/*
 * \brief  Genode side of the Aoc sessions
 * \date   2026-12-15
 *
 * The policy of a session names the services it may use, by name or name
 * prefix. A service belongs to one session at a time, a session whose
 * services are taken is denied. The services of the channel nodes (acd.c)
 * are never handed out.
 *
 * ! + policy | label_prefix: pixel_audio
 * !   + service | prefix: audio_
 * !   + service | name: control
 */

/*
 * SPDX-License-Identifier: MIT
 */

#include <base/attached_rom_dataspace.h>
#include <base/heap.h>
#include <base/session_object.h>
#include <os/session_policy.h>
#include <root/component.h>
#include <aoc_session/aoc_session.h>
#include <lx_kit/env.h>

#include "aoc_session.h"

namespace Pixel_aoc {

	using namespace Genode;

	struct Session_component;
	struct Root;
}


static Genode::Env *_env;

extern "C" void pixel_aoc_session_init(Genode::Env &env) { _env = &env; }


struct Pixel_aoc::Session_component : Session_object<Aoc::Session>
{
	Allowed const _allowed;

	Dataspace_capability const _dram;

	Signal_context_capability _sigh { };

	Session_component(Entrypoint &ep, Resources const &resources,
	                  Label const &label, Allowed const &allowed,
	                  Dataspace_capability dram)
	:
		Session_object(ep, resources, label), _allowed(allowed), _dram(dram)
	{
		for (unsigned i = 0; i < MAX_SERVICES; i++)
			if (_allowed.contains(i))
				pixel_aoc_claim(i, this);
	}

	~Session_component()
	{
		for (unsigned i = 0; i < MAX_SERVICES; i++)
			if (_allowed.contains(i))
				pixel_aoc_release(i);
	}

	void signal()
	{
		if (_sigh.valid())
			Signal_transmitter(_sigh).submit();
	}

	/* Aoc::Session */

	Dataspace_capability dram() override { return _dram; }

	Info info() override
	{
		struct pixel_aoc_info i { };
		if (pixel_aoc_info(&i))
			return { };

		return { .dram_phys  = i.dram_phys,  .dram_size = i.dram_size,
		         .ipc_offset = i.ipc_offset, .services  = i.services,
		         .online     = 1 };
	}

	Allowed allowed() override { return _allowed; }

	void sigh(Signal_context_capability sigh) override { _sigh = sigh; }

	bool notify(unsigned index) override
	{
		if (!_allowed.contains(index))
			return false;

		pixel_aoc_notify(index);
		Lx_kit::env().scheduler.execute();
		return true;
	}
};


struct Pixel_aoc::Root : Root_component<Session_component>
{
	Env &_env;

	Attached_rom_dataspace _config { _env, "config" };

	/* services claimed by a session */
	Aoc::Session::Allowed _claimed { };

	Dataspace_capability _dram()
	{
		struct pixel_aoc_info info { };
		if (pixel_aoc_info(&info))
			return { };

		Dataspace_capability cap { };
		Lx_kit::env().devices.for_each([&] (Lx_kit::Device &device) {
			device.for_each_io_mem([&] (Lx_kit::Device::Io_mem &io) {
				if (io.addr == info.dram_phys && io.io_mem.constructed())
					cap = io.io_mem->cap(); }); });
		return cap;
	}

	Aoc::Session::Allowed _allowed(Node const &policy)
	{
		Aoc::Session::Allowed allowed { };

		unsigned const n = min(pixel_aoc_services(), unsigned(Aoc::Session::MAX_SERVICES));

		for (unsigned i = 0; i < n; i++) {
			char const *name = pixel_aoc_service_name(i);
			if (!name || pixel_aoc_service_bound(i))
				continue;

			bool match = false;
			policy.for_each_sub_node("service", [&] (Node const &service) {
				using Name = String<32>;
				Name const exact  = service.attribute_value("name",   Name());
				Name const prefix = service.attribute_value("prefix", Name());
				if ((exact.valid()  && exact == name)
				 || (prefix.valid() && !strcmp(prefix.string(), name, prefix.length() - 1)))
					match = true; });

			if (match)
				allowed.mask[i/64] |= 1ULL << (i % 64);
		}
		return allowed;
	}

	Create_result _create_session(char const *args) override
	{
		Session_label const label = label_from_args(args);

		_config.update();

		return with_matching_policy(label, _config.node(),

			[&] (Node const &policy) -> Create_result {

				Aoc::Session::Allowed const allowed = _allowed(policy);

				for (unsigned i = 0; i < Aoc::Session::MAX_SERVICES/64; i++)
					if (allowed.mask[i] & _claimed.mask[i]) {
						warning("denied '", label, "': a service is in use");
						return Session_error::DENIED;
					}

				Dataspace_capability const dram = _dram();
				if (!dram.valid()) {
					error("no AoC DRAM for '", label, "'");
					return Session_error::DENIED;
				}

				for (unsigned i = 0; i < Aoc::Session::MAX_SERVICES/64; i++)
					_claimed.mask[i] |= allowed.mask[i];

				return *new (md_alloc())
					Session_component(_env.ep(), session_resources_from_args(args),
					                  label, allowed, dram);
			},
			[&] () -> Create_result {
				warning("no policy for '", label, "'");
				return Session_error::DENIED; });
	}

	void _destroy_session(Session_component &session) override
	{
		Aoc::Session::Allowed const allowed = session.allowed();
		for (unsigned i = 0; i < Aoc::Session::MAX_SERVICES/64; i++)
			_claimed.mask[i] &= ~allowed.mask[i];

		Genode::destroy(md_alloc(), &session);
	}

	Root(Env &env, Allocator &md_alloc)
	: Root_component<Session_component>(env.ep(), md_alloc), _env(env) { }
};


extern "C" void pixel_aoc_session_signal(void *ctx)
{
	static_cast<Pixel_aoc::Session_component *>(ctx)->signal();
}


extern "C" void pixel_aoc_session_announce(void)
{
	using namespace Pixel_aoc;

	static Sliced_heap sliced_heap { _env->ram(), _env->rm() };
	static Pixel_aoc::Root root     { *_env, sliced_heap };

	_env->parent().announce(_env->ep().manage(root));
}
