/*
 * \brief  Interface between the Linux side (acd.c) and the Genode side
 *         (acd_server.cc) of the channel nodes
 * \date   2026-12-15
 *
 * The Android_chardev sessions run on entrypoints of their own: they post a
 * request, wake up the component's entrypoint and wait until a Linux worker
 * task executed it.
 */

/*
 * SPDX-License-Identifier: MIT
 */

#ifndef _PIXEL_AOC__ACD_H_
#define _PIXEL_AOC__ACD_H_

#ifdef __cplusplus
extern "C" {
#endif

enum pixel_aoc_acd_op {
	PIXEL_AOC_ACD_OPEN, PIXEL_AOC_ACD_CLOSE, PIXEL_AOC_ACD_READ,
	PIXEL_AOC_ACD_WRITE, PIXEL_AOC_ACD_IOCTL };

enum { PIXEL_AOC_ACD_READABLE = 1, PIXEL_AOC_ACD_WRITABLE = 2,
       PIXEL_AOC_ACD_HANGUP   = 4 };

struct pixel_aoc_acd_request
{
	enum pixel_aoc_acd_op op;

	char const *name;           /* in:     node name (OPEN) */
	void       *file;           /* in/out: result of OPEN, input of all others */
	void       *buf;            /* session buffer */
	unsigned long len;          /* READ/WRITE: size, IOCTL: input bytes in 'buf' */
	unsigned long out_cap;      /* IOCTL: output bytes expected in 'buf' */
	unsigned long cmd, arg;     /* IOCTL */

	long result;                /* out: Linux return value (negative errno) */
	int  would_block;           /* out: READ found no message */

	struct pixel_aoc_acd_request *next;
};


/* Linux side (acd.c) */

/* READABLE | WRITABLE | HANGUP of an open file, callable from any thread */
unsigned pixel_aoc_acd_ready(void *file);

/* the AoC is online: start the workers, announce the service */
void pixel_aoc_acd_start(void);

/* hand posted requests to idle workers, called by the entrypoint */
void pixel_aoc_acd_handle_io(void);


/* Genode side (acd_server.cc) */

struct pixel_aoc_acd_request *pixel_aoc_acd_next_request(void);
void pixel_aoc_acd_request_done(struct pixel_aoc_acd_request *);

/* the readiness of an open file changed */
void pixel_aoc_acd_changed(void);

void pixel_aoc_acd_announce(void);

#ifdef __cplusplus
}
#endif

#endif /* _PIXEL_AOC__ACD_H_ */
