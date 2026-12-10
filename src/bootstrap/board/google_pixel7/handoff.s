/*
 * \brief   CPU state at the hand-off from the firmware of the Google Pixel 7
 * \author  Ivan Loskutov
 * \date    2026-10-07
 *
 * Each CPU enters bootstrap at EL2 with a state that the generic arm_64
 * code does not expect. It is brought in order here, before the generic
 * code runs.
 */

/*
 * SPDX-License-Identifier: MIT
 */

.section .text

	/******************************
	 ** Entry of secondary CPUs  **
	 ******************************/

	.global _pixel7_start_secondary
	_pixel7_start_secondary:
	bl pixel7_sanitize_cpu_state
	bl pixel7_invalidate_stack
	b  _crt0_start_secondary


	/******************************************************
	 ** void pixel7_invalidate_stack()                   **
	 **                                                  **
	 ** Needs no stack, modifies x8-x11 only             **
	 ******************************************************/

	/*
	 * A CPU that comes back after its power-down when idle runs bootstrap
	 * again: its stack is written with the MMU off and read with the MMU
	 * on. The caches may still hold lines of the stack from its last run,
	 * which the reads with the MMU on would hit. Drop them first.
	 */
	pixel7_invalidate_stack:
	mrs  x8, mpidr_el1
	ubfx x8, x8, #8, #8         /* CPU number: Aff1 (MT set) */
	ldr  x9, =bootstrap_stack_size
	ldr  x9, [x9]
	mul  x10, x8, x9
	ldr  x8, =bootstrap_stack
	add  x10, x10, x8           /* start of the CPU's stack */
	add  x11, x10, x9           /* end */
	1:
	dc   ivac, x10
	add  x10, x10, #64          /* cache line size */
	cmp  x10, x11
	b.lo 1b
	dsb  sy
	ret


	/******************************************************
	 ** void pixel7_sanitize_cpu_state()                 **
	 **                                                  **
	 ** Needs no stack, modifies x8 only                 **
	 ******************************************************/

	.global pixel7_sanitize_cpu_state
	pixel7_sanitize_cpu_state:

	/*
	 * The kernel enables the physical timer without programming it. Let it
	 * expire right away instead of at the compare value left by the
	 * firmware, which may lie far in the future.
	 */
	mov  x8, #1
	msr  cntp_tval_el0, x8

	mrs  x8, CurrentEL
	cmp  x8, #(2 << 2)
	b.ne 1f

	/*
	 * The firmware may hand over with the virtualization host extensions
	 * enabled (HCR_EL2.E2H), which changes the layout of other EL2
	 * registers and redirects accesses of EL1 registers. Keep only RW
	 * (EL1 is aarch64) before any other register is touched.
	 */
	mov  x8, #(1 << 31)
	msr  hcr_el2, x8
	isb

	/* no traps of debug and performance-monitor accesses to EL2 */
	msr  mdcr_el2, xzr

	/*
	 * System-register interface of the GIC for EL2 and EL1 (ICC_SRE_EL2:
	 * SRE, Enable). The boot loader sets it, a CPU that comes back after
	 * its power-down has it reset: without it, no interrupt reaches EL1.
	 */
	mrs  x8, S3_4_C12_C9_5
	orr  x8, x8, #0x1
	orr  x8, x8, #0x8
	msr  S3_4_C12_C9_5, x8
	isb

	/*
	 * WXN, E0E, and EE of SCTLR_EL1 are UNKNOWN after reset, the generic
	 * code keeps them as found
	 */
	mrs  x8, sctlr_el1
	bic  x8, x8, #(1 << 19)
	bic  x8, x8, #(3 << 24)
	msr  sctlr_el1, x8
	isb
	1:
	ret
