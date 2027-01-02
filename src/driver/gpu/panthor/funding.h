/*
 * \brief  How much memory a client's pool of GPU buffers takes and asks for
 *
 * Free of Genode types, tested on the host (test/test_funding.cc).
 */

/*
 * SPDX-License-Identifier: MIT
 */

#ifndef _FUNDING_H_
#define _FUNDING_H_

namespace Funding {

	using Bytes = unsigned long;

	enum : Bytes {
		MIN_CHUNK = 4ul << 20,
		MAX_CHUNK = 16ul << 20,

		/*
		 * Quota a client keeps available beyond its buffers. A tiler heap
		 * grows while the GPU works, where the client cannot be asked: a
		 * chunk must be affordable then. The client is asked at a job
		 * submission once less than LOW_HEADROOM is left.
		 */
		HEADROOM     = 24ul << 20,
		LOW_HEADROOM = MAX_CHUNK,

		/* bookkeeping of the platform driver for one dataspace */
		DS_OVERHEAD = 16ul << 10,
	};

	/**
	 * Size of a new dataspace for an object of 'size' bytes if the pool has
	 * 'pool_size' bytes: small for small clients, few for large ones
	 */
	static inline Bytes chunk_size(Bytes pool_size, Bytes size)
	{
		Bytes chunk = pool_size/4 & ~(MIN_CHUNK - 1);

		if (chunk < MIN_CHUNK) chunk = MIN_CHUNK;
		if (chunk > MAX_CHUNK) chunk = MAX_CHUNK;

		return size > chunk ? size : chunk;
	}

	/**
	 * Quota to ask the client for, so that it can pay 'amount' and keeps
	 * the headroom
	 */
	static inline Bytes missing(Bytes avail, Bytes amount)
	{
		Bytes const wanted = amount + HEADROOM;

		return wanted > avail ? wanted - avail : 0;
	}
}

#endif /* _FUNDING_H_ */
