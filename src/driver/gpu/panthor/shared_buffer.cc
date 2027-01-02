/*
 * \brief  Backing store of the GEM objects: DMA buffers, uncached by default
 * \author Ivan Loskutov
 * \date   2026-10-07
 *
 * Replaces dde_linux's 'shared_dma_buffer.cc' (cached buffers). panthor
 * maps its kernel buffer objects write-combined ('vmap' with
 * 'pgprot_writecombine') and shares some of them with the firmware without
 * any synchronization point: the request and acknowledge words of the
 * firmware interface. With a cached mapping the firmware does not see the
 * driver's requests (first device runs: the firmware boots, but the first
 * ping 12 s later is never answered).
 *
 * The buffer objects of the clients (handed out by
 * 'Gpu::Session::map_cpu') are uncached as well by default (class
 * EMUL_BUFFER_CLIENT): correct without any cache maintenance, slow to
 * read. A client that creates an object with the flag WB_MMAP gets cached
 * memory for it (class EMUL_BUFFER_CLIENT_CACHED) and must clean the cache
 * before the GPU reads and invalidate it before the CPU reads what the GPU
 * wrote, itself or with the request type BO_SYNC ('Info::bo_cached',
 * include/gpu/panthor_session.h). The
 * class is a property of the single object: the kernel's objects never
 * become cached.
 *
 * The objects of a client are carved out of larger dataspaces of that
 * client, one set per class ('Chunk'). They come from a Dma session of the
 * client's own ('Pool'), which the client's Gpu session pays for. A Dma
 * session never gives back quota while it exists, so the memory returns to
 * the client when its session is closed. The driver's own objects have
 * dataspaces of their own and are paid by the driver.
 */

/*
 * SPDX-License-Identifier: MIT
 */

#include <util/string.h>
#include <util/list.h>
#include <base/allocator_avl.h>
#include <lx_kit/env.h>
#include <dma_session/connection.h>
#include <lx_kit/dma_buffer.h>
#include <lx_emul/alloc.h>
#include <lx_emul/page_virt.h>

#include "emul.h"
#include "funding.h"
#include "shared_buffer.h"

/*
 * A buffer: a dataspace of its own ('chunk' nullptr) or a range of a chunk
 */
struct genode_shared_dataspace
{
	struct Chunk;

	Lx_kit::Mem_allocator::Buffer &buffer;   /* own, or the chunk's */
	Chunk                * const  chunk;
	Genode::addr_t         const  offset;
	Genode::size_t         const  size;

	Genode::addr_t virt_addr() const { return buffer.virt_addr() + offset; }
};


static bool _cached(enum emul_buffer_class buffer_class)
{
	switch (buffer_class) {
	case EMUL_BUFFER_KERNEL:        return false;   /* shared with the firmware */
	case EMUL_BUFFER_CLIENT:        return false;   /* no cache maintenance */
	case EMUL_BUFFER_CLIENT_CACHED: return true;    /* maintained by the client */
	}
	return false;
}


extern "C" int emul_buffer_cached(enum emul_buffer_class buffer_class)
{
	return _cached(buffer_class);
}


/*
 * Dataspace of a client from which its objects of one class are carved
 *
 * The page range is registered once per chunk, a new object only costs
 * the zeroing. A chunk that becomes empty is kept for the client's next
 * objects up to SPARE_BYTES, else its memory is reused by the client's Dma
 * session.
 */
struct genode_shared_dataspace::Chunk : Genode::List<Chunk>::Element
{
	struct Pool;

	Lx_kit::Mem_allocator::Buffer &buffer;
	enum emul_buffer_class  const  buffer_class;
	Pool                          &pool;
	Genode::Allocator_avl          range { &Lx_kit::env().heap };
	Genode::size_t                 used  { 0 };

	Chunk(Lx_kit::Mem_allocator::Buffer &buffer,
	      enum emul_buffer_class buffer_class, Pool &pool)
	:
		buffer(buffer), buffer_class(buffer_class), pool(pool)
	{
		if (range.add_range(buffer.virt_addr(), buffer.size()).failed())
			Genode::error("chunk of GEM buffers: add_range failed");
	}

	/* offset of the new range, or ~0 */
	Genode::addr_t alloc(Genode::size_t size)
	{
		return range.alloc_aligned(size, Genode::Align { .log2 = 12 }).convert<Genode::addr_t>(
			[&] (Genode::Allocator::Allocation &a) {
				a.deallocate = false;
				used += size;
				return (Genode::addr_t)a.ptr - buffer.virt_addr(); },
			[&] (Genode::Alloc_error) { return ~0ul; });
	}

	void free(Genode::addr_t offset, Genode::size_t size)
	{
		range.free((void *)(buffer.virt_addr() + offset));
		used -= size;
	}
};


/*
 * GPU memory of one client
 *
 * The pool outlives the client's session if objects do (a group that is
 * still on the GPU), and is destroyed with the last one.
 */
struct genode_shared_dataspace::Chunk::Pool : Genode::List<Pool>::Element
{
	Pool(Pool const &) = delete;
	Pool &operator = (Pool const &) = delete;

	unsigned const id;

	emul_buffer_payer *payer;   /* nullptr once the session is gone */

	bool open = true;

	Dma::Connection dma { Lx_kit::env().env };

	Lx_kit::Mem_allocator cached {
		Lx_kit::env().env, Lx_kit::env().heap, dma,
		Lx_kit::env().memory_map, Genode::CACHED };

	Lx_kit::Mem_allocator uncached {
		Lx_kit::env().env, Lx_kit::env().heap, dma,
		Lx_kit::env().memory_map, Genode::UNCACHED };

	Genode::List<Chunk> chunks { };

	Genode::size_t size    = 0;   /* of all chunks */
	Genode::size_t spare   = 0;   /* of the empty chunks */
	Genode::size_t prepaid = 0;   /* quota of the Dma session without buffer */
	Genode::size_t missing = 0;   /* what the client could not pay */

	bool headroom_asked = false;

	Pool(unsigned id, emul_buffer_payer &payer) : id(id), payer(&payer) { }

	Genode::size_t avail() const { return payer ? payer->avail_gpu_quota() : 0; }

	bool pay(Genode::size_t amount)
	{
		Genode::size_t const need = amount > prepaid ? amount - prepaid : 0;

		if (need) {
			/*
			 * The driver used quota of its sessions for itself: an upgrade
			 * would wait for the parent, maybe forever
			 */
			if (need > Lx_kit::env().env.pd().stats().ram.avail().value) {
				Genode::error("the driver lacks ", need, " bytes its client paid");
				return false;
			}
			if (!payer || !payer->try_withdraw_gpu_quota(need)) {
				missing = Genode::max(missing, Funding::missing(avail(), need));
				return false;
			}
			dma.upgrade_ram(need);
			prepaid += need;
		}
		prepaid -= amount;
		return true;
	}
};


namespace {

	using Chunk = genode_shared_dataspace::Chunk;
	using Pool  = Chunk::Pool;

	enum : Genode::size_t {
		SPARE_BYTES = 32ul << 20,   /* empty chunks a client keeps */

		/* the client pays for its Dma session: quota and session object */
		POOL_OVERHEAD = 128ul << 10,

		/* kept for the driver's heap and kernel memory */
		RESERVE = 32ul << 20,
	};

	Genode::List<Pool> _pools { };
	unsigned           _next_id = 1;

	struct Out_of_quota { };

	Pool *_pool(unsigned id)
	{
		for (Pool *p = _pools.first(); p; p = p->next())
			if (p->id == id) return p;
		return nullptr;
	}

	Lx_kit::Mem_allocator &_allocator(Pool *pool, enum emul_buffer_class buffer_class)
	{
		if (pool)
			return _cached(buffer_class) ? pool->cached : pool->uncached;

		return _cached(buffer_class) ? Lx_kit::env().memory
		                             : Lx_kit::env().uncached_memory;
	}

	/* quota of the clients that they did not spend yet, part of the driver's */
	Genode::size_t _unspent()
	{
		Genode::size_t sum = 0;
		for (Pool const *p = _pools.first(); p; p = p->next())
			sum += p->avail();
		return sum;
	}

	/*
	 * An upgrade beyond the driver's own quota would become a resource
	 * request to the parent, which blocks the driver until it is answered,
	 * maybe never (Sculpt's runtime does not answer). The object fails
	 * instead.
	 */
	void _check_driver_quota(Genode::size_t size)
	{
		if (size + RESERVE + _unspent() > Lx_kit::env().env.pd().stats().ram.avail().value) {
			Genode::error("GEM buffer of ", size, " bytes exceeds the driver's RAM quota");
			throw Out_of_quota();
		}
	}

	/* throws if the Dma session cannot provide the buffer */
	Lx_kit::Mem_allocator::Buffer &_alloc_buffer(Pool *pool, Genode::size_t size,
	                                             enum emul_buffer_class buffer_class)
	{
		if (!pool)
			_check_driver_quota(size);

		Lx_kit::Mem_allocator::Buffer &b = _allocator(pool, buffer_class).alloc_buffer(size);

		lx_emul_add_page_range((void *)b.virt_addr(), b.size());

		/*
		 * A fresh dataspace is zeroed by core through a cached mapping.
		 * The GPU must see the zeros (not what the memory held before),
		 * and the client's first cache operation must not find anything:
		 * what Linux does when it maps the pages of an object for the
		 * device.
		 */
		if (_cached(buffer_class))
			lx_emul_mem_cache_clean_invalidate((void *)b.virt_addr(), b.size());

		return b;
	}

	void _release_buffer(Pool *pool, Lx_kit::Mem_allocator::Buffer &b,
	                     enum emul_buffer_class buffer_class)
	{
		lx_emul_remove_page_range((void *)b.virt_addr(), b.size());
		_allocator(pool, buffer_class).free_buffer((void *)b.virt_addr());
	}

	/* the chunk must be empty */
	void _release_chunk(Chunk &chunk)
	{
		Pool &pool = chunk.pool;
		Genode::size_t const size = chunk.buffer.size();

		pool.chunks.remove(&chunk);
		_release_buffer(&pool, chunk.buffer, chunk.buffer_class);
		pool.size    -= size;
		pool.prepaid += size + Funding::DS_OVERHEAD;
		Genode::destroy(Lx_kit::env().heap, &chunk);
	}

	/* closes the Dma session, whose quota returns to the driver */
	void _destroy_if_unused(Pool &pool)
	{
		if (pool.open || pool.chunks.first())
			return;

		_pools.remove(&pool);
		Genode::destroy(Lx_kit::env().heap, &pool);
	}
}


extern "C" unsigned emul_buffer_pool_open(struct emul_buffer_payer *payer)
{
	if (!payer->try_withdraw_gpu_quota(POOL_OVERHEAD)) {
		Genode::error("quota of the Gpu session too low for its Dma session");
		return 0;
	}

	try {
		Pool &pool = *new (Lx_kit::env().heap) Pool(_next_id++, *payer);
		_pools.insert(&pool);
		return pool.id;
	} catch (...) {
		Genode::error("could not open the Dma session of a Gpu session");
		return 0;
	}
}


extern "C" void emul_buffer_pool_close(unsigned id)
{
	Pool * const pool = _pool(id);
	if (!pool)
		return;

	pool->open = false;

	/* the others go when their last buffer is freed */
	for (Chunk *c = pool->chunks.first(), *next = nullptr; c; c = next) {
		next = c->next();
		if (!c->used)
			_release_chunk(*c);
	}
	_destroy_if_unused(*pool);
}


extern "C" void emul_buffer_pool_begin(unsigned id)
{
	if (Pool * const pool = _pool(id))
		pool->missing = 0;
}


extern "C" unsigned long emul_buffer_pool_missing(unsigned id)
{
	Pool * const pool = _pool(id);

	return pool ? pool->missing : 0;
}


extern "C" unsigned long emul_buffer_pool_low_headroom(unsigned id)
{
	Pool * const pool = _pool(id);
	if (!pool || pool->headroom_asked)
		return 0;

	Genode::size_t const avail = pool->avail() + pool->prepaid;
	if (avail >= Funding::LOW_HEADROOM)
		return 0;

	pool->headroom_asked = true;
	return Funding::missing(avail, 0);
}


void emul_buffer_payer::upgraded()
{
	for (Pool *p = _pools.first(); p; p = p->next())
		if (p->payer == this) p->headroom_asked = false;
}


Genode::size_t emul_buffer_payer::gpu_memory() const
{
	Genode::size_t sum = 0;
	for (Pool const *p = _pools.first(); p; p = p->next())
		if (p->payer == this) sum += p->size + p->prepaid + POOL_OVERHEAD;
	return sum;
}


void emul_buffer_payer::leave()
{
	for (Pool *p = _pools.first(); p; p = p->next())
		if (p->payer == this) p->payer = nullptr;
}


static genode_shared_dataspace *_alloc_in_chunk(Pool &pool, Genode::size_t size,
                                                enum emul_buffer_class buffer_class)
{
	using namespace Genode;

	for (Chunk *c = pool.chunks.first(); c; c = c->next()) {
		if (c->buffer_class != buffer_class)
			continue;

		bool const was_empty = !c->used;

		addr_t const offset = c->alloc(size);
		if (offset == ~0ul)
			continue;

		if (was_empty)
			pool.spare -= c->buffer.size();

		/* a new object reads zeros, also through the GPU */
		void * const virt = (void *)(c->buffer.virt_addr() + offset);
		bzero(virt, size);
		if (_cached(buffer_class))
			lx_emul_mem_cache_clean_invalidate(virt, size);

		return new (Lx_kit::env().heap)
			genode_shared_dataspace { c->buffer, c, offset, size };
	}
	return nullptr;
}


extern "C" struct genode_shared_dataspace *
emul_buffer_alloc(unsigned long size, enum emul_buffer_class buffer_class,
                  unsigned owner)
{
	using namespace Genode;

	size = (size + 0xfff) & ~0xffful;

	try {
		if (!owner) {
			Lx_kit::Mem_allocator::Buffer &b = _alloc_buffer(nullptr, size, buffer_class);
			return new (Lx_kit::env().heap)
				genode_shared_dataspace { b, nullptr, 0, b.size() };
		}

		Pool * const pool = _pool(owner);
		if (!pool || !pool->open)
			return nullptr;

		if (genode_shared_dataspace * const ds = _alloc_in_chunk(*pool, size, buffer_class))
			return ds;

		/* no message: the client is asked for the quota */
		size_t const chunk_size = Funding::chunk_size(pool->size, size);
		if (!pool->pay(chunk_size + Funding::DS_OVERHEAD))
			return nullptr;

		/* the payment stays with the pool if the allocation fails */
		pool->prepaid += chunk_size + Funding::DS_OVERHEAD;
		Lx_kit::Mem_allocator::Buffer &b = _alloc_buffer(pool, chunk_size, buffer_class);
		pool->prepaid -= chunk_size + Funding::DS_OVERHEAD;

		Chunk &chunk = *new (Lx_kit::env().heap) Chunk(b, buffer_class, *pool);
		pool->chunks.insert(&chunk);
		pool->size  += b.size();
		pool->spare += b.size();

		return _alloc_in_chunk(*pool, size, buffer_class);

	} catch (...) {
		Genode::error("allocation of a ", size, "-byte GEM buffer failed");
		return nullptr;
	}
}


extern "C" void
emul_buffer_free(struct genode_shared_dataspace *ds,
                 enum emul_buffer_class buffer_class)
{
	Chunk * const chunk = ds->chunk;

	if (!chunk) {
		_release_buffer(nullptr, ds->buffer, buffer_class);
		Genode::destroy(Lx_kit::env().heap, ds);
		return;
	}

	chunk->free(ds->offset, ds->size);
	Genode::destroy(Lx_kit::env().heap, ds);

	if (chunk->used)
		return;

	Pool &pool = chunk->pool;

	if (pool.open && pool.spare + chunk->buffer.size() <= SPARE_BYTES) {
		pool.spare += chunk->buffer.size();
		return;
	}

	_release_chunk(*chunk);
	_destroy_if_unused(pool);
}


extern "C" void *
emul_buffer_virt_addr(struct genode_shared_dataspace *ds)
{
	return (void *)ds->virt_addr();
}


extern "C" unsigned long
emul_buffer_offset(struct genode_shared_dataspace *ds)
{
	return ds->offset;
}


Genode::Dataspace_capability
genode_shared_dataspace_capability(struct genode_shared_dataspace *ds)
{
	return ds->buffer.cap();
}
