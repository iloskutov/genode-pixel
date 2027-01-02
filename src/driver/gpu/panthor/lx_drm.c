/*
 * \brief  DRM side of the Gpu session of the panthor GPU driver
 * \author Ivan Loskutov
 * \date   2026-10-08
 *
 * One pseudo DRM file per Gpu session (as in the lima port). The requests
 * of a session arrive as argument structures of DRM ioctls whose pointer
 * members were validated and relocated by the session (tunnel.h), and are
 * handed to 'drm_ioctl'. In addition: the file-descriptor table of a
 * session, the lookup of a buffer object's backing store, buffer objects
 * of imported memory, and the value of the LATEST_FLUSH_ID register.
 */

/*
 * Copyright (C) 2026 Ivan Loskutov
 *
 * This file is distributed under the terms of the GNU General Public License
 * version 2.
 */

#include <lx_emul.h>

#include <linux/anon_inodes.h>
#include <linux/delay.h>
#include <linux/dma-buf.h>
#include <linux/dma-resv.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/kdev_t.h>
#include <linux/ktime.h>
#include <linux/scatterlist.h>
#include <linux/sched/signal.h>
#include <linux/slab.h>

#include <drm/drm_device.h>
#include <drm/drm_drv.h>
#include <drm/drm_file.h>
#include <drm/drm_gem.h>
#include <drm/drm_ioctl.h>
#include <drm/drm_prime.h>
#include <drm/drm_syncobj.h>
#include <uapi/drm/drm.h>
#include <uapi/drm/panthor_drm.h>

#include <../drivers/gpu/drm/panthor/panthor_device.h>
#include <../drivers/gpu/drm/panthor/panthor_gem.h>
#include <../drivers/gpu/drm/panthor/panthor_mmu.h>
#include <../drivers/gpu/drm/panthor/panthor_regs.h>

#include <lx_emul/alloc.h>
#include <lx_emul/task.h>

#include "bo_sync.h"
#include "emul.h"
#include "lx_drm.h"


/* lx_emul.c */
extern struct file_operations const *lx_drm_fops;


/*
 * Argument structures of the request types that are no ioctls
 * ('Fd_close', 'Bo_sync_op', 'Bo_sync', 'Test_sleep', 'Bo_query_info',
 * 'Bo_import' of include/gpu/panthor_session.h)
 */

struct lx_drm_fd_close
{
	__s32 fd;
	__u32 pad;
};


struct lx_drm_bo_sync_op
{
	__u32 handle;
	__u32 type;
	__u64 offset;
	__u64 size;
};


struct lx_drm_bo_sync
{
	struct drm_panthor_obj_array ops;
};


struct lx_drm_test_sleep
{
	__u32 ms;
	__u32 pad;
};


struct lx_drm_bo_query_info
{
	__u32 handle;
	__u32 extra_flags;
	__u32 create_flags;
	__u32 pad;
};


struct lx_drm_bo_import
{
	__u32 vram_id;
	__u32 pad;
	__u64 size;
	__u32 handle;
	__u32 pad1;
};


/* PANTHOR_MAX_VMS_PER_FILE (panthor_mmu.c) */
enum { EMUL_VM_MAX = 32 };


struct lx_drm_private
{
	struct file           *file;
	struct inode          *inode;
	struct emul_fd_table   fds;
	unsigned               pool;   /* objects in shared dataspaces (shared_buffer.cc) */
	struct list_head       node;   /* in '_clients' */

	/* VMs of the client by handle, index 0 is not used */
	struct panthor_vm     *vms[EMUL_VM_MAX + 1];
};

static LIST_HEAD(_clients);


/*
 * Buffer objects the driver creates for a client (ring buffers, tiler
 * heaps): the client pays for them, found by the VM they are mapped to. A
 * tiler heap also grows in a work queue, where nothing else tells the
 * client. The driver's function has the name 'panthor_kernel_bo_create_orig'
 * (target.mk).
 */
struct panthor_kernel_bo *
panthor_kernel_bo_create_orig(struct panthor_device *, struct panthor_vm *,
                              size_t, u32, u32, u64, char const *);

struct panthor_kernel_bo *
panthor_kernel_bo_create(struct panthor_device *ptdev, struct panthor_vm *vm,
                         size_t size, u32 bo_flags, u32 vm_map_flags,
                         u64 gpu_va, char const *name)
{
	struct emul_shmem_origin  origin = { .buffer_class = EMUL_BUFFER_KERNEL };
	struct lx_drm_private    *prv;
	struct panthor_kernel_bo *bo;
	void * const              saved = current->journal_info;
	unsigned i;

	list_for_each_entry(prv, &_clients, node)
		for (i = 1; i <= EMUL_VM_MAX; i++)
			if (vm && prv->vms[i] == vm)
				origin.owner = prv->pool;

	current->journal_info = &origin;
	bo = panthor_kernel_bo_create_orig(ptdev, vm, size, bo_flags, vm_map_flags,
	                                   gpu_va, name);
	current->journal_info = saved;
	return bo;
}


/*
 * The render node of the first DRM device (minors 128...), then its primary
 * node: the ioctls the sessions use are allowed on both.
 */
static unsigned const _minors[] = { 128, 0 };


void *lx_drm_open(struct emul_buffer_payer *payer)
{
	struct lx_drm_private *prv;
	unsigned i;
	int err = -ENODEV;

	if (!lx_drm_fops || !lx_drm_fops->open)
		return NULL;

	prv = kzalloc(sizeof(*prv), GFP_KERNEL);
	if (!prv)
		return NULL;

	prv->inode = kzalloc(sizeof(struct inode), GFP_KERNEL);
	if (!prv->inode)
		goto free_private;

	prv->file = kzalloc(sizeof(struct file), GFP_KERNEL);
	if (!prv->file)
		goto free_inode;

	/*
	 * Never released by 'fput': the file is owned by the session. The
	 * operations are the ones of the DRM core's character device, its
	 * open function ('drm_stub_open') looks up the minor and installs the
	 * operations of the driver.
	 */
	file_ref_init(&prv->file->f_ref, 1);
	prv->file->f_op    = lx_drm_fops;
	prv->file->f_inode = prv->inode;
	prv->file->f_flags = O_RDWR;
	prv->file->f_mode  = FMODE_READ | FMODE_WRITE | FMODE_OPENED;

	for (i = 0; i < ARRAY_SIZE(_minors) && err; i++) {
		prv->inode->i_rdev = MKDEV(DRM_MAJOR, _minors[i]);
		err = lx_drm_fops->open(prv->inode, prv->file);
	}

	if (err) {
		printk("lx_drm_open: no DRM device (error %d)\n", err);
		goto free_file;
	}

	emul_fd_table_attach(&prv->fds);
	INIT_LIST_HEAD(&prv->node);

	if (payer) {
		prv->pool = emul_buffer_pool_open(payer);
		if (!prv->pool) {
			lx_drm_close(prv);
			return NULL;
		}
		list_add(&prv->node, &_clients);
	}

	return prv;

free_file:
	kfree(prv->file);
free_inode:
	kfree(prv->inode);
free_private:
	kfree(prv);
	return NULL;
}


void lx_drm_close(void *p)
{
	struct lx_drm_private *prv = p;

	if (!prv)
		return;

	emul_fd_table_release(&prv->fds);

	/*
	 * 'lx_drm_fops' are the operations of the DRM core's character device,
	 * whose open function replaced the file's operations by the driver's
	 */
	if (prv->file->f_op && prv->file->f_op->release)
		(void)prv->file->f_op->release(prv->inode, prv->file);
	else
		printk("lx_drm_close: DRM file has no release function\n");

	list_del(&prv->node);

	emul_buffer_pool_close(prv->pool);

	kfree(prv->file);
	kfree(prv->inode);
	kfree(prv);
}


static struct drm_file *_drm_file(struct lx_drm_private *prv)
{
	return prv->file->private_data;
}


static struct panthor_device *_ptdev(struct lx_drm_private *prv)
{
	return container_of(_drm_file(prv)->minor->dev, struct panthor_device, base);
}


unsigned lx_drm_flush_id(void *p)
{
	struct lx_drm_private *prv = p;
	struct panthor_device *ptdev;

	if (!prv)
		return 0;

	ptdev = _ptdev(prv);

	/*
	 * As the user-MMIO page of Linux: the register while the device is
	 * powered, else the content of panthor's dummy page (1: no flush is
	 * needed after a power cycle). Without CONFIG_PM the device is always
	 * active once the probe function passed.
	 */
	if (atomic_read(&ptdev->pm.state) != PANTHOR_DEVICE_PM_STATE_ACTIVE)
		return 1;

	return gpu_read(ptdev, CSF_GPU_LATEST_FLUSH_ID);
}


int lx_drm_info(void *p, unsigned *major, unsigned *minor, unsigned *patch,
                void *gpu_info, unsigned gpu_info_size,
                void *csif_info, unsigned csif_info_size)
{
	struct lx_drm_private *prv = p;
	struct drm_device *dev;
	struct drm_panthor_dev_query query;
	int err;

	if (!prv)
		return -ENODEV;

	dev = _drm_file(prv)->minor->dev;

	*major = dev->driver->major;
	*minor = dev->driver->minor;
	*patch = dev->driver->patchlevel;

	query =(struct drm_panthor_dev_query) {
		.type    = DRM_PANTHOR_DEV_QUERY_GPU_INFO,
		.size    = gpu_info_size,
		.pointer = (unsigned long)gpu_info,
	};
	err = drm_ioctl(prv->file, DRM_IOCTL_PANTHOR_DEV_QUERY, (unsigned long)&query);
	if (err)
		return err;

	query = (struct drm_panthor_dev_query) {
		.type    = DRM_PANTHOR_DEV_QUERY_CSIF_INFO,
		.size    = csif_info_size,
		.pointer = (unsigned long)csif_info,
	};
	return drm_ioctl(prv->file, DRM_IOCTL_PANTHOR_DEV_QUERY, (unsigned long)&query);
}


/*
 * Backing store of a buffer object (lx_emul.c, 'shmem_file_setup')
 */
static struct emul_shmem_buffer *_bo_buffer(struct drm_gem_object *obj)
{
	if (!obj->filp || !obj->filp->f_mapping)
		return NULL;

	return obj->filp->f_mapping->i_private_data;
}


struct genode_shared_dataspace *lx_drm_bo_dataspace(void *p, unsigned handle,
                                                    unsigned long *size)
{
	struct lx_drm_private          *prv = p;
	struct drm_gem_object          *obj;
	struct emul_shmem_buffer       *buffer;
	struct genode_shared_dataspace *ds = NULL;

	if (!prv)
		return NULL;

	obj = drm_gem_object_lookup(_drm_file(prv), handle);
	if (!obj)
		return NULL;

	/* what 'panthor_gem_mmap' and 'drm_gem_shmem_mmap' refuse */
	if ((to_panthor_bo(obj)->flags & DRM_PANTHOR_BO_NO_MMAP)
	 || drm_gem_is_imported(obj))
		goto out;

	buffer = _bo_buffer(obj);
	if (buffer) {
		ds    = buffer->dataspace;
		*size = obj->size;
	}
out:
	drm_gem_object_put(obj);
	return ds;
}


unsigned lx_drm_payload_size(unsigned op)
{
	switch ((enum lx_drm_op)op) {
	case LX_DRM_NOP:                     return 0;
	case LX_DRM_DEV_QUERY:               return sizeof(struct drm_panthor_dev_query);
	case LX_DRM_VM_CREATE:               return sizeof(struct drm_panthor_vm_create);
	case LX_DRM_VM_DESTROY:              return sizeof(struct drm_panthor_vm_destroy);
	case LX_DRM_VM_BIND:                 return sizeof(struct drm_panthor_vm_bind);
	case LX_DRM_VM_GET_STATE:            return sizeof(struct drm_panthor_vm_get_state);
	case LX_DRM_BO_CREATE:               return sizeof(struct drm_panthor_bo_create);
	case LX_DRM_GROUP_CREATE:            return sizeof(struct drm_panthor_group_create);
	case LX_DRM_GROUP_DESTROY:           return sizeof(struct drm_panthor_group_destroy);
	case LX_DRM_GROUP_SUBMIT:            return sizeof(struct drm_panthor_group_submit);
	case LX_DRM_GROUP_GET_STATE:         return sizeof(struct drm_panthor_group_get_state);
	case LX_DRM_TILER_HEAP_CREATE:       return sizeof(struct drm_panthor_tiler_heap_create);
	case LX_DRM_TILER_HEAP_DESTROY:      return sizeof(struct drm_panthor_tiler_heap_destroy);
	case LX_DRM_BO_SET_LABEL:            return sizeof(struct drm_panthor_bo_set_label);
	case LX_DRM_GEM_CLOSE:               return sizeof(struct drm_gem_close);
	case LX_DRM_SYNCOBJ_CREATE:          return sizeof(struct drm_syncobj_create);
	case LX_DRM_SYNCOBJ_DESTROY:         return sizeof(struct drm_syncobj_destroy);
	case LX_DRM_SYNCOBJ_HANDLE_TO_FD:    return sizeof(struct drm_syncobj_handle);
	case LX_DRM_SYNCOBJ_FD_TO_HANDLE:    return sizeof(struct drm_syncobj_handle);
	case LX_DRM_SYNCOBJ_WAIT:            return sizeof(struct drm_syncobj_wait);
	case LX_DRM_SYNCOBJ_RESET:           return sizeof(struct drm_syncobj_array);
	case LX_DRM_SYNCOBJ_SIGNAL:          return sizeof(struct drm_syncobj_array);
	case LX_DRM_SYNCOBJ_TIMELINE_WAIT:   return sizeof(struct drm_syncobj_timeline_wait);
	case LX_DRM_SYNCOBJ_QUERY:           return sizeof(struct drm_syncobj_timeline_array);
	case LX_DRM_SYNCOBJ_TRANSFER:        return sizeof(struct drm_syncobj_transfer);
	case LX_DRM_SYNCOBJ_TIMELINE_SIGNAL: return sizeof(struct drm_syncobj_timeline_array);
	case LX_DRM_FD_CLOSE:                return sizeof(struct lx_drm_fd_close);
	case LX_DRM_BO_SYNC:                 return sizeof(struct lx_drm_bo_sync);
	case LX_DRM_TEST_SLEEP:              return sizeof(struct lx_drm_test_sleep);
	case LX_DRM_BO_QUERY_INFO:           return sizeof(struct lx_drm_bo_query_info);
	case LX_DRM_BO_MMAP_OFFSET:          return sizeof(struct drm_panthor_bo_mmap_offset);
	case LX_DRM_BO_IMPORT:               return sizeof(struct lx_drm_bo_import);
	}
	return ~0u;
}


/*
 * The time-outs of a message are relative, the ones of the ioctls absolute
 * values of the kernel's monotonic clock
 */
static s64 _absolute_ns(s64 relative_ns)
{
	s64 const now = (s64)ktime_get_ns();

	if (relative_ns <= 0)
		return 0;

	if (relative_ns > S64_MAX - now)
		return S64_MAX;

	return now + relative_ns;
}


static int _syncobj_wait(struct lx_drm_private *prv, struct drm_syncobj_wait *wait)
{
	s64 const timeout  = wait->timeout_nsec;
	u64 const deadline = wait->deadline_nsec;
	int err;

	wait->timeout_nsec = _absolute_ns(timeout);
	if (wait->flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_DEADLINE)
		wait->deadline_nsec = _absolute_ns((s64)min_t(u64, deadline, S64_MAX));

	err = drm_ioctl(prv->file, DRM_IOCTL_SYNCOBJ_WAIT, (unsigned long)wait);

	wait->timeout_nsec  = timeout;
	wait->deadline_nsec = deadline;
	return err;
}


static int _syncobj_timeline_wait(struct lx_drm_private *prv,
                                  struct drm_syncobj_timeline_wait *wait)
{
	s64 const timeout  = wait->timeout_nsec;
	u64 const deadline = wait->deadline_nsec;
	int err;

	wait->timeout_nsec = _absolute_ns(timeout);
	if (wait->flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_DEADLINE)
		wait->deadline_nsec = _absolute_ns((s64)min_t(u64, deadline, S64_MAX));

	err = drm_ioctl(prv->file, DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT, (unsigned long)wait);

	wait->timeout_nsec  = timeout;
	wait->deadline_nsec = deadline;
	return err;
}


/*
 * Store the current LATEST_FLUSH_ID in the queue submits, what a Linux
 * client does by reading the user-MMIO page right before the ioctl
 */
static void _sample_flush_id(struct lx_drm_private *prv,
                             struct drm_panthor_group_submit *submit)
{
	struct drm_panthor_obj_array const *array = &submit->queue_submits;
	u32 const flush_id = lx_drm_flush_id(prv);
	u32 i;

	/* the session checked: stride >= sizeof(struct drm_panthor_queue_submit) */
	for (i = 0; i < array->count; i++) {
		struct drm_panthor_queue_submit *qsubmit =
			(void *)(unsigned long)(array->array + (u64)i*array->stride);

		if (qsubmit->stream_size)
			qsubmit->latest_flush = flush_id;
	}
}


/*
 * Busy time of the GPU, for the policy of its clock ('lx_gpu_load'): the
 * time with at least one job in flight, from a successful GROUP_SUBMIT to
 * the signal of the fence that the submit's signal operation carries.
 *
 * panthor's own accounting (panthor_devfreq_record_busy/idle) takes the
 * GPU as idle at the scheduler tick right after a submit, before the
 * firmware has taken up the job, and measured below 3 % while glmark2 ran
 * GPU-bound. Everything here runs in the one thread of the driver.
 */
struct lx_gpu_job { struct dma_fence_cb cb; };

static unsigned           _jobs_in_flight;
static ktime_t            _busy_since;
static unsigned long long _busy_ns;


static void _gpu_job_done(struct dma_fence *fence, struct dma_fence_cb *cb)
{
	kfree(container_of(cb, struct lx_gpu_job, cb));

	if (_jobs_in_flight && --_jobs_in_flight == 0)
		_busy_ns += ktime_to_ns(ktime_sub(ktime_get(), _busy_since));
}


static void _track_submit(struct lx_drm_private *prv,
                          struct drm_panthor_group_submit const *submit)
{
	struct drm_panthor_obj_array const *array = &submit->queue_submits;
	u32 i, j;

	/* the session checked the strides of both arrays (tunnel.h) */
	for (i = 0; i < array->count; i++) {
		struct drm_panthor_queue_submit const *qsubmit =
			(void *)(unsigned long)(array->array + (u64)i*array->stride);

		for (j = 0; j < qsubmit->syncs.count; j++) {
			struct drm_panthor_sync_op const *op = (void *)(unsigned long)
				(qsubmit->syncs.array + (u64)j*qsubmit->syncs.stride);

			bool const timeline = (op->flags & DRM_PANTHOR_SYNC_OP_HANDLE_TYPE_MASK)
			                   == DRM_PANTHOR_SYNC_OP_HANDLE_TYPE_TIMELINE_SYNCOBJ;
			struct dma_fence  *fence = NULL;
			struct lx_gpu_job *job;

			if (!(op->flags & DRM_PANTHOR_SYNC_OP_SIGNAL))
				continue;

			if (drm_syncobj_find_fence(_drm_file(prv), op->handle,
			                           timeline ? op->timeline_value : 0,
			                           0, &fence))
				continue;

			job = kmalloc(sizeof(*job), GFP_KERNEL);
			if (!job) {
				dma_fence_put(fence);
				return;
			}

			if (_jobs_in_flight++ == 0)
				_busy_since = ktime_get();

			/* a fence that is signalled already ends the job at once */
			if (dma_fence_add_callback(fence, &job->cb, _gpu_job_done))
				_gpu_job_done(fence, &job->cb);

			dma_fence_put(fence);
			break;  /* one fence per queue submit */
		}
	}
}


int lx_gpu_load(unsigned long long *busy_ns, unsigned long long *total_ns)
{
	static ktime_t last;

	ktime_t const now = ktime_get();
	unsigned long long busy = _busy_ns;

	if (_jobs_in_flight) {
		busy += ktime_to_ns(ktime_sub(now, _busy_since));
		_busy_since = now;
	}
	_busy_ns = 0;

	*busy_ns  = busy;
	*total_ns = last ? ktime_to_ns(ktime_sub(now, last)) : 0;
	last = now;
	return 0;
}


/*
 * Cache maintenance for ranges of buffer objects (panthor 1.7's BO_SYNC,
 * which the kernel driver of this port does not have)
 *
 * Everything in the request is a client's: the array was bounded by the
 * session (tunnel.h), handles are looked up in the session's DRM file,
 * ranges are checked against the object's size without wrap, and the
 * amount of work per request is bounded because this task shares one
 * thread with the kernel driver and all other sessions. The request is
 * checked as a whole first, so that a refused request has no effect.
 *
 * Both types clean and invalidate: there is no plain clean in the
 * emulation, and dropping the cached copy of data that was written back is
 * always correct.
 */
static int _bo_sync(struct lx_drm_private *prv, struct lx_drm_bo_sync *sync)
{
	unsigned long long total = 0;
	unsigned pass;
	u32 i;

	if (!emul_config_bo_cached())
		return -ENOSYS;

	for (pass = 0; pass < 2; pass++) {
		for (i = 0; i < sync->ops.count; i++) {
			struct lx_drm_bo_sync_op const *op =
				(void *)(unsigned long)(sync->ops.array + (u64)i*sync->ops.stride);

			struct drm_gem_object    *obj;
			struct emul_shmem_buffer *buffer;
			int err = 0;

			if (op->type >= BO_SYNC_TYPES)
				return -EINVAL;

			obj = drm_gem_object_lookup(_drm_file(prv), op->handle);
			if (!obj)
				return -ENOENT;

			/* an imported object has no backing store here: refused */
			buffer = _bo_buffer(obj);

			if (!buffer || !bo_sync_range_valid(op->offset, op->size, obj->size))
				err = -EINVAL;

			else if (pass == 0 && !bo_sync_account(&total, op->size))
				err = -EINVAL;

			/* objects without WB_MMAP are uncached: nothing to do */
			else if (pass == 1 && op->size
			      && buffer->buffer_class == EMUL_BUFFER_CLIENT_CACHED)
				lx_emul_mem_cache_clean_invalidate(buffer->addr + op->offset,
				                                   op->size);

			drm_gem_object_put(obj);

			if (err)
				return err;
		}
	}
	return 0;
}


/*
 * BO_CREATE with the flag WB_MMAP of panthor 1.7: the flag selects cached
 * backing memory here and is not passed on to the kernel driver, which
 * would refuse it.
 */
static int _bo_create(struct lx_drm_private *prv, struct drm_panthor_bo_create *args,
                      unsigned version)
{
	u32 const flags  = args->flags;
	int const cached = bo_create_cached(flags, emul_config_bo_cached());
	struct emul_shmem_origin origin;
	int err;

	if (cached < 0)
		return -EINVAL;

	/* the object lies in a shared dataspace, at BO_MMAP_OFFSET (protocol 1.2) */
	if ((version & 0xffff) < 2)
		return -EINVAL;

	args->flags = flags & ~(u32)BO_SYNC_FLAG_WB_MMAP;

	/* the object's backing store is for a client (lx_emul.c), which pays */
	origin = (struct emul_shmem_origin) {
		.buffer_class = cached ? EMUL_BUFFER_CLIENT_CACHED : EMUL_BUFFER_CLIENT,
		.owner        = prv->pool };

	current->journal_info = &origin;

	err = drm_ioctl(prv->file, DRM_IOCTL_PANTHOR_BO_CREATE, (unsigned long)args);

	current->journal_info = NULL;

	args->flags = flags;
	return err;
}


/*
 * BO_QUERY_INFO of panthor 1.7
 */
static int _bo_query_info(struct lx_drm_private *prv,
                          struct lx_drm_bo_query_info *info)
{
	struct drm_gem_object    *obj;
	struct emul_shmem_buffer *buffer;

	if (!emul_config_bo_cached())
		return -ENOSYS;

	if (info->pad)
		return -EINVAL;

	obj = drm_gem_object_lookup(_drm_file(prv), info->handle);
	if (!obj)
		return -ENOENT;

	buffer = _bo_buffer(obj);

	info->extra_flags  = drm_gem_is_imported(obj) ? 1 /* BO_IS_IMPORTED */ : 0;
	info->create_flags = to_panthor_bo(obj)->flags;

	if (buffer && buffer->buffer_class == EMUL_BUFFER_CLIENT_CACHED)
		info->create_flags |= BO_SYNC_FLAG_WB_MMAP;

	drm_gem_object_put(obj);
	return 0;
}


/*
 * BO_MMAP_OFFSET of the protocol: the object's offset in the dataspace of
 * 'map_cpu', refused as 'lx_drm_bo_dataspace' refuses
 */
static int _bo_mmap_offset(struct lx_drm_private *prv,
                           struct drm_panthor_bo_mmap_offset *args)
{
	struct genode_shared_dataspace *ds;
	unsigned long size = 0;

	if (args->pad)
		return -EINVAL;

	ds = lx_drm_bo_dataspace(prv, args->handle, &size);
	if (!ds)
		return -EINVAL;

	args->offset = emul_buffer_offset(ds);
	return 0;
}


/*
 * Remember a new VM of the client for 'panthor_kernel_bo_create'
 */
static void _track_vm(struct lx_drm_private *prv, unsigned id)
{
	struct panthor_file *pfile = _drm_file(prv)->driver_priv;
	struct panthor_vm   *vm    = panthor_vm_pool_get_vm(pfile->vms, id);

	if (vm && id <= EMUL_VM_MAX)
		prv->vms[id] = vm;

	panthor_vm_put(vm);
}


unsigned lx_drm_pool(void *p)
{
	struct lx_drm_private *prv = p;

	return prv ? prv->pool : 0;
}


int lx_drm_tunnel(void *p, unsigned op, unsigned flags, unsigned version,
                  void *payload)
{
	struct lx_drm_private *prv = p;
	unsigned long const    arg = (unsigned long)payload;
	unsigned int           cmd = 0;

	/* requests that need no DRM device */
	switch ((enum lx_drm_op)op) {

	case LX_DRM_NOP:
		return 0;

	case LX_DRM_TEST_SLEEP:
		{
			struct lx_drm_test_sleep const *sleep = payload;

			if (!emul_config_test_ops())
				return -ENOSYS;

			if (sleep->ms > 10000)
				return -EINVAL;

			/* interruptible, so that 'lx_drm_cancel' can be tested */
			if (msleep_interruptible(sleep->ms))
				return -ERESTARTSYS;

			return 0;
		}

	default:
		break;
	}

	if (!prv)
		return -ENODEV;

	switch ((enum lx_drm_op)op) {

	case LX_DRM_NOP:
	case LX_DRM_TEST_SLEEP:
		return 0;

	/* the session imports the memory first ('lx_drm_bo_import') */
	case LX_DRM_BO_IMPORT:
		return -ENOSYS;

	case LX_DRM_SYNCOBJ_WAIT:
		return _syncobj_wait(prv, payload);

	case LX_DRM_SYNCOBJ_TIMELINE_WAIT:
		return _syncobj_timeline_wait(prv, payload);

	case LX_DRM_FD_CLOSE:
		return emul_fd_close(((struct lx_drm_fd_close const *)payload)->fd);

	case LX_DRM_BO_SYNC:
		return _bo_sync(prv, payload);

	case LX_DRM_VM_CREATE:
		{
			struct drm_panthor_vm_create const *create = payload;

			int const err = drm_ioctl(prv->file, DRM_IOCTL_PANTHOR_VM_CREATE, arg);

			if (!err)
				_track_vm(prv, create->id);

			return err;
		}

	case LX_DRM_VM_DESTROY:
		{
			struct drm_panthor_vm_destroy const *destroy = payload;

			int const err = drm_ioctl(prv->file, DRM_IOCTL_PANTHOR_VM_DESTROY, arg);

			/* its heaps are gone, a later VM may have the same address */
			if (!err && destroy->id <= EMUL_VM_MAX)
				prv->vms[destroy->id] = NULL;

			return err;
		}

	case LX_DRM_BO_QUERY_INFO:
		return _bo_query_info(prv, payload);

	case LX_DRM_GROUP_SUBMIT:
		{
			int err;

			if (flags & LX_DRM_FLAG_SAMPLE_FLUSH_ID)
				_sample_flush_id(prv, payload);

			err = drm_ioctl(prv->file, DRM_IOCTL_PANTHOR_GROUP_SUBMIT, arg);
			if (!err)
				_track_submit(prv, payload);
			return err;
		}

	case LX_DRM_BO_CREATE:
		return _bo_create(prv, payload, version);

	case LX_DRM_BO_MMAP_OFFSET:
		return _bo_mmap_offset(prv, payload);

	case LX_DRM_DEV_QUERY:               cmd = DRM_IOCTL_PANTHOR_DEV_QUERY;          break;
	case LX_DRM_VM_BIND:                 cmd = DRM_IOCTL_PANTHOR_VM_BIND;            break;
	case LX_DRM_VM_GET_STATE:            cmd = DRM_IOCTL_PANTHOR_VM_GET_STATE;       break;
	case LX_DRM_GROUP_CREATE:            cmd = DRM_IOCTL_PANTHOR_GROUP_CREATE;       break;
	case LX_DRM_GROUP_DESTROY:           cmd = DRM_IOCTL_PANTHOR_GROUP_DESTROY;      break;
	case LX_DRM_GROUP_GET_STATE:         cmd = DRM_IOCTL_PANTHOR_GROUP_GET_STATE;    break;
	case LX_DRM_TILER_HEAP_CREATE:       cmd = DRM_IOCTL_PANTHOR_TILER_HEAP_CREATE;  break;
	case LX_DRM_TILER_HEAP_DESTROY:      cmd = DRM_IOCTL_PANTHOR_TILER_HEAP_DESTROY; break;
	case LX_DRM_BO_SET_LABEL:            cmd = DRM_IOCTL_PANTHOR_BO_SET_LABEL;       break;
	case LX_DRM_GEM_CLOSE:               cmd = DRM_IOCTL_GEM_CLOSE;                  break;
	case LX_DRM_SYNCOBJ_CREATE:          cmd = DRM_IOCTL_SYNCOBJ_CREATE;             break;
	case LX_DRM_SYNCOBJ_DESTROY:         cmd = DRM_IOCTL_SYNCOBJ_DESTROY;            break;
	case LX_DRM_SYNCOBJ_HANDLE_TO_FD:    cmd = DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD;       break;
	case LX_DRM_SYNCOBJ_FD_TO_HANDLE:    cmd = DRM_IOCTL_SYNCOBJ_FD_TO_HANDLE;       break;
	case LX_DRM_SYNCOBJ_RESET:           cmd = DRM_IOCTL_SYNCOBJ_RESET;              break;
	case LX_DRM_SYNCOBJ_SIGNAL:          cmd = DRM_IOCTL_SYNCOBJ_SIGNAL;             break;
	case LX_DRM_SYNCOBJ_QUERY:           cmd = DRM_IOCTL_SYNCOBJ_QUERY;              break;
	case LX_DRM_SYNCOBJ_TRANSFER:        cmd = DRM_IOCTL_SYNCOBJ_TRANSFER;           break;
	case LX_DRM_SYNCOBJ_TIMELINE_SIGNAL: cmd = DRM_IOCTL_SYNCOBJ_TIMELINE_SIGNAL;    break;
	}

	if (!cmd)
		return -ENOSYS;

	return drm_ioctl(prv->file, cmd, arg);
}


/*
 * Buffer objects of imported memory (Op::BO_IMPORT)
 *
 * The session imported a range of a client's dataspace with the Dma
 * session of the platform driver and knows its bus address only: the
 * memory is not the driver's, there is no 'struct page' for it. The range
 * is wrapped as a dma-buf of this file's own making and imported the way
 * panthor imports the dma-bufs of other drivers ('drm_gem_prime_import',
 * 'drm_gem_shmem_prime_import_sg_table'): the result is a shmem object
 * with the table of the range and the mark of an import, for which panthor
 * neither allocates nor pins pages. It has no shmem file, so that
 * 'lx_drm_bo_dataspace' and BO_SYNC find no backing store for it. The
 * table is built here with the bus address set directly,
 * 'dma_map_sg_attrs' of the emulation only knows the driver's own buffers.
 *
 * The GEM object holds the dma-buf (attachment) until it is freed, i.e.,
 * after its handle is closed and its last GPU mapping is gone.
 * 'drm_prime_gem_destroy' then drops the dma-buf, whose file release
 * hands the import back to the session ('lx_drm_import_released'), which
 * releases the range at the platform driver.
 */

struct lx_drm_import_buf
{
	struct dma_buf  dmabuf;
	struct dma_resv resv;
	unsigned long   bus_addr;

	/* session's record, NULL while the object is not created */
	void *import;
};


static struct sg_table *_import_map(struct dma_buf_attachment *attach,
                                    enum dma_data_direction dir)
{
	struct lx_drm_import_buf *buf = attach->dmabuf->priv;
	struct sg_table *sgt;

	sgt = kzalloc(sizeof(*sgt), GFP_KERNEL);
	if (!sgt)
		return ERR_PTR(-ENOMEM);

	if (sg_alloc_table(sgt, 1, GFP_KERNEL)) {
		kfree(sgt);
		return ERR_PTR(-ENOMEM);
	}

	sgt->sgl->offset         = 0;
	sgt->sgl->length         = buf->dmabuf.size;
	sg_dma_address(sgt->sgl) = buf->bus_addr;
	sg_dma_len(sgt->sgl)     = buf->dmabuf.size;

	return sgt;
}


static void _import_unmap(struct dma_buf_attachment *attach,
                          struct sg_table *sgt, enum dma_data_direction dir)
{
	sg_free_table(sgt);
	kfree(sgt);
}


/* no 'release': the dma-buf is not exported, its file release frees it */
static struct dma_buf_ops const _import_dmabuf_ops = {
	.map_dma_buf   = _import_map,
	.unmap_dma_buf = _import_unmap,
};


/* called by 'fput' (lx_emul.c) when the last reference is dropped */
static int _import_file_release(struct inode *inode, struct file *file)
{
	struct lx_drm_import_buf *buf = file->private_data;

	WARN_ON(!list_empty(&buf->dmabuf.attachments));

	dma_resv_fini(&buf->resv);

	if (buf->import)
		lx_drm_import_released(buf->import);

	kfree(buf);
	return 0;
}


static struct file_operations const _import_fops = {
	.release = _import_file_release,
};


int lx_drm_bo_import(void *p, unsigned long bus_addr, unsigned long size,
                     void *import, unsigned *handle)
{
	struct lx_drm_private    *prv = p;
	struct lx_drm_import_buf *buf;
	struct drm_gem_object    *obj;
	struct file              *file;
	int err;

	if (!prv)
		return -ENODEV;

	/* one table entry: its length has 32 bits */
	if (!size || !PAGE_ALIGNED(size) || !PAGE_ALIGNED(bus_addr)
	 || size > UINT_MAX - PAGE_SIZE + 1)
		return -EINVAL;

	buf = kzalloc(sizeof(*buf), GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	buf->bus_addr = bus_addr;

	file = anon_inode_getfile("lx_drm_import", &_import_fops, buf, O_RDWR);
	if (IS_ERR(file)) {
		kfree(buf);
		return PTR_ERR(file);
	}

	/* what 'dma_buf_export' sets up, without the dma-buf file system */
	buf->dmabuf.priv     = buf;
	buf->dmabuf.ops      = &_import_dmabuf_ops;
	buf->dmabuf.size     = size;
	buf->dmabuf.exp_name = "lx_drm_import";
	buf->dmabuf.file     = file;
	buf->dmabuf.resv     = &buf->resv;
	spin_lock_init(&buf->dmabuf.name_lock);
	init_waitqueue_head(&buf->dmabuf.poll);
	INIT_LIST_HEAD(&buf->dmabuf.attachments);
	dma_resv_init(&buf->resv);

	/* takes a reference to the dma-buf for the object */
	obj = drm_gem_prime_import(_drm_file(prv)->minor->dev, &buf->dmabuf);
	if (IS_ERR(obj)) {
		fput(file);
		return PTR_ERR(obj);
	}

	err = drm_gem_handle_create(_drm_file(prv), obj, handle);

	/* from here on, the release of the dma-buf is the session's business */
	if (!err)
		buf->import = import;

	/* the handle holds the object, the object the dma-buf */
	drm_gem_object_put(obj);
	fput(file);

	return err;
}


void lx_drm_cancel(struct task_struct *task)
{
	set_tsk_thread_flag(task, TIF_SIGPENDING);

	/* not 'wake_up_process': the caller is no task of the emulation */
	lx_emul_task_unblock(task);
}


void lx_drm_cancel_done(void)
{
	clear_tsk_thread_flag(current, TIF_SIGPENDING);
}
