/*
 * \brief  Interface between the Linux part (lx_user.c) and the Genode part (main.cc)
 * \author Ivan Loskutov
 * \date   2026-12-14
 *
 * All code runs cooperatively on the component's entrypoint, the session
 * included. The session appends commands and wakes up the worker task of
 * the Linux part, the worker reports by events. Nothing blocks.
 */

/*
 * SPDX-License-Identifier: MIT
 */

#ifndef _EXYNOS_MFC__LX_BRIDGE_H_
#define _EXYNOS_MFC__LX_BRIDGE_H_

#ifdef __cplusplus
extern "C" {
#endif

enum { LX_VDEC_NO_BUFFER = 0xffffffffu };

/* decoder contexts, each with a worker task and for one session */
enum { LX_VDEC_CONTEXTS = 8 };

enum lx_vdec_op {
	LX_VDEC_START,       /* codec: 0 H264, 1 HEVC, 2 VP8, 3 VP9, size: input size */
	LX_VDEC_QUEUE_INPUT, /* id, size: bytes of the access unit, timestamp_us */
	LX_VDEC_QUEUE_FRAME, /* id, id1: luma, chroma */
	LX_VDEC_DRAIN,
	LX_VDEC_FLUSH,
	LX_VDEC_CLOSE        /* the session is gone: stop, release, 'genode_vdec_closed' */
};

struct lx_vdec_command
{
	enum lx_vdec_op op;
	unsigned        codec;
	unsigned        id, id1;
	unsigned long   size;
	unsigned long   timestamp_us;
};

enum lx_vdec_event_type {
	LX_VDEC_NONE, LX_VDEC_INPUT_DONE, LX_VDEC_FORMAT, LX_VDEC_FRAME,
	LX_VDEC_EOS, LX_VDEC_ERROR, LX_VDEC_FLUSHED };

/* as Vdec_session::Session::Event */
struct lx_vdec_event
{
	enum lx_vdec_event_type type;
	unsigned id0, id1;
	unsigned width, height, stride0, stride1, size0, size1;
	unsigned min_frames, max_frames;
	int      code;
	unsigned long timestamp_us;
};


/*
 * Implemented in lx_user.c
 */

/* the session posted commands */
void lx_vdec_commands_posted(unsigned context);


/*
 * Implemented in main.cc, called from the worker task of the context
 */

/* take the oldest command, 0 if there is none */
int genode_vdec_next_command(unsigned context, struct lx_vdec_command *);

/*
 * Import a buffer into the codec's address space, at the first use
 *
 * The codec needs its firmware at the lowest device address, so nothing is
 * imported before the node is open. Returns 0, a Linux error otherwise.
 */
int genode_vdec_import(unsigned context, unsigned id, unsigned long *bus_addr,
                       unsigned long *size);

/* the buffers an event names are the client's again */
void genode_vdec_event(unsigned context, struct lx_vdec_event const *);

/* after LX_VDEC_CLOSE: the decoder is idle, the buffers are not used any more */
void genode_vdec_closed(unsigned context);

/* the device nodes exist: announce the service */
void genode_vdec_driver_ready(void);

#ifdef __cplusplus
}
#endif

#endif /* _EXYNOS_MFC__LX_BRIDGE_H_ */
