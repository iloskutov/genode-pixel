/*
 * \brief  The AoC core as a client of the AoC driver (Aoc session)
 * \date   2026-12-15
 *
 * The AoC driver 'pixel_aoc' owns the AoC. This component runs the
 * shared-memory side of the services that its policy grants, as the AoC
 * core does in Linux: the vendor's service library (aoc_service_core.c)
 * and IPC code (aoc_ipc_core.c) work on the AoC DRAM, which the session
 * maps, and the vendor's service drivers (aoc_alsa) find the services on
 * the bus "aoc" as in Linux. This file stands in for what they use of
 * aoc.c:
 *
 * - the bus "aoc", which matches a driver to the services by name, and the
 *   service devices, added once the session is open;
 * - the state of the core (aoc_prvdata, aoc_state, aoc_control);
 * - the mailboxes: a message to the AoC is the session's 'notify', a
 *   signal of the session is a mailbox interrupt of the services, handled
 *   by a thread as aoc.c does (aoc_process_services);
 * - the physical address of a ring, for mmap.
 *
 * The heaps of mmap streams (aoc_get_heap_base_phys_addr) are unknown to
 * the client: their base is 0.
 */

/*
 * SPDX-License-Identifier: MIT
 */

#include <lx_emul.h>
#include <lx_emul/task.h>

#include <linux/bitmap.h>
#include <linux/glob.h>
#include <linux/kthread.h>
#include <linux/mailbox_client.h>
#include <linux/mailbox_controller.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/wait.h>

#include <aoc.h>
#include "aoc_client.h"

#define LOG(fmt, ...) printk("pixel_audio: " fmt "\n", ##__VA_ARGS__)

enum { MAX_SERVICES = PIXEL_AUDIO_AOC_MAX_SERVICES, MBOX_CHANNELS = 64 };

enum AOC_FW_STATE            aoc_state;
struct aoc_control_block    *aoc_control;
struct platform_device      *aoc_platform_device;

static struct aoc_prvdata    _prvdata;
static struct aoc_service_dev *_services[MAX_SERVICES];
static DECLARE_BITMAP(_read_blocked,  MAX_SERVICES);
static DECLARE_BITMAP(_write_blocked, MAX_SERVICES);

/* a mailbox channel of the AoC is rung by 'notify' of a service on it */
static struct mbox_chan _channel[MBOX_CHANNELS];
static struct mbox_slot _slot[MBOX_CHANNELS];
static int              _notify_service[MBOX_CHANNELS];

static bool volatile        _signalled;
static DECLARE_WAIT_QUEUE_HEAD(_signal_queue);
static struct task_struct *_signal_task;


/*********
 ** Bus **
 *********/

static bool driver_matches(struct aoc_driver const *driver, char const *name)
{
	char const * const *names = driver->service_names;

	while (names && *names) {
		if (glob_match(*names, name))
			return true;
		names++;
	}
	return false;
}


/* the AoC core's rules without generic drivers: a driver names its services */
static int aoc_bus_match(struct device *dev, struct device_driver *drv)
{
	return driver_matches(AOC_DRIVER(drv), dev_name(dev));
}


static int aoc_bus_probe(struct device *dev)
{
	struct aoc_driver *driver = AOC_DRIVER(dev->driver);

	return driver->probe ? driver->probe(AOC_DEVICE(dev)) : -ENODEV;
}


static void aoc_bus_remove(struct device *dev)
{
	struct aoc_driver *driver = AOC_DRIVER(dev->driver);

	if (driver->remove)
		driver->remove(AOC_DEVICE(dev));
}


static struct bus_type aoc_bus_type = {
	.name   = "aoc",
	.match  = aoc_bus_match,
	.probe  = aoc_bus_probe,
	.remove = aoc_bus_remove,
};


/* before the service drivers register (module_init) */
static int __init aoc_client_bus_init(void)
{
	return bus_register(&aoc_bus_type);
}

postcore_initcall(aoc_client_bus_init);


int aoc_driver_register(struct aoc_driver *driver)
{
	driver->drv.bus = &aoc_bus_type;
	return driver_register(&driver->drv);
}


void aoc_driver_unregister(struct aoc_driver *driver)
{
	driver_unregister(&driver->drv);
}


/***************************
 ** State of the AoC core **
 ***************************/

bool aoc_fw_ready(void)
{
	return aoc_control != NULL && aoc_control->magic == AOC_MAGIC;
}


bool aoc_is_valid_dram_address(struct aoc_prvdata *prv, void *addr)
{
	return addr >= prv->dram_virt
	    && (size_t)((char *)addr - (char *)prv->dram_virt) < prv->dram_size;
}


phys_addr_t aoc_service_ring_base_phys_addr(struct aoc_service_dev *dev,
                                            aoc_direction dir, size_t *out_size)
{
	struct aoc_prvdata *prvdata = dev_get_drvdata(dev->dev.parent);
	aoc_service        *service = service_at_index(prvdata, dev->service_index);
	void               *base    = aoc_service_ring_base(service, prvdata->ipc_base, dir);

	if (out_size)
		*out_size = aoc_service_ring_size(service, dir);

	return (char *)base - (char *)prvdata->dram_virt + prvdata->dram_resource.start;
}


phys_addr_t aoc_get_heap_base_phys_addr(struct aoc_service_dev *dev,
                                        aoc_direction dir, size_t *out_size)
{
	struct aoc_prvdata *prvdata = dev_get_drvdata(dev->dev.parent);
	aoc_service        *service = service_at_index(prvdata, dev->service_index);

	if (out_size)
		*out_size = aoc_service_ring_size(service, dir);

	return dir == AOC_DOWN ? prvdata->audio_playback_heap_base
	                       : prvdata->audio_capture_heap_base;
}


/* a restart of the AoC is the AoC driver's decision */
void aoc_trigger_watchdog(char const *reason)
{
	LOG("aoc: watchdog requested (%s), not forwarded to the AoC driver", reason);
}


/***************
 ** Mailboxes **
 ***************/

int mbox_send_message(struct mbox_chan *chan, void *msg)
{
	unsigned const index = (unsigned)(chan - _channel);

	if (index >= MBOX_CHANNELS || _notify_service[index] < 0)
		return -EINVAL;

	/* the AoC reads the indices and data the caller wrote (write-combined) */
	wmb();

	return pixel_audio_aoc_notify((unsigned)_notify_service[index]) ? 0 : -EIO;
}


/* as aoc_process_services of aoc.c, for all services of this client */
static void process_services(void)
{
	unsigned i;

	for (i = 0; i < MAX_SERVICES; i++) {
		struct aoc_service_dev *dev = _services[i];

		if (!dev)
			continue;

		if (dev->handler) {
			dev->handler(dev);
			continue;
		}

		if (test_bit(i, _read_blocked)
		 && aoc_service_can_read_message(dev->service, AOC_UP))
			wake_up(&dev->read_queue);

		if (test_bit(i, _write_blocked)
		 && aoc_service_can_write_message(dev->service, AOC_DOWN))
			wake_up(&dev->write_queue);
	}
}


static int signal_thread(void *arg)
{
	for (;;) {
		wait_event(_signal_queue, _signalled);
		_signalled = false;
		process_services();
	}
	return 0;
}


void pixel_audio_aoc_signal(void)
{
	_signalled = true;

	/* called by a signal handler, not by a task: no wake_up */
	if (_signal_task)
		lx_emul_task_unblock(_signal_task);
}


/*************
 ** Startup **
 *************/

static void release_service(struct device *dev) { }


static int add_service(unsigned index)
{
	struct aoc_service_dev *dev;
	aoc_service            *service = service_at_index(&_prvdata, index);
	char                    name[AOC_SERVICE_NAME_LENGTH + 1] = { 0 };
	unsigned                mbox;
	int                     rc;

	if (!service || !aoc_is_valid_dram_address(&_prvdata, service))
		return -ENODEV;

	dev = kzalloc(sizeof(*dev), GFP_KERNEL);
	if (!dev)
		return -ENOMEM;

	memcpy(name, aoc_service_name(service), AOC_SERVICE_NAME_LENGTH);
	mbox = aoc_service_irq_index(service);

	device_initialize(&dev->dev);
	dev_set_name(&dev->dev, "%s", name);
	dev->dev.parent  = &aoc_platform_device->dev;
	dev->dev.bus     = &aoc_bus_type;
	dev->dev.release = release_service;

	dev->service       = service;
	dev->ipc_base      = _prvdata.ipc_base;
	dev->service_index = index;
	dev->mbox_index    = mbox;
	dev->wake_capable  = aoc_service_is_queue(service);
	init_waitqueue_head(&dev->read_queue);
	init_waitqueue_head(&dev->write_queue);

	if (mbox < MBOX_CHANNELS && _notify_service[mbox] < 0)
		_notify_service[mbox] = index;

	_services[index] = dev;

	/* the driver core probes the matching service driver */
	rc = device_add(&dev->dev);
	if (rc) {
		_services[index] = NULL;
		put_device(&dev->dev);
	}
	return rc;
}


int pixel_audio_aoc_start(void)
{
	struct pixel_audio_aoc_info info;
	unsigned i, n = 0, bound = 0;

	if (!pixel_audio_aoc_connect(&info)) {
		LOG("stage aoc FAILED: no Aoc session");
		return -ENODEV;
	}

	aoc_platform_device = platform_device_register_simple("aoc_client", -1, NULL, 0);
	if (IS_ERR(aoc_platform_device)) {
		LOG("stage aoc FAILED: no platform device for the services");
		return PTR_ERR(aoc_platform_device);
	}

	_prvdata.dev                 = &aoc_platform_device->dev;
	_prvdata.dram_virt           = info.dram;
	_prvdata.dram_size           = info.dram_size;
	_prvdata.dram_resource.start = info.dram_phys;
	_prvdata.dram_resource.end   = info.dram_phys + info.dram_size - 1;
	_prvdata.ipc_base            = (char *)info.dram + info.ipc_offset;
	_prvdata.services            = _services;
	_prvdata.read_blocked_mask   = _read_blocked;
	_prvdata.write_blocked_mask  = _write_blocked;
	_prvdata.mbox_channels       = _slot;
	_prvdata.aoc_mbox_channels   = MBOX_CHANNELS;
	_prvdata.total_services      = info.services;
	dev_set_drvdata(&aoc_platform_device->dev, &_prvdata);

	for (i = 0; i < MBOX_CHANNELS; i++) {
		_slot[i].channel  = &_channel[i];
		_slot[i].index    = i;
		_notify_service[i] = -1;
	}

	aoc_control = _prvdata.ipc_base;
	if (!aoc_fw_ready()) {
		LOG("stage aoc FAILED: no firmware control block at offset %#lx",
		    info.ipc_offset);
		return -ENODEV;
	}
	aoc_state = AOC_STATE_ONLINE;

	_signal_task = kthread_run(signal_thread, NULL, "pixel_audio_aoc");

	for (i = 0; i < MAX_SERVICES && i < info.services; i++) {
		if (!pixel_audio_aoc_allowed(i))
			continue;
		n++;
		if (add_service(i) == 0 && _services[i]->dev.driver)
			bound++;
	}

	LOG("stage aoc ok: %u of %u services granted, %u bound to a driver",
	    n, info.services, bound);
	return 0;
}
