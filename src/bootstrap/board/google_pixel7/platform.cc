/*
 * \brief   Platform implementations specific for base-hw and Google Pixel 7
 * \author  Piotr Tworek
 * \author  Ivan Loskutov
 * \date    2026-02-06
 *
 * Derived from the following file of the Genode OS framework and adapted to
 * the Google Pixel 7:
 *
 *   repos/base-hw/src/bootstrap/board/virt_qemu_arm_v8a/platform.cc
 */

/*
 * Copyright (C) 2019 Genode Labs GmbH
 *
 * This file is distributed under the terms of the GNU Affero General Public
 * License version 3, see the file LICENSE.AGPL.
 *
 * SPDX-License-Identifier: AGPL-3.0-only
 */

#include <platform.h>

#include "watchdog.h"

extern "C" void   pixel7_sanitize_cpu_state();
extern "C" void * _pixel7_start_secondary;
extern "C" Genode::uint64_t _crt0_boot_arg;


/*
 * Release a PHY from its isolation
 *
 * The isolation bit (bit 0) is in a register of the power-management unit
 * that only the secure monitor may write. Its call SMC_CMD_PRIV_REG reads
 * (option 0) and writes (option 1) such a register. The vendors' PHY
 * drivers do it when they power a PHY up, which a driver cannot do from
 * user level. The isolation is never set again.
 */
static void release_phy_isolation(unsigned pmu_register, char const *name)
{
	enum : unsigned {
		SMC_CMD_PRIV_REG = 0x82000504,
		PRIV_REG_READ    = 0,
		PRIV_REG_WRITE   = 1,
	};

	/* SMC calling convention: x0..x3 in, the result in x0 */
	auto smc = [] (Genode::umword_t func, Genode::umword_t a0,
	               Genode::umword_t a1,   Genode::umword_t a2) {
		Genode::umword_t r0 = 0, r1 = 0, r2 = 0, r3 = 0;
		Hw::Psci_smc_functor::call(func, a0, a1, a2, 0, 0, 0, 0, r0, r1, r2, r3);
		return int(r0); };

	int const value = smc(SMC_CMD_PRIV_REG, pmu_register, PRIV_REG_READ, 0);

	if (smc(SMC_CMD_PRIV_REG, pmu_register, PRIV_REG_WRITE, (unsigned)value | 1))
		Genode::error("failed to release the isolation of the ", name, " PHY");
}


/*
 * The boot loader's device tree, which it passes in x0 (kept by 'crt0.s',
 * forwarded by the trampoline of 'tool/boot_img'), and the bootconfig it
 * appends to the initrd (the 'androidboot.*' options of Android 12 and
 * later), which /chosen locates
 *
 * The device tree stays where the boot loader put it (page-aligned, at
 * 0xb4000000 above the initrd, beyond the trampoline's copy of the Genode
 * image): its pages are left out of the RAM regions, so neither bootstrap
 * nor core uses them as RAM. The bootconfig ends the initrd at
 * any offset and is copied into bootstrap's memory, which core leaves
 * alone; Linux allows at most 32767 bytes (XBC_DATA_MAX), the copy ends
 * with a null.
 *
 * The boot loader wrote them with the caches on, so the lines may still be
 * dirty in the cache: they are cleaned to memory before bootstrap reads
 * them with the MMU off.
 */
/*
 * TODO: verify the parsing below with tests (a host test of these functions
 * with malformed input and a fuzzer). Bootstrap runs with the MMU off, so a
 * bad read is a data abort before any log. Not yet bounded by the blob: the
 * header offsets
 * (off_dt_struct, off_dt_strings) against totalsize, node names (strlen)
 * and property names (strings + nameoff), the property header and value
 * against totalsize, 'pos + len' wrapping around, the header version; nor
 * are the boot loader's x0 and linux,initrd-start/-end checked to lie in
 * RAM outside bootstrap and the Genode image before they are read.
 */
enum { DTB_MAX = 1024*1024, BOOTCONFIG_MAX = 32*1024 };

static Genode::uint8_t boot_config[BOOTCONFIG_MAX] __attribute__((aligned(4096)));

static void clean_to_poc(Genode::addr_t base, Genode::size_t size)
{
	for (Genode::addr_t a = base & ~63UL; a < base + size; a += 64)
		asm volatile ("dc civac, %0" :: "r" (a) : "memory");
	asm volatile ("dsb sy" ::: "memory");
}

static Genode::uint32_t be32(Genode::uint8_t const *p) {
	return __builtin_bswap32(*(Genode::uint32_t const *)p); }

static Genode::uint32_t le32(Genode::uint8_t const *p) {
	return Genode::uint32_t(p[0]) | Genode::uint32_t(p[1]) << 8
	     | Genode::uint32_t(p[2]) << 16 | Genode::uint32_t(p[3]) << 24; }

/**
 * Value of the integer property 'name' of /chosen (one or two cells)
 */
static Genode::uint64_t chosen_value(Genode::uint8_t const *dt, char const *name)
{
	using namespace Genode;

	enum { BEGIN_NODE = 1, END_NODE = 2, PROP = 3, NOP = 4, END = 9 };

	uint32_t const total   = be32(dt + 4);
	uint32_t const structs = be32(dt + 8);
	uint32_t const strings = be32(dt + 12);

	unsigned depth = 0;
	bool     chosen = false;   /* in /chosen itself */

	for (uint32_t pos = structs; pos + 4 <= total; ) {
		uint32_t const token = be32(dt + pos); pos += 4;

		if (token == BEGIN_NODE) {
			char const *n = (char const *)dt + pos;
			size_t const len = strlen(n);
			depth++;
			chosen = (depth == 2 && len == 6 && !memcmp(n, "chosen", 6));
			pos = (pos + uint32_t(len) + 1 + 3) & ~3u;
		}
		else if (token == END_NODE) {
			if (depth) depth--;
			chosen = false;
		}
		else if (token == PROP) {
			uint32_t const len = be32(dt + pos);
			char const *prop = (char const *)dt + strings + be32(dt + pos + 4);
			pos += 8;
			if (chosen && !strcmp(prop, name)) {
				if (len == 4) return be32(dt + pos);
				if (len == 8) return uint64_t(be32(dt + pos)) << 32 | be32(dt + pos + 4);
				return 0;
			}
			pos = (pos + len + 3) & ~3u;
		}
		else if (token != NOP)
			return 0;
	}
	return 0;
}

/**
 * Copy the bootconfig at the end of the initrd, return its size
 *
 * The end is the data, its size and checksum (le32 each) and the magic
 * "#BOOTCONFIG\n", maybe aligned by up to three bytes (as Linux reads it,
 * init/main.c).
 */
static Genode::size_t keep_boot_config(Genode::uint8_t const *dt)
{
	using namespace Genode;

	addr_t const start = addr_t(chosen_value(dt, "linux,initrd-start"));
	addr_t const end   = addr_t(chosen_value(dt, "linux,initrd-end"));
	if (!start || end < start + 20)
		return 0;

	clean_to_poc(end - 64, 64);

	static char const magic[] = "#BOOTCONFIG\n";
	enum { MAGIC_LEN = sizeof(magic) - 1 };

	for (unsigned align = 0; align < 4; align++) {
		uint8_t const *m = (uint8_t const *)(end - align - MAGIC_LEN);
		if (memcmp(m, magic, MAGIC_LEN))
			continue;

		uint32_t const size = le32(m - 8);
		if (size == 0 || size >= BOOTCONFIG_MAX || addr_t(m - 8) - size < start)
			return 0;

		uint8_t const *data = m - 8 - size;
		clean_to_poc(addr_t(data), size);

		/* the checksum is the sum of the bytes */
		uint32_t sum = 0;
		for (uint32_t i = 0; i < size; i++) sum += data[i];
		if (sum != le32(m - 4)) {
			warning("bootconfig of the boot loader: wrong checksum");
			return 0;
		}
		memcpy(boot_config, data, size);
		clean_to_poc(addr_t(boot_config), size);
		return size;
	}
	return 0;
}

static Board::Boot_info keep_boot_dtb()
{
	using namespace Genode;

	addr_t const dtb = _crt0_boot_arg;

	if (!dtb) {
		warning("no device tree from the boot loader");
		return { };
	}
	clean_to_poc(dtb, 8);
	size_t const size = be32((uint8_t const *)dtb + 4);
	if ((dtb & 0xfff) || be32((uint8_t const *)dtb) != 0xd00dfeed
	 || size < 40 || size > DTB_MAX) {
		warning("no device tree at ", Hex(dtb), " from the boot loader");
		return { };
	}
	clean_to_poc(dtb, size);

	size_t const config_size = keep_boot_config((uint8_t const *)dtb);

	log("device tree of the boot loader at ", Hex(dtb), ": ", size,
	    " bytes, bootconfig: ", config_size, " bytes");

	return { .dtb_addr        = dtb,                 .dtb_size        = size,
	         .bootconfig_addr = (addr_t)boot_config, .bootconfig_size = config_size,
	         .resume_entry    = 0 };
}


/**
 * Leave the pages of [base, base + size) out of 'regions'
 */
static void reserve(Hw::Memory_region_array &regions,
                    Genode::addr_t base, Genode::size_t size)
{
	Hw::Memory_region const r { base, size };
	Hw::Memory_region_array left { };

	regions.for_each([&] (unsigned, Hw::Memory_region const &m) {
		if (r.end() <= m.base || r.base >= m.end()) {
			left.add(m);
			return;
		}
		if (m.base < r.base)  left.add(Hw::Memory_region { m.base, r.base - m.base });
		if (r.end() < m.end()) left.add(Hw::Memory_region { r.end(), m.end() - r.end() });
	});
	regions = left;
}


Bootstrap::Platform::Board::Board()
:
	early_ram_regions(
		/*
		 * bank 1: 0x80000000-0xffffffff, without the 'no-map' reserved
		 * memory of the device tree: the security chip (gsa@90200000,
		 * 4 MiB), the AoC DSP (aoc@94000000, 48 MiB), the modem (cp_rmem_1,
		 * cp_rmem, cp_msi_rmem), and the boot loader's framebuffer
		 * (0xfac00000, 10 MiB), which the display keeps scanning out;
		 * and without the memory the boot loader hands to the secure world
		 * (its log: "secure dram base 0xb7200000, size 0x8e00000", "secure
		 * PGTBL base 0xe0000000, size 58720256"): an access from the normal
		 * world ends in an SError
		 */
		Memory_region { 0x80000000, 0x10200000 },  /* before gsa */
		Memory_region { 0x90600000, 0x03a00000 },  /* after gsa, before aoc */
		Memory_region { 0x97000000, 0x20200000 },  /* after aoc, before the secure DRAM */
		Memory_region { 0xc0000000, 0x20000000 },  /* before the secure page tables */
		Memory_region { 0xe3800000, 0x04800000 },  /* before cp_rmem_1 */
		Memory_region { 0xea000000, 0x00400000 },  /* between cp_rmem_1 and cp_rmem */
		Memory_region { 0xeac00000, 0x0b600000 },  /* after cp_rmem, before cp_msi_rmem */
		Memory_region { 0xf6201000, 0x049ff000 },  /* after cp_msi_rmem, before fb */
		Memory_region { 0xfb600000, 0x04a00000 },  /* after the framebuffer */

		/* bank 2: 0x880000000-0x9ffffffff, 6 GiB */
		Memory_region { 0x880000000UL, 0x180000000UL }),
	late_ram_regions(Memory_region { }),
	core_mmio(Memory_region { ::Board::UART_BASE, ::Board::UART_SIZE },
	          /* I2C of the MAX77759, the serial reset monitor writes the boot mode */
	          Memory_region { ::Board::PMIC_I2C_BASE, ::Board::PMIC_I2C_SIZE },
	          /* the kernel arms it before a CPU powers down when idle */
	          Memory_region { ::Board::PMU_INTR_GEN_BASE, ::Board::PMU_INTR_GEN_SIZE },
	          Memory_region { ::Board::Cpu_mmio::IRQ_CONTROLLER_DISTR_BASE,
	                          ::Board::Cpu_mmio::IRQ_CONTROLLER_DISTR_SIZE },
	          Memory_region { ::Board::Cpu_mmio::IRQ_CONTROLLER_REDIST_BASE,
	                          ::Board::Cpu_mmio::IRQ_CONTROLLER_REDIST_SIZE })
{
	/* boot CPU, the secondary CPUs do it at their entry */
	pixel7_sanitize_cpu_state();

#ifdef PIXEL7_WATCHDOG_OFF
	Watchdog::stop();
#else
	Watchdog::stop_cluster1();
#endif

	/* PMU registers of the vendor's device tree (pmu_offset of the PHYs) */
	release_phy_isolation(0x18063ec4, "PCIe1");   /* WiFi */
	release_phy_isolation(0x18063eb0, "USB");
	release_phy_isolation(0x18063eb4, "USB DP");


	info = keep_boot_dtb();
	info.resume_entry = (Genode::addr_t)&_pixel7_start_secondary;
	if (info.dtb_size)
		reserve(early_ram_regions, info.dtb_addr, info.dtb_size);

	/*
	 * Debug memory of the device tree that outlives a reset: dss_log
	 * (0xfd3f0000), debug_kinfo (0xfd3fe000), ramoops (0xfd3ff000, 4 MiB),
	 * bldr_log (0xfd800000, 1 MiB, the boot loader's log), and
	 * suspend_diag_log (0xfd90c000)
	 */
	reserve(early_ram_regions, 0xfd3f0000, 0x510000);
	reserve(early_ram_regions, 0xfd90c000, 0x1000);
}


/*
 * The secondary CPUs do not enter bootstrap at the generic entry point but
 * at '_pixel7_start_secondary', which continues there.
 */
void Board::Cpu::wake_up_all_cpus(void *)
{
	for (unsigned cpu_id = 1; cpu_id < NR_OF_CPUS; cpu_id++) {

		/* each CPU is its own cluster: Aff1 = cpu_id, Aff0 = 0 */
		if (!Board::Psci::cpu_on(cpu_id << 8, &_pixel7_start_secondary))
			Genode::error("Failed to boot CPU", cpu_id);
	}
}
