/*
 * \brief  Dummy definitions of the exynos_mfc driver
 * \author Ivan Loskutov
 * \date   2026-12-14
 */

/*
 * SPDX-License-Identifier: GPL-2.0
 */

#include <lx_emul.h>

/*
 * The video nodes are used from inside the kernel (lx_user.c): "user"
 * pointers of an ioctl are kernel pointers, arm64's raw_copy_to/from_user
 * become plain copies (target.mk).
 */

unsigned long lx_emul_mfc_copy_to_user(void *to, const void *from, unsigned long n)
{
	memcpy(to, from, n);
	return 0;
}


unsigned long lx_emul_mfc_copy_from_user(void *to, const void *from, unsigned long n)
{
	memcpy(to, from, n);
	return 0;
}


/* the driver's pin states (pinctrl-names) are not in the device tree */

#include <linux/pinctrl/consumer.h>

struct pinctrl *devm_pinctrl_get(struct device *dev) { return ERR_PTR(-ENODEV); }

void devm_pinctrl_put(struct pinctrl *p) { }

struct pinctrl_state *pinctrl_lookup_state(struct pinctrl *p, const char *name)
{
	return ERR_PTR(-ENODEV);
}

int pinctrl_select_state(struct pinctrl *p, struct pinctrl_state *s)
{
	return -ENODEV;
}


/* v4l_querycap compares the parent's bus with the PCI bus */

#include <linux/device/bus.h>

struct bus_type pci_bus_type;


#include <linux/reboot.h>

enum reboot_mode reboot_mode;
enum reboot_mode panic_reboot_mode;


/*
 * Partition manager of the system-level cache: never called, the
 * registration fails (lx_emul.c)
 */

#include <soc/google/pt.h>

void pt_client_unregister(struct pt_handle *handle)
{
	lx_emul_trace_and_stop(__func__);
}

ptid_t pt_client_enable(struct pt_handle *handle, int id)
{
	lx_emul_trace_and_stop(__func__);
}

void pt_client_disable(struct pt_handle *handle, int id)
{
	lx_emul_trace_and_stop(__func__);
}

ptid_t pt_client_mutate(struct pt_handle *handle, int old_id, int new_id)
{
	lx_emul_trace_and_stop(__func__);
}
