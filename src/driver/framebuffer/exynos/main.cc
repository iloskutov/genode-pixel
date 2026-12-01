/*
 * \brief  Framebuffer driver for the display of the Google Pixel 7
 * \author Norman Feske
 * \author Ivan Loskutov
 * \date   2026-09-30
 *
 * Derived from the framebuffer driver for the Allwinner A64 SoC of the
 * genode-allwinner repository.
 */

/*
 * Copyright (C) 2021 Genode Labs GmbH
 *
 * This file is distributed under the terms of the GNU General Public License
 * version 2.
 */

#include <base/attached_rom_dataspace.h>
#include <base/component.h>
#include <cpu/cache.h>
#include <capture_session/connection.h>
#include <os/pixel_rgb888.h>
#include <util/reconstructible.h>
#include <lx_emul/fb.h>
#include <lx_emul/init.h>
#include <lx_kit/env.h>
#include <lx_kit/init.h>

namespace Framebuffer {
	using namespace Genode;
	struct Driver;
}


struct Framebuffer::Driver
{
	Env                  & env;
	Attached_rom_dataspace dtb_rom { env, "dtb" };
	Attached_rom_dataspace config  { env, "config" };

	/*
	 * config display="on|off" switches the panel via DPMS,
	 * brightness="1..100" (percent) sets the panel's backlight level
	 */
	bool     _display_on = true;
	unsigned _brightness = 0;   /* 0: as the boot loader left it */

	void _handle_config()
	{
		config.update();

		bool const on = config.node().attribute_value("display", String<8>("on")) != "off";
		if (on != _display_on) {
			_display_on = on;
			lx_emul_framebuffer_power(on);
		}

		unsigned const brightness = config.node().attribute_value("brightness", 0u);
		if (brightness >= 1 && brightness <= 100 && brightness != _brightness) {
			_brightness = brightness;
			lx_emul_framebuffer_brightness(brightness);
		}

		Lx_kit::env().scheduler.execute();
	}

	Signal_handler<Driver> _config_handler { env.ep(), *this, &Driver::_handle_config };

	class Fb
	{
		private:

			Capture::Connection         _capture;
			Capture::Area const         _size;
			Capture::Connection::Screen _captured_screen;
			void                      * _base;

			/*
			 * config capture_scanout (default yes, read at start): the display
			 * reads nitpicker's capture buffers instead of the driver's own
			 * buffer, so nothing is copied. Two sessions, one per buffer
			 * shown in turn: nitpicker tracks the changes per session, so
			 * a capture brings each buffer up to date by itself. Both are
			 * imported into the display's address space (display SysMMU)
			 * at the first paint; if that fails, the driver copies into
			 * its own buffer as without the option.
			 */
			Constructible<Capture::Connection>         _capture2 { };
			Constructible<Capture::Connection::Screen> _screen2  { };

			struct Scanout { addr_t bus_addr; void *fb; } _scanout[2] { };

			enum class Scanout_state { OFF, PENDING, ON } _scanout_state { Scanout_state::OFF };

			Capture::Connection &_session(unsigned i) {
				return i ? *_capture2 : _capture; }

			/*
			 * Import 'size' bytes of capture buffer 'i' and make a
			 * framebuffer over them, nullptr or the reason of a failure
			 */
			char const *_import(unsigned i, size_t size, Scanout &s)
			{
				Dma::Connection &dma = Lx_kit::env().dma;

				using Import_error = Dma::Session::Import_error;

				char const *failure = nullptr;
				dma.import(_session(i).dataspace(), 0, size).with_result(
					[&] (Dma::Session::Import const &import) { s.bus_addr = import.bus_addr; },
					[&] (Import_error e) {
						failure = e == Import_error::DENIED  ? "import denied"
						        : e == Import_error::INVALID ? "import invalid"
						        :                              "import failed"; });
				if (failure)
					return failure;

				/* the DPP's base-address register has 32 bit */
				if ((uint64_t)s.bus_addr + size > 1ULL << 32) {
					dma.release(s.bus_addr);
					return "capture buffer above 4 GiB for the display (SysMMU off?)";
				}

				s.fb = lx_emul_framebuffer_import_fb(s.bus_addr, size, _size.w, _size.h);
				if (!s.fb) {
					dma.release(s.bus_addr);
					return "framebuffer over a capture buffer failed";
				}
				return nullptr;
			}

			/*
			 * Import both capture buffers, or none. Runs before the first
			 * capture: no plane has shown a capture buffer when an import
			 * is released again.
			 */
			void _import_scanout()
			{
				/* as Capture::Session::buffer_bytes defines it */
				size_t const size = align_addr(_size.count() * sizeof(Capture::Pixel),
				                               { 12 });

				char const *failure  = nullptr;
				unsigned    imported = 0;
				for (; imported < 2 && !failure; )
					if (!(failure = _import(imported, size, _scanout[imported])))
						imported++;

				if (failure) {
					for (unsigned i = 0; i < imported; i++) {
						lx_emul_framebuffer_import_fb_free(_scanout[i].fb);
						Lx_kit::env().dma.release(_scanout[i].bus_addr);
					}
					_scanout[0] = { }; _scanout[1] = { };
					_screen2.destruct();
					_capture2.destruct();
					_scanout_state = Scanout_state::OFF;
					warning("capture_scanout: ", failure, ", copying into the driver's buffer");
					return;
				}

				log("capture_scanout: the display shows the capture buffers at ",
				    Hex(_scanout[0].bus_addr), " and ", Hex(_scanout[1].bus_addr));
				_scanout_state = Scanout_state::ON;
			}

			/*
			 * Write the captured rows back from the data cache
			 *
			 * DECON only reads the buffer and the driver never reads what
			 * a device wrote: no invalidation, the lines stay in the cache.
			 */
			static void _clean(addr_t addr, size_t size)
			{
				enum { LINE = 64 };

				addr_t const end = addr + size;
				for (addr_t a = addr & ~(addr_t)(LINE - 1); a < end; a += LINE)
					asm volatile ("dc cvac, %0" :: "r" (a));
				asm volatile ("dsb sy");
			}

			size_t _paint_scanout(unsigned const i)
			{
				Capture::Rect rect { };
				_session(i).capture_at(Capture::Point(0, 0)).for_each_rect(
					[&] (Capture::Rect const r) {
						rect = rect.area.count() ? Capture::Rect::compound(rect, r) : r; });

				if (!rect.area.count())
					return 0;

				Capture::Pixel const *base = nullptr;
				(i ? *_screen2 : _captured_screen).with_texture(
					[&] (Texture<Capture::Pixel> const &texture) { base = texture.pixel(); });

				size_t const pitch = _size.w * sizeof(Capture::Pixel);
				_clean((addr_t)base + rect.y1() * pitch, rect.h() * pitch);
				return rect.area.count();
			}

			/*
			 * Non_copyable
			 */
			Fb(const Fb&);
			Fb & operator=(const Fb&);

		public:

			void *scanout_fb(unsigned index) const
			{
				return _scanout_state == Scanout_state::ON ? _scanout[index & 1].fb
				                                           : nullptr;
			}

			/**
			 * Paint captured pixels into the framebuffer
			 *
			 * The framebuffer is cached memory, read by DECON's DMA: the rows
			 * of the painted area are cleaned from the data cache.
			 *
			 * \return number of pixels painted
			 */
			size_t paint(unsigned index)
			{
				using Pixel = Capture::Pixel;

				if (_scanout_state == Scanout_state::PENDING)
					_import_scanout();

				if (_scanout_state == Scanout_state::ON)
					return _paint_scanout(index & 1);

				Surface<Pixel> surface((Pixel*)_base, _size);
				Capture::Rect const rect = _captured_screen.apply_to_surface(surface);
				if (!rect.area.count())
					return 0;

				size_t const pitch = _size.w * sizeof(Pixel);
				cache_clean_invalidate_data((addr_t)_base + rect.y1() * pitch,
				                            rect.h() * pitch);
				return rect.area.count();
			}

			void capture_stopped()
			{
				_capture.capture_stopped();
				if (_capture2.constructed())
					_capture2->capture_stopped();
			}

			void wakeup_sigh(Signal_context_capability sigh)
			{
				_capture.wakeup_sigh(sigh);
				if (_capture2.constructed())
					_capture2->wakeup_sigh(sigh);
			}

			Fb(Env & env, void * base, unsigned xres, unsigned yres, bool scanout)
			:
				_capture(env),
				_size{xres, yres},
				_captured_screen(_capture, env.rm(), { .px       = _size,
				                                       .mm       = { },
				                                       .viewport = { { }, _size },
				                                       .rotate   = { },
				                                       .flip     = { } }),
				_base(base)
			{
				if (!scanout)
					return;

				_capture2.construct(env);
				_screen2.construct(*_capture2, env.rm(),
				                   Capture::Connection::Screen::Attr {
				                       .px       = _size,
				                       .mm       = { },
				                       .viewport = { { }, _size },
				                       .rotate   = { },
				                       .flip     = { } });
				_scanout_state = Scanout_state::PENDING;
			}
	};

	Constructible<Fb> fb {};

	/*
	 * Capture as in the Intel display driver: the lx update task (lx_user.c)
	 * paints and commits in sequence, and stops capturing after a few rounds
	 * without changes; nitpicker's wakeup signal resumes it.
	 */
	void _handle_wakeup()
	{
		lx_emul_framebuffer_wakeup();
		Lx_kit::env().scheduler.execute();
	}

	Signal_handler<Driver> _wakeup_handler { env.ep(), *this, &Driver::_handle_wakeup };

	/**
	 * Paint captured changes, return true if the framebuffer changed
	 */
	bool capture(bool may_stop, unsigned index)
	{
		if (!fb.constructed())
			return false;

		if (fb->paint(index))
			return true;

		if (may_stop)
			fb->capture_stopped();

		return false;
	}

	Signal_handler<Driver> _signal_handler {
		env.ep(), *this, &Driver::_handle_signal };

	void _handle_signal()
	{
		Lx_kit::env().scheduler.execute();
	}

	Driver(Env & env) : env(env)
	{
		Lx_kit::initialize(env, _signal_handler);
		env.exec_static_constructors();
	}

	void start()
	{
		log("--- exynos-drm framebuffer driver started ---");

		lx_emul_start_kernel(dtb_rom.local_addr<void>());

		config.sigh(_config_handler);
		_handle_config();
	}
};


static Framebuffer::Driver & driver(Genode::Env & env)
{
	static Framebuffer::Driver driver(env);
	return driver;
}


/**
 * Can be called already as side-effect of `lx_emul_start_kernel`,
 * that's why the Driver object needs to be constructed already here.
 */
extern "C" void lx_emul_framebuffer_ready(void * base, unsigned long,
                                          unsigned xres, unsigned yres)
{
	Genode::Env & env = Lx_kit::env().env;
	Framebuffer::Driver &drv = driver(env);
	drv.fb.construct(env, base, xres, yres,
	                 drv.config.node().attribute_value("capture_scanout", true));
	drv.fb->wakeup_sigh(drv._wakeup_handler);
}


extern "C" int lx_emul_framebuffer_capture(int may_stop, unsigned index)
{
	return driver(Lx_kit::env().env).capture(may_stop, index);
}


extern "C" void *lx_emul_framebuffer_scanout_fb(unsigned index)
{
	Framebuffer::Driver &drv = driver(Lx_kit::env().env);
	return drv.fb.constructed() ? drv.fb->scanout_fb(index) : nullptr;
}


void Component::construct(Genode::Env &env)
{
	driver(env).start();
}
