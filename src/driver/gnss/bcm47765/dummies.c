/*
 * \brief  Hand-written dummies of the BCM47765 GNSS driver
 * \author Ivan Loskutov
 * \date   2026-12-14
 *
 * The dummies shared with other drivers are in src/lib/lx_emul/gs201/
 * common_dummies.c, these are specific to the GNSS driver.
 */

/*
 * SPDX-License-Identifier: MIT
 */

#include <lx_emul.h>


#include <linux/mfd/syscon.h>

/*
 * The protocol of the SPI controller's USI is selected by the platform
 * driver (clock 'usi5-spi-mode'). Without the syscon, the SPI driver leaves
 * it alone.
 */
struct regmap *syscon_regmap_lookup_by_phandle(struct device_node *np,
                                               const char *property)
{
	return ERR_PTR(-ENODEV);
}


#include <linux/clk.h>

/* clocks are looked up by name (clkdev shadow), not by index */
struct clk *of_clk_get(struct device_node *np, int index) { return ERR_PTR(-ENOENT); }


#include <linux/delay.h>

void __ndelay(unsigned long nsecs) { udelay(DIV_ROUND_UP(nsecs, 1000)); }


#include <linux/pm_runtime.h>
#include <linux/pm_wakeup.h>

int  pm_runtime_force_suspend(struct device *dev) { return 0; }
int  pm_runtime_force_resume(struct device *dev) { return 0; }
void pm_relax(struct device *dev) { }


#include <linux/suspend.h>

/* the AP never suspends */
int register_pm_notifier(struct notifier_block *nb) { return 0; }
int unregister_pm_notifier(struct notifier_block *nb) { return 0; }


/* target.mk: the "user" pointers of the device nodes are kernel pointers */
unsigned long lx_emul_gnss_copy_to_user(void *to, const void *from, unsigned long n)
{
	memcpy(to, from, n);
	return 0;
}


unsigned long lx_emul_gnss_copy_from_user(void *to, const void *from, unsigned long n)
{
	memcpy(to, from, n);
	return 0;
}


#include <linux/regmap.h>

/* the USI syscon does not exist (see above), its register accesses stop */
int regmap_read(struct regmap *map, unsigned int reg, unsigned int *val)
{
	lx_emul_trace_and_stop(__func__);
}


int regmap_update_bits_base(struct regmap *map, unsigned int reg, unsigned int mask,
                            unsigned int val, bool *change, bool async, bool force)
{
	lx_emul_trace_and_stop(__func__);
}


#include <linux/fs.h>

ssize_t simple_read_from_buffer(void __user *to, size_t count, loff_t *ppos,
                                const void *from, size_t available)
{
	lx_emul_trace_and_stop(__func__);
}


void unregister_chrdev_region(dev_t from, unsigned count) { }
