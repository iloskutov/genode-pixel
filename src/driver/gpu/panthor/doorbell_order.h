/*
 * \brief  Ordered doorbells for the GPU's firmware
 * \author Ivan Loskutov
 * \date   2027-01-02
 *
 * Included ahead of panthor's files that signal the firmware (target.mk).
 */

/*
 * This file is distributed under the terms of the GNU General Public License
 * version 2.
 */

#ifndef _DOORBELL_ORDER_H_
#define _DOORBELL_ORDER_H_

#include <linux/spinlock.h>
#include "panthor_fw.h"

/*
 * To signal a request, the driver writes the request to the memory shared
 * with the firmware, and sets the doorbell's 'req' bit to the inverse of the
 * bit in 'ack'. Without a barrier in between, the CPU may read 'ack' before
 * the firmware can see the request. If the firmware acknowledges an earlier
 * doorbell at that moment, it still reads the old request, and the new 'req'
 * bit equals the one it has just handled: the request is lost ("CSG update
 * request timedout", followed by a reset of the GPU).
 */
#undef  panthor_fw_toggle_reqs
#define panthor_fw_toggle_reqs(__iface, __in_reg, __out_reg, __mask) \
	do { \
		u32 __cur_val, __new_val, __out_val; \
		mb(); \
		spin_lock(&(__iface)->lock); \
		__cur_val = READ_ONCE((__iface)->input->__in_reg); \
		__out_val = READ_ONCE((__iface)->output->__out_reg); \
		__new_val = ((__out_val ^ (__mask)) & (__mask)) | (__cur_val & ~(__mask)); \
		WRITE_ONCE((__iface)->input->__in_reg, __new_val); \
		spin_unlock(&(__iface)->lock); \
	} while (0)

#endif /* _DOORBELL_ORDER_H_ */
