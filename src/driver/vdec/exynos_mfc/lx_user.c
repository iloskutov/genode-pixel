/*
 * \brief  Linux user of the exynos_mfc driver: decoder contexts for sessions
 * \author Ivan Loskutov
 * \date   2026-12-14
 *
 * Each decoder context has a worker task. It opens the decoder's video node
 * from inside the kernel with the file operations of its character device,
 * executes the commands of its Vdec session (lx_bridge.h) with V4L2 calls and
 * turns the buffers that come back into events. A worker of its own, as
 * parsing the header of a stream blocks. The buffers of the client are
 * dma-buf files over the device addresses that the platform driver imported
 * them to (V4L2_MEMORY_DMABUF). The worker sleeps until the session posts a
 * command or the codec completes a buffer: the done queues of the two
 * queues wake it up.
 */

/*
 * SPDX-License-Identifier: GPL-2.0
 */

#include <lx_emul.h>
#include <lx_emul/task.h>

#include <linux/cdev.h>
#include <linux/dma-buf.h>
#include <linux/dma-heap.h>
#include <linux/fs.h>
#include <linux/mm.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/sched.h>
#include <linux/sched/task.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/videodev2.h>
#include <linux/wait.h>
#include <media/v4l2-dev.h>

#include "mfc_common.h"
#include "lx_bridge.h"

extern void lx_emul_mfc_close_fd(int fd);
extern struct dma_buf *lx_emul_dma_buf_import(unsigned long dma_addr,
                                              unsigned long size);

enum {
	MAX_BUFFERS = 64,    /* Vdec_session::Session::MAX_BUFFERS */
	NUM_IN      = 8,     /* bitstream buffers queued at a time */
	NUM_IN_SLOTS = NUM_IN + 1,  /* and one for the end of the stream */
	EOS_SLOT    = NUM_IN,
	EXTRA_FRAMES = 2,    /* frames to queue beyond what the codec needs */
	HELD_FRAMES  = 4,    /* frames the client may hold beyond that */
	MAX_FRAMES   = 32,
	MAX_PLANES   = 2,
	NUM_TAGS     = 128,  /* more than access units and frames in the codec */
};


struct lx_file
{
	struct inode inode;
	struct file  file;
};


/* a buffer of the session: a dma-buf over imported memory */
struct buffer
{
	struct dma_buf *dmabuf;
	int             fd;
	unsigned long   size;
};

/* a buffer of a V4L2 queue and the buffers of the session it holds */
struct slot
{
	bool     busy;
	unsigned id0, id1;
};


struct decoder
{
	/* of the worker, stay when the session ends */
	unsigned            context;
	wait_queue_head_t   worker_wq;
	atomic_t            work;
	struct task_struct *task;

	/* of the session, from here on cleared by 'close_decoder' */
	struct lx_file *file;
	bool            opened;

	struct buffer buffers[MAX_BUFFERS];

	/* the queue of the bitstream */
	struct slot in[NUM_IN_SLOTS];
	bool        in_streaming;

	/* the queue of the frames, known after the header is parsed */
	struct slot cap[MAX_FRAMES];
	unsigned    cap_slots;
	unsigned    cap_queued;
	unsigned    min_frames;
	unsigned    planes;
	bool        cap_ready;
	bool        cap_streaming;

	/* the codec was told the end of the stream */
	bool draining;

	/* an empty buffer for the end of the stream */
	struct buffer eos;

	/* timestamps of the access units by their tags */
	unsigned long timestamps_us[NUM_TAGS];
	unsigned      next_tag;

	wait_queue_entry_t in_wait, cap_wait;
};


static struct decoder decoders[LX_VDEC_CONTEXTS];


/*
 * Runs on the entrypoint, outside of any task: 'wake_up' needs a current
 * task, the worker is unblocked directly (it checks its condition again)
 */
void lx_user_handle_io(void)
{
	unsigned i;

	for (i = 0; i < LX_VDEC_CONTEXTS; i++)
		if (decoders[i].task && atomic_read(&decoders[i].work))
			lx_emul_task_unblock(decoders[i].task);
}


void lx_vdec_commands_posted(unsigned context)
{
	atomic_set(&decoders[context].work, 1);
}


static int done_wake(struct wait_queue_entry *entry, unsigned mode, int sync,
                     void *key)
{
	struct decoder *d = entry->private;

	atomic_set(&d->work, 1);
	wake_up(&d->worker_wq);
	return 0;
}


static struct video_device *decoder_node(void)
{
	struct device_node      *np;
	struct platform_device  *pdev;
	struct mfc_dev          *dev;

	np = of_find_compatible_node(NULL, NULL, "samsung,exynos-mfc");
	if (!np)
		return NULL;

	pdev = of_find_device_by_node(np);
	of_node_put(np);
	if (!pdev)
		return NULL;

	dev = platform_get_drvdata(pdev);
	return dev ? dev->vfd_dec : NULL;
}


static struct lx_file *open_node(struct video_device *vdev)
{
	struct lx_file *f = kzalloc(sizeof(*f), GFP_KERNEL);
	int err;

	if (!f)
		return NULL;

	f->inode.i_rdev = MKDEV(VIDEO_MAJOR, vdev->minor);
	f->file.f_inode = &f->inode;
	f->file.f_op    = vdev->cdev->ops;
	f->file.f_mode  = FMODE_READ | FMODE_WRITE;
	f->file.f_flags = O_RDWR | O_NONBLOCK;

	err = f->file.f_op->open(&f->inode, &f->file);
	if (err) {
		printk("exynos_mfc: open of %s failed: %d\n", vdev->name, err);
		kfree(f);
		return NULL;
	}
	return f;
}


static long ioctl(struct lx_file *f, unsigned cmd, void *arg)
{
	return f->file.f_op->unlocked_ioctl(&f->file, cmd, (unsigned long)arg);
}


static void close_node(struct lx_file *f)
{
	f->file.f_op->release(&f->inode, &f->file);
	kfree(f);
}


/*
 * Events
 */

static void event(struct decoder *d, enum lx_vdec_event_type type, unsigned id0, unsigned id1,
                  int code)
{
	struct lx_vdec_event e = { .type = type, .id0 = id0, .id1 = id1,
	                           .code = code };
	genode_vdec_event(d->context, &e);
}


static void report_error(struct decoder *d, int code, unsigned id0, unsigned id1)
{
	event(d, LX_VDEC_ERROR, id0, id1, code);
}


/*
 * Buffers
 */

/* the dma-buf of a buffer of the session, made at its first use */
static int use_buffer(struct decoder *d, unsigned id)
{
	unsigned long bus_addr, size;
	struct dma_buf *dmabuf;
	struct buffer  *b;
	int err;

	if (id >= MAX_BUFFERS)
		return -EINVAL;

	if (d->buffers[id].dmabuf)
		return 0;

	if ((err = genode_vdec_import(d->context, id, &bus_addr, &size)))
		return err;

	dmabuf = lx_emul_dma_buf_import(bus_addr, size);
	if (IS_ERR(dmabuf))
		return PTR_ERR(dmabuf);

	b = &d->buffers[id];
	b->fd = dma_buf_fd(dmabuf, O_CLOEXEC);
	if (b->fd < 0) {
		dma_buf_put(dmabuf);
		return b->fd;
	}
	b->dmabuf = dmabuf;
	b->size   = size;
	return 0;
}


static void remove_buffer(struct decoder *d, unsigned id)
{
	if (id >= MAX_BUFFERS || !d->buffers[id].dmabuf)
		return;

	lx_emul_mfc_close_fd(d->buffers[id].fd);
	d->buffers[id].dmabuf = NULL;
}


/*
 * Decoder
 */

/*
 * The tag of an access unit, a per-buffer control, comes back with its frame.
 * The timestamp of the V4L2 buffer does not always: with the codec's queue in
 * use, the vendor's driver copies it only if a frame is displayed by the time
 * the picture is decoded. It serves the vendor's estimate of the frame rate.
 */
static int queue_input(struct decoder *d, unsigned slot, struct buffer *b, unsigned long bytes,
                       unsigned long timestamp_us)
{
	struct v4l2_plane  plane = { };
	struct v4l2_buffer buf   = { };
	struct v4l2_control tag  = { .id    = V4L2_CID_MPEG_MFC51_VIDEO_FRAME_TAG,
	                             .value = d->next_tag };
	int err;

	if ((err = ioctl(d->file, VIDIOC_S_CTRL, &tag)))
		return err;

	d->timestamps_us[d->next_tag] = timestamp_us;
	d->next_tag = (d->next_tag + 1) % NUM_TAGS;

	plane.m.fd      = b->fd;
	plane.length    = b->size;
	plane.bytesused = bytes;

	buf.index    = slot;
	buf.type     = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
	buf.memory   = V4L2_MEMORY_DMABUF;
	buf.m.planes = &plane;
	buf.length   = 1;

	buf.timestamp.tv_sec  = timestamp_us / USEC_PER_SEC;
	buf.timestamp.tv_usec = timestamp_us % USEC_PER_SEC;

	return ioctl(d->file, VIDIOC_QBUF, &buf);
}


static int queue_frame(struct decoder *d, unsigned slot, unsigned id0, unsigned id1)
{
	struct v4l2_plane  plane[MAX_PLANES] = { };
	struct v4l2_buffer buf = { };

	plane[0].m.fd   = d->buffers[id0].fd;
	plane[0].length = d->buffers[id0].size;
	plane[1].m.fd   = d->buffers[id1].fd;
	plane[1].length = d->buffers[id1].size;

	buf.index    = slot;
	buf.type     = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
	buf.memory   = V4L2_MEMORY_DMABUF;
	buf.m.planes = plane;
	buf.length   = d->planes;

	return ioctl(d->file, VIDIOC_QBUF, &buf);
}


static int request_buffers(struct decoder *d, int type, unsigned count)
{
	struct v4l2_requestbuffers req = { };

	req.count  = count;
	req.type   = type;
	req.memory = V4L2_MEMORY_DMABUF;
	return ioctl(d->file, VIDIOC_REQBUFS, &req);
}


static int stream(struct decoder *d, int type, bool on)
{
	return ioctl(d->file, on ? VIDIOC_STREAMON : VIDIOC_STREAMOFF, &type);
}


static int alloc_eos_buffer(struct decoder *d)
{
	struct dma_heap *heap = dma_heap_find("system-uncached");
	struct dma_buf  *dmabuf = dma_heap_buffer_alloc(heap, PAGE_SIZE, O_RDWR, 0);

	if (IS_ERR(dmabuf))
		return PTR_ERR(dmabuf);

	d->eos.fd = dma_buf_fd(dmabuf, O_CLOEXEC);
	if (d->eos.fd < 0) {
		dma_buf_put(dmabuf);
		return d->eos.fd;
	}
	d->eos.dmabuf = dmabuf;
	d->eos.size   = PAGE_SIZE;
	return 0;
}


static unsigned pixel_format(unsigned codec)
{
	switch (codec) {
	case 0:  return V4L2_PIX_FMT_H264;
	case 1:  return V4L2_PIX_FMT_HEVC;
	case 2:  return V4L2_PIX_FMT_VP8;
	case 3:  return V4L2_PIX_FMT_VP9;
	default: return 0;
	}
}


static int start(struct decoder *d, unsigned codec, unsigned long input_size)
{
	struct video_device *vdev = decoder_node();
	struct v4l2_format   fmt  = { };
	struct mfc_ctx      *ctx;
	int err;

	if (d->opened)
		return -EBUSY;
	if (!vdev)
		return -ENODEV;
	if (!pixel_format(codec))
		return -EINVAL;

	/* the firmware is loaded by the open: it gets the lowest device address */
	d->file = open_node(vdev);
	if (!d->file)
		return -ENODEV;

	if ((err = alloc_eos_buffer(d))) {
		close_node(d->file);
		d->file = NULL;
		return err;
	}

	fmt.type = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
	fmt.fmt.pix_mp.pixelformat = pixel_format(codec);
	fmt.fmt.pix_mp.num_planes  = 1;
	fmt.fmt.pix_mp.plane_fmt[0].sizeimage = input_size;
	if ((err = ioctl(d->file, VIDIOC_S_FMT, &fmt)) ||
	    (err = request_buffers(d, V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE, NUM_IN_SLOTS))) {
		lx_emul_mfc_close_fd(d->eos.fd);
		close_node(d->file);
		memset_startat(d, 0, file);
		return err;
	}

	/* the codec completes buffers: wake up the worker */
	ctx = fh_to_mfc_ctx(d->file->file.private_data);
	init_waitqueue_func_entry(&d->in_wait,  done_wake);
	init_waitqueue_func_entry(&d->cap_wait, done_wake);
	d->in_wait.private = d->cap_wait.private = d;
	add_wait_queue(&ctx->vq_src.done_wq, &d->in_wait);
	add_wait_queue(&ctx->vq_dst.done_wq, &d->cap_wait);

	d->opened = true;
	return 0;
}


/*
 * The first access unit is queued: the header gives the frames' size
 */
static int negotiate_frames(struct decoder *d)
{
	struct v4l2_format  fmt  = { };
	struct v4l2_crop    crop = { };
	struct v4l2_control ctrl = { };
	struct lx_vdec_event e   = { .type = LX_VDEC_FORMAT, .id0 = LX_VDEC_NO_BUFFER,
	                             .id1 = LX_VDEC_NO_BUFFER };
	int err;

	/* waits until the header is parsed */
	fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
	if ((err = ioctl(d->file, VIDIOC_G_FMT, &fmt)))
		return err;

	fmt.fmt.pix_mp.pixelformat = V4L2_PIX_FMT_NV12M;
	if ((err = ioctl(d->file, VIDIOC_S_FMT, &fmt)))
		return err;

	/* the vendor's S_FMT does not return the resulting format */
	memset(&fmt, 0, sizeof(fmt));
	fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
	if ((err = ioctl(d->file, VIDIOC_G_FMT, &fmt)))
		return err;

	d->planes = fmt.fmt.pix_mp.num_planes;
	if (d->planes != MAX_PLANES)
		return -EPROTO;

	ctrl.id = V4L2_CID_MIN_BUFFERS_FOR_CAPTURE;
	if (ioctl(d->file, VIDIOC_G_CTRL, &ctrl))
		return -EPROTO;

	d->min_frames = ctrl.value + EXTRA_FRAMES;
	d->cap_slots  = min_t(unsigned, d->min_frames + HELD_FRAMES, MAX_FRAMES);

	if ((err = request_buffers(d, V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, d->cap_slots)))
		return err;

	e.width  = fmt.fmt.pix_mp.width;
	e.height = fmt.fmt.pix_mp.height;
	crop.type = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
	if (!ioctl(d->file, VIDIOC_G_CROP, &crop)) {
		e.width  = crop.c.width;
		e.height = crop.c.height;
	}
	e.stride0    = fmt.fmt.pix_mp.plane_fmt[0].bytesperline;
	e.stride1    = fmt.fmt.pix_mp.plane_fmt[1].bytesperline;
	e.size0      = fmt.fmt.pix_mp.plane_fmt[0].sizeimage;
	e.size1      = fmt.fmt.pix_mp.plane_fmt[1].sizeimage;
	e.min_frames = d->min_frames;
	e.max_frames = d->cap_slots;

	d->cap_ready = true;
	genode_vdec_event(d->context, &e);
	return 0;
}


static struct slot *free_slot(struct slot *slots, unsigned count, unsigned *index)
{
	unsigned i;

	for (i = 0; i < count; i++)
		if (!slots[i].busy) {
			*index = i;
			return &slots[i];
		}
	return NULL;
}


static void handle_queue_input(struct decoder *d, struct lx_vdec_command const *c)
{
	unsigned index;
	struct slot *slot = free_slot(d->in, NUM_IN, &index);
	int err;

	if (!d->opened || !slot) {
		report_error(d, -EINVAL, c->id, LX_VDEC_NO_BUFFER);
		return;
	}

	if ((err = use_buffer(d, c->id))) {
		report_error(d, err, c->id, LX_VDEC_NO_BUFFER);
		return;
	}

	if ((err = queue_input(d, index, &d->buffers[c->id], c->size, c->timestamp_us))) {
		report_error(d, err, c->id, LX_VDEC_NO_BUFFER);
		return;
	}
	slot->busy = true;
	slot->id0  = c->id;

	if (d->in_streaming)
		return;

	if ((err = stream(d, V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE, true))) {
		report_error(d, err, LX_VDEC_NO_BUFFER, LX_VDEC_NO_BUFFER);
		return;
	}
	d->in_streaming = true;

	/* the format stays after a flush */
	if (!d->cap_ready && (err = negotiate_frames(d)))
		report_error(d, err, LX_VDEC_NO_BUFFER, LX_VDEC_NO_BUFFER);
}


static void handle_queue_frame(struct decoder *d, struct lx_vdec_command const *c)
{
	unsigned index;
	struct slot *slot = free_slot(d->cap, d->cap_slots, &index);
	int err;

	if (!d->cap_ready || !slot) {
		report_error(d, -EINVAL, c->id, c->id1);
		return;
	}

	if ((err = use_buffer(d, c->id)) || (err = use_buffer(d, c->id1))) {
		report_error(d, err, c->id, c->id1);
		return;
	}

	if ((err = queue_frame(d, index, c->id, c->id1))) {
		report_error(d, err, c->id, c->id1);
		return;
	}
	slot->busy = true;
	slot->id0  = c->id;
	slot->id1  = c->id1;
	d->cap_queued++;

	if (!d->cap_streaming && d->cap_queued >= d->min_frames) {
		if ((err = stream(d, V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, true)))
			report_error(d, err, LX_VDEC_NO_BUFFER, LX_VDEC_NO_BUFFER);
		else
			d->cap_streaming = true;
	}
}


/*
 * The vendor marks the end of a stream by two flags of the last source
 * buffer, a per-buffer control that is read when the buffer is prepared
 * (bits of its 'enum mfc_mb_flag'): the buffer has no data, and it is the
 * last. The codec then outputs all frames it holds, the last one is an
 * empty buffer. An empty buffer of V4L2 is no mark: the vendor's qbuf makes
 * it a full one.
 */
enum { FLAG_EMPTY_DATA = 30, FLAG_LAST_FRAME = 31 };

static int set_source_flags(struct decoder *d, unsigned flags)
{
	struct v4l2_control ctrl = { .id = V4L2_CID_MPEG_VIDEO_SRC_BUF_FLAG,
	                             .value = (int)flags };

	return ioctl(d->file, VIDIOC_S_CTRL, &ctrl);
}


static void handle_drain(struct decoder *d)
{
	int err;

	/* nothing was queued since the flush: the codec holds no frame */
	if (!d->in_streaming) {
		event(d, LX_VDEC_EOS, LX_VDEC_NO_BUFFER, LX_VDEC_NO_BUFFER, 0);
		return;
	}

	if (d->in[EOS_SLOT].busy) {
		report_error(d, -EINVAL, LX_VDEC_NO_BUFFER, LX_VDEC_NO_BUFFER);
		return;
	}

	if ((err = set_source_flags(d, 1u << FLAG_EMPTY_DATA | 1u << FLAG_LAST_FRAME)) ||
	    (err = queue_input(d, EOS_SLOT, &d->eos, 0, 0))) {
		report_error(d, err, LX_VDEC_NO_BUFFER, LX_VDEC_NO_BUFFER);
		set_source_flags(d, 0);
		return;
	}

	/* the flags are for this buffer only */
	set_source_flags(d, 0);

	d->in[EOS_SLOT].busy = true;
	d->in[EOS_SLOT].id0  = LX_VDEC_NO_BUFFER;
	d->draining = true;
}


/*
 * Both queues give up their buffers when they are switched off, also those
 * that are done and not dequeued yet. They start again as at first, with the
 * next access unit and with 'min_frames' frames.
 */
static void handle_flush(struct decoder *d)
{
	int err = 0;

	if (d->cap_streaming)
		err = stream(d, V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, false);
	if (!err && d->in_streaming)
		err = stream(d, V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE, false);
	if (err) {
		report_error(d, err, LX_VDEC_NO_BUFFER, LX_VDEC_NO_BUFFER);
		return;
	}

	memset(d->in,  0, sizeof(d->in));
	memset(d->cap, 0, sizeof(d->cap));
	d->cap_queued    = 0;
	d->cap_streaming = false;
	d->in_streaming  = false;
	d->draining      = false;

	event(d, LX_VDEC_FLUSHED, LX_VDEC_NO_BUFFER, LX_VDEC_NO_BUFFER, 0);
}


static void close_decoder(struct decoder *d)
{
	unsigned i;

	if (d->opened) {
		struct mfc_ctx *ctx = fh_to_mfc_ctx(d->file->file.private_data);

		remove_wait_queue(&ctx->vq_src.done_wq, &d->in_wait);
		remove_wait_queue(&ctx->vq_dst.done_wq, &d->cap_wait);

		if (d->cap_streaming)
			stream(d, V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, false);
		if (d->in_streaming)
			stream(d, V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE, false);
		if (d->cap_ready)
			request_buffers(d, V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE, 0);
		request_buffers(d, V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE, 0);

		close_node(d->file);
	}

	if (d->eos.dmabuf)
		lx_emul_mfc_close_fd(d->eos.fd);

	for (i = 0; i < MAX_BUFFERS; i++)
		remove_buffer(d, i);

	memset_startat(d, 0, file);
}


/*
 * What the codec completed
 *
 * After a drain, the codec returns all frame buffers it has not used, empty:
 * the EOS. An empty one at another time is a picture without output.
 */
static bool collect_frames(struct decoder *d)
{
	bool progress = false;

	for (;;) {
		struct v4l2_plane  plane[MAX_PLANES] = { };
		struct v4l2_buffer buf = { };
		struct slot       *slot;

		buf.type     = V4L2_BUF_TYPE_VIDEO_CAPTURE_MPLANE;
		buf.memory   = V4L2_MEMORY_DMABUF;
		buf.m.planes = plane;
		buf.length   = d->planes;
		if (ioctl(d->file, VIDIOC_DQBUF, &buf))
			break;

		slot = &d->cap[buf.index];
		slot->busy = false;
		d->cap_queued--;

		if (buf.flags & V4L2_BUF_FLAG_ERROR)
			report_error(d, -EIO, slot->id0, slot->id1);
		else if (plane[0].bytesused) {
			struct v4l2_control  tag = { .id = V4L2_CID_MPEG_MFC51_VIDEO_FRAME_TAG };
			struct lx_vdec_event e   = {
				.type = LX_VDEC_FRAME, .id0 = slot->id0, .id1 = slot->id1 };

			/* the control is of the buffer dequeued last */
			if (!ioctl(d->file, VIDIOC_G_CTRL, &tag) && (unsigned)tag.value < NUM_TAGS)
				e.timestamp_us = d->timestamps_us[tag.value];
			else
				printk("exynos_mfc: frame without a valid tag\n");

			genode_vdec_event(d->context, &e);
		} else if (d->draining) {
			event(d, LX_VDEC_EOS, slot->id0, slot->id1, 0);
		} else {
			report_error(d, -EIO, slot->id0, slot->id1);
		}
		progress = true;
	}
	return progress;
}


static bool collect_inputs(struct decoder *d)
{
	bool progress = false;

	for (;;) {
		struct v4l2_plane  plane = { };
		struct v4l2_buffer buf   = { };
		struct slot       *slot;

		buf.type     = V4L2_BUF_TYPE_VIDEO_OUTPUT_MPLANE;
		buf.memory   = V4L2_MEMORY_DMABUF;
		buf.m.planes = &plane;
		buf.length   = 1;
		if (ioctl(d->file, VIDIOC_DQBUF, &buf))
			break;

		slot = &d->in[buf.index];
		slot->busy = false;

		/* the buffer that ends the stream is the driver's own */
		if (buf.index != EOS_SLOT)
			event(d, LX_VDEC_INPUT_DONE, slot->id0, LX_VDEC_NO_BUFFER, 0);

		progress = true;
	}
	return progress;
}


static bool collect(struct decoder *d)
{
	bool progress;

	if (!d->opened)
		return false;

	progress  = collect_frames(d);
	progress |= collect_inputs(d);
	return progress;
}


static bool execute_commands(struct decoder *d)
{
	struct lx_vdec_command c;
	bool progress = false;

	while (genode_vdec_next_command(d->context, &c)) {
		int err = 0;

		progress = true;

		switch (c.op) {
		case LX_VDEC_START:
			if ((err = start(d, c.codec, c.size)))
				report_error(d, err, LX_VDEC_NO_BUFFER, LX_VDEC_NO_BUFFER);
			break;
		case LX_VDEC_QUEUE_INPUT: handle_queue_input(d, &c); break;
		case LX_VDEC_QUEUE_FRAME: handle_queue_frame(d, &c); break;
		case LX_VDEC_DRAIN:       handle_drain(d); break;
		case LX_VDEC_FLUSH:       handle_flush(d); break;
		case LX_VDEC_CLOSE:
			close_decoder(d);
			genode_vdec_closed(d->context);
			break;
		}
	}
	return progress;
}


static int worker(void *arg)
{
	struct decoder *d = arg;

	d->task = current;

	/* the first worker announces the service */
	if (d->context == 0) {
		if (!decoder_node())
			printk("exynos_mfc: no decoder node, the driver did not probe\n");
		else
			genode_vdec_driver_ready();
	}

	for (;;) {
		bool progress;

		/* a wake-up after this point finds the flag set */
		atomic_set(&d->work, 0);

		/* commands first: they may complete what 'collect' finds */
		progress  = execute_commands(d);
		progress |= collect(d);

		if (!progress)
			wait_event(d->worker_wq, atomic_read(&d->work));
	}
	return 0;
}


void lx_user_init(void)
{
	unsigned i;

	/*
	 * The emulation has no count of its RAM. With less than 1.5 GiB, the
	 * vendor's driver refuses streams of 480p and more.
	 */
	totalram_pages_add(SZ_4G >> PAGE_SHIFT);

	for (i = 0; i < LX_VDEC_CONTEXTS; i++) {
		decoders[i].context = i;
		init_waitqueue_head(&decoders[i].worker_wq);
		kernel_thread(worker, &decoders[i], CLONE_FS | CLONE_FILES);
	}
}
