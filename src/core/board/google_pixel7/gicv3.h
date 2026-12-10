/*
 * \brief  GICv3 with virtualization extensions for DynamIQ SoCs
 * \author Stefan Kalkowski
 * \author Ivan Loskutov
 * \date   2026-02-07
 *
 * Derived from the following file of the Genode OS framework and adapted to
 * the Google Pixel 7:
 *
 *   repos/base-hw/src/core/spec/arm/virtualization/gicv3.h
 */

/*
 * Copyright (C) 2019 Genode Labs GmbH
 *
 * This file is distributed under the terms of the GNU Affero General Public
 * License version 3, see the file LICENSE.AGPL.
 *
 * SPDX-License-Identifier: AGPL-3.0-only
 */

#ifndef _CORE__BOARD__GOOGLE_PIXEL7__GICV3_H_
#define _CORE__BOARD__GOOGLE_PIXEL7__GICV3_H_

#include <hw/spec/arm/gicv3.h>

namespace Board {

	using Hw::Global_interrupt_controller;

	class Local_interrupt_controller;
	class Cpu;

	/**
	 * Reboot into the boot loader if requested via the kernel's UART
	 *
	 * Implemented by 'reboot_serial.cc' or 'reboot_none.cc', selected by the
	 * build argument REBOOT.
	 */
	void poll_serial_reset();
};

/* the kernel lock's report of a too long wait polls it too */
#define BOARD_POLL_SERIAL_RESET 1


class Board::Local_interrupt_controller : public Hw::Local_interrupt_controller
{
	public:

		using uint32_t = Genode::uint32_t;
		using uint64_t = Genode::uint64_t;

		struct Virtual_context
		{
			uint64_t lr       { 0 };
			uint64_t lr_timer { 0 }; /* the kernel's, for the virtual timer */
			uint64_t lr_sgi[2] { 0, 0 }; /* the kernel's, for SGIs */
			uint32_t apr      { 0 };
			uint32_t vmcr  { 0x4c0000 };
			uint32_t misr  { 0 };
			uint32_t eisr  { 0 };
			uint32_t elrsr { 0xffffffff };
		};

		bool ack_virtual_irq(Virtual_context &c)
		{
			if (!(c.eisr & 1)) return false;

			c.lr    = 0;
			c.elrsr = 0xffffffff;
			c.misr  = 0;
			c.eisr  = 0;
			return true;
		}

		/*
		 * The virtual timer's interrupt goes into a list register of its
		 * own, by the kernel instead of the VMM: the guest's end of it is a
		 * maintenance interrupt for the kernel only, not an exit to the VMM
		 */
		void insert_timer_irq(Virtual_context &c, unsigned irq)
		{
			if (c.lr_timer) return;

			c.lr_timer = irq | 1ULL << 41 | 1ULL << 60 | 1ULL << 62;
		}

		bool ack_timer_irq(Virtual_context &c)
		{
			if (!(c.eisr & 2)) return false;

			c.lr_timer = 0;
			c.eisr    &= ~2u;
			return true;
		}

		void insert_virtual_irq(Virtual_context &c, unsigned irq)
		{
			enum { SPURIOUS = 1023 };

			if (irq == SPURIOUS || c.lr) return;

			c.lr = irq | 1ULL << 41 | 1ULL << 60 | 1ULL << 62;
		}

		/**
		 * Take pending interrupt request
		 *
		 * Called by the kernel whenever it handles an interrupt, which
		 * makes it the hook for the serial reset monitor.
		 */
		bool take_request(unsigned &irq)
		{
			poll_serial_reset();

			return Hw::Local_interrupt_controller::take_request(irq);
		}

		/**
		 * Send inter-processor interrupt
		 *
		 * On DynamIQ SoCs (MPIDR MT=1), each CPU resides in its own
		 * cluster: Aff1 = cpu_id, Aff0 = 0. The ICC_SGI1R_EL1 format
		 * requires the target Aff1 in bits [23:16] and the TargetList
		 * bitmask (for Aff0) in bits [15:0].
		 */
		void send_ipi(Hw::Arm_cpu::Id cpu_id)
		{
			Cpu_interface::Icc_sgi1r_el1::write(
				((uint64_t)cpu_id.value << 16) | 1);
		}

		Local_interrupt_controller(Global_interrupt_controller &gic, Cpu &)
		: Hw::Local_interrupt_controller(gic) { }

		/*
		 * SGIs and PPIs enabled at the redistributor, all at once
		 */
		struct Sgi_ppi_enable : Redistributor_sgi_ppi::Register<0x100, 32> { };

		uint32_t sgi_ppi_enabled() { return _redistr_sgi.read<Sgi_ppi_enable>(); }

		/**
		 * Set the CPU's interface and redistributor up again after its
		 * power-down, as at the start, with the SGIs and PPIs of 'enabled'
		 *
		 * As Linux does at the CPU's return ('gic_cpu_sys_reg_init'), an
		 * EOI also deactivates the interrupt (EOImode 0, the kernel never
		 * writes ICC_DIR_EL1) and no priority is active. Both are UNKNOWN
		 * after a reset.
		 */
		void power_up(uint32_t const enabled)
		{
			_redistributor_init();
			_cpui.init();

			uint64_t ctlr = 0;
			asm volatile ("mrs %0, S3_0_C12_C12_4" : "=r" (ctlr));
			asm volatile ("msr S3_0_C12_C12_4, %0  \n" /* ICC_CTLR_EL1 */
			              "msr S3_0_C12_C9_0, xzr  \n" /* ICC_AP1R0_EL1 */
			              "isb"
			              :: "r" (ctlr & ~2ULL) : "memory");

			_redistr_sgi.write<Sgi_ppi_enable>(enabled);
		}
};

#endif /* _CORE__BOARD__GOOGLE_PIXEL7__GICV3_H_ */
