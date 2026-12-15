/*
 * \brief  Genode side of the Aoc session of pixel_audio
 * \date   2026-12-15
 */

/*
 * SPDX-License-Identifier: MIT
 */

#include <base/env.h>
#include <util/reconstructible.h>
#include <aoc_session/connection.h>
#include <lx_kit/env.h>

#include "aoc_client.h"

namespace Pixel_audio {

	using namespace Genode;

	struct Aoc_client;
}


struct Pixel_audio::Aoc_client
{
	Env &_env;

	Aoc::Connection _aoc { _env };

	Aoc::Session::Info    const _info    { _aoc.info() };
	Aoc::Session::Allowed const _allowed { _aoc.allowed() };

	addr_t _dram = 0;   /* local address of the AoC DRAM */

	Signal_handler<Aoc_client> _signal_handler {
		_env.ep(), *this, &Aoc_client::_handle_signal };

	void _handle_signal()
	{
		pixel_audio_aoc_signal();
		Lx_kit::env().scheduler.execute();
	}

	Aoc_client(Env &env) : _env(env)
	{
		_env.rm().attach(_aoc.dram(), {
			.size       = { },  .offset    = { },
			.use_at     = { },  .at        = { },
			.executable = { },  .writeable = true
		}).with_result(
			[&] (Local::Constrained_region_map::Attachment &a) {
				a.deallocate = false;
				_dram = addr_t(a.ptr); },
			[&] (Local::Constrained_region_map::Error) {
				error("pixel_audio: cannot map the AoC DRAM"); });

		_aoc.sigh(_signal_handler);
	}
};


static Genode::Constructible<Pixel_audio::Aoc_client> _aoc_client;

static Genode::Env *_env;

extern "C" void pixel_audio_aoc_init(Genode::Env &env) { _env = &env; }


extern "C" bool pixel_audio_aoc_connect(struct pixel_audio_aoc_info *info)
{
	if (!_env)
		return false;

	_aoc_client.construct(*_env);

	Pixel_audio::Aoc_client const &c = *_aoc_client;
	if (!c._dram || !c._info.online)
		return false;

	info->dram       = (void *)c._dram;
	info->dram_phys  = c._info.dram_phys;
	info->dram_size  = c._info.dram_size;
	info->ipc_offset = c._info.ipc_offset;
	info->services   = c._info.services;
	return true;
}


extern "C" bool pixel_audio_aoc_allowed(unsigned index)
{
	return _aoc_client.constructed() && _aoc_client->_allowed.contains(index);
}


extern "C" bool pixel_audio_aoc_notify(unsigned index)
{
	return _aoc_client.constructed() && _aoc_client->_aoc.notify(index);
}
