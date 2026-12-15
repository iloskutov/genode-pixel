/*
 * \brief  Interface between the Linux side and the Genode side of the Aoc
 *         session of pixel_audio
 * \date   2026-12-15
 */

/*
 * SPDX-License-Identifier: MIT
 */

#ifndef _PIXEL_AUDIO__AOC_CLIENT_H_
#define _PIXEL_AUDIO__AOC_CLIENT_H_

#ifdef __cplusplus
extern "C" {
#endif

enum { PIXEL_AUDIO_AOC_MAX_SERVICES = 128 };

struct pixel_audio_aoc_info
{
	void          *dram;         /* local mapping of the carveout */
	unsigned long  dram_phys;
	unsigned long  dram_size;
	unsigned long  ipc_offset;
	unsigned       services;
};

/* Genode side (aoc_connection.cc) */

/**
 * Open the Aoc session and map the AoC DRAM, blocks until the AoC is online
 */
bool pixel_audio_aoc_connect(struct pixel_audio_aoc_info *);
bool pixel_audio_aoc_allowed(unsigned index);
bool pixel_audio_aoc_notify(unsigned index);

/* Linux side (aoc_client.c) */

/**
 * Stage "aoc": connect, add the granted services to the bus "aoc"
 */
int  pixel_audio_aoc_start(void);

/**
 * A signal of the session: an interrupt of the services or a state change
 */
void pixel_audio_aoc_signal(void);

#ifdef __cplusplus
}
#endif

#endif /* _PIXEL_AUDIO__AOC_CLIENT_H_ */
