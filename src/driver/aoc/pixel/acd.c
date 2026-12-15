/*
 * \brief  Channel nodes of the AoC as Android_chardev sessions
 * \date   2026-12-15
 *
 * aoc_channel_dev.c of the vendor runs unchanged: it binds the channel
 * services (com.google.usf, com.google.chre, ...) and registers a node
 * "acd-<service>" per service. Every operation on an Android_chardev
 * session ends in its file_operations, as a system call does on Linux.
 * The nodes are recorded when the driver registers them: register_chrdev
 * and device_create are renamed for aoc_channel_dev.c in target.mk.
 *
 * The sysfs attributes of the AoC device (aoc.c), e.g.
 * "aoc_clock_and_kernel_boottime", are read-only nodes under their names:
 * sysfs_create_groups is renamed for aoc.c (aoc_shim.h), a read calls the
 * attribute's show function as sysfs does.
 *
 * Differences to Linux, all at the system-call boundary:
 *
 * - Each session is an open file of its own, so each gets a channel of
 *   its own, as each open() on Linux.
 * - A read never blocks: an empty channel reports 'would_block'. A write
 *   blocks while the AoC's queue is full, as without O_NONBLOCK.
 * - The readiness is polled again whenever the driver wakes the file's
 *   wait queue and after every operation. WRITABLE is always set, the
 *   driver's poll reports only input.
 */

/*
 * SPDX-License-Identifier: MIT
 */

#include <lx_emul.h>
#include <lx_emul/task.h>

#include <linux/device.h>
#include <linux/fs.h>
#include <linux/ioctl.h>
#include <linux/kthread.h>
#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/poll.h>
#include <linux/slab.h>
#include <linux/sysfs.h>
#include <linux/wait.h>

#include <lx_emul/time.h>

#include "acd.h"


/***********
 ** Nodes **
 ***********/

enum { NAME_LEN = 64, ACD_MAJOR = 240 };

struct acd_node
{
	struct list_head list;
	char             name[NAME_LEN];
	dev_t            devt;
	struct device           *dev;    /* sysfs attribute: its device */
	struct device_attribute *attr;   /* sysfs attribute, else NULL   */
};

static LIST_HEAD(_nodes);

static struct file_operations const *_fops;


static struct acd_node *node_by_name(char const *name)
{
	struct acd_node *n;

	list_for_each_entry(n, &_nodes, list)
		if (!strcmp(n->name, name))
			return n;

	return NULL;
}


int pixel_aoc_acd_register_chrdev(unsigned major, unsigned baseminor,
                                  unsigned count, char const *name,
                                  struct file_operations const *fops)
{
	_fops = fops;
	return ACD_MAJOR;
}


struct device *pixel_aoc_acd_device_create(struct class *class,
                                           struct device *parent, dev_t devt,
                                           void *drvdata, char const *fmt, ...)
{
	struct acd_node *n = kzalloc(sizeof(*n), GFP_KERNEL);
	va_list args;

	if (!n)
		return ERR_PTR(-ENOMEM);

	va_start(args, fmt);
	vsnprintf(n->name, sizeof(n->name), fmt, args);
	va_end(args);

	n->devt = devt;
	list_add_tail(&n->list, &_nodes);

	return device_create(class, parent, devt, drvdata, "%s", n->name);
}


/* aoc_shim.h: the attributes of aoc.c, recorded as nodes */
int pixel_aoc_acd_sysfs_create_groups(struct kobject *kobj,
                                      struct attribute_group const **groups)
{
	struct device *dev = container_of(kobj, struct device, kobj);
	unsigned g, a;

	for (g = 0; groups && groups[g]; g++)
		for (a = 0; groups[g]->attrs && groups[g]->attrs[a]; a++) {
			struct acd_node *n = kzalloc(sizeof(*n), GFP_KERNEL);
			if (!n)
				return -ENOMEM;

			strscpy(n->name, groups[g]->attrs[a]->name, sizeof(n->name));
			n->dev  = dev;
			n->attr = container_of(groups[g]->attrs[a], struct device_attribute, attr);
			list_add_tail(&n->list, &_nodes);
		}

	return sysfs_create_groups(kobj, groups);
}


/*
 * aoc_shim.h: the boot time that aoc.c pairs with the AoC clock
 * (aoc_clock_and_kernel_boottime) is the time of the Genode timer, on
 * which the libc's CLOCK_MONOTONIC of the clients is based, not the
 * kernel's own boot time, which starts with this component
 */
ktime_t pixel_aoc_acd_ktime_get_boottime(void)
{
	return (ktime_t)lx_emul_time_counter() * NSEC_PER_USEC;
}


/* target.mk: the "user" pointers of the channel nodes are kernel pointers */
unsigned long pixel_aoc_acd_copy_to_user(void *to, void const *from, unsigned long n)
{
	memcpy(to, from, n);
	return 0;
}


unsigned long pixel_aoc_acd_copy_from_user(void *to, void const *from, unsigned long n)
{
	memcpy(to, from, n);
	return 0;
}


/****************
 ** Open files **
 ****************/

struct acd_file
{
	struct list_head          list;
	struct acd_node          *node;
	struct inode              inode;
	struct dentry             dentry;
	struct file               file;
	struct poll_table_struct  pt;
	struct wait_queue_entry   wait;
	struct wait_queue_head   *head;
	unsigned volatile         ready;
};

static LIST_HEAD(_files);
static DEFINE_MUTEX(_files_lock);   /* the ready task may sleep in poll */

static struct task_struct *_ready_task;


unsigned pixel_aoc_acd_ready(void *file)
{
	return ((struct acd_file *)file)->ready;
}


static int file_woken(struct wait_queue_entry *wait, unsigned mode, int sync, void *key)
{
	/* not polled here: the waker may hold locks that poll takes */
	if (_ready_task)
		wake_up_process(_ready_task);
	return 0;
}


static void file_queue_proc(struct file *file, struct wait_queue_head *head,
                            struct poll_table_struct *pt)
{
	struct acd_file *f = container_of(pt, struct acd_file, pt);

	if (f->head == head)
		return;

	if (f->head) {
		pr_err("acd: %s: more than one wait queue\n", f->node->name);
		return;
	}

	f->head = head;
	init_waitqueue_func_entry(&f->wait, file_woken);
	add_wait_queue(head, &f->wait);
}


static void file_update_ready(struct acd_file *f)
{
	__poll_t mask;

	if (f->node->attr)   /* a sysfs attribute is always readable */
		return;

	mask = _fops->poll(&f->file, &f->pt);
	unsigned ready = PIXEL_AOC_ACD_WRITABLE;

	if (mask & (EPOLLIN | EPOLLRDNORM)) ready |= PIXEL_AOC_ACD_READABLE;
	if (mask & EPOLLHUP)                ready |= PIXEL_AOC_ACD_HANGUP;

	if (ready == f->ready)
		return;

	f->ready = ready;
	pixel_aoc_acd_changed();
}


/****************
 ** Operations **
 ****************/

static void acd_open(struct pixel_aoc_acd_request *r)
{
	struct acd_node *n = node_by_name(r->name);
	struct acd_file *f;

	if (!n || (!n->attr && !_fops)) {
		r->result = -ENOENT;
		return;
	}

	f = kzalloc(sizeof(*f), GFP_KERNEL);
	if (!f) {
		r->result = -ENOMEM;
		return;
	}

	f->node              = n;

	if (n->attr) {
		f->ready  = PIXEL_AOC_ACD_READABLE | PIXEL_AOC_ACD_WRITABLE;
		r->file   = f;
		r->result = 0;
		return;
	}

	f->inode.i_rdev      = n->devt;
	f->dentry.d_inode    = &f->inode;
	f->file.f_path.dentry = &f->dentry;
	f->file.f_inode      = &f->inode;
	f->file.f_op         = _fops;
	f->file.f_flags      = O_RDWR;
	init_poll_funcptr(&f->pt, file_queue_proc);

	r->result = _fops->open(&f->inode, &f->file);
	if (r->result) {
		kfree(f);
		return;
	}

	r->file = f;

	mutex_lock(&_files_lock);
	list_add_tail(&f->list, &_files);
	file_update_ready(f);
	mutex_unlock(&_files_lock);
}


static void acd_close(struct pixel_aoc_acd_request *r)
{
	struct acd_file *f = r->file;

	if (f->node->attr) {
		kfree(f);
		r->result = 0;
		return;
	}

	mutex_lock(&_files_lock);
	list_del(&f->list);
	mutex_unlock(&_files_lock);

	/* the wait queue is part of the file's private data, freed by release */
	if (f->head)
		remove_wait_queue(f->head, &f->wait);

	r->result = _fops->release(&f->inode, &f->file);
	kfree(f);
}


/* sysfs: the show function fills a page, a read takes it from the position */
static void attr_read(struct pixel_aoc_acd_request *r, struct acd_file *f)
{
	char   *page = kzalloc(PAGE_SIZE, GFP_KERNEL);
	ssize_t len;

	if (!page) {
		r->result = -ENOMEM;
		return;
	}

	len = f->node->attr->show ? f->node->attr->show(f->node->dev, f->node->attr, page) : -EIO;
	if (len < 0)
		r->result = len;
	else if (f->file.f_pos >= len)
		r->result = 0;
	else {
		r->result = min_t(ssize_t, len - f->file.f_pos, r->len);
		memcpy(r->buf, page + f->file.f_pos, r->result);
		f->file.f_pos += r->result;
	}
	kfree(page);
}


static void acd_read(struct pixel_aoc_acd_request *r)
{
	struct acd_file *f = r->file;

	if (f->node->attr) {
		attr_read(r, f);
		return;
	}

	f->file.f_flags |= O_NONBLOCK;
	r->result = _fops->read(&f->file, r->buf, r->len, &f->file.f_pos);
	f->file.f_flags &= ~O_NONBLOCK;

	if (r->result == -EAGAIN) {
		r->result      = 0;
		r->would_block = 1;
	}
}


static void acd_write(struct pixel_aoc_acd_request *r)
{
	struct acd_file *f = r->file;

	if (f->node->attr) {   /* the attributes are served read-only */
		r->result = -EACCES;
		return;
	}

	r->result = _fops->write(&f->file, r->buf, r->len, &f->file.f_pos);
}


static void acd_ioctl(struct pixel_aoc_acd_request *r)
{
	struct acd_file *f = r->file;

	/* a command with data gets the session buffer as its user pointer */
	unsigned long const arg = _IOC_SIZE(r->cmd) ? (unsigned long)r->buf : r->arg;

	r->result = (!f->node->attr && _fops->unlocked_ioctl)
	          ? _fops->unlocked_ioctl(&f->file, r->cmd, arg) : -ENOTTY;
}


static void acd_execute(struct pixel_aoc_acd_request *r)
{
	switch (r->op) {
	case PIXEL_AOC_ACD_OPEN:  acd_open(r);  return;
	case PIXEL_AOC_ACD_CLOSE: acd_close(r); return;
	case PIXEL_AOC_ACD_READ:  acd_read(r);  break;
	case PIXEL_AOC_ACD_WRITE: acd_write(r); break;
	case PIXEL_AOC_ACD_IOCTL: acd_ioctl(r); break;
	}

	mutex_lock(&_files_lock);
	file_update_ready(r->file);
	mutex_unlock(&_files_lock);
}


/***********
 ** Tasks **
 ***********/

enum { NUM_WORKERS = 4 };

struct acd_worker
{
	struct task_struct           *task;
	struct pixel_aoc_acd_request *request;
	bool                          idle;
};

static struct acd_worker _workers[NUM_WORKERS];


static int worker_task(void *arg)
{
	struct acd_worker *w = arg;

	for (;;) {
		if (!w->request)
			w->request = pixel_aoc_acd_next_request();

		if (!w->request) {
			w->idle = true;
			lx_emul_task_schedule(true);
			w->idle = false;
			continue;
		}

		acd_execute(w->request);
		pixel_aoc_acd_request_done(w->request);
		w->request = NULL;
	}
	return 0;
}


/*
 * Compares the readiness of the open files whenever a wait queue of the
 * driver is woken
 */
static int ready_task(void *arg)
{
	struct acd_file *f;

	for (;;) {
		set_current_state(TASK_INTERRUPTIBLE);

		mutex_lock(&_files_lock);
		list_for_each_entry(f, &_files, list)
			file_update_ready(f);
		mutex_unlock(&_files_lock);

		schedule();
	}
	return 0;
}


void pixel_aoc_acd_start(void)
{
	struct acd_node *n;
	unsigned count = 0;
	unsigned i;

	list_for_each_entry(n, &_nodes, list)
		count++;

	if (!count) {
		printk("pixel_aoc: no channel nodes, Android_chardev not announced\n");
		return;
	}

	for (i = 0; i < NUM_WORKERS; i++) {
		_workers[i].task = kthread_run(worker_task, &_workers[i], "acd_worker");
		_workers[i].idle = false;
	}

	_ready_task = kthread_run(ready_task, NULL, "acd_ready");

	list_for_each_entry(n, &_nodes, list)
		printk("pixel_aoc: %s node %s\n", n->attr ? "attribute" : "channel", n->name);

	pixel_aoc_acd_announce();
}


void pixel_aoc_acd_handle_io(void)
{
	unsigned i;

	for (i = 0; i < NUM_WORKERS; i++) {
		struct acd_worker *w = &_workers[i];

		if (!w->task || !w->idle)
			continue;

		w->request = pixel_aoc_acd_next_request();
		if (!w->request)
			break;

		w->idle = false;
		lx_emul_task_unblock(w->task);
	}
}
