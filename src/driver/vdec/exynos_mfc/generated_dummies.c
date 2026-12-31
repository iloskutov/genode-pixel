/*
 * \brief  Dummy definitions of Linux Kernel functions
 * \author Automatically generated file - do no edit
 * \date   2026-12-14
 */

#include <lx_emul.h>

#include <linux/mm.h>

void __show_mem(unsigned int filter,nodemask_t * nodemask,int max_zone_idx)
{
	lx_emul_trace_and_stop(__func__);
}

#include <linux/kernel.h>

void bust_spinlocks(int yes)
{
	lx_emul_trace_and_stop(__func__);
}

#include <linux/console.h>

void console_flush_on_panic(enum con_flush_mode mode)
{
	lx_emul_trace_and_stop(__func__);
}

#include <linux/console.h>

void console_unblank(void)
{
	lx_emul_trace_and_stop(__func__);
}

#include <linux/printk.h>

void console_verbose(void)
{
	lx_emul_trace_and_stop(__func__);
}

#include <linux/dma-fence-array.h>

struct dma_fence_array * dma_fence_array_create(int num_fences,struct dma_fence ** fences,u64 context,unsigned seqno,bool signal_on_any)
{
	lx_emul_trace_and_stop(__func__);
}

#include <linux/dma-fence-unwrap.h>

struct dma_fence * dma_fence_unwrap_first(struct dma_fence * head,struct dma_fence_unwrap * cursor)
{
	lx_emul_trace_and_stop(__func__);
}

#include <linux/dma-fence-unwrap.h>

struct dma_fence * dma_fence_unwrap_next(struct dma_fence_unwrap * cursor)
{
	lx_emul_trace_and_stop(__func__);
}

#include <linux/dma-mapping.h>

int dma_map_sgtable(struct device * dev,struct sg_table * sgt,enum dma_data_direction dir,unsigned long attrs)
{
	lx_emul_trace_and_stop(__func__);
}

#include <linux/dcache.h>

char * dynamic_dname(char * buffer,int buflen,const char * fmt,...)
{
	lx_emul_trace_and_stop(__func__);
}

#include <linux/reboot.h>

void emergency_restart(void)
{
	lx_emul_trace_and_stop(__func__);
}

#include <linux/fs.h>

void kill_anon_super(struct super_block * sb)
{
	lx_emul_trace_and_stop(__func__);
}

#include <linux/kmsg_dump.h>

void kmsg_dump(enum kmsg_dump_reason reason)
{
	lx_emul_trace_and_stop(__func__);
}

#include <linux/mmzone.h>

struct mem_section **mem_section;

#include <linux/mm.h>

int pin_user_pages_fast(unsigned long start,int nr_pages,unsigned int gup_flags,struct page ** pages)
{
	lx_emul_trace_and_stop(__func__);
}

#include <linux/mm.h>

int set_page_dirty_lock(struct page * page)
{
	lx_emul_trace_and_stop(__func__);
}

#include <linux/sched/debug.h>

void show_state_filter(unsigned int state_filter)
{
	lx_emul_trace_and_stop(__func__);
}

#include <linux/smp.h>

void smp_send_stop(void)
{
	lx_emul_trace_and_stop(__func__);
}

#include <linux/mm.h>

void split_page(struct page * page,unsigned int order)
{
	lx_emul_trace_and_stop(__func__);
}

#include <linux/uaccess.h>

long strnlen_user(const char __user * str,long count)
{
	lx_emul_trace_and_stop(__func__);
}

#include <linux/printk.h>

int __read_mostly suppress_printk;

#include <linux/sync_file.h>

struct sync_file * sync_file_create(struct dma_fence * fence)
{
	lx_emul_trace_and_stop(__func__);
}

#include <linux/sync_file.h>

struct dma_fence * sync_file_get_fence(int fd)
{
	lx_emul_trace_and_stop(__func__);
}

#include <linux/mm.h>

void unpin_user_pages(struct page ** pages,unsigned long npages)
{
	lx_emul_trace_and_stop(__func__);
}

#include <media/v4l2-common.h>

void v4l2_spi_subdev_unregister(struct v4l2_subdev * sd)
{
	lx_emul_trace_and_stop(__func__);
}

#include <linux/mm.h>

int vm_map_pages(struct vm_area_struct * vma,struct page ** pages,unsigned long num)
{
	lx_emul_trace_and_stop(__func__);
}

#include <linux/vmalloc.h>

void * vm_map_ram(struct page ** pages,unsigned int count,int node)
{
	lx_emul_trace_and_stop(__func__);
}

#include <linux/vmalloc.h>

void vm_unmap_ram(const void * mem,unsigned int count)
{
	lx_emul_trace_and_stop(__func__);
}
