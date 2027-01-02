/*
 * \brief  UFS storage driver for the Google Pixel 7
 * \author Ivan Loskutov
 * \date   2026-10-28
 */

/*
 * SPDX-License-Identifier: MIT
 */

#include <base/attached_rom_dataspace.h>
#include <base/component.h>
#include <os/reporter.h>
#include <lx_emul/init.h>
#include <lx_emul/shared_dma_buffer.h>
#include <lx_kit/env.h>
#include <lx_kit/init.h>
#include <lx_user/io.h>
#include <genode_c_api/block.h>

/* local includes */
#include <boot_unit.h>

/* genode_block.cc */
void genode_block_await_units(Genode::Node const &config);

namespace Ufs_driver {
	using namespace Genode;
	struct Main;
}


struct Ufs_driver::Main
{
	Env &_env;

	Attached_rom_dataspace _config_rom { _env, "config" };
	Attached_rom_dataspace _dtb_rom    { _env, "dtb" };

	Signal_handler<Main> _signal_handler {
		_env.ep(), *this, &Main::_handle_signal };

	Signal_handler<Main> _config_handler {
		_env.ep(), *this, &Main::_handle_config };

	void _handle_signal()
	{
		lx_user_handle_io();
		Lx_kit::env().scheduler.execute();
		genode_block_notify_peers();
	}

	void _handle_config()
	{
		_config_rom.update();
		genode_block_apply_config(_config_rom.node());
	}

	/*
	 * The enabled boot unit, with 'boot_unit: yes' in the config: the ROM
	 * names the wanted one, the report the one of the device
	 */
	struct Boot_unit : Noncopyable
	{
		Attached_rom_dataspace rom;
		Expanding_reporter     reporter;

		Signal_handler<Boot_unit> handler;

		void handle()
		{
			rom.update();
			lx_user_boot_unit_update();
			Lx_kit::env().scheduler.execute();
		}

		Boot_unit(Env &env)
		:
			rom(env, "boot_unit"), reporter(env, "boot_unit", "boot_unit"),
			handler(env.ep(), *this, &Boot_unit::handle)
		{
			rom.sigh(handler);
		}
	};

	Constructible<Boot_unit> _boot_unit { };

	static Main *&_main() { static Main *main; return main; }

	static void with_boot_unit(auto const &fn)
	{
		if (_main() && _main()->_boot_unit.constructed())
			fn(*_main()->_boot_unit);
	}

	Main(Env &env) : _env(env)
	{
		Lx_kit::initialize(_env, _signal_handler);
		_env.exec_static_constructors();

		_main() = this;
		if (_config_rom.node().attribute_value("boot_unit", false))
			_boot_unit.construct(_env);

		genode_block_init(genode_env_ptr(env),
		                  genode_allocator_ptr(Lx_kit::env().heap),
		                  genode_signal_handler_ptr(_signal_handler),
		                  lx_emul_shared_dma_buffer_allocate,
		                  lx_emul_shared_dma_buffer_free);

		_config_rom.sigh(_config_handler);
		_handle_config();
		genode_block_await_units(_config_rom.node());

		lx_emul_start_kernel(_dtb_rom.local_addr<void>());
	}
};


int genode_boot_unit_used()
{
	int used = 0;
	Ufs_driver::Main::with_boot_unit([&] (auto &) { used = 1; });
	return used;
}


unsigned genode_boot_unit_wanted()
{
	unsigned wanted = 0;
	Ufs_driver::Main::with_boot_unit([&] (auto &unit) {
		if (unit.rom.valid())
			wanted = unit.rom.node().attribute_value("enabled", 0u); });
	return wanted;
}


void genode_boot_unit_report(unsigned enabled)
{
	Ufs_driver::Main::with_boot_unit([&] (auto &unit) {
		unit.reporter.generate([&] (Genode::Generator &g) {
			g.attribute("enabled", enabled); }); });
}


void Component::construct(Genode::Env &env)
{
	static Ufs_driver::Main main(env);
}
