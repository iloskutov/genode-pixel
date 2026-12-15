/*
 * \brief  Linux emulation of the pixel_audio driver (code with behaviour)
 * \author Ivan Loskutov
 * \date   2026-10-01
 *
 * Plain no-op stubs are in dummies.c. Every function here deviates from or
 * stands in for a Linux mechanism, the reason is given at each one.
 */

/*
 * SPDX-License-Identifier: MIT
 */

#include <lx_emul.h>

#include <linux/init.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/string.h>


/***************************************
 ** Staged creation of the DT devices **
 ***************************************/

/*
 * The drivers of this component register during the initcalls. Their
 * devices must not appear at that time: the sound card needs the AoC
 * services, and the bring-up wants the probes one at a time with a log line
 * in between (lx_user.c). The nodes are therefore marked as
 * already populated before the platform bus is filled from the device tree
 * (of_platform_default_populate_init, arch_initcall_sync) and their devices
 * are created later by 'pixel_audio_create_device'.
 */

static char const * const _held_nodes[] = {
	/*
	 * The SPI controller's probe registers the amplifiers, whose probe
	 * resets the chips and reads them over SPI; the sound card's probe
	 * needs the AoC services.
	 */
	PIXEL_AUDIO_DT_SPI7,   PIXEL_AUDIO_DT_SOUND,
};


static int __init pixel_audio_hold_devices(void)
{
	unsigned i;

	for (i = 0; i < ARRAY_SIZE(_held_nodes); i++) {
		struct device_node *np = of_find_node_by_path(_held_nodes[i]);

		if (!np) {
			printk("pixel_audio: device-tree node %s missing\n",
			       _held_nodes[i]);
			continue;
		}
		of_node_set_flag(np, OF_POPULATED);
		of_node_put(np);
	}
	return 0;
}

postcore_initcall(pixel_audio_hold_devices);


struct platform_device *pixel_audio_create_device(char const *path)
{
	struct device_node     *np = of_find_node_by_path(path);
	struct platform_device *pdev;

	if (!np)
		return NULL;

	of_node_clear_flag(np, OF_POPULATED);

	pdev = of_platform_device_create(np, NULL, NULL);

	of_node_put(np);
	return pdev;
}


/***************************************
 ** User access from inside the kernel **
 ***************************************/

/*
 * The ALSA devices are used through their file operations by code of this
 * component (card.c), the "user" pointers of the ioctls are kernel pointers.
 * arm64's raw_copy_to/from_user end in '__arch_copy_to/from_user', which the
 * common dummies define as trace-and-stop; this target is compiled with the
 * two names redirected to the plain copies below (target.mk).
 */
unsigned long pixel_audio_copy_to_user(void *to, const void *from,
                                       unsigned long n)
{
	memcpy(to, from, n);
	return 0;
}


unsigned long pixel_audio_copy_from_user(void *to, const void *from,
                                         unsigned long n)
{
	memcpy(to, from, n);
	return 0;
}


/*****************
 ** Async calls **
 *****************/

#include <linux/async.h>

/*
 * kernel/async.c is not built (the common dummies run async calls
 * synchronously). DAPM powers the widgets of the DAPM contexts of a card
 * with 'async_schedule_domain' and waits with
 * 'async_synchronize_full_domain' (soc-dapm.c, dapm_power_widgets): here
 * each context is handled in the caller, one after the other.
 */
async_cookie_t async_schedule_node_domain(async_func_t func, void *data,
                                          int node, struct async_domain *domain)
{
	func(data, 0);
	return 0;
}


void async_synchronize_full_domain(struct async_domain *domain) { }
