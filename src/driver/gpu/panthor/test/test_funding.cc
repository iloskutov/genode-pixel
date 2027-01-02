/*
 * \brief  Host test: sizes of a client's pool of GPU buffers
 *
 * Covers ../funding.h.
 */

/*
 * SPDX-License-Identifier: MIT
 */

#include <cstdint>
#include <cstdio>

#include "funding.h"
#include "check.h"

using namespace Funding;

enum : Bytes { MIB = 1ul << 20 };


int main()
{
	/* small clients get small chunks, the size follows the pool */
	CHECK_EQ(chunk_size(0,         4096), (Bytes)MIN_CHUNK);
	CHECK_EQ(chunk_size(31*MIB,    4096), 4*MIB);
	CHECK_EQ(chunk_size(32*MIB,    4096), 8*MIB);
	CHECK_EQ(chunk_size(64*MIB,    4096), (Bytes)MAX_CHUNK);
	CHECK_EQ(chunk_size(1024*MIB,  4096), (Bytes)MAX_CHUNK);

	/* an object that is larger gets a chunk of its size */
	CHECK_EQ(chunk_size(0, 5*MIB),        5*MIB);
	CHECK_EQ(chunk_size(1024*MIB, MAX_CHUNK + 4096), MAX_CHUNK + 4096);

	/* the client is asked for the amount and the headroom */
	CHECK_EQ(missing(0, 0),               (Bytes)HEADROOM);
	CHECK_EQ(missing(HEADROOM, 0),        0ul);
	CHECK_EQ(missing(MIB, 4*MIB),         4*MIB + HEADROOM - MIB);
	CHECK_EQ(missing(4*MIB + HEADROOM, 4*MIB), 0ul);

	/* a client that paid what was asked can pay, and a heap can grow */
	for (Bytes pool = 0; pool < 300*MIB; pool += MIB) {
		Bytes const amount = chunk_size(pool, 4096) + DS_OVERHEAD;
		Bytes const avail  = missing(0, amount);
		CHECK(avail >= amount);
		CHECK(avail - amount >= LOW_HEADROOM + DS_OVERHEAD);
	}
	return check_result("test_funding");
}
