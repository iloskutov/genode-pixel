/*
 * \brief  Aoc session: services of the AoC for a driver that runs their
 *         vendor service driver (e.g. aoc_alsa in pixel_audio)
 * \date   2026-12-15
 *
 * The server owns the AoC: it loads and starts the firmware and handles
 * the mailbox interrupts. A client gets the AoC DRAM carveout, in which the
 * services' queues and rings live, runs the shared-memory side of the
 * services itself (aoc_ipc_core.c, aoc_service_core.c), and asks the server
 * to ring the AoC after it wrote. The server's policy names the services a
 * client may use. A session is created only while the AoC is online.
 */

/*
 * SPDX-License-Identifier: MIT
 */

#ifndef _INCLUDE__AOC_SESSION__AOC_SESSION_H_
#define _INCLUDE__AOC_SESSION__AOC_SESSION_H_

#include <base/rpc_client.h>
#include <base/signal.h>
#include <dataspace/capability.h>
#include <session/session.h>

namespace Aoc {

	using namespace Genode;

	struct Session;
	struct Session_client;
}


struct Aoc::Session : Genode::Session
{
	static char const *service_name() { return "Aoc"; }

	enum { CAP_QUOTA = 4, RAM_QUOTA = 16*1024 };

	enum { MAX_SERVICES = 128 };

	struct Info
	{
		uint64_t dram_phys;     /* physical base of the carveout */
		uint64_t dram_size;
		uint64_t ipc_offset;    /* of the IPC region in the carveout */
		uint32_t services;      /* number of services of the firmware */
		uint32_t online;        /* 0 once the AoC went down (SSR) */
	};

	/* the services the client may use, bit i for service index i */
	struct Allowed
	{
		uint64_t mask[MAX_SERVICES/64];

		bool contains(unsigned i) const {
			return i < MAX_SERVICES && (mask[i/64] >> (i % 64)) & 1; }
	};

	/**
	 * The AoC DRAM carveout, write-combined
	 */
	virtual Dataspace_capability dram() = 0;

	virtual Info info() = 0;

	virtual Allowed allowed() = 0;

	/**
	 * Signal after a mailbox interrupt of one of the allowed services and
	 * on a change of 'info().online'
	 *
	 * The client checks all its services that wait, as the AoC core does
	 * for the services of an interrupt.
	 */
	virtual void sigh(Signal_context_capability) = 0;

	/**
	 * Ring the AoC for service 'index' after a write to it
	 *
	 * \return false if the service is not allowed
	 */
	virtual bool notify(unsigned index) = 0;

	GENODE_RPC(Rpc_dram,    Dataspace_capability, dram);
	GENODE_RPC(Rpc_info,    Info, info);
	GENODE_RPC(Rpc_allowed, Allowed, allowed);
	GENODE_RPC(Rpc_sigh,    void, sigh, Signal_context_capability);
	GENODE_RPC(Rpc_notify,  bool, notify, unsigned);
	GENODE_RPC_INTERFACE(Rpc_dram, Rpc_info, Rpc_allowed, Rpc_sigh, Rpc_notify);
};


struct Aoc::Session_client : Rpc_client<Session>
{
	explicit Session_client(Capability<Session> cap) : Rpc_client<Session>(cap) { }

	Dataspace_capability dram()    override { return call<Rpc_dram>(); }
	Info                 info()    override { return call<Rpc_info>(); }
	Allowed              allowed() override { return call<Rpc_allowed>(); }

	void sigh(Signal_context_capability sigh) override { call<Rpc_sigh>(sigh); }

	bool notify(unsigned index) override { return call<Rpc_notify>(index); }
};

#endif /* _INCLUDE__AOC_SESSION__AOC_SESSION_H_ */
