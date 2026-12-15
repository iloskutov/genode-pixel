/*
 * \brief  Genode side of the channel nodes: the Android_chardev service
 * \date   2026-12-15
 *
 * Each session is an open file of its node (acd.c). The policy of a client
 * names the nodes it may open:
 *
 * ! + policy | label_prefix: sensors
 * !   + node | prefix: acd-com.google.usf
 */

/*
 * SPDX-License-Identifier: MIT
 */

#include <base/heap.h>
#include <base/mutex.h>
#include <base/semaphore.h>
#include <base/thread.h>
#include <android_chardev_server/server.h>
#include <lx_kit/env.h>

#include "acd.h"

namespace Pixel_aoc {
	using namespace Genode;
	struct Acd_request;
	struct Acd_backend;
	struct Acd_notifier;
	struct Acd;
	using Chardev = Android_chardev_session::Session;
}


struct Pixel_aoc::Acd_request : pixel_aoc_acd_request
{
	Blockade done { };

	Acd_request(pixel_aoc_acd_op op, char const *name, void *file, void *buf,
	            unsigned long len, unsigned long out_cap = 0,
	            unsigned long cmd = 0, unsigned long arg = 0)
	:
		pixel_aoc_acd_request { op, name, file, buf, len, out_cap, cmd, arg,
		                        0, 0, nullptr }
	{ }
};


struct Pixel_aoc::Acd_backend : Android_chardev_server::Backend, Noncopyable
{
	Signal_context_capability const _wakeup;

	Mutex        _queue_mutex { };
	Acd_request *_head { nullptr }, *_tail { nullptr };

	Acd_backend(Acd_backend const &) = delete;
	Acd_backend &operator = (Acd_backend const &) = delete;

	Acd_backend(Signal_context_capability wakeup) : _wakeup(wakeup) { }

	void _execute(Acd_request &r)
	{
		{
			Mutex::Guard guard(_queue_mutex);
			if (_tail) _tail->next = &r; else _head = &r;
			_tail = &r;
		}
		Signal_transmitter(_wakeup).submit();
		r.done.block();
	}

	Acd_request *next_request()
	{
		Mutex::Guard guard(_queue_mutex);
		Acd_request * const r = _head;
		if (r) {
			_head = static_cast<Acd_request *>(r->next);
			if (!_head) _tail = nullptr;
		}
		return r;
	}

	static Chardev::Io_result _io_result(Acd_request const &r)
	{
		if (r.would_block) return { Chardev::WOULD_BLOCK, 0, 0 };
		if (r.result < 0)  return { Chardev::ERROR, int32_t(-r.result), 0 };
		return { Chardev::OK, 0, uint32_t(r.result) };
	}

	bool open(File &file) override
	{
		Acd_request r { PIXEL_AOC_ACD_OPEN, file.node.string(), nullptr, nullptr, 0 };
		_execute(r);
		if (r.result < 0) {
			if (r.result != -2 /* ENOENT */)
				error(file.node, ": open failed: ", r.result);
			return false;
		}
		file.data = r.file;
		return true;
	}

	void close(File &file) override
	{
		if (!file.data)
			return;

		Acd_request r { PIXEL_AOC_ACD_CLOSE, nullptr, file.data, nullptr, 0 };
		_execute(r);
		file.data = nullptr;
	}

	Chardev::Io_result read(File &file, uint8_t *buf, size_t max) override
	{
		Acd_request r { PIXEL_AOC_ACD_READ, nullptr, file.data, buf, max };
		_execute(r);
		return _io_result(r);
	}

	Chardev::Io_result write(File &file, uint8_t const *buf, size_t len) override
	{
		Acd_request r { PIXEL_AOC_ACD_WRITE, nullptr, file.data,
		                const_cast<uint8_t *>(buf), len };
		_execute(r);
		return _io_result(r);
	}

	Chardev::Ioctl_result ioctl(File &file, unsigned long cmd, unsigned long arg,
	                            uint8_t *buf, size_t in_len, size_t out_cap) override
	{
		Acd_request r { PIXEL_AOC_ACD_IOCTL, nullptr, file.data, buf, in_len,
		                out_cap, cmd, arg };
		_execute(r);

		if (r.result < 0) return { Chardev::ERROR, int32_t(-r.result), 0, 0 };
		return { Chardev::OK, 0, r.result, uint32_t(out_cap) };
	}

	uint32_t ready(File &file) override
	{
		if (!file.data)
			return 0;

		unsigned const lx = pixel_aoc_acd_ready(file.data);
		uint32_t ready = 0;
		if (lx & PIXEL_AOC_ACD_READABLE) ready |= Chardev::READABLE;
		if (lx & PIXEL_AOC_ACD_WRITABLE) ready |= Chardev::WRITABLE;
		if (lx & PIXEL_AOC_ACD_HANGUP)   ready |= Chardev::HANGUP;
		return ready;
	}
};


/**
 * Passes the changes of the readiness to the server from a thread of its
 * own, the server is not to be called from inside a backend call
 */
struct Pixel_aoc::Acd_notifier : Thread, Noncopyable
{
	Semaphore _sem { };
	bool volatile _pending { false };

	Android_chardev_server::Server &_server;

	Acd_notifier(Env &env, Android_chardev_server::Server &server)
	:
		Thread(env, "acd_notify", Thread::Stack_size { 16*1024 }),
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


struct Pixel_aoc::Acd : Noncopyable
{
	Env &_env;

	Heap _heap { _env.ram(), _env.rm() };

	Signal_handler<Acd> _io_handler { _env.ep(), *this, &Acd::_handle_io };

	void _handle_io()
	{
		pixel_aoc_acd_handle_io();
		Lx_kit::env().scheduler.execute();
	}

	Acd_backend _backend { _io_handler };

	Android_chardev_server::Server _server { _env, _heap, _backend };

	Acd_notifier _notifier { _env, _server };

	Acd(Env &env) : _env(env) { _notifier.start(); }
};


static Pixel_aoc::Acd *_acd;


extern "C" void pixel_aoc_acd_init(Genode::Env &env)
{
	static Pixel_aoc::Acd acd(env);
	_acd = &acd;
}


extern "C" struct pixel_aoc_acd_request *pixel_aoc_acd_next_request(void)
{
	return _acd->_backend.next_request();
}


extern "C" void pixel_aoc_acd_request_done(struct pixel_aoc_acd_request *r)
{
	static_cast<Pixel_aoc::Acd_request *>(r)->done.wakeup();
}


extern "C" void pixel_aoc_acd_changed(void)
{
	_acd->_notifier.changed();
}


extern "C" void pixel_aoc_acd_announce(void)
{
	_acd->_server.announce();
}
