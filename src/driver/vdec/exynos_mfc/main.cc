/*
 * \brief  Video codec driver for the Google Pixel 7 (Samsung MFC)
 * \author Ivan Loskutov
 * \date   2026-12-14
 *
 * The vendor's MFC driver (google_soc_gs port) with the kernel's V4L2 core
 * and videobuf2 serves the Vdec service. The session and the Linux part
 * (lx_user.c) run on the component's entrypoint. The session posts commands
 * for the worker task of the Linux part and wakes it up, the worker reports
 * by events (lx_bridge.h). Buffers are ranges of dataspaces of the client,
 * which the platform driver imports into the codec's address space: the
 * driver passes the device addresses to Linux, nothing is copied.
 *
 * Each session has a decoder context of the Linux part. The context of a
 * session that ended is stopped in the background and then free again, so
 * there are more contexts than sessions.
 */

/*
 * SPDX-License-Identifier: MIT
 */

#include <base/attached_rom_dataspace.h>
#include <base/component.h>
#include <base/heap.h>
#include <base/log.h>
#include <root/component.h>
#include <lx_emul/init.h>
#include <lx_kit/env.h>
#include <lx_kit/init.h>
#include <lx_user/io.h>
#include <vdec_session/vdec_session.h>
#include <lx_bridge.h>

extern "C" void lx_emul_rom_firmware_size(char const *name, unsigned long size);

namespace Exynos_mfc {
	using namespace Genode;
	using Vdec = Vdec_session::Session;
	struct Context;
	struct Contexts;
	struct Session_component;
	struct Root;
	struct Main;

	using Root_component_ = Genode::Root_component<Session_component>;
}


/*
 * The decoder context: what the worker task and the session share
 */
struct Exynos_mfc::Context : Noncopyable
{
	using Result    = Vdec::Result;
	using Buffer_id = Vdec::Buffer_id;

	/* Linux errno values for the worker */
	enum { ERR_PERM = 1, ERR_INVAL = 22, ERR_RANGE = 34 };

	enum { QUEUE_SIZE = 256, MAX_INPUTS = 8 /* as NUM_IN of lx_user.c */ };

	static_assert(Vdec::NO_BUFFER == LX_VDEC_NO_BUFFER);

	enum class Use { FREE, ADDED, INPUT, FRAME_LUMA, FRAME_CHROMA };

	/*
	 * A range of a dataspace of the client. It is imported when the worker
	 * uses it first, not when it is added (see 'genode_vdec_import').
	 */
	struct Buffer
	{
		Use                  use      { Use::FREE };
		Dataspace_capability ds       { };
		addr_t               offset   { 0 };
		size_t               size     { 0 };
		bool                 imported { false };
		addr_t               bus_addr { 0 };
	};

	unsigned const _index;   /* context of the Linux part */

	Signal_context_capability const _wakeup;

	/*
	 * The buffers of a session that ended stay imported until the worker has
	 * stopped the codec
	 */
	enum class State { FREE, OPEN, CLOSING };

	State _state { State::FREE };

	Buffer _buffers[Vdec::MAX_BUFFERS] { };

	lx_vdec_command _commands[QUEUE_SIZE] { };
	unsigned        _commands_first { 0 }, _commands_count { 0 };

	Vdec::Event _events[QUEUE_SIZE] { };
	unsigned    _events_first { 0 }, _events_count { 0 };

	Signal_context_capability _sigh { };

	bool     _started   { false };
	bool     _format    { false };
	bool     _draining  { false };
	bool     _flushing  { false };
	unsigned _inputs    { 0 };
	unsigned _frames    { 0 };
	unsigned _max_frames { 0 };

	Context(unsigned index, Signal_context_capability wakeup)
	: _index(index), _wakeup(wakeup) { }

	bool _post(lx_vdec_command const &c)
	{
		if (_commands_count >= QUEUE_SIZE)
			return false;

		_commands[(_commands_first + _commands_count++) % QUEUE_SIZE] = c;
		lx_vdec_commands_posted(_index);
		Signal_transmitter(_wakeup).submit();
		return true;
	}

	bool next_command(lx_vdec_command &c)
	{
		if (!_commands_count)
			return false;

		c = _commands[_commands_first];
		_commands_first = (_commands_first + 1) % QUEUE_SIZE;
		_commands_count--;
		return true;
	}

	void _unqueue(Buffer_id id)
	{
		if (id >= Vdec::MAX_BUFFERS)
			return;

		Buffer &b = _buffers[id];
		switch (b.use) {
		case Use::INPUT:        _inputs--; break;
		case Use::FRAME_LUMA:   _frames--; break;
		default: break;
		}
		if (b.use != Use::FREE)
			b.use = Use::ADDED;
	}

	void event(lx_vdec_event const &e)
	{
		if (_state != State::OPEN)
			return;

		switch (e.type) {
		case LX_VDEC_FORMAT:
			_format     = true;
			_max_frames = e.max_frames;
			break;
		case LX_VDEC_EOS:
			_draining = false;
			/* fall through */
		case LX_VDEC_INPUT_DONE:
		case LX_VDEC_FRAME:
		case LX_VDEC_ERROR:
			/* a failed operation is over */
			if (e.type == LX_VDEC_ERROR && e.id0 == LX_VDEC_NO_BUFFER)
				_draining = _flushing = false;
			_unqueue(e.id0);
			_unqueue(e.id1);
			break;
		case LX_VDEC_FLUSHED:
			for (Buffer_id id = 0; id < Vdec::MAX_BUFFERS; id++)
				_unqueue(id);
			_draining = _flushing = false;
			break;
		default: break;
		}

		if (_events_count == QUEUE_SIZE) {
			warning("event queue full, event dropped");
			return;
		}

		_events[(_events_first + _events_count++) % QUEUE_SIZE] = {
			.type = Vdec::Event::Type(e.type), .id0 = e.id0, .id1 = e.id1,
			.width = e.width, .height = e.height,
			.stride0 = e.stride0, .stride1 = e.stride1,
			.size0 = e.size0, .size1 = e.size1,
			.min_frames = e.min_frames, .max_frames = e.max_frames,
			.code = e.code, .timestamp_us = e.timestamp_us };

		if (_sigh.valid())
			Signal_transmitter(_sigh).submit();
	}

	Vdec::Event pop_event()
	{
		if (!_events_count)
			return { .type = Vdec::Event::NONE, .id0 = Vdec::NO_BUFFER,
			         .id1 = Vdec::NO_BUFFER, .width = 0, .height = 0, .stride0 = 0, .stride1 = 0, .size0 = 0,
			         .size1 = 0, .min_frames = 0, .max_frames = 0, .code = 0,
			         .timestamp_us = 0 };

		Vdec::Event const e = _events[_events_first];
		_events_first = (_events_first + 1) % QUEUE_SIZE;
		_events_count--;
		return e;
	}

	bool _added(Buffer_id id) const {
		return id < Vdec::MAX_BUFFERS && _buffers[id].use == Use::ADDED; }

	void _drop(Buffer &b)
	{
		if (b.imported)
			Lx_kit::env().dma.release(b.bus_addr);
		b = { };
	}

	/* called by the worker */
	int import(Buffer_id id, unsigned long &bus_addr, unsigned long &size)
	{
		/* the session ended, its codec is stopped without them */
		if (_state != State::OPEN || id >= Vdec::MAX_BUFFERS || _buffers[id].use == Use::FREE)
			return -ERR_INVAL;

		Buffer &b = _buffers[id];

		if (!b.imported) {
			int err = -ERR_PERM;
			Lx_kit::env().dma.import(b.ds, b.offset, b.size).with_result(
				[&] (Dma::Session::Import const &import) {
					if (import.bus_addr + b.size > 1ULL << 32) {
						warning("buffer imported above 4 GiB (",
						        Hex(import.bus_addr), "), the codec cannot reach it");
						Lx_kit::env().dma.release(import.bus_addr);
						err = -ERR_RANGE;
						return;
					}
					b.imported = true;
					b.bus_addr = import.bus_addr;
					err = 0;
				},
				[&] (Dma::Session::Import_error e) {
					if (e == Dma::Session::Import_error::DENIED)
						warning("import denied: is 'dma_import' set in the policy "
						        "of the platform driver?");
					err = e == Dma::Session::Import_error::INVALID ? -ERR_INVAL : -ERR_PERM; });
			if (err)
				return err;
		}

		bus_addr = b.bus_addr;
		size     = b.size;
		return 0;
	}


	/*
	 * Session operations
	 */

	Result start(Vdec::Codec codec, uint32_t input_size)
	{
		if (_started || !input_size)
			return Result::INVALID;

		if (unsigned(codec) > unsigned(Vdec::Codec::VP9))
			return Result::UNSUPPORTED;

		lx_vdec_command c { .op = LX_VDEC_START, .codec = unsigned(codec),
		                    .id = 0, .id1 = 0, .size = input_size,
		                    .timestamp_us = 0 };
		if (!_post(c))
			return Result::NO_BUFFERS;

		_started = true;
		return Result::OK;
	}

	Vdec::Add_result add_buffer(Dataspace_capability ds, addr_t offset, size_t size)
	{
		enum { PAGE_MASK = 4095 };

		if (!ds.valid() || !size || (offset & PAGE_MASK) || (size & PAGE_MASK))
			return { Result::INVALID, 0 };

		Buffer_id id = 0;
		while (id < Vdec::MAX_BUFFERS && _buffers[id].use != Use::FREE) id++;

		if (id == Vdec::MAX_BUFFERS)
			return { Result::NO_BUFFERS, 0 };

		_buffers[id] = { Use::ADDED, ds, offset, size, false, 0 };
		return { Result::OK, id };
	}

	Result queue_input(Buffer_id id, uint32_t bytes, uint64_t timestamp_us)
	{
		if (!_started || _flushing || !_added(id) || !bytes || bytes > _buffers[id].size)
			return Result::INVALID;

		if (_inputs == MAX_INPUTS)
			return Result::NO_BUFFERS;

		lx_vdec_command c { .op = LX_VDEC_QUEUE_INPUT, .codec = 0, .id = id,
		                    .id1 = 0, .size = bytes, .timestamp_us = timestamp_us };
		if (!_post(c))
			return Result::NO_BUFFERS;

		_buffers[id].use = Use::INPUT;
		_inputs++;
		return Result::OK;
	}

	Result queue_frame(Buffer_id luma, Buffer_id chroma)
	{
		if (!_format || _flushing || luma == chroma || !_added(luma) || !_added(chroma))
			return Result::INVALID;

		if (_frames == _max_frames)
			return Result::NO_BUFFERS;

		lx_vdec_command c { .op = LX_VDEC_QUEUE_FRAME, .codec = 0, .id = luma,
		                    .id1 = chroma, .size = 0, .timestamp_us = 0 };
		if (!_post(c))
			return Result::NO_BUFFERS;

		_buffers[luma].use   = Use::FRAME_LUMA;
		_buffers[chroma].use = Use::FRAME_CHROMA;
		_frames++;
		return Result::OK;
	}

	Result drain()
	{
		if (!_started || !_format || _draining || _flushing)
			return Result::INVALID;

		lx_vdec_command c { .op = LX_VDEC_DRAIN, .codec = 0, .id = 0, .id1 = 0, .size = 0,
		                    .timestamp_us = 0 };
		if (!_post(c))
			return Result::NO_BUFFERS;

		_draining = true;
		return Result::OK;
	}

	Result flush()
	{
		if (!_started || _flushing)
			return Result::INVALID;

		lx_vdec_command c { .op = LX_VDEC_FLUSH, .codec = 0, .id = 0, .id1 = 0, .size = 0,
		                    .timestamp_us = 0 };
		if (!_post(c))
			return Result::NO_BUFFERS;

		_flushing = true;
		return Result::OK;
	}

	void open_session()
	{
		_state = State::OPEN;
		_events_first = _events_count = 0;
		_sigh = Signal_context_capability();
		_started = _format = _draining = _flushing = false;
		_inputs = _frames = _max_frames = 0;
	}

	void close_session()
	{
		_state = State::CLOSING;
		_sigh  = Signal_context_capability();

		/* what the worker has not begun is of no use any more */
		_commands_count = 0;
		_post({ .op = LX_VDEC_CLOSE, .codec = 0, .id = 0, .id1 = 0, .size = 0,
		        .timestamp_us = 0 });
	}

	/* the worker stopped the codec */
	void closed()
	{
		for (Buffer &b : _buffers)
			if (b.use != Use::FREE)
				_drop(b);

		_state = State::FREE;
	}
};


struct Exynos_mfc::Session_component : Rpc_object<Vdec>
{
	Env     &_env;
	Context &_ctx;

	Session_component(Env &env, Context &ctx) : _env(env), _ctx(ctx) {
		_ctx.open_session(); }

	/*
	 * The client frees its buffers once the session is closed: wait until
	 * the worker has stopped the codec and the imports are released. The
	 * interrupts and the timer of the Linux part are I/O signals.
	 */
	~Session_component()
	{
		_ctx.close_session();

		for (;;) {
			lx_user_handle_io();
			Lx_kit::env().scheduler.execute();
			if (_ctx._state == Context::State::FREE)
				break;
			_env.ep().wait_and_dispatch_one_io_signal();
		}
	}

	Result start(Vdec::Codec codec, uint32_t input_size) override {
		return _ctx.start(codec, input_size); }

	Add_result add_buffer(Dataspace_capability ds, addr_t offset, size_t size) override {
		return _ctx.add_buffer(ds, offset, size); }

	Result queue_input(Buffer_id id, uint32_t bytes, uint64_t timestamp_us) override {
		return _ctx.queue_input(id, bytes, timestamp_us); }

	Result queue_frame(Buffer_id luma, Buffer_id chroma) override {
		return _ctx.queue_frame(luma, chroma); }

	Result drain() override { return _ctx.drain(); }

	Result flush() override { return _ctx.flush(); }

	void sigh(Signal_context_capability sigh) override { _ctx._sigh = sigh; }

	Event pop_event() override { return _ctx.pop_event(); }
};


struct Exynos_mfc::Contexts : Noncopyable
{
	Constructible<Context> _contexts[LX_VDEC_CONTEXTS] { };

	Contexts(Signal_context_capability wakeup)
	{
		for (unsigned i = 0; i < LX_VDEC_CONTEXTS; i++)
			_contexts[i].construct(i, wakeup);
	}

	Context &context(unsigned i) { return *_contexts[i]; }

	/* a context for a new session, or nullptr */
	Context *unused()
	{
		for (auto &c : _contexts)
			if (c->_state == Context::State::FREE)
				return &*c;
		return nullptr;
	}
};


struct Exynos_mfc::Root : Root_component_
{
	Env      &_env;
	Contexts &_contexts;

	Create_result _create_session(char const *) override
	{
		Context * const ctx = _contexts.unused();
		if (!ctx) {
			warning("no decoder context left for a session");
			return Create_error::DENIED;
		}
		return *new (md_alloc()) Session_component(_env, *ctx);
	}

	Root(Env &env, Allocator &md_alloc, Contexts &contexts)
	:
		Root_component_(&env.ep().rpc_ep(), &md_alloc),
		_env(env), _contexts(contexts)
	{ }
};


struct Exynos_mfc::Main : Noncopyable
{
	Env                   &_env;
	Attached_rom_dataspace _dtb_rom    { _env, "dtb" };
	Attached_rom_dataspace _config_rom { _env, "config" };

	Signal_handler<Main> _signal_handler {
		_env.ep(), *this, &Main::_handle_signal };

	void _handle_signal()
	{
		lx_user_handle_io();
		Lx_kit::env().scheduler.execute();
	}

	Contexts _contexts { _signal_handler };

	Sliced_heap _sliced_heap { _env.ram(), _env.rm() };

	Root _root { _env, _sliced_heap, _contexts };

	void announce() { _env.parent().announce(_env.ep().manage(_root)); }

	Main(Env &env) : _env(env)
	{
		/* exact sizes of firmware images, ROM dataspaces are page-rounded */
		_config_rom.node().for_each_sub_node("firmware", [&] (Node const &node) {
			using Name = String<64>;
			Name          const name = node.attribute_value("name", Name());
			unsigned long const size = node.attribute_value("size", 0UL);
			if (name.valid() && size)
				lx_emul_rom_firmware_size(name.string(), size);
		});

		Lx_kit::initialize(_env, _signal_handler);
		_env.exec_static_constructors();

		lx_emul_start_kernel(_dtb_rom.local_addr<void>());
	}
};


static Exynos_mfc::Main *_main_ptr;


void Component::construct(Genode::Env &env)
{
	static Exynos_mfc::Main main(env);
	_main_ptr = &main;
}


extern "C" int genode_vdec_next_command(unsigned context, struct lx_vdec_command *c)
{
	return _main_ptr->_contexts.context(context).next_command(*c);
}


extern "C" int genode_vdec_import(unsigned context, unsigned id,
                                  unsigned long *bus_addr, unsigned long *size)
{
	return _main_ptr->_contexts.context(context).import(id, *bus_addr, *size);
}


extern "C" void genode_vdec_event(unsigned context, struct lx_vdec_event const *e)
{
	_main_ptr->_contexts.context(context).event(*e);
}


extern "C" void genode_vdec_closed(unsigned context)
{
	_main_ptr->_contexts.context(context).closed();
}


extern "C" void genode_vdec_driver_ready(void)
{
	_main_ptr->announce();
}
