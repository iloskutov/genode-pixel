/*
 * \brief  SysMMUs of the GS201 as IOMMUs of the platform driver
 * \author Ivan Loskutov
 * \date   2026-10-13
 *
 * Each device of type "samsung,sysmmu-v8" is one IOMMU: the display's
 * three instances ('sysmmu_dpu', described below) and the video codec's
 * two ('sysmmu_mfc', device 'mfc'). The registers of an instance are
 * accessed only while translation is on or being switched on: the
 * framework powers the bound device's domains before, and the codec's
 * domain is off while no session uses the codec.
 *
 * The display (device 'dpu') reads its buffers through three instances of
 * the Samsung SysMMU v8, one per pair of DPP channels (sysmmu@1C100000,
 * @1C110000, @1C120000). All three are driven as ONE IOMMU with one page
 * table ('Sysmmu::Table'): the framework hands a buffer to the domain
 * once, and each instance translates the same device addresses.
 *
 * The device node of the devices ROM (type "samsung,sysmmu-v8") carries
 * the three register windows, the three fault interrupts and, as
 * 'reserved_memory', the ranges that are mapped one to one for as long as
 * the IOMMU exists (the boot loader's framebuffer, which DECON shows when
 * translation is switched on).
 *
 * Rules found on the phone:
 *
 * - Register 0x00c of an instance is never touched (external abort). The
 *   page-table base of VID 0 is 0x800c.
 * - The write of the page-table base is dropped while the VID is enabled:
 *   CTRL_VM = 0 comes first.
 * - The TLB configuration registers (0x2000 ...) are not written.
 * - The tables lie in uncached memory, no cache maintenance.
 *
 * Translation is off until a device that is bound to the IOMMU
 * ('<io_mmu name=".."/>') is acquired by a session, and off again when the
 * last one is released. Mappings can arrive before that (a session's
 * buffers are added to the domain independently of its devices): they are
 * in the table when the enable sequence invalidates the TLB. Switching
 * translation off leaves the table as it is: the framework unmaps each
 * buffer itself when it frees it, and until then it counts on the mapping.
 *
 * One session at a time: all sessions hand out device addresses from
 * 0x1000 upwards, and there is one table. A second session that is open
 * while the first one has buffers gets a domain that maps nothing
 * ('Domain_generations', sysmmu_policy.h).
 *
 * The table memory of an IOMMU (about 1.55 MiB of the platform driver's
 * RAM: 512 KiB around the table of level 1, 1 MiB for 1024 tables of
 * level 2, i.e., 1 GiB of mappings) is allocated at once, nothing later:
 * an allocation that exceeds the quota would block the platform driver, in
 * the middle of a client's request, until its parent grants more. The
 * display's is allocated at start, with its register windows and fault
 * interrupts, the codec's with the first domain, its registers and
 * interrupts at the first enable: a configuration with a codec client
 * gives the platform driver the quota for them.
 *
 * Differences from the vendor's driver (samsung-iommu.c), all deliberate:
 * the fault-stall bit of CTRL_VM (bit 3) is not set, so a faulting read is
 * not held; MMU_CTRL is enabled before the VID, and CFG_VM is written (the
 * vendor enables the VID first and never writes CFG_VM); switching off is
 * full bypass (MMU_CTRL = 0), where the vendor's path for instances
 * without block mode leaves MMU_CTRL on and only disables the VID; the
 * BLOCK bit is not used (these instances have no block mode, CAPA1 bit 15).
 *
 * Config attribute of the platform driver: sysmmu_verbose="yes" logs each
 * register write of the enable sequence before it is done.
 */

/*
 * Copyright (C) 2026 Ivan Loskutov <ivan.loskutov@gmail.com>
 *
 * This file is distributed under the terms of the GNU Affero General Public
 * License version 3.
 */

#ifndef _SRC__DRIVER__PLATFORM__GS201__SYSMMU_H_
#define _SRC__DRIVER__PLATFORM__GS201__SYSMMU_H_

/* Genode includes */
#include <base/attached_ram_dataspace.h>
#include <base/log.h>
#include <irq_session/connection.h>
#include <os/attached_mmio.h>
#include <util/reconstructible.h>

/* platform-driver includes */
#include <device.h>
#include <io_mmu.h>

/* local includes */
#include <sysmmu_table.h>
#include <sysmmu_policy.h>

namespace Sysmmu {
	using namespace Driver;

	class Instance;
	class Table_memory;
	class Io_mmu;
	class Io_mmu_factory;
}


/**
 * Registers of one SysMMU
 */
class Sysmmu::Instance : Attached_mmio<0x10000>
{
	private:

		/*
		 * Global registers. There is deliberately no register 0x00c.
		 */
		struct Mmu_ctrl   : Register<0x000, 32> { enum { ENABLE = 0x5 }; };
		struct Mmu_cfg    : Register<0x004, 32>
		{
			struct Qos          : Bitfield<7,  4> { };
			struct Qos_override : Bitfield<11, 1> { };
		};
		struct Version    : Register<0x034, 32> { };
		struct Int_status : Register<0x060, 32> { };
		struct Int_clear  : Register<0x064, 32> { };
		struct Capa1      : Register<0x874, 32>
		{
			struct Vcr : Bitfield<14, 1> { };
		};

		/* fault address and information, and where the modem's SysMMU has them */
		struct Fault_va             : Register<0x1000, 32> { };
		struct Fault_trans_info     : Register<0x1004, 32> { };
		struct Fault_va_alt         : Register<0x1010, 32> { };
		struct Fault_trans_info_alt : Register<0x1014, 32> { };

		/* register set of VID 0 */
		struct Ctrl_vm : Register<0x8000, 32> { enum { ENABLE = 1 }; };
		struct Cfg_vm  : Register<0x8004, 32>
		{
			enum : uint32_t { SHAREABLE = (1u << 29) | (1u << 28) };
		};
		struct Flpt_base       : Register<0x800c, 32> { };
		struct All_inv         : Register<0x8010, 32> { };
		struct Range_inv       : Register<0x8018, 32> { };
		struct Range_inv_start : Register<0x8020, 32> { };
		struct Range_inv_end   : Register<0x8024, 32> { };

		unsigned const _index;
		bool     const _verbose;

		template <typename REG>
		void _write(char const *name, uint32_t const value)
		{
			if (_verbose)
				log("sysmmu ", _index, ": write ", name, " = ", Hex(value));

			write<REG>(value);
		}

	public:

		struct Fault { uint32_t status, va, info, va_alt, info_alt; };

		Instance(Env &env, addr_t base, size_t size, unsigned index, bool verbose)
		:
			Attached_mmio(env, {(char *)base, size}),
			_index(index), _verbose(verbose)
		{ }

		/**
		 * Translate with the table of level 1 at 'l1_phys'
		 *
		 * The sequence of the modem's SysMMU (src/driver/cpif/sysmmu.h).
		 */
		void enable(addr_t l1_phys)
		{
			/* the base is only taken over while the VID is off */
			_write<Ctrl_vm>  ("CTRL_VM",   0);
			_write<Flpt_base>("FLPT_BASE", uint32_t(l1_phys >> 12));
			_write<All_inv>  ("ALL_INV",   1);

			Mmu_cfg::access_t cfg = read<Mmu_cfg>();
			Mmu_cfg::Qos::set(cfg, 15);
			Mmu_cfg::Qos_override::set(cfg, 1);
			_write<Mmu_cfg> ("MMU_CFG",  cfg);
			_write<Mmu_ctrl>("MMU_CTRL", read<Mmu_ctrl>() | Mmu_ctrl::ENABLE);

			_write<Ctrl_vm>("CTRL_VM", read<Ctrl_vm>() | Ctrl_vm::ENABLE);
			_write<Cfg_vm> ("CFG_VM",  read<Cfg_vm>()  | Cfg_vm::SHAREABLE);
			_write<All_inv>("ALL_INV", 1);

			if (_verbose)
				log("sysmmu ", _index, ": enabled,"
				    " FLPT_BASE ", Hex(read<Flpt_base>()),
				    " CTRL_VM ",   Hex(read<Ctrl_vm>()),
				    " CFG_VM ",    Hex(read<Cfg_vm>()),
				    " MMU_CFG ",   Hex(read<Mmu_cfg>()),
				    " MMU_CTRL ",  Hex(read<Mmu_ctrl>()));
		}

		/**
		 * Pass addresses through untranslated
		 */
		void disable()
		{
			write<Ctrl_vm>(0);
			write<Mmu_cfg>(0);
			write<Mmu_ctrl>(0);
		}

		void invalidate_all() { write<All_inv>(1); }

		void invalidate(addr_t iova, size_t size)
		{
			if (!size)
				return;

			write<Range_inv_start>(uint32_t(iova) & ~0xfffu);
			write<Range_inv_end>  (uint32_t(iova + size - 1) & ~0xfffu);
			write<Range_inv>(1);
		}

		/**
		 * Read and clear a pending fault
		 *
		 * \param verbose  log which registers are read before reading them
		 *
		 * \return false if no interrupt is pending
		 */
		bool fault(Fault &out, bool verbose)
		{
			out = { };
			out.status = read<Int_status>();
			if (!out.status)
				return false;

			if (verbose)
				log("sysmmu ", _index, ": fault status ", Hex(out.status),
				    ", read 0x1000, 0x1004");
			out.va   = read<Fault_va>();
			out.info = read<Fault_trans_info>();

			if (verbose)
				log("sysmmu ", _index, ": read 0x1010, 0x1014");
			out.va_alt   = read<Fault_va_alt>();
			out.info_alt = read<Fault_trans_info_alt>();

			write<Int_clear>(out.status);
			return true;
		}

		uint32_t version() const { return read<Version>(); }
		uint32_t capa1()   const { return read<Capa1>();   }

		/**
		 * Return true if the instance has the register set of VID 0
		 */
		bool vm_registers() const { return read<Capa1::Vcr>(); }
};


/**
 * Memory of the page tables
 *
 * It is the platform driver's own memory (uncached, never handed out),
 * allocated as a whole at construction: 512 KiB that hold the
 * 256-KiB-aligned table of level 1, and 1 MiB for the 'MAX_TABLES'
 * tables of level 2. Nothing is allocated afterwards: beyond the budget
 * 'alloc_l2' fails.
 *
 * The budget: a table of level 2 maps 1 MiB. The boot loader's framebuffer
 * holds 10 tables for good, a full-screen window buffer of double height
 * needs 20 to 21.
 */
class Sysmmu::Table_memory : public Table::Memory
{
	public:

		enum : size_t {
			MAX_TABLES = 1024,                      /* 1 GiB of mappings */
			L2_BYTES   = MAX_TABLES*Table::L2_BYTES,
		};

	private:

		Env &_env;

		Attached_ram_dataspace _l1_ds { _env.ram(), _env.rm(),
		                                2*Table::L1_BYTES, UNCACHED };

		addr_t const _l1_ds_phys { _env.pd().dma_addr(_l1_ds.cap()) };

		/* offset of the first address inside that is aligned physically */
		addr_t const _l1_offset {
			align_addr(_l1_ds_phys, Align { .log2 = 18 }) - _l1_ds_phys };

		Attached_ram_dataspace _l2_ds { _env.ram(), _env.rm(),
		                                L2_BYTES, UNCACHED };

		addr_t const _l2_phys { _env.pd().dma_addr(_l2_ds.cap()) };

		bool _used[MAX_TABLES] { };

	public:

		Table_memory(Env &env) : _env(env) { }

		bool valid() const { return _l1_ds_phys && _l2_phys; }

		uint32_t *l1() { return (uint32_t *)(_l1_ds.local_addr<char>() + _l1_offset); }

		addr_t l1_phys() const { return _l1_ds_phys + _l1_offset; }


		/*******************
		 ** Table::Memory **
		 *******************/

		Block alloc_l2() override
		{
			if (!_l2_phys)
				return { nullptr, 0 };

			for (unsigned i = 0; i < MAX_TABLES; i++) {
				if (_used[i])
					continue;

				size_t const offset = i*Table::L2_BYTES;

				uint32_t * const virt =
					(uint32_t *)(_l2_ds.local_addr<char>() + offset);

				for (unsigned e = 0; e < Table::L2_ENTRIES; e++)
					virt[e] = 0;

				_used[i] = true;
				return { virt, _l2_phys + offset };
			}
			return { nullptr, 0 };
		}

		void free_l2(Block block) override
		{
			if (block.phys < _l2_phys || block.phys >= _l2_phys + L2_BYTES)
				return;

			_used[(block.phys - _l2_phys)/Table::L2_BYTES] = false;
		}
};


class Sysmmu::Io_mmu : public Driver::Io_mmu
{
	public:

		enum { MAX_INSTANCES = 3, MAX_RESERVED = 4 };

		/**
		 * Thrown by the constructor if the SysMMUs cannot be driven
		 */
		struct Unusable { char const *reason; };

	private:

		/**
		 * Domain of one session ('Pd')
		 *
		 * All domains work on the one table, and only the live one does
		 * anything ('Domain_generations'). A dead domain never owns a
		 * mapping, so its 'remove_range' has nothing to do.
		 *
		 * The tables are the platform driver's own memory, a session is
		 * not charged for them ('costs' of the base class: nothing).
		 */
		struct Domain : Driver::Io_mmu::Domain
		{
			Io_mmu        &_io_mmu;
			unsigned const _generation;
			bool     const _born_live;
			bool           _refusal_logged = false;

			Domain(Io_mmu &io_mmu, unsigned generation, bool born_live)
			:
				_io_mmu(io_mmu), _generation(generation), _born_live(born_live)
			{ }

			bool _live() const
			{
				return _io_mmu._generations.live(_generation);
			}

			Result add_range(Range const &range, addr_t const phys,
			                 Dataspace_capability const) override
			{
				if (!_live()) {
					if (!_refusal_logged)
						error("sysmmu ", _io_mmu._name, ": ",
						      Hex_range<addr_t>(range.start, range.size),
						      " and all further buffers of domain ",
						      _generation, " are not mapped: ",
						      _born_live
						      ? "a newer session took the SysMMU over"
						      : "its session was opened while buffers of "
						        "another one were mapped, a second session "
						        "is not supported");
					_refusal_logged = true;
					return Error::DENIED;
				}

				if (!_io_mmu._map(range, phys))
					return Error::DENIED;

				return Ok();
			}

			void remove_range(Range const &range) override
			{
				if (_live())
					_io_mmu._unmap(range);
			}
		};

		struct Fault_irq
		{
			Io_mmu        &_io_mmu;
			unsigned const _index;
			Irq_connection _irq;
			Fault_brake    _brake { };
			bool           _masked = false;

			Signal_handler<Fault_irq> _handler;

			void _handle()
			{
				/* without the acknowledgement the interrupt stays masked */
				_masked = !_io_mmu._handle_fault(_index, _brake.interrupt());
				if (!_masked)
					_irq.ack_irq();
			}

			Fault_irq(Env &env, Io_mmu &io_mmu, unsigned index, unsigned number)
			:
				_io_mmu(io_mmu), _index(index), _irq(env, number),
				_handler(env.ep(), *this, &Fault_irq::_handle)
			{
				_irq.sigh(_handler);
				_irq.ack_irq();
			}

			/**
			 * Count from zero again, and listen again if the interrupt
			 * stayed masked
			 */
			void rearm()
			{
				_brake.rearm();
				if (_masked)
					_irq.ack_irq();
				_masked = false;
			}
		};

		/*
		 * Noncopyable
		 */
		Io_mmu(Io_mmu const &) = delete;
		Io_mmu &operator = (Io_mmu const &) = delete;

		Env       &_env;
		Allocator &_alloc;
		bool const _verbose;

		Constructible<Instance>  _instances[MAX_INSTANCES] { };
		Constructible<Fault_irq> _fault_irqs[MAX_INSTANCES] { };

		bool _checked = false;   /* registers checked at the first enable */
		bool _usable  = false;

		/*
		 * Register windows and fault interrupts of the instances, attached
		 * and opened at start if reserved ranges are mapped (display), else
		 * at the first enable (codec): the codec's IOMMU costs no sessions
		 * in a system without a codec client
		 */
		Device::Io_mem::Range _windows[MAX_INSTANCES] { };
		unsigned              _irq_numbers[MAX_INSTANCES] { };
		unsigned              _window_count = 0, _irq_count = 0;
		bool                  _hw_constructed = false;

		void _construct_hw()
		{
			if (_hw_constructed)
				return;

			_hw_constructed = true;
			for (unsigned i = 0; i < _window_count; i++)
				_instances[i].construct(_env, _windows[i].start,
				                        _windows[i].size, i, _verbose);
			for (unsigned i = 0; i < _irq_count; i++)
				_fault_irqs[i].construct(_env, *this, i, _irq_numbers[i]);
		}

		struct Tables
		{
			Table_memory memory;
			Table        table { memory.l1(), memory };

			Tables(Env &env) : memory(env) { }
		};

		/*
		 * The tables are allocated when they are needed first: at start if
		 * reserved ranges are mapped (display), else with the first domain,
		 * when a session of a client whose policy holds a device of this
		 * IOMMU is created (codec). A system without such a client does not
		 * spend the 1.6 MiB.
		 */
		Constructible<Tables> _tables_obj { };

		Tables &_tables()
		{
			if (!_tables_obj.constructed())
				_tables_obj.construct(_env);
			return *_tables_obj;
		}

		Domain_generations _generations { };

		/* the domain that was created live last, nullptr if none was */
		Driver::Io_mmu::Domain const *_live_domain = nullptr;

		/* ranges that are always mapped one to one */
		Range    _reserved[MAX_RESERVED] { };
		unsigned _reserved_count = 0;
		size_t   _reserved_pages = 0;

		bool _enabled = false;

		void _for_each_instance(auto const &fn)
		{
			for (unsigned i = 0; i < MAX_INSTANCES; i++)
				if (_instances[i].constructed())
					fn(*_instances[i]);
		}

		/**
		 * Let the writes to the tables reach the memory before a register
		 * tells the hardware about them
		 */
		static void _sync() { asm volatile ("dsb sy" ::: "memory"); }

		static size_t _page_aligned(size_t size)
		{
			return align_addr(size, AT_PAGE);
		}

		bool _map(Range const &range, addr_t phys)
		{
			size_t const size = _page_aligned(range.size);

			if (!_tables().table.map(range.start, phys, size)) {
				error("sysmmu ", _name, ": cannot map ",
				      Hex_range<addr_t>(range.start, size), " to ", Hex(phys),
				      " (", _tables().table.l2_tables(), " of ",
				      (unsigned)Table_memory::MAX_TABLES,
				      " tables of level 2 in use)");
				return false;
			}
			_sync();

			if (_enabled)
				_for_each_instance([&] (Instance &instance) {
					instance.invalidate(range.start, size); });

			return true;
		}

		void _unmap(Range const &range)
		{
			size_t const size = _page_aligned(range.size);

			_tables().table.unmap(range.start, size);
			_sync();

			if (_enabled)
				_for_each_instance([&] (Instance &instance) {
					instance.invalidate(range.start, size); });
		}

		/**
		 * Read and clear the fault of an instance, log it if 'action' says so
		 *
		 * \return true if the interrupt is to be acknowledged
		 */
		bool _handle_fault(unsigned index, Fault_brake::Action action)
		{
			using Action = Fault_brake::Action;

			/*
			 * With translation off, the power domain may be off as well and
			 * the registers not accessible
			 */
			if (!_enabled || action == Action::IGNORE || !_instances[index].constructed())
				return false;

			bool const full = (action == Action::LOG_AND_ACK);

			Instance::Fault fault { };
			bool const pending = _instances[index]->fault(fault, _verbose && full);

			if (full && pending)
				error("sysmmu ", _name, " ", index, ": fault status ", Hex(fault.status),
				      " address ", Hex(fault.va), " info ", Hex(fault.info),
				      " (0x1010: ", Hex(fault.va_alt),
				      ", 0x1014: ", Hex(fault.info_alt), ")");

			if (full && !pending)
				warning("sysmmu ", _name, " ", index, ": fault interrupt without status");

			if (action == Action::STOP) {
				error("sysmmu ", _name, " ", index, ": ", (unsigned)Fault_brake::LIMIT,
				      " fault interrupts, last status ", Hex(fault.status),
				      " address ", Hex(fault.va), ": the interrupt stays "
				      "masked until translation is switched on again");
				return false;
			}
			return true;
		}


		/********************
		 ** Driver::Io_mmu **
		 ********************/

		/*
		 * The registers are accessible only while the power domain of the
		 * device is on, which the framework switches on before the first
		 * enable: they are checked here, not when the IOMMU is created.
		 */
		bool _check()
		{
			if (_checked)
				return _usable;

			_construct_hw();
			_checked = true;
			_usable  = _tables().memory.valid();
			_for_each_instance([&] (Instance &instance) {
				if (!instance.vm_registers())
					_usable = false; });

			if (!_usable)
				error("sysmmu ", _name, ": an instance lacks the VM register set "
				      "or the page tables a physical address, translation stays off");
			return _usable;
		}

		void _enable() override
		{
			if (!_check())
				return;

			_sync();

			_for_each_instance([&] (Instance &instance) {
				instance.enable(_tables().memory.l1_phys()); });

			_enabled = true;

			for (unsigned i = 0; i < MAX_INSTANCES; i++)
				if (_fault_irqs[i].constructed())
					_fault_irqs[i]->rearm();

			log("sysmmu ", _name, ": translation on, version ",
			    Hex(_instances[0]->version()), " capa1 ",
			    Hex(_instances[0]->capa1()), ", table at ",
			    Hex(_tables().memory.l1_phys()), ", ", _tables().table.l2_tables(), " of ",
			    (unsigned)Table_memory::MAX_TABLES,
			    " tables of level 2 in use");
		}

		/*
		 * The table is left alone: the buffers of the session stay mapped
		 * for the next enable, the framework unmaps each one when it is
		 * freed ('Dma_component').
		 */
		void _disable() override
		{
			if (!_enabled)
				return;

			_for_each_instance([&] (Instance &instance) {
				instance.disable(); });

			_enabled = false;

			log("sysmmu ", _name, ": translation off, ", _tables().table.l2_tables(),
			    " tables of level 2 kept");
		}

	public:

		/**
		 * \param alloc  allocator of the domains
		 *
		 * \throw Unusable
		 *
		 * May also throw what the session to an interrupt throws.
		 */
		Io_mmu(Env                  &env,
		       Io_mmu_devices       &io_mmu_devices,
		       Device::Name   const &name,
		       Device         const &device,
		       Allocator            &alloc,
		       bool                  verbose)
		:
			Driver::Io_mmu(io_mmu_devices, name),
			_env(env), _alloc(alloc), _verbose(verbose)
		{
			using Io_range = Device::Io_mem::Range;

			device.for_each_io_mem([&] (unsigned idx, Io_range range,
			                            Device::Pci_bar, bool)
			{
				if (idx == _window_count && idx < MAX_INSTANCES)
					_windows[_window_count++] = range;
			});

			if (!_window_count)
				throw Unusable { "no register window" };

			device.for_each_reserved_memory([&] (unsigned idx, Io_range range)
			{
				if (idx >= MAX_RESERVED) {
					warning("sysmmu ", _name, ": reserved range ", idx, " ignored");
					return;
				}
				_reserved[_reserved_count++] = range;
			});

			if (_reserved_count) {
				if (!_tables().memory.valid())
					throw Unusable { "page-table memory without physical address" };

				for (unsigned i = 0; i < _reserved_count; i++)
					if (!_tables().table.map(_reserved[i].start, _reserved[i].start,
					                _page_aligned(_reserved[i].size)))
						throw Unusable { "a reserved range cannot be mapped" };
				_sync();

				_reserved_pages = _tables().table.pages();
			}

			device.for_each_irq([&] (unsigned idx, unsigned number,
			                         Irq_session::Polarity,
			                         Irq_session::Trigger, bool)
			{
				if (idx == _irq_count && idx < MAX_INSTANCES)
					_irq_numbers[_irq_count++] = number;
			});

			unsigned const instances = _window_count;

			if (_tables_obj.constructed()) {

				/* the display's domain is on: without its SysMMUs, it runs
				   with physical addresses */
				if (!_check())
					throw Unusable { "not usable" };

				log("sysmmu ", _name, ": ", instances, " instances, table at ",
				    Hex(_tables().memory.l1_phys()), ", ", _tables().table.l2_tables(),
				    " of ", (unsigned)Table_memory::MAX_TABLES,
				    " tables of level 2 in use, translation off");
			} else
				log("sysmmu ", _name, ": ", instances, " instances, tables taken "
				    "with the first domain, registers with the first enable");
		}

		bool mpu() const override { return false; }

		/**
		 * Hand out the domain of a new session
		 *
		 * Nobody tells when a session's domain is gone: 'Pd' never calls
		 * 'destroy_domain'. So each call gets a small object of its own
		 * that is never freed (one per session that is opened for the
		 * display, i.e., per start of the display driver), and what such an
		 * object may do is decided by its generation.
		 */
		Driver::Io_mmu::Domain & create_domain() override
		{
			size_t const foreign = _tables().table.pages() - _reserved_pages;

			unsigned const generation = _generations.create(foreign == 0);

			Domain &domain = *new (_alloc) Domain(*this, generation, foreign == 0);

			if (foreign == 0) {
				_live_domain = &domain;
				if (generation > 1)
					log("sysmmu ", _name, ": domain ", generation, " is the live one");
			} else {
				warning("sysmmu ", _name, ": domain ", generation, " is dead, ",
				        foreign, " pages of another session are mapped "
				        "(one session at a time)");
			}
			return domain;
		}

		void destroy_domain(Driver::Io_mmu::Domain &) override { }

		void enregister(Device const &device,
		                Driver::Io_mmu::Domain &domain) override
		{
			if (&domain != _live_domain)
				error("sysmmu ", _name, ": ", device.name(), " is acquired by a "
				      "session without a live domain, its buffers are "
				      "not mapped");

			_enable_domain();
		}

		void deregister(Device const &, Driver::Io_mmu::Domain &) override
		{
			_disable_domain();
		}

		void iotlb_flush(Driver::Io_mmu::Domain &) override
		{
			if (!_enabled)
				return;

			_sync();
			_for_each_instance([&] (Instance &instance) {
				instance.invalidate_all(); });
		}
};


class Sysmmu::Io_mmu_factory : public Driver::Io_mmu_factory
{
	private:

		Env        &_env;
		bool const  _verbose;

	public:

		/**
		 * \param verbose  log the register writes of the enable sequence
		 */
		Io_mmu_factory(Env &env, Registry<Driver::Io_mmu_factory> &registry,
		               bool verbose)
		:
			Driver::Io_mmu_factory(registry, Device::Type { "samsung,sysmmu-v8" }),
			_env(env), _verbose(verbose)
		{ }

		/**
		 * Create the IOMMU, or none at all
		 *
		 * If the constructor throws, everything it had allocated is freed
		 * again and no IOMMU is registered: the devices bound to it are
		 * then used with physical addresses.
		 */
		void create(Allocator &alloc, Io_mmu_devices &io_mmu_devices,
		            Device const &device, Device_model &) override
		{
			char const *reason = "an interrupt or memory is not available";

			try {
				new (alloc) Sysmmu::Io_mmu(_env, io_mmu_devices, device.name(),
				                           device, alloc, _verbose);
				return;
			}
			catch (Sysmmu::Io_mmu::Unusable const &e) { reason = e.reason; }
			catch (...) { }

			error("sysmmu ", device.name(), ": ", reason, ": its devices run "
			      "without translation");
		}
};

#endif /* _SRC__DRIVER__PLATFORM__GS201__SYSMMU_H_ */
