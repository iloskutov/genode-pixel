/*
 * \brief  The device nodes of the GNSS driver for Genode
 * \author Ivan Loskutov
 * \date   2026-12-14
 *
 * The receiver is driven by the vendor's daemons through the nodes of the
 * driver: the misc device "ttyBCM" (the SPI stream), the character devices
 * "bbd_*", and the sysfs attributes of the SPI device ("nstandby",
 * "sspmcureq"). Every operation on an Android_chardev session ends in the
 * file_operations or the attribute of that name, as a system call does on
 * Linux. The nodes are recorded when the driver registers them:
 * misc_register, cdev_add with device_create, device_create_file (the
 * latter two renamed for the vendor's sources in target.mk).
 *
 * Differences to Linux, all at the system-call boundary:
 *
 * - A read of a node with a poll operation that does not report EPOLLIN
 *   reports 'would_block': the vendor's reads return 0 when empty, which
 *   would be an end of file to the client.
 * - An attribute reads like a sysfs file, its 'show' text once per open.
 * - One 'struct file' per node, shared by all sessions of that node. The
 *   node is opened at the first session and released at the last.
 * - No ioctls, the driver has none.
 */

/*
 * SPDX-License-Identifier: MIT
 */

#include <lx_user/init.h>
#include <lx_user/io.h>
#include <lx_emul/task.h>

#include <linux/cdev.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/fs.h>
#include <linux/list.h>
#include <linux/miscdevice.h>
#include <linux/poll.h>
#include <linux/sched/task.h>
#include <linux/slab.h>
#include <linux/wait.h>

#include "lx_bridge.h"


/*********************
 ** Node registry   **
 *********************/

enum { MAX_WAIT_HEADS = 2, NAME_LEN = 24 };

struct node_wait
{
	struct wait_queue_entry  entry;
	struct wait_queue_head  *head;
};

struct gnss_node
{
	struct list_head list;
	char             name[NAME_LEN];

	/* device node */
	struct file_operations const *fops;
	struct miscdevice            *misc;
	struct cdev                  *cdev;
	dev_t                         devt;
	struct inode                  inode;
	struct dentry                 dentry;
	struct file                   file;
	struct poll_table_struct      pt;
	struct node_wait              waits[MAX_WAIT_HEADS];

	/* sysfs attribute */
	struct device           *dev;
	struct device_attribute *attr;
	char                    *page;
	size_t                   page_len;
	loff_t                   page_pos;

	unsigned volatile ready;
	unsigned          opens;

	/* stall report: last read of the node, readable since */
	unsigned long last_read, readable_since;
	bool          stall_reported;
};


static LIST_HEAD(_nodes);

static struct task_struct *_ready_task;


static struct gnss_node *node_by_name(char const *name)
{
	struct gnss_node *n;

	list_for_each_entry(n, &_nodes, list)
		if (!strcmp(n->name, name))
			return n;

	return NULL;
}


static struct gnss_node *node_add(char const *name)
{
	struct gnss_node *n = kzalloc(sizeof(*n), GFP_KERNEL);

	if (!n)
		return NULL;

	strscpy(n->name, name, sizeof(n->name));
	list_add_tail(&n->list, &_nodes);
	pr_info("gnss: node %s\n", name);
	return n;
}


int misc_register(struct miscdevice *misc)
{
	struct gnss_node *n = node_add(misc->name);

	if (!n)
		return -ENOMEM;

	n->fops = misc->fops;
	n->misc = misc;
	return 0;
}


void misc_deregister(struct miscdevice *misc) { }


/* character devices added, named by their device_create */
enum { MAX_CDEVS = 8 };

static struct { dev_t devt; struct cdev *cdev; } _cdevs[MAX_CDEVS];


int cdev_add(struct cdev *cdev, dev_t devt, unsigned count)
{
	unsigned i;

	for (i = 0; i < MAX_CDEVS; i++) {
		if (_cdevs[i].cdev)
			continue;

		_cdevs[i].devt = devt;
		_cdevs[i].cdev = cdev;
		return 0;
	}
	return -ENOMEM;
}


void cdev_del(struct cdev *cdev) { }


struct device *bridge_device_create(struct class *class, struct device *parent,
                                    dev_t devt, void *drvdata, char const *fmt, ...)
{
	char name[NAME_LEN];
	struct gnss_node *n;
	va_list args;
	unsigned i;

	va_start(args, fmt);
	vsnprintf(name, sizeof(name), fmt, args);
	va_end(args);

	for (i = 0; i < MAX_CDEVS; i++) {
		if (!_cdevs[i].cdev || _cdevs[i].devt != devt)
			continue;

		n = node_add(name);
		if (n) {
			n->cdev = _cdevs[i].cdev;
			n->fops = _cdevs[i].cdev->ops;
			n->devt = devt;
		}
		break;
	}

	return device_create(class, parent, devt, drvdata, "%s", name);
}


int bridge_device_create_file(struct device *dev, struct device_attribute const *attr)
{
	struct gnss_node *n = node_add(attr->attr.name);

	if (!n)
		return -ENOMEM;

	n->dev  = dev;
	n->attr = (struct device_attribute *)attr;
	return 0;
}


/***************
 ** Readiness **
 ***************/

unsigned lx_bridge_ready(void *node)
{
	return ((struct gnss_node *)node)->ready;
}


static int node_woken(struct wait_queue_entry *wait, unsigned mode, int sync, void *key)
{
	/* not polled here: the waker may hold locks that poll takes */
	if (_ready_task)
		wake_up_process(_ready_task);
	return 0;
}


static void node_queue_proc(struct file *file, struct wait_queue_head *head,
                            struct poll_table_struct *pt)
{
	struct gnss_node *n = container_of(pt, struct gnss_node, pt);
	unsigned i;

	for (i = 0; i < MAX_WAIT_HEADS; i++) {
		if (n->waits[i].head == head)
			return;

		if (n->waits[i].head)
			continue;

		/* for good: the node is never freed */
		n->waits[i].head = head;
		init_waitqueue_func_entry(&n->waits[i].entry, node_woken);
		add_wait_queue(head, &n->waits[i].entry);
		return;
	}
	pr_err("gnss: %s: too many wait queues\n", n->name);
}


static void node_update_ready(struct gnss_node *n)
{
	unsigned ready = 0;

	if (!n->opens)
		ready = 0;
	else if (n->attr || !n->fops->poll)
		ready = LX_BRIDGE_READABLE | LX_BRIDGE_WRITABLE;
	else {
		__poll_t const mask = n->fops->poll(&n->file, &n->pt);

		if (mask & (EPOLLIN | EPOLLRDNORM))  ready |= LX_BRIDGE_READABLE;
		if (mask & (EPOLLOUT | EPOLLWRNORM)) ready |= LX_BRIDGE_WRITABLE;
		if (mask & EPOLLHUP)                 ready |= LX_BRIDGE_HANGUP;
	}

	if (ready == n->ready)
		return;

	if ((ready & LX_BRIDGE_READABLE) && !(n->ready & LX_BRIDGE_READABLE))
		n->readable_since = jiffies;

	n->ready = ready;
	genode_bridge_changed();
}


/****************
 ** Operations **
 ****************/

static void bridge_open(struct lx_bridge_request *r)
{
	struct gnss_node *n = node_by_name(r->name);

	if (!n) {
		r->result = -ENOENT;
		return;
	}

	r->node = n;

	if (n->opens) {
		n->opens++;
		r->result = 0;
		return;
	}

	if (n->attr) {
		if (!n->page)
			n->page = kzalloc(PAGE_SIZE, GFP_KERNEL);
		n->page_len = 0;
		n->page_pos = 0;
		r->result   = n->page ? 0 : -ENOMEM;
	} else {
		memset(&n->inode, 0, sizeof(n->inode));
		memset(&n->dentry, 0, sizeof(n->dentry));
		memset(&n->file, 0, sizeof(n->file));

		n->inode.i_rdev       = n->devt;
		n->inode.i_cdev       = n->cdev;
		n->dentry.d_inode     = &n->inode;
		n->file.f_path.dentry = &n->dentry;
		n->file.f_inode       = &n->inode;
		n->file.f_op          = n->fops;
		n->file.f_flags       = O_RDWR | O_NONBLOCK;

		/* as misc_open: the file points to the misc device first */
		n->file.private_data  = n->misc;

		init_poll_funcptr(&n->pt, node_queue_proc);

		r->result = n->fops->open ? n->fops->open(&n->inode, &n->file) : 0;
	}

	if (r->result == 0)
		n->opens++;

	pr_info("gnss: open %s -> %ld\n", n->name, r->result);
	node_update_ready(n);
}


static void bridge_close(struct lx_bridge_request *r)
{
	struct gnss_node *n = r->node;

	r->result = 0;

	if (!n->opens || --n->opens)
		return;

	if (!n->attr && n->fops->release)
		r->result = n->fops->release(&n->inode, &n->file);

	node_update_ready(n);
}


static void attr_read(struct gnss_node *n, struct lx_bridge_request *r)
{
	size_t count;

	if (!n->attr->show) {
		r->result = -EIO;
		return;
	}

	if (n->page_pos == 0) {
		ssize_t const len = n->attr->show(n->dev, n->attr, n->page);
		if (len < 0) {
			r->result = len;
			return;
		}
		n->page_len = min_t(size_t, len, PAGE_SIZE);
	}

	count = min_t(size_t, r->len, n->page_len - n->page_pos);
	memcpy(r->buf, n->page + n->page_pos, count);
	n->page_pos += count;
	r->result    = count;
}


static void attr_write(struct gnss_node *n, struct lx_bridge_request *r)
{
	size_t const len = min_t(size_t, r->len, PAGE_SIZE - 1);

	if (!n->attr->store) {
		r->result = -EIO;
		return;
	}

	/* sysfs hands 'store' a terminated copy */
	memcpy(n->page, r->buf, len);
	n->page[len] = 0;
	r->result = n->attr->store(n->dev, n->attr, n->page, len);
	pr_info("gnss: %s store '%s' -> %ld\n", n->name, n->page, r->result);   /* TEMPORARY */
}


/* TEMPORARY: trace of the first transfers of a node */
static void trace_io(struct gnss_node *n, char const *op, struct lx_bridge_request *r)
{
	static unsigned count;
	static unsigned long bytes;
	unsigned char const *b = r->buf;

	if (r->result <= 0)
		return;

	bytes += r->result;
	if (++count <= 64)
		pr_info("gnss: %s %s %ld: %*ph\n", n->name, op, r->result,
		        (int)min_t(long, r->result, 16), b);
	else if (count % 100 == 0)
		pr_info("gnss: %u transfers, %lu bytes, last %s %s\n", count, bytes, n->name, op);
}


static void bridge_read(struct lx_bridge_request *r)
{
	struct gnss_node *n = r->node;

	if (n->attr) {
		attr_read(n, r);
		return;
	}

	if (!n->fops->read) {
		r->result = -EINVAL;
		return;
	}

	if (n->fops->poll && !(n->fops->poll(&n->file, &n->pt) & (EPOLLIN | EPOLLRDNORM))) {
		r->would_block = 1;
		return;
	}

	r->result = n->fops->read(&n->file, r->buf, r->len, &n->file.f_pos);
	n->last_read = jiffies;
	trace_io(n, "read", r);
	node_update_ready(n);
}


static void bridge_write(struct lx_bridge_request *r)
{
	struct gnss_node *n = r->node;

	if (n->attr) {
		attr_write(n, r);
		return;
	}

	if (!n->fops->write) {
		r->result = -EINVAL;
		return;
	}

	r->result = n->fops->write(&n->file, r->buf, r->len, &n->file.f_pos);
	trace_io(n, "write", r);
	node_update_ready(n);
}


/***********
 ** Tasks **
 ***********/

enum { NUM_WORKERS = 4 };

struct bridge_worker
{
	struct task_struct       *task;
	struct lx_bridge_request *request;
	bool                      idle;
	unsigned long             since;      /* start of the request */
	bool                      reported;   /* stall reported */
};

static struct bridge_worker _workers[NUM_WORKERS];


static void bridge_execute(struct lx_bridge_request *r)
{
	switch (r->op) {
	case LX_BRIDGE_OPEN:  bridge_open(r);  break;
	case LX_BRIDGE_CLOSE: bridge_close(r); break;
	case LX_BRIDGE_READ:  bridge_read(r);  break;
	case LX_BRIDGE_WRITE: bridge_write(r); break;
	case LX_BRIDGE_IOCTL: r->result = -ENOTTY; break;
	}
}


static int bridge_worker_task(void *arg)
{
	struct bridge_worker *w = arg;

	for (;;) {
		if (!w->request)
			w->request = genode_bridge_next_request();

		if (!w->request) {
			w->idle = true;
			lx_emul_task_schedule(true);
			w->idle = false;
			continue;
		}

		w->since    = jiffies;
		w->reported = false;
		bridge_execute(w->request);
		if (w->reported)
			pr_info("gnss: worker %ld: stalled request done after %u ms\n",
			        (long)(w - _workers), jiffies_to_msecs(jiffies - w->since));
		genode_bridge_request_done(w->request);
		w->request = NULL;
	}
	return 0;
}


static char const *op_name(enum lx_bridge_op op)
{
	switch (op) {
	case LX_BRIDGE_OPEN:  return "open";
	case LX_BRIDGE_CLOSE: return "close";
	case LX_BRIDGE_READ:  return "read";
	case LX_BRIDGE_WRITE: return "write";
	case LX_BRIDGE_IOCTL: return "ioctl";
	}
	return "?";
}


/*
 * Stalls of the clients' operations, reported once each: a request that a
 * worker executes for more than 2 s, a node readable for more than 3 s
 * without a read
 */
static void report_stalls(void)
{
	struct gnss_node *n;
	unsigned i;

	for (i = 0; i < NUM_WORKERS; i++) {
		struct bridge_worker     *w = &_workers[i];
		struct lx_bridge_request *r = w->request;

		if (w->idle || !r || w->reported || time_before(jiffies, w->since + 2*HZ))
			continue;

		w->reported = true;
		pr_err("gnss: worker %u: %s of %s (%lu bytes) runs for %u ms\n", i,
		       op_name(r->op), r->node ? ((struct gnss_node *)r->node)->name : r->name,
		       r->len, jiffies_to_msecs(jiffies - w->since));
	}

	list_for_each_entry(n, &_nodes, list) {
		bool const readable = n->ready & LX_BRIDGE_READABLE;
		unsigned long const since = max(n->readable_since, n->last_read);

		if (!readable || n->attr) {
			n->stall_reported = false;
			continue;
		}
		if (time_before(jiffies, since + 3*HZ)) {
			n->stall_reported = false;
			continue;
		}
		if (n->stall_reported)
			continue;

		n->stall_reported = true;
		pr_err("gnss: %s: readable for %u ms without a read (%u opens)\n",
		       n->name, jiffies_to_msecs(jiffies - since), n->opens);
	}
}


/*
 * Waits for the probe, then compares the readiness of the nodes whenever a
 * wait queue of the driver is woken, and once a second
 */
static int bridge_ready_task(void *arg)
{
	struct gnss_node *n;

	while (!node_by_name("ttyBCM"))
		msleep(100);

	pr_info("gnss: receiver probed\n");
	genode_bridge_driver_ready();

	_ready_task = current;

	for (;;) {
		list_for_each_entry(n, &_nodes, list)
			node_update_ready(n);

		report_stalls();

		set_current_state(TASK_INTERRUPTIBLE);
		schedule_timeout(HZ);
	}
	return 0;
}


static struct task_struct *_spawn(int (*fn)(void *), void *arg)
{
	return find_task_by_pid_ns(kernel_thread(fn, arg, CLONE_FS | CLONE_FILES), NULL);
}


void lx_user_init(void)
{
	unsigned i;

	for (i = 0; i < NUM_WORKERS; i++)
		_workers[i].task = _spawn(bridge_worker_task, &_workers[i]);

	_spawn(bridge_ready_task, NULL);
}


void lx_user_handle_io(void)
{
	unsigned i;

	for (i = 0; i < NUM_WORKERS; i++) {
		struct bridge_worker *w = &_workers[i];

		if (!w->idle)
			continue;

		w->request = genode_bridge_next_request();
		if (!w->request)
			break;

		w->idle = false;
		lx_emul_task_unblock(w->task);
	}
}
