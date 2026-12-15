/*
 * \brief  DDE audio driver of the Pixel 7: sound card on the AoC, sessions
 * \author Ivan Loskutov
 * \date   2026-10-01
 *
 * Two ROMs configure the driver: 'settings' holds what is fixed for a boot
 * (verbosity, firmware sizes), 'config' is the mixer policy and changes at
 * run time (audio.cc). The AoC is the AoC driver's, reached through an Aoc
 * session (aoc_connection.cc).
 */

/*
 * SPDX-License-Identifier: MIT
 */

#include <base/attached_rom_dataspace.h>
#include <base/component.h>
#include <lx_emul/init.h>
#include <lx_kit/env.h>
#include <lx_kit/init.h>

#include "pixel_audio.h"
#include "audio_main.h"

extern "C" void lx_emul_rom_firmware_size(char const *name, unsigned long size);
extern "C" void pixel_audio_aoc_init(Genode::Env &);

namespace Pixel_audio {
	using namespace Genode;
	struct Main;
}


struct pixel_audio_config pixel_audio_config;


struct Pixel_audio::Main
{
	Env &_env;

	Attached_rom_dataspace _dtb_rom  { _env, "dtb" };
	Attached_rom_dataspace _settings { _env, "settings" };

	Signal_handler<Main> _signal_handler {
		_env.ep(), *this, &Main::_handle_signal };

	void _handle_signal()
	{
		Lx_kit::env().scheduler.execute();
	}

	/**
	 * Read the settings once, the bring-up runs once per boot
	 */
	void _read_config()
	{
		Node const config = _settings.node();

		struct pixel_audio_config &c = pixel_audio_config;

		c.verbose = config.attribute_value("verbose", false);

		/* exact sizes of firmware images, ROM dataspaces are page-rounded */
		config.for_each_sub_node("firmware", [&] (Node const &node) {
			using Name = String<64>;
			Name          const name = node.attribute_value("name", Name());
			unsigned long const size = node.attribute_value("size", 0UL);
			if (name.valid() && size)
				lx_emul_rom_firmware_size(name.string(), size);
		});

	}

	Main(Env &env) : _env(env)
	{
		log("--- Pixel audio driver ---");

		Lx_kit::initialize(_env, _signal_handler);
		_env.exec_static_constructors();

		_read_config();

		pixel_audio_aoc_init(_env);

		/* the 'config' ROM of the sound card, consumed from stage "play" on */
		audio_init(_env);

		lx_emul_start_kernel(_dtb_rom.local_addr<void>());
	}
};


void Component::construct(Genode::Env &env)
{
	static Pixel_audio::Main main(env);
}
