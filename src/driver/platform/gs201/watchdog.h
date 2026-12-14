/*
 * \brief  Watchdog of cluster 0 of the GS201, kept from resetting the phone
 * \author Ivan Loskutov
 * \date   2026-12-05
 *
 * The boot loader leaves the watchdog timer of cluster 0 running and
 * bootstrap keeps it (unless built with 'WATCHDOG=off'). A thread of its
 * own restarts the timer every 'period_ms', so a hang of the whole system
 * (the kernel, the hypervisor, a lockup when overheated) resets the phone,
 * while a busy entrypoint of the driver does not. A kernel that restarts
 * the timer itself (muesli: only while every CPU is alive) keeps its
 * registers: the driver goes without. The register layout is that of the
 * Linux driver drivers/watchdog/s3c2410_wdt.c.
 */

/*
 * SPDX-License-Identifier: MIT
 */

#ifndef _SRC__DRIVER__PLATFORM__GS201__WATCHDOG_H_
#define _SRC__DRIVER__PLATFORM__GS201__WATCHDOG_H_

#include <base/attached_io_mem_dataspace.h>
#include <util/reconstructible.h>
#include <base/thread.h>
#include <timer_session/connection.h>

namespace Driver { struct Watchdog; }


struct Driver::Watchdog : Genode::Thread
{
	enum : Genode::addr_t { BASE = 0x10060000, SIZE = 0x1000 };

	enum : unsigned { WTCON = 0x0, WTDAT = 0x4, WTCNT = 0x8 };

	enum : Genode::uint32_t { WTCON_ENABLE = 1u << 5, WTCON_RESET = 1u << 0 };

	Genode::Env &_env;

	unsigned const _period_ms;

	Genode::Constructible<Genode::Attached_io_mem_dataspace> _mmio { };

	Timer::Connection _timer { _env };

	Genode::uint32_t volatile &_reg(unsigned offset) {
		return *(Genode::uint32_t volatile *)(_mmio->local_addr<char>() + offset); }

	void entry() override
	{
		Genode::uint32_t const con = _reg(WTCON);

		if (!(con & WTCON_ENABLE)) {
			Genode::log("watchdog: off (WTCON=", Genode::Hex(con), ")");
			return;
		}

		Genode::log("watchdog: restarted every ", _period_ms, " ms (WTCON=",
		            Genode::Hex(con), " WTDAT=", Genode::Hex(_reg(WTDAT)), ")");

		for (;;) {
			_reg(WTCNT) = _reg(WTDAT);
			_timer.msleep(_period_ms);
		}
	}

	Watchdog(Genode::Env &env, unsigned period_ms)
	:
		Genode::Thread(env, "watchdog", Stack_size { 4096 * sizeof(long) }),
		_env(env), _period_ms(period_ms)
	{
		try { _mmio.construct(_env, BASE, SIZE); }
		catch (Genode::Attached_dataspace::Invalid_dataspace) {
			Genode::log("watchdog: restarted by the kernel");
			return;
		}
		start();
	}
};

#endif /* _SRC__DRIVER__PLATFORM__GS201__WATCHDOG_H_ */
