/*
 * \brief  Linux-side definitions of the exynos_mfc driver
 * \author Ivan Loskutov
 * \date   2026-12-14
 */

/*
 * SPDX-License-Identifier: MIT
 */

#ifndef _EXYNOS_MFC__LX_EMUL_H_
#define _EXYNOS_MFC__LX_EMUL_H_

/* Needed to trace and stop */
#include <lx_emul/debug.h>

/* fix for wait_for_completion_timeout where the __sched include is missing */
#include <linux/sched/debug.h>

/* fix for missing include in linux/dynamic_debug.h */
#include <linux/compiler_attributes.h>

/* fix for missing include in linux/irqdesc.h */
#include <linux/irq.h>

#endif /* _EXYNOS_MFC__LX_EMUL_H_ */
