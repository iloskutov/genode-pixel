/*
 * \brief  Linux emulation of the exynos_mfc driver
 * \author Ivan Loskutov
 * \date   2026-12-14
 *
 * What the vendor's MFC driver expects of an Android kernel and the
 * emulation environment has not: the DMA-BUF heap "system-uncached", the
 * mapping of the firmware at a device address of the SysMMUs, registers of
 * the SysMMUs, and character devices for the video nodes.
 */

/*
 * SPDX-License-Identifier: GPL-2.0
 */

#include <lx_emul.h>
#include <lx_emul/alloc.h>

#include <linux/cdev.h>
#include <linux/dma-buf.h>
#include <linux/dma-heap.h>
#include <linux/iommu.h>
#include <linux/iosys-map.h>
#include <linux/of_address.h>
#include <linux/scatterlist.h>
#include <linux/slab.h>



/*
 * Pseudo file system
 *
 * As in the framebuffer driver: the codec's buffers of the heap are
 * dma-bufs, whose files must have a working life cycle: the last fput()
 * releases the file and, through the dentry operations of the dma-buf
 * pseudo fs (init_pseudo), the dma-buf itself.
 */

#include <linux/fs.h>
#include <linux/fs_context.h>
#include <linux/mount.h>
#include <linux/pseudo_fs.h>
#include <linux/file.h>
#include <linux/slab.h>

struct pseudo_fs_context *init_pseudo(struct fs_context *fc, unsigned long magic)
{
	struct pseudo_fs_context *ctx = kzalloc(sizeof(*ctx), GFP_KERNEL);

	if (ctx) {
		ctx->magic      = magic;
		fc->fs_private  = ctx;
	}
	return ctx;
}


struct vfsmount *kern_mount(struct file_system_type *type)
{
	struct vfsmount   *mnt = kzalloc(sizeof(*mnt), GFP_KERNEL);
	struct super_block *sb = kzalloc(sizeof(*sb),  GFP_KERNEL);
	struct fs_context   fc = { .fs_type = type };

	if (!mnt || !sb) {
		kfree(mnt);
		kfree(sb);
		return ERR_PTR(-ENOMEM);
	}

	if (type->init_fs_context && type->init_fs_context(&fc) == 0 && fc.fs_private) {
		struct pseudo_fs_context *ctx = fc.fs_private;

		sb->s_d_op  = ctx->dops;
		sb->s_magic = ctx->magic;
		kfree(ctx);
	}

	mnt->mnt_sb = sb;
	return mnt;
}


int simple_pin_fs(struct file_system_type *type, struct vfsmount **mount, int *count)
{
	if (!*mount) {
		struct vfsmount *mnt = kern_mount(type);

		if (IS_ERR(mnt))
			return PTR_ERR(mnt);

		*mount = mnt;
	}
	++*count;
	return 0;
}


void simple_release_fs(struct vfsmount **mount, int *count)
{
	--*count;
}


struct inode *alloc_anon_inode(struct super_block *sb)
{
	struct inode *inode = kzalloc(sizeof(*inode), GFP_KERNEL);

	if (!inode)
		return ERR_PTR(-ENOMEM);

	inode->i_sb = sb;
	atomic_set(&inode->i_count, 1);
	return inode;
}


void iput(struct inode *inode)
{
	if (inode && atomic_dec_and_test(&inode->i_count))
		kfree(inode);
}


void inode_set_bytes(struct inode *inode, loff_t bytes)
{
	inode->i_blocks = bytes >> 9;
	inode->i_bytes  = bytes & 511;
}


struct file *alloc_file_pseudo(struct inode *inode, struct vfsmount *mnt,
                               const char *name, int flags,
                               const struct file_operations *fops)
{
	struct file   *file   = kzalloc(sizeof(*file),   GFP_KERNEL);
	struct dentry *dentry = kzalloc(sizeof(*dentry), GFP_KERNEL);

	if (!file || !dentry) {
		kfree(file);
		kfree(dentry);
		return ERR_PTR(-ENOMEM);
	}

	dentry->d_inode = inode;
	dentry->d_sb    = mnt ? mnt->mnt_sb : NULL;
	dentry->d_op    = dentry->d_sb ? dentry->d_sb->s_d_op : NULL;

	atomic_long_set(&file->f_count, 1);
	file->f_path.mnt    = mnt;
	file->f_path.dentry = dentry;
	file->f_inode       = inode;
	file->f_op          = fops;
	file->f_flags       = flags;
	file->f_mode        = OPEN_FMODE(flags);
	return file;
}


void fput(struct file *file)
{
	struct dentry *dentry;

	if (!atomic_long_dec_and_test(&file->f_count))
		return;

	dentry = file->f_path.dentry;

	if (file->f_op && file->f_op->release)
		file->f_op->release(file->f_inode, file);

	if (dentry) {
		if (dentry->d_op && dentry->d_op->d_release)
			dentry->d_op->d_release(dentry);
		kfree(dentry);
	}
	iput(file->f_inode);
	kfree(file);
}


/*
 * DMA-BUF heap "system-uncached"
 *
 * Physically contiguous, uncached memory of lx_emul, which the platform
 * driver maps in the codec's SysMMUs: the bus address is the device address
 * of the codec. The driver allocates its firmware, context and internal
 * buffers from the heap.
 */

struct dma_heap { char const *name; };

static struct dma_heap uncached_heap = { .name = "system-uncached" };

struct lx_heap_buffer
{
	void         *vaddr;
	unsigned long dma_addr;
	size_t        size;
};


static struct sg_table *lx_heap_map_dma_buf(struct dma_buf_attachment *attach,
                                            enum dma_data_direction dir)
{
	struct lx_heap_buffer *buf = attach->dmabuf->priv;
	struct sg_table       *sgt = kzalloc(sizeof(*sgt), GFP_KERNEL);

	if (!sgt)
		return ERR_PTR(-ENOMEM);

	if (sg_alloc_table(sgt, 1, GFP_KERNEL)) {
		kfree(sgt);
		return ERR_PTR(-ENOMEM);
	}

	sg_set_page(sgt->sgl, virt_to_page(buf->vaddr), buf->size, 0);
	sg_dma_address(sgt->sgl) = buf->dma_addr;
	sg_dma_len(sgt->sgl)     = buf->size;
	return sgt;
}


static void lx_heap_unmap_dma_buf(struct dma_buf_attachment *attach,
                                  struct sg_table *sgt,
                                  enum dma_data_direction dir)
{
	sg_free_table(sgt);
	kfree(sgt);
}


static void lx_heap_release(struct dma_buf *dmabuf)
{
	struct lx_heap_buffer *buf = dmabuf->priv;

	lx_emul_mem_free(buf->vaddr);
	kfree(buf);
}


static int lx_heap_vmap(struct dma_buf *dmabuf, struct iosys_map *map)
{
	struct lx_heap_buffer *buf = dmabuf->priv;

	iosys_map_set_vaddr(map, buf->vaddr);
	return 0;
}


static void lx_heap_vunmap(struct dma_buf *dmabuf, struct iosys_map *map) { }


static const struct dma_buf_ops lx_heap_buf_ops = {
	.map_dma_buf   = lx_heap_map_dma_buf,
	.unmap_dma_buf = lx_heap_unmap_dma_buf,
	.release       = lx_heap_release,
	.vmap          = lx_heap_vmap,
	.vunmap        = lx_heap_vunmap,
};


struct dma_heap *dma_heap_find(const char *name)
{
	if (strcmp(name, uncached_heap.name) == 0)
		return &uncached_heap;

	printk("dma_heap_find: no heap '%s'\n", name);
	return NULL;
}


void dma_heap_put(struct dma_heap *heap) { }


struct dma_buf *dma_heap_buffer_alloc(struct dma_heap *heap, size_t len,
                                      unsigned int fd_flags,
                                      unsigned int heap_flags)
{
	DEFINE_DMA_BUF_EXPORT_INFO(exp_info);
	struct lx_heap_buffer *buf;
	struct dma_buf        *dmabuf;

	buf = kzalloc(sizeof(*buf), GFP_KERNEL);
	if (!buf)
		return ERR_PTR(-ENOMEM);

	buf->size  = PAGE_ALIGN(len);
	buf->vaddr = lx_emul_mem_alloc_aligned_uncached(buf->size, PAGE_SIZE);
	if (!buf->vaddr) {
		kfree(buf);
		return ERR_PTR(-ENOMEM);
	}
	buf->dma_addr = lx_emul_mem_dma_addr(buf->vaddr);

	exp_info.exp_name = heap->name;
	exp_info.ops      = &lx_heap_buf_ops;
	exp_info.size     = buf->size;
	exp_info.flags    = fd_flags;
	exp_info.priv     = buf;

	dmabuf = dma_buf_export(&exp_info);
	if (IS_ERR(dmabuf)) {
		lx_emul_mem_free(buf->vaddr);
		kfree(buf);
	}
	return dmabuf;
}


/*
 * DMA-BUF over memory that is not the driver's: a buffer of a client, which
 * the platform driver imported into the codec's address space (Dma session,
 * main.cc). The driver knows the device address and the size only. It never
 * maps the buffer, so there is no vmap, and releasing the dma-buf frees the
 * bookkeeping, not the memory.
 *
 * The vendor identifies the buffers of the frame queue by the physical
 * address of the first page of their sg table (page_to_phys), and no page
 * lies behind the device address. So each buffer has a page of its own, one
 * page of the heap, as a token: its address is unique, the codec never
 * reaches it.
 */

struct lx_import_buffer
{
	unsigned long dma_addr;
	size_t        size;
	void         *token;
};


static struct sg_table *lx_import_map_dma_buf(struct dma_buf_attachment *attach,
                                              enum dma_data_direction dir)
{
	struct lx_import_buffer *buf = attach->dmabuf->priv;
	struct sg_table         *sgt = kzalloc(sizeof(*sgt), GFP_KERNEL);

	if (!sgt)
		return ERR_PTR(-ENOMEM);

	if (sg_alloc_table(sgt, 1, GFP_KERNEL)) {
		kfree(sgt);
		return ERR_PTR(-ENOMEM);
	}

	sg_set_page(sgt->sgl, virt_to_page(buf->token), buf->size, 0);
	sg_dma_address(sgt->sgl) = buf->dma_addr;
	sg_dma_len(sgt->sgl)     = buf->size;
	return sgt;
}


static void lx_import_release(struct dma_buf *dmabuf)
{
	struct lx_import_buffer *buf = dmabuf->priv;

	lx_emul_mem_free(buf->token);
	kfree(buf);
}


static const struct dma_buf_ops lx_import_buf_ops = {
	.map_dma_buf   = lx_import_map_dma_buf,
	.unmap_dma_buf = lx_heap_unmap_dma_buf,
	.release       = lx_import_release,
};


struct dma_buf *lx_emul_dma_buf_import(unsigned long dma_addr, unsigned long size)
{
	DEFINE_DMA_BUF_EXPORT_INFO(exp_info);
	struct lx_import_buffer *buf;
	struct dma_buf          *dmabuf;

	/* sg lengths are 32 bit, and so are the codec's addresses */
	if (!size || (size & ~PAGE_MASK) || (dma_addr & ~PAGE_MASK)
	 || (u64)dma_addr + size > 1ULL << 32)
		return ERR_PTR(-EINVAL);

	buf = kzalloc(sizeof(*buf), GFP_KERNEL);
	if (!buf)
		return ERR_PTR(-ENOMEM);

	buf->token = lx_emul_mem_alloc_aligned_uncached(PAGE_SIZE, PAGE_SIZE);
	if (!buf->token) {
		kfree(buf);
		return ERR_PTR(-ENOMEM);
	}

	buf->dma_addr = dma_addr;
	buf->size     = size;

	exp_info.exp_name = "import";
	exp_info.ops      = &lx_import_buf_ops;
	exp_info.size     = size;
	exp_info.flags    = O_RDWR;
	exp_info.priv     = buf;

	dmabuf = dma_buf_export(&exp_info);
	if (IS_ERR(dmabuf)) {
		lx_emul_mem_free(buf->token);
		kfree(buf);
	}

	return dmabuf;
}


/*
 * File descriptors
 *
 * V4L2 takes dma-bufs by file descriptor (V4L2_MEMORY_DMABUF), the vendor
 * driver looks them up again (dma_buf_get). lx_user.c gets descriptors
 * with dma_buf_fd. A table of files, no process: descriptors are those of
 * the whole kernel.
 */

enum { LX_MAX_FDS = 1024 };   /* 65 per session (lx_user.c) */

static struct file *lx_fds[LX_MAX_FDS];

/* marks a descriptor that is reserved but not installed yet */
#define LX_FD_RESERVED ((struct file *)1)


int get_unused_fd_flags(unsigned flags)
{
	int fd;

	for (fd = 3; fd < LX_MAX_FDS; fd++)
		if (!lx_fds[fd]) {
			lx_fds[fd] = LX_FD_RESERVED;
			return fd;
		}
	return -EMFILE;
}


void put_unused_fd(unsigned int fd)
{
	if (fd < LX_MAX_FDS && lx_fds[fd] == LX_FD_RESERVED)
		lx_fds[fd] = NULL;
}


void fd_install(unsigned int fd, struct file *file)
{
	if (fd < LX_MAX_FDS)
		lx_fds[fd] = file;
}


struct file *fget(unsigned int fd)
{
	struct file *file;

	if (fd >= LX_MAX_FDS)
		return NULL;

	file = lx_fds[fd];
	if (!file || file == LX_FD_RESERVED)
		return NULL;

	atomic_long_inc(&file->f_count);
	return file;
}


/* drop the descriptor's reference, as close(2) */
void lx_emul_mfc_close_fd(int fd)
{
	struct file *file;

	if (fd < 0 || fd >= LX_MAX_FDS)
		return;

	file = lx_fds[fd];
	lx_fds[fd] = NULL;
	if (file && file != LX_FD_RESERVED)
		fput(file);
}


/*
 * Firmware at a device address
 *
 * The vendor driver maps the firmware at the fixed device address of the
 * node's "samsung,iommu-reserved-map" with 'iommu_map_sg'. Here the
 * platform driver maps every buffer of lx_emul at its bus address already,
 * so the firmware stays where its heap buffer is. The codec addresses its
 * buffers relative to the firmware base, which must be below all of them
 * (mfc_alloc_common_context).
 */

#include "mfc_common.h"

int mfc_iommu_map_firmware(struct mfc_core *core, struct mfc_special_buf *fw_buf)
{
	fw_buf->daddr    = sg_dma_address(fw_buf->sgt->sgl);
	fw_buf->map_size = fw_buf->size;
	return 0;
}


/*
 * Registers of the SysMMUs, SSMTs and the like
 *
 * The core node's 'iommu' child names the codec's SysMMUs, whose registers
 * belong to the platform driver. The vendor driver reads them for dumps
 * only: it gets a page of zeros.
 */

void __iomem *lx_emul_mfc_of_iomap(struct device_node *np, int index)
{
	struct resource res;

	if (of_address_to_resource(np, index, &res))
		return NULL;

	return (void __iomem *)kzalloc(PAGE_SIZE, GFP_KERNEL);
}


/*
 * Partition manager of the system-level cache
 *
 * The registration fails, so the driver leaves the cache off.
 */

#include <soc/google/pt.h>

struct pt_handle *pt_client_register(struct device_node *node, void *data,
                                     void (*resize_callback)(void *data, int id,
                                                             size_t size_allocated))
{
	return ERR_PTR(-ENODEV);
}


/*
 * IOMMU API, as far as the core uses it (target.mk)
 *
 * Faults are logged by the platform driver, the handler is never called.
 * There is no IOMMU domain: the firmware mapping above does not need one.
 */

int iommu_register_device_fault_handler(struct device *dev,
                                        iommu_dev_fault_handler_t handler,
                                        void *data)
{
	return 0;
}


int iommu_unregister_device_fault_handler(struct device *dev)
{
	return 0;
}


struct iommu_domain *iommu_get_domain_for_dev(struct device *dev)
{
	return NULL;
}


/*
 * Cache maintenance of scatter lists
 *
 * The firmware and the codec's internal buffers are uncached, the client
 * maintains the cache for its buffers (vdec_session.h).
 */

#include <linux/dma-mapping.h>

void dma_sync_sg_for_device(struct device *dev, struct scatterlist *sg,
                            int nelems, enum dma_data_direction dir) { }


void dma_sync_sg_for_cpu(struct device *dev, struct scatterlist *sg,
                         int nelems, enum dma_data_direction dir) { }


/*
 * Memory regions
 *
 * The core claims its register window with 'request_mem_region'. The
 * window is the platform device's, so there is nothing to arbitrate.
 */

#include <linux/ioport.h>

struct resource *__request_region(struct resource *parent,
                                  resource_size_t start, resource_size_t n,
                                  const char *name, int flags)
{
	struct resource *res = kzalloc(sizeof(*res), GFP_KERNEL);

	if (!res)
		return NULL;

	res->name  = name;
	res->start = start;
	res->end   = start + n - 1;
	res->flags = IORESOURCE_BUSY | flags;
	return res;
}


void __release_region(struct resource *parent, resource_size_t start,
                      resource_size_t n) { }


/*
 * Character devices of the video nodes
 *
 * lx_user.c opens a video node with the file operations of its cdev.
 */

struct cdev *cdev_alloc(void)
{
	return kzalloc(sizeof(struct cdev), GFP_KERNEL);
}


int cdev_add(struct cdev *p, dev_t dev, unsigned count)
{
	p->dev   = dev;
	p->count = count;
	return 0;
}


void cdev_del(struct cdev *p)
{
	kfree(p);
}


int register_chrdev_region(dev_t from, unsigned count, const char *name)
{
	return 0;
}


void unregister_chrdev_region(dev_t from, unsigned count) { }
