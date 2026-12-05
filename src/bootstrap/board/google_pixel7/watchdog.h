/*
 * \brief   Watchdog timers of the Google Pixel 7 at the hand-off to bootstrap
 * \author  Ivan Loskutov
 * \date    2026-10-01
 *
 * The register layout is taken from the Linux driver
 * drivers/watchdog/s3c2410_wdt.c.
 */

/*
 * SPDX-License-Identifier: MIT
 */

#ifndef _BOOTSTRAP__BOARD__GOOGLE_PIXEL7__WATCHDOG_H_
#define _BOOTSTRAP__BOARD__GOOGLE_PIXEL7__WATCHDOG_H_

#include <cpu/mmio_access.h>

namespace Watchdog {

	enum : Genode::addr_t {
		CLUSTER0_BASE = 0x10060000,
		CLUSTER1_BASE = 0x10070000,
		WTCON         = 0x0,
	};

	/*
	 * The boot loader hands over with the watchdog timers running. The timer
	 * of cluster 1 raises an FIQ routed to the secure world, which tries to
	 * save a debug snapshot and hangs the system instead of resetting it.
	 * The timer of cluster 0 resets the phone (RST_STAT
	 * "CLUSTER0_NONCPU_WDTRESET"), the boot loader then reports "APC
	 * Watchdog Early" and keeps the ramoops memory. The platform driver
	 * (gs201_platform) restarts it periodically.
	 *
	 * Called before the MMU is enabled.
	 */

	/**
	 * Stop the timer of cluster 1, cluster 0 keeps running
	 */
	static inline void stop_cluster1()
	{
		Hw::mmio_write<Genode::uint32_t>(CLUSTER1_BASE + WTCON, 0);
	}

	/**
	 * Stop the timers of both clusters
	 *
	 * Only for images without the platform driver ('WATCHDOG=off'), as
	 * nothing restarts the timer of cluster 0 there.
	 */
	static inline void stop()
	{
		Hw::mmio_write<Genode::uint32_t>(CLUSTER0_BASE + WTCON, 0);
		stop_cluster1();
	}
}

#endif /* _BOOTSTRAP__BOARD__GOOGLE_PIXEL7__WATCHDOG_H_ */
