/*
 * \brief  Connection to the Vdec service
 * \author Ivan Loskutov
 * \date   2026-12-14
 */

/*
 * SPDX-License-Identifier: MIT
 */

#ifndef _INCLUDE__VDEC_SESSION__CONNECTION_H_
#define _INCLUDE__VDEC_SESSION__CONNECTION_H_

#include <base/connection.h>
#include <vdec_session/vdec_session.h>

namespace Vdec_session { struct Connection; }


struct Vdec_session::Connection : Genode::Connection<Session>, Session_client
{
	Connection(Genode::Env &env, Genode::Session_label const &label = Genode::Session_label())
	:
		Genode::Connection<Session>(env, label,
		                            Genode::Ram_quota { RAM_QUOTA }, Args()),
		Session_client(cap())
	{ }
};

#endif /* _INCLUDE__VDEC_SESSION__CONNECTION_H_ */
