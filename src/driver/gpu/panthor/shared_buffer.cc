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
 * The objects of a client of protocol 1.2 are carved out of larger
 * dataspaces of that client, one set per class ('Chunk', emul.h,
 * 'emul_buffer_pool_open'); the others have a dataspace of their own.
 */

/*
 * SPDX-License-Identifier: MIT
 */

#include <util/string.h>
#include <util/list.h>
#include <base/allocator_avl.h>
#include <lx_kit/env.h>
#include <lx_kit/dma_buffer.h>
#include <lx_emul/alloc.h>
#include <lx_emul/page_virt.h>

#include "emul.h"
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


static Lx_kit::Mem_allocator &_allocator(enum emul_buffer_class buffer_class)
{
	return _cached(buffer_class) ? Lx_kit::env().memory
	                             : Lx_kit::env().uncached_memory;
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
 * objects up to SPARE_BYTES, else (and when the client is gone) it goes
 * back to the driver's quota.
 */
struct genode_shared_dataspace::Chunk : Genode::List<Chunk>::Element
{
	Lx_kit::Mem_allocator::Buffer &buffer;
	enum emul_buffer_class  const  buffer_class;
	unsigned                const  owner;
	Genode::Allocator_avl          range { &Lx_kit::env().heap };
	Genode::size_t                 used  { 0 };

	Chunk(Lx_kit::Mem_allocator::Buffer &buffer,
	      enum emul_buffer_class buffer_class, unsigned owner)
	:
		buffer(buffer), buffer_class(buffer_class), owner(owner)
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


namespace {

	using Chunk = genode_shared_dataspace::Chunk;

	enum : Genode::size_t {
		CHUNK_SIZE  = 32ul << 20,
		SPARE_BYTES = 64ul << 20,   /* empty chunks kept */
	};

	enum { OWNERS = 32 };

	Genode::List<Chunk> _chunks { };
	Genode::size_t      _spare      = 0;
	unsigned            _live[OWNERS] { };   /* clients with an open session */
	unsigned            _next_owner = 1;

	bool _owner_live(unsigned owner)
	{
		if (!owner) return false;
		for (unsigned o : _live) if (o == owner) return true;
		return false;
	}

	/*
	 * Quota the Dma session holds for buffers ahead of their allocation
	 *
	 * Without, an allocation that finds the session short of quota upgrades
	 * it by its own size through the parent and retries ('Dma::Connection'):
	 * a round trip through the runtime per buffer, 8 ms on the Pixel 7 even
	 * for small ones. Upgraded in chunks instead; the quota of a freed
	 * buffer stays with the session.
	 */
	Genode::size_t _prepaid = 0;

	enum : Genode::size_t {
		PREPAY_CHUNK = 64ul << 20,

		/* kept for the driver's heap and kernel memory */
		RESERVE = 32ul << 20,
	};

	struct Out_of_quota { };

	/*
	 * An upgrade beyond the driver's own quota would become a resource
	 * request to the parent, which blocks the driver until it is answered,
	 * maybe never (Sculpt's runtime does not answer). The object fails
	 * instead.
	 */
	void _prepay(Genode::size_t size)
	{
		if (_prepaid < size) {
			Genode::size_t const avail = Lx_kit::env().env.pd().stats().ram.avail().value;
			Genode::size_t const need  = size - _prepaid;

			Genode::size_t chunk = need > PREPAY_CHUNK ? need : PREPAY_CHUNK;
			if (chunk + RESERVE > avail)
				chunk = need;
			if (chunk + RESERVE > avail) {
				Genode::error("GEM buffer of ", size, " bytes exceeds the driver's RAM quota");
				throw Out_of_quota();
			}
			Lx_kit::env().dma.upgrade_ram(chunk);
			_prepaid += chunk;
		}
		_prepaid -= size;
	}

	/* throws if the Dma session cannot provide the buffer */
	Lx_kit::Mem_allocator::Buffer &_alloc_buffer(Genode::size_t size,
	                                             enum emul_buffer_class buffer_class)
	{
		_prepay(size);

		Lx_kit::Mem_allocator::Buffer &b = _allocator(buffer_class).alloc_buffer(size);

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

	void _release_buffer(Lx_kit::Mem_allocator::Buffer &b,
	                     enum emul_buffer_class buffer_class)
	{
		_prepaid += b.size();
		lx_emul_remove_page_range((void *)b.virt_addr(), b.size());
		_allocator(buffer_class).free_buffer((void *)b.virt_addr());
	}

	void _release_chunk(Chunk &chunk)
	{
		_chunks.remove(&chunk);
		_release_buffer(chunk.buffer, chunk.buffer_class);
		Genode::destroy(Lx_kit::env().heap, &chunk);
	}
}


extern "C" unsigned emul_buffer_pool_open(void)
{
	for (unsigned &o : _live)
		if (!o) { o = _next_owner++; return o; }

	return 0;   /* dataspaces of its own for this client */
}


extern "C" void emul_buffer_pool_close(unsigned owner)
{
	if (!owner)
		return;

	for (unsigned &o : _live)
		if (o == owner) o = 0;

	/* the others go when their last buffer is freed */
	for (Chunk *c = _chunks.first(), *next = nullptr; c; c = next) {
		next = c->next();
		if (c->owner == owner && !c->used) {
			_spare -= c->buffer.size();
			_release_chunk(*c);
		}
	}
}


static genode_shared_dataspace *_alloc_in_chunk(Genode::size_t size,
                                                enum emul_buffer_class buffer_class,
                                                unsigned owner)
{
	using namespace Genode;

	for (Chunk *c = _chunks.first(); c; c = c->next()) {
		if (c->owner != owner || c->buffer_class != buffer_class)
			continue;

		bool const was_empty = !c->used;

		addr_t const offset = c->alloc(size);
		if (offset == ~0ul)
			continue;

		if (was_empty)
			_spare -= c->buffer.size();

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

	/*
	 * The memory comes from the driver's own quota (Dma session of the
	 * platform driver): a client that asks for more than is left gets
	 * ENOMEM instead of taking the driver down.
	 */
	try {
		if (!_owner_live(owner)) {
			Lx_kit::Mem_allocator::Buffer &b = _alloc_buffer(size, buffer_class);
			return new (Lx_kit::env().heap)
				genode_shared_dataspace { b, nullptr, 0, b.size() };
		}

		if (genode_shared_dataspace * const ds = _alloc_in_chunk(size, buffer_class, owner))
			return ds;

		/* a new chunk, of the object's size if it is larger */
		Lx_kit::Mem_allocator::Buffer &b =
			_alloc_buffer(max(size, (size_t)CHUNK_SIZE), buffer_class);
		Chunk &chunk = *new (Lx_kit::env().heap) Chunk(b, buffer_class, owner);
		_chunks.insert(&chunk);
		_spare += b.size();

		return _alloc_in_chunk(size, buffer_class, owner);

	} catch (...) {
		Genode::error("allocation of a ", size, "-byte GEM buffer failed");
		return nullptr;
	}
}


extern "C" void
emul_buffer_free(struct genode_shared_dataspace *ds,
                 enum emul_buffer_class buffer_class, unsigned)
{
	Chunk * const chunk = ds->chunk;

	if (!chunk) {
		_release_buffer(ds->buffer, buffer_class);
		Genode::destroy(Lx_kit::env().heap, ds);
		return;
	}

	chunk->free(ds->offset, ds->size);
	Genode::destroy(Lx_kit::env().heap, ds);

	if (chunk->used)
		return;

	if (_owner_live(chunk->owner) && _spare + chunk->buffer.size() <= SPARE_BYTES) {
		_spare += chunk->buffer.size();
		return;
	}

	_release_chunk(*chunk);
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
