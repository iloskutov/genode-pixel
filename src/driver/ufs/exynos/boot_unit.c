/*
 * \brief  The unit of the storage that holds the active boot loader
 * \author Ivan Loskutov
 * \date   2027-01-02
 *
 * The attribute bBootLunEn of the UFS device enables boot unit 1 or 2, the
 * boot loader of slot a or b, like 'boot_lun_enabled' in the sysfs of the
 * vendor's driver (ufs-pixel.c). The value 0 disables both, the phone would
 * not boot: only 1 and 2 are written.
 */

/*
 * This file is distributed under the terms of the GNU General Public License
 * version 2.
 */

#include <linux/blkdev.h>
#include <linux/pm_runtime.h>
#include <linux/sched/task.h>
#include <scsi/scsi_device.h>
#include <scsi/scsi_host.h>
#include <ufs/ufshcd.h>

#include <lx_emul/task.h>

#include "boot_unit.h"


static struct scsi_device *device;
static struct task_struct *task;


static int query(enum query_opcode opcode, u32 *value)
{
	struct ufs_hba * const hba = shost_priv(device->host);
	int err;

	pm_runtime_get_sync(hba->dev);
	err = ufshcd_query_attr_retry(hba, opcode, QUERY_ATTR_IDN_BOOT_LU_EN,
	                              0, 0, value);
	pm_runtime_put_sync(hba->dev);
	return err;
}


static int boot_unit_loop(void *data)
{
	for (;;) {
		u32 value = 0;

		if (device && !query(UPIU_QUERY_OPCODE_READ_ATTR, &value)) {

			u32 wanted = genode_boot_unit_wanted();

			if ((wanted == 1 || wanted == 2) && wanted != value) {
				if (query(UPIU_QUERY_OPCODE_WRITE_ATTR, &wanted))
					printk("boot_unit: cannot enable unit %u\n", wanted);

				/* what the device says, not what was asked for */
				if (query(UPIU_QUERY_OPCODE_READ_ATTR, &value))
					value = 0;
			}
			if (value)
				genode_boot_unit_report(value);
		}
		lx_emul_task_schedule(true);
	}
	return 0;
}


void lx_user_boot_unit_init(void)
{
	pid_t const pid = kernel_thread(boot_unit_loop, NULL, CLONE_FS | CLONE_FILES);
	task = find_task_by_pid_ns(pid, NULL);
}


void lx_user_boot_unit_update(void)
{
	if (task)
		lx_emul_task_unblock(task);
}


void lx_user_boot_unit_device(struct gendisk *disk)
{
	if (device)
		return;

	device = to_scsi_device(disk_to_dev(disk)->parent);
	lx_user_boot_unit_update();
}
