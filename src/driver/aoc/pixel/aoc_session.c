/*
 * \brief  Linux side of the Aoc sessions
 * \date   2026-12-15
 *
 * A service that a client claims gets a handler at its service device:
 * aoc.c calls it at a mailbox interrupt of the service instead of waking
 * readers and writers of its own (aoc_process_services), the handler
 * signals the client. Mailbox messages to the AoC are sent by a thread of
 * this component: the Aoc RPCs run on the entrypoint, outside of any
 * kernel task, and only mark the services to ring.
 */

/*
 * SPDX-License-Identifier: MIT
 */

#include <lx_emul.h>
#include <lx_emul/task.h>

#include <linux/bitmap.h>
#include <linux/kthread.h>
#include <linux/mailbox_client.h>
#include <linux/wait.h>

#include <aoc.h>
#include "aoc_session.h"

extern enum AOC_FW_STATE       aoc_state;
extern struct platform_device *aoc_platform_device;

enum { MAX_SERVICES = PIXEL_AOC_MAX_SERVICES };

static void *_ctx[MAX_SERVICES];   /* the claiming session, NULL if free */

static DECLARE_BITMAP(_to_notify, MAX_SERVICES);
static DECLARE_WAIT_QUEUE_HEAD(_notify_queue);
static struct task_struct *_notify_task;


static struct aoc_prvdata *prvdata(void)
{
	return aoc_platform_device ? platform_get_drvdata(aoc_platform_device) : NULL;
}


static struct aoc_service_dev *service(unsigned index)
{
	struct aoc_prvdata *p = prvdata();

	if (!p || index >= MAX_SERVICES || (int)index >= aoc_num_services())
		return NULL;

	return service_dev_at_index(p, index);
}


static void handle_interrupt(struct aoc_service_dev *dev)
{
	void *ctx = _ctx[dev->service_index];

	if (ctx)
		pixel_aoc_session_signal(ctx);
}


static int notify_thread(void *arg)
{
	for (;;) {
		unsigned i;

		wait_event(_notify_queue, !bitmap_empty(_to_notify, MAX_SERVICES));

		for_each_set_bit(i, _to_notify, MAX_SERVICES) {
			struct aoc_prvdata     *p   = prvdata();
			struct aoc_service_dev *dev = service(i);

			clear_bit(i, _to_notify);

			if (p && dev && dev->mbox_index < p->aoc_mbox_channels)
				mbox_send_message(p->mbox_channels[dev->mbox_index].channel, NULL);
		}
	}
	return 0;
}


void pixel_aoc_session_start(void)
{
	_notify_task = kthread_run(notify_thread, NULL, "pixel_aoc_notify");
	pixel_aoc_session_announce();
}


unsigned pixel_aoc_services(void)
{
	return aoc_state == AOC_STATE_ONLINE ? (unsigned)aoc_num_services() : 0;
}


char const *pixel_aoc_service_name(unsigned index)
{
	struct aoc_service_dev *dev = service(index);

	return dev ? dev_name(&dev->dev) : NULL;
}


bool pixel_aoc_service_bound(unsigned index)
{
	struct aoc_service_dev *dev = service(index);

	return dev && dev->dev.driver;
}


int pixel_aoc_info(struct pixel_aoc_info *info)
{
	struct aoc_prvdata *p = prvdata();

	if (!p || aoc_state != AOC_STATE_ONLINE)
		return -ENODEV;

	info->dram_phys  = p->dram_resource.start;
	info->dram_size  = p->dram_size;
	info->ipc_offset = (unsigned long)((char *)p->ipc_base - (char *)p->dram_virt);
	info->services   = (unsigned)aoc_num_services();
	return 0;
}


bool pixel_aoc_claim(unsigned index, void *ctx)
{
	struct aoc_service_dev *dev = service(index);

	if (!dev || _ctx[index] || dev->handler || dev->dev.driver)
		return false;

	_ctx[index]  = ctx;
	dev->handler = handle_interrupt;
	return true;
}


void pixel_aoc_release(unsigned index)
{
	struct aoc_service_dev *dev = service(index);

	if (dev)
		dev->handler = NULL;
	if (index < MAX_SERVICES)
		_ctx[index] = NULL;
}


void pixel_aoc_notify(unsigned index)
{
	if (index >= MAX_SERVICES)
		return;

	set_bit(index, _to_notify);

	/* called by the entrypoint (RPC), not by a task: no wake_up */
	if (_notify_task)
		lx_emul_task_unblock(_notify_task);
}
