/*
 * \brief   Platform implementations of the Google Pixel 7
 * \author  Adrian-Ken Rueegsegger
 * \author  Ivan Loskutov
 * \date    2026-11-21
 *
 * Derived from the following file of the Genode OS framework, with the
 * ROM 'boot_dtb' added:
 *
 *   repos/base-hw/src/core/spec/arm/platform_support.cc
 */

/*
 * Copyright (C) 2015-2017 Genode Labs GmbH
 *
 * This file is distributed under the terms of the GNU Affero General Public
 * License version 3, see the file LICENSE.AGPL.
 *
 * SPDX-License-Identifier: AGPL-3.0-only
 */

/* core includes */
#include <platform.h>

using namespace Core;


void Platform::_init_io_port_alloc() { };


/*
 * The boot loader's device tree and bootconfig, as ROMs 'boot_dtb' and
 * 'boot_config': the /chosen node has the IMEIs, the RF ID and the kernel
 * command line of this phone, the bootconfig its 'androidboot.*' options,
 * for the import of the phone's data. Neither is part of core's RAM: the
 * device tree lies where the boot loader put it, its pages left out of the
 * RAM regions by bootstrap, the bootconfig is bootstrap's copy in its
 * memory. A ROM is page-sized: the device tree knows its size, the
 * bootconfig ends with a null.
 */
void Platform::_init_additional_platform_info(Generator &)
{
	Board::Boot_info const &info = _boot_info().plat_info;

	if (info.dtb_size)
		new (core_mem_alloc())
			Rom_module(_rom_fs, "boot_dtb", info.dtb_addr,
			           align_addr(info.dtb_size, { PAGE_SIZE_LOG2 }));

	if (info.bootconfig_size)
		new (core_mem_alloc())
			Rom_module(_rom_fs, "boot_config", info.bootconfig_addr,
			           align_addr(info.bootconfig_size + 1, { PAGE_SIZE_LOG2 }));
}


long Platform::irq(long const user_irq) { return user_irq; }


bool Platform::alloc_msi_vector(addr_t &, addr_t &) { return false; }


void Platform::free_msi_vector(addr_t, addr_t) { }
