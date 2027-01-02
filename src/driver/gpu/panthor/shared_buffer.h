/*
 * \brief  Backing store of the GEM objects: access for the Gpu session
 * \author Ivan Loskutov
 * \date   2026-10-08
 */

/*
 * SPDX-License-Identifier: MIT
 */

#ifndef _SHARED_BUFFER_H_
#define _SHARED_BUFFER_H_

#include <dataspace/capability.h>
#include <util/interface.h>

struct genode_shared_dataspace;

/**
 * Dataspace of a GEM object's backing store
 */
Genode::Dataspace_capability
genode_shared_dataspace_capability(struct genode_shared_dataspace *);

/**
 * Gpu session that pays for the GPU memory of its client
 */
struct emul_buffer_payer : Genode::Interface
{
	virtual bool try_withdraw_gpu_quota(Genode::size_t) = 0;

	virtual Genode::size_t avail_gpu_quota() const = 0;

	/* the client upgraded its session */
	void upgraded();

	/* quota in use, 0 once everything is freed after the session's end */
	Genode::size_t gpu_memory() const;

	/* must be called before the payer vanishes, what is left is orphaned */
	void leave();
};

#endif /* _SHARED_BUFFER_H_ */
