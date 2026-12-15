/*
 * \brief  Connection to the AoC driver
 * \date   2026-12-15
 */

/*
 * SPDX-License-Identifier: MIT
 */

#ifndef _INCLUDE__AOC_SESSION__CONNECTION_H_
#define _INCLUDE__AOC_SESSION__CONNECTION_H_

#include <base/connection.h>
#include <aoc_session/aoc_session.h>

namespace Aoc { struct Connection; }


struct Aoc::Connection : Genode::Connection<Session>, Session_client
{
	Connection(Genode::Env &env, Genode::Session_label const &label = { })
	:
		Genode::Connection<Session>(env, label,
		                            Genode::Ram_quota { RAM_QUOTA }, Args()),
		Session_client(cap())
	{ }
};

#endif /* _INCLUDE__AOC_SESSION__CONNECTION_H_ */
