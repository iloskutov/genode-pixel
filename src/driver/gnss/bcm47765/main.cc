/*
 * \brief  GNSS driver for the Google Pixel 7 (Broadcom BCM47765)
 * \author Ivan Loskutov
 * \date   2026-12-14
 *
 * The Linux part (lx_user.c) runs on the component's entrypoint. The
 * Android_chardev sessions run on entrypoints of their own: they post a
 * request, wake up the entrypoint and wait until a Linux worker task
 * executed it. The bridge is the one of the modem driver.
 */

/*
 * SPDX-License-Identifier: MIT
 */

#include <base/attached_rom_dataspace.h>
#include <base/component.h>
#include <base/heap.h>
#include <base/mutex.h>
#include <base/semaphore.h>
#include <base/thread.h>
#include <android_chardev_server/server.h>
#include <lx_emul/init.h>
#include <lx_kit/env.h>
#include <lx_kit/init.h>
#include <lx_user/io.h>
#include <lx_bridge.h>

namespace Bcm47765_gnss {
	using namespace Genode;
	struct Request;
	struct Backend;
	struct Notifier;
	struct Main;
	using Android_chardev_server::Node;
	using Chardev = Android_chardev_session::Session;
}


struct Bcm47765_gnss::Request : lx_bridge_request
{
	Blockade done { };

	Request(lx_bridge_op op, char const *name, void *node, void *buf,
	        unsigned long len)
	:
		lx_bridge_request { op, name, node, buf, len, 0, 0, 0, 0, 0, nullptr }
	{ }
};


struct Bcm47765_gnss::Backend : Android_chardev_server::Backend, Noncopyable
{
	enum { MAX_NODES = 16 };

	Signal_context_capability const _wakeup;

	Mutex    _queue_mutex { };
	Request *_head { nullptr }, *_tail { nullptr };

	struct Lx_node { Node name { }; void *lx { nullptr }; };

	Mutex   _nodes_mutex { };
	Lx_node _nodes[MAX_NODES] { };

	Backend(Backend const &) = delete;
	Backend &operator = (Backend const &) = delete;

	Backend(Signal_context_capability wakeup) : _wakeup(wakeup) { }

	void _execute(Request &r)
	{
		{
			Mutex::Guard guard(_queue_mutex);
			if (_tail) _tail->next = &r; else _head = &r;
			_tail = &r;
		}
		Signal_transmitter(_wakeup).submit();
		r.done.block();
	}

	Request *next_request()
	{
		Mutex::Guard guard(_queue_mutex);
		Request * const r = _head;
		if (r) {
			_head = static_cast<Request *>(r->next);
			if (!_head) _tail = nullptr;
		}
		return r;
	}

	void *_lx_node(Node const &name)
	{
		Mutex::Guard guard(_nodes_mutex);
		for (Lx_node const &n : _nodes)
			if (n.lx && n.name == name)
				return n.lx;
		return nullptr;
	}

	void _remember(Node const &name, void *lx)
	{
		Mutex::Guard guard(_nodes_mutex);
		for (Lx_node &n : _nodes) {
			if (n.lx && n.name == name) return;
			if (!n.lx) {
				n = { name, lx };
				return;
			}
		}
		error("too many device nodes, '", name, "' is never readable");
	}

	static Chardev::Io_result _io_result(Request const &r)
	{
		if (r.would_block) return { Chardev::WOULD_BLOCK, 0, 0 };
		if (r.result < 0)  return { Chardev::ERROR, int32_t(-r.result), 0 };
		return { Chardev::OK, 0, uint32_t(r.result) };
	}

	bool open(File &file) override
	{
		Request r { LX_BRIDGE_OPEN, file.node.string(), nullptr, nullptr, 0 };
		_execute(r);
		if (r.result < 0) {
			if (r.node) error(file.node, ": open failed: ", r.result);
			return false;
		}
		_remember(file.node, r.node);
		return true;
	}

	void close(File &file) override
	{
		Request r { LX_BRIDGE_CLOSE, file.node.string(), _lx_node(file.node), nullptr, 0 };
		if (r.node) _execute(r);
	}

	Chardev::Io_result read(File &file, uint8_t *buf, size_t max) override
	{
		Request r { LX_BRIDGE_READ, file.node.string(), _lx_node(file.node), buf, max };
		_execute(r);
		return _io_result(r);
	}

	Chardev::Io_result write(File &file, uint8_t const *buf, size_t len) override
	{
		Request r { LX_BRIDGE_WRITE, file.node.string(), _lx_node(file.node),
		            const_cast<uint8_t *>(buf), len };
		_execute(r);
		return _io_result(r);
	}

	Chardev::Ioctl_result ioctl(File &, unsigned long, unsigned long,
	                            uint8_t *, size_t, size_t) override
	{
		return { Chardev::ERROR, 25 /* ENOTTY */, 0, 0 };
	}

	uint32_t ready(File &file) override
	{
		void * const node = _lx_node(file.node);
		if (!node)
			return 0;

		unsigned const lx = lx_bridge_ready(node);
		uint32_t ready = 0;
		if (lx & LX_BRIDGE_READABLE) ready |= Chardev::READABLE;
		if (lx & LX_BRIDGE_WRITABLE) ready |= Chardev::WRITABLE;
		if (lx & LX_BRIDGE_HANGUP)   ready |= Chardev::HANGUP;
		return ready;
	}
};


struct Bcm47765_gnss::Notifier : Thread, Noncopyable
{
	Semaphore _sem { };
	bool volatile _pending { false };

	Android_chardev_server::Server &_server;

	Notifier(Env &env, Android_chardev_server::Server &server)
	:
		Thread(env, "chardev_notify", Thread::Stack_size { 16*1024 }),
		_server(server)
	{ }

	void changed()
	{
		if (_pending) return;
		_pending = true;
		_sem.up();
	}

	void entry() override
	{
		for (;;) {
			_sem.down();
			_pending = false;
			_server.backend_changed();
		}
	}
};


struct Bcm47765_gnss::Main : Noncopyable
{
	Env &_env;

	Heap _heap { _env.ram(), _env.rm() };

	Attached_rom_dataspace _dtb_rom { _env, "dtb" };

	Signal_handler<Main> _signal_handler {
		_env.ep(), *this, &Main::_handle_signal };

	void _handle_signal()
	{
		lx_user_handle_io();
		Lx_kit::env().scheduler.execute();
	}

	Backend _backend { _signal_handler };

	Android_chardev_server::Server _server { _env, _heap, _backend };

	Notifier _notifier { _env, _server };

	Signal_handler<Main> _announce_handler {
		_env.ep(), *this, &Main::_handle_announce };

	void _handle_announce() { _server.announce(); }

	Main(Env &env);
};


static Bcm47765_gnss::Main *_main_ptr;


Bcm47765_gnss::Main::Main(Env &env) : _env(env)
{
	log("--- BCM47765 GNSS driver ---");

	Lx_kit::initialize(_env, _signal_handler);
	_env.exec_static_constructors();

	_notifier.start();

	_main_ptr = this;

	lx_emul_start_kernel(_dtb_rom.local_addr<void>());
}


extern "C" struct lx_bridge_request *genode_bridge_next_request(void)
{
	return _main_ptr->_backend.next_request();
}


extern "C" void genode_bridge_request_done(struct lx_bridge_request *r)
{
	static_cast<Bcm47765_gnss::Request *>(r)->done.wakeup();
}


extern "C" void genode_bridge_changed(void)
{
	_main_ptr->_notifier.changed();
}


extern "C" void genode_bridge_driver_ready(void)
{
	Genode::Signal_transmitter(_main_ptr->_announce_handler).submit();
}


void Component::construct(Genode::Env &env)
{
	static Bcm47765_gnss::Main main(env);
}
