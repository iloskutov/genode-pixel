/*
 * \brief  The unit of the storage that holds the active boot loader
 * \author Ivan Loskutov
 * \date   2027-01-02
 */

/*
 * This file is distributed under the terms of the GNU General Public License
 * version 2.
 */

#ifndef _BOOT_UNIT_H_
#define _BOOT_UNIT_H_

#ifdef __cplusplus
extern "C" {
#endif

struct gendisk;

/* boot_unit.c: start the task, look at the wanted unit, a unit is attached */
void lx_user_boot_unit_init(void);
void lx_user_boot_unit_update(void);
void lx_user_boot_unit_device(struct gendisk *);

/* main.cc: whether configured, the wanted unit (0 if none), the enabled one */
int      genode_boot_unit_used(void);
unsigned genode_boot_unit_wanted(void);
void     genode_boot_unit_report(unsigned);

#ifdef __cplusplus
}
#endif

#endif /* _BOOT_UNIT_H_ */
