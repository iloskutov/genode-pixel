/*
 * \brief  Page table of the Samsung SysMMU v8
 * \author Ivan Loskutov
 * \date   2026-10-13
 *
 * Two levels of 32-bit entries that hold a physical address shifted right
 * by four bits:
 *
 *   level 1  65536 entries (256 KiB), one per MiB of device address space
 *            [1:0] 0 fault, 1 table of level 2, 2 section of 1 MiB
 *   level 2  256 entries (1 KiB), one per 4-KiB page
 *            [1:0] 0 fault, 2 page of 4 KiB
 *
 * Only tables of level 2 and 4-KiB pages are used. The format has no
 * permission bits: the device may read and write whatever is mapped.
 * Device addresses are 32 bit, physical addresses up to 36 bit: of the
 * 65536 entries of level 1 (the size the hardware expects) only the first
 * 4096 are ever used, and the bookkeeping of this class covers just those.
 *
 * The class knows nothing about registers or caches. The memory of the
 * tables comes from the caller ('Memory'), who must hand out zeroed blocks
 * that the device reads uncached.
 */

/*
 * Copyright (C) 2026 Ivan Loskutov <ivan.loskutov@gmail.com>
 *
 * This file is distributed under the terms of the GNU Affero General Public
 * License version 3.
 */

#ifndef _SRC__DRIVER__PLATFORM__GS201__SYSMMU_TABLE_H_
#define _SRC__DRIVER__PLATFORM__GS201__SYSMMU_TABLE_H_

#include <base/stdint.h>
#include <util/interface.h>

namespace Sysmmu {
	using namespace Genode;
	class Table;
}


class Sysmmu::Table
{
	public:

		enum : size_t {
			PAGE_SIZE   = 0x1000,
			L1_ENTRIES  = 65536,
			L1_BYTES    = L1_ENTRIES*4,   /* also the alignment of level 1 */
			L1_USED     = 4096,           /* megabytes of device addresses */
			L2_ENTRIES  = 256,
			L2_BYTES    = L2_ENTRIES*4,   /* also the alignment of level 2 */
		};

		struct Memory : Interface
		{
			struct Block { uint32_t *virt; addr_t phys; };

			/**
			 * Return a zeroed table of level 2, 'virt' is nullptr if none
			 * is left
			 *
			 * 'phys' must be aligned to 1 KiB and below 64 GiB. 'Table'
			 * hands a block that breaks this back via 'free_l2' and treats
			 * it as exhaustion.
			 */
			virtual Block alloc_l2() = 0;

			/**
			 * Take back a table of level 2 that 'Table' has emptied again,
			 * it is all zero
			 */
			virtual void free_l2(Block) = 0;
		};

	private:

		enum : uint32_t { L1_TABLE = 1, L2_PAGE = 2, TYPE_MASK = 3 };

		enum : uint64_t { SPACE = 1ull << 32, MAX_PHYS = 1ull << 36 };

		uint32_t * const _l1;
		Memory          &_memory;

		/* virtual address of each table of level 2, nullptr if absent */
		uint32_t *_l2[L1_USED] { };

		uint16_t _used[L1_USED] { };     /* entries in use per table */
		unsigned _l2_tables = 0;
		size_t   _pages     = 0;         /* pages mapped in total */

		/*
		 * Index into level 1, '_l2' and '_used'. Below 'L1_USED' for each
		 * address that passed '_valid' or is below 'SPACE': nothing else
		 * may be passed.
		 */
		static unsigned _i1(addr_t iova) { return unsigned(iova >> 20); }
		static unsigned _i2(addr_t iova) { return unsigned((iova & 0xfffff) >> 12); }

		static bool _valid(addr_t iova, size_t size)
		{
			/* compare by subtraction: a sum could wrap around */
			return size && !(iova & (PAGE_SIZE - 1)) && !(size & (PAGE_SIZE - 1))
			    && uint64_t(iova) < SPACE && uint64_t(size) <= SPACE - iova;
		}

		static bool _block_ok(Memory::Block block)
		{
			return !(block.phys & (L2_BYTES - 1)) && uint64_t(block.phys) < MAX_PHYS;
		}

		bool _mapped(addr_t iova) const
		{
			uint32_t const * const l2 = _l2[_i1(iova)];
			return l2 && (l2[_i2(iova)] & TYPE_MASK) == L2_PAGE;
		}

		void _unmap_page(addr_t iova)
		{
			unsigned const i1 = _i1(iova);
			uint32_t * const l2 = _l2[i1];
			if (!l2 || (l2[_i2(iova)] & TYPE_MASK) != L2_PAGE)
				return;

			l2[_i2(iova)] = 0;
			_pages--;
			if (--_used[i1])
				return;

			/* the table is empty: take it out of level 1, then free it */
			addr_t const phys = addr_t(_l1[i1] & ~0x3fu) << 4;
			_l1[i1] = 0;
			_l2[i1] = nullptr;
			_l2_tables--;
			_memory.free_l2({ l2, phys });
		}

	public:

		/**
		 * \param l1  zeroed table of level 1 ('L1_BYTES')
		 */
		Table(uint32_t *l1, Memory &memory) : _l1(l1), _memory(memory) { }

		/**
		 * Map 'size' bytes at device address 'iova' to 'phys'
		 *
		 * \return false if an argument is not page-aligned or out of range,
		 *         a page of the range is mapped already, or no table of
		 *         level 2 is left. Nothing stays mapped in that case.
		 */
		[[nodiscard]] bool map(addr_t iova, addr_t phys, size_t size)
		{
			if (!_valid(iova, size) || (phys & (PAGE_SIZE - 1))
			 || uint64_t(phys) >= MAX_PHYS || uint64_t(size) > MAX_PHYS - phys)
				return false;

			for (size_t off = 0; off < size; off += PAGE_SIZE)
				if (_mapped(iova + off))
					return false;

			for (size_t off = 0; off < size; off += PAGE_SIZE) {
				unsigned const i1 = _i1(iova + off);

				if (!_l2[i1]) {
					Memory::Block block = _memory.alloc_l2();
					if (block.virt && !_block_ok(block)) {
						_memory.free_l2(block);
						block = { nullptr, 0 };
					}
					if (!block.virt) {
						unmap(iova, off);
						return false;
					}
					_l2[i1] = block.virt;
					_l2_tables++;
					_l1[i1] = uint32_t(block.phys >> 4) | L1_TABLE;
				}
				_l2[i1][_i2(iova + off)] = uint32_t((phys + off) >> 4) | L2_PAGE;
				_used[i1]++;
				_pages++;
			}
			return true;
		}

		/**
		 * Unmap the pages of the range that are mapped
		 */
		void unmap(addr_t iova, size_t size)
		{
			if (!size || !_valid(iova, size))
				return;

			for (size_t off = 0; off < size; off += PAGE_SIZE)
				_unmap_page(iova + off);
		}

		unsigned l2_tables() const { return _l2_tables; }

		/**
		 * Return the number of pages that are mapped
		 */
		size_t pages() const { return _pages; }
};

#endif /* _SRC__DRIVER__PLATFORM__GS201__SYSMMU_TABLE_H_ */
