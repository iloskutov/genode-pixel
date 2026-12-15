/*
 * \brief  Interface between the Linux side and the Genode side of the
 *         Aoc sessions
 * \date   2026-12-15
 */

/*
 * SPDX-License-Identifier: MIT
 */

#ifndef _PIXEL_AOC__AOC_SESSION_H_
#define _PIXEL_AOC__AOC_SESSION_H_

#ifdef __cplusplus
extern "C" {
#endif

enum { PIXEL_AOC_MAX_SERVICES = 128 };

struct pixel_aoc_info
{
	unsigned long dram_phys;
	unsigned long dram_size;
	unsigned long ipc_offset;
	unsigned      services;
};

/* Linux side (aoc_session.c) */

unsigned    pixel_aoc_services(void);   /* 0 while the AoC is not online */
char const *pixel_aoc_service_name(unsigned index);

/* the service is used by a driver of this component (channel nodes) */
bool        pixel_aoc_service_bound(unsigned index);
int         pixel_aoc_info(struct pixel_aoc_info *);

/**
 * Hand the mailbox interrupts of a service to a session
 *
 * \return false if the service does not exist or is claimed already
 */
bool pixel_aoc_claim(unsigned index, void *ctx);
void pixel_aoc_release(unsigned index);

/**
 * Ring the AoC for a service, from the component's notify thread
 */
void pixel_aoc_notify(unsigned index);

/* Genode side (aoc_server.cc) */

void pixel_aoc_session_announce(void);
void pixel_aoc_session_signal(void *ctx);

#ifdef __cplusplus
}
#endif

#endif /* _PIXEL_AOC__AOC_SESSION_H_ */
