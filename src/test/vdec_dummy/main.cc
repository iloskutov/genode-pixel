/*
 * \brief  Vdec service without a codec, for the test of its clients in Qemu
 * \author Ivan Loskutov
 * \date   2026-12-28
 *
 * Follows the protocol of the driver with a stream known beforehand: the ROM
 * "stream" has the bitstream, "frames" its decoded frames (NV12, 'width' x
 * 'height' of the config), one for each access unit and in this order. The
 * planes have padding at the end of each row. The input is compared with the
 * stream, the result is logged at the end of the stream (EOS).
 *
 * As a codec, it needs 'MIN_FRAMES' frame buffers to start, and holds back
 * 'DELAY' frames until the client drains it.
 */

/*
 * SPDX-License-Identifier: MIT
 */

#include <base/attached_dataspace.h>
#include <base/attached_rom_dataspace.h>
#include <base/component.h>
#include <base/heap.h>
#include <base/session_object.h>
#include <cpu/cache.h>
#include <root/component.h>
#include <vdec_session/vdec_session.h>

namespace Vdec_dummy {
	using namespace Genode;
	using Vdec = Vdec_session::Session;
	struct Stream;
	template <typename, unsigned> struct Ring;
	struct Session_component;
	struct Root;
	struct Main;
}


struct Vdec_dummy::Stream
{
	Attached_rom_dataspace stream, frames, config;

	uint32_t const width  = config.node().attribute_value("width",  0u),
	               height = config.node().attribute_value("height", 0u);

	size_t const frame_size = width*height*3/2;

	Stream(Env &env) : stream(env, "stream"), frames(env, "frames"), config(env, "config") { }
};


template <typename T, unsigned MAX>
struct Vdec_dummy::Ring
{
	T        _items[MAX] { };
	unsigned _first = 0, count = 0;

	bool full() const { return count == MAX; }

	void add(T const &item) { if (!full()) _items[(_first + count++) % MAX] = item; }

	T take()
	{
		T const item = _items[_first];
		_first = (_first + 1) % MAX;
		count--;
		return item;
	}

	void clear() { count = 0; }
};


struct Vdec_dummy::Session_component : Rpc_object<Vdec>
{
	enum { MAX_INPUTS = 8, MIN_FRAMES = 4, DELAY = 2 };

	struct Buffer
	{
		Constructible<Attached_dataspace> ds { };

		addr_t offset = 0;
		size_t size   = 0;
		bool   queued = false;

		char *addr() { return ds->local_addr<char>() + offset; }
	};

	struct Input { Buffer_id id; uint32_t bytes; uint64_t timestamp_us; };
	struct Frame { Buffer_id luma, chroma; uint64_t timestamp_us; };

	Env          &_env;
	Stream const &_stream;

	Buffer _buffers[MAX_BUFFERS] { };

	Ring<Input, MAX_INPUTS>  _inputs { };
	Ring<Frame, MAX_BUFFERS> _frames { }, _held { };
	Ring<Event, 256>         _events { };

	Signal_context_capability _sigh { };

	bool     _started = false, _format = false, _drain = false, _flushing = false;
	unsigned _unit    = 0;   /* next access unit */
	size_t   _offset  = 0;   /* of it in the stream */
	bool     _differs = false;

	uint32_t const _stride = (_stream.width + 64 + 63) & ~63u;

	Session_component(Env &env, Stream const &stream) : _env(env), _stream(stream) { }

	Buffer *_buffer(Buffer_id id) {
		return id < MAX_BUFFERS && _buffers[id].ds.constructed() ? &_buffers[id] : nullptr; }

	void _submit(Event const &e)
	{
		if (_events.full()) error("event lost");
		_events.add(e);
		if (_sigh.valid()) Signal_transmitter(_sigh).submit();
	}

	void _submit(Event::Type type, Buffer_id id0, Buffer_id id1, uint64_t timestamp_us = 0)
	{
		Event e { };
		e.type = type; e.id0 = id0; e.id1 = id1; e.timestamp_us = timestamp_us;
		_submit(e);
	}

	void _submit_format()
	{
		Event e { };
		e.type       = Event::FORMAT;
		e.width      = _stream.width;
		e.height     = _stream.height;
		e.stride0    = e.stride1 = _stride;
		e.size0      = _stride*e.height;
		e.size1      = _stride*(e.height/2);
		e.min_frames = MIN_FRAMES;
		e.max_frames = MIN_FRAMES + 4;
		_submit(e);
	}

	void _check(Input const &input)
	{
		size_t const total = _stream.stream.size();

		if (_offset + input.bytes > total
		 || memcmp(_buffers[input.id].addr(), _stream.stream.local_addr<char>() + _offset,
		           input.bytes))
			_differs = true;

		_offset += input.bytes;
	}

	void _draw(Frame const &frame)
	{
		size_t const w = _stream.width, h = _stream.height,
		             n = _stream.frames.size()/_stream.frame_size;

		char const * const src = _stream.frames.local_addr<char const>()
		                       + (_unit % n)*_stream.frame_size;

		auto plane = [&] (Buffer &b, char const *from, size_t rows) {
			for (size_t y = 0; y < rows; y++)
				memcpy(b.addr() + y*_stride, from + y*w, w);
			cache_clean_invalidate_data((addr_t)b.addr(), rows*_stride);
		};
		plane(_buffers[frame.luma],   src,       h);
		plane(_buffers[frame.chroma], src + w*h, h/2);
	}

	void _output()
	{
		Frame const f = _held.take();
		_buffers[f.luma].queued = _buffers[f.chroma].queued = false;
		_submit(Event::FRAME, f.luma, f.chroma, f.timestamp_us);
	}

	void _decode()
	{
		if (_inputs.count && !_format) {
			_format = true;
			_submit_format();
		}

		_started |= _frames.count >= MIN_FRAMES;

		while (_started && _inputs.count && _frames.count) {

			Input const input = _inputs.take();
			Frame       frame = _frames.take();

			_check(input);
			_draw(frame);
			_unit++;

			_buffers[input.id].queued = false;
			_submit(Event::INPUT_DONE, input.id, NO_BUFFER);

			frame.timestamp_us = input.timestamp_us;
			_held.add(frame);
			if (_held.count > DELAY) _output();
		}

		if (_drain && !_inputs.count) {
			while (_held.count) _output();
			_drain = false;
			_submit(Event::EOS, NO_BUFFER, NO_BUFFER);
			log("end of stream: ", _unit, " access units, input ",
			    _differs || !_unit ? "differs from" : "matches", " the stream");
		}
	}


	/********************
	 ** Vdec interface **
	 ********************/

	Result start(Codec, uint32_t) override { return Result::OK; }

	Add_result add_buffer(Dataspace_capability ds, addr_t offset, size_t size) override
	{
		for (Buffer_id id = 0; id < MAX_BUFFERS; id++) {
			Buffer &b = _buffers[id];
			if (b.ds.constructed()) continue;

			b.ds.construct(_env.rm(), ds);
			b.offset = offset;
			b.size   = size;
			b.queued = false;
			if (offset <= b.ds->size() && size <= b.ds->size() - offset)
				return { Result::OK, id };

			b.ds.destruct();
			return { Result::INVALID, 0 };
		}
		return { Result::NO_BUFFERS, 0 };
	}

	Result queue_input(Buffer_id id, uint32_t bytes, uint64_t timestamp_us) override
	{
		Buffer * const b = _buffer(id);
		if (!b || b->queued || !bytes || bytes > b->size || _flushing) return Result::INVALID;
		if (_inputs.full()) return Result::NO_BUFFERS;

		b->queued = true;
		_inputs.add({ id, bytes, timestamp_us });
		_decode();
		return Result::OK;
	}

	Result queue_frame(Buffer_id luma, Buffer_id chroma) override
	{
		Buffer * const l = _buffer(luma), * const c = _buffer(chroma);
		if (!l || !c || l == c || l->queued || c->queued || _flushing || !_format
		 || l->size < _stride*_stream.height || c->size < _stride*_stream.height/2)
			return Result::INVALID;

		l->queued = c->queued = true;
		_frames.add({ luma, chroma, 0 });
		_decode();
		return Result::OK;
	}

	Result drain() override
	{
		if (!_format || _flushing) return Result::INVALID;
		_drain = true;
		_decode();
		return Result::OK;
	}

	Result flush() override
	{
		if (_flushing) return Result::INVALID;
		for (Buffer &b : _buffers) b.queued = false;
		_inputs.clear();
		_frames.clear();
		_held.clear();
		_started = _drain = _differs = false;
		_unit    = 0;
		_offset  = 0;
		_flushing = true;
		_submit(Event::FLUSHED, NO_BUFFER, NO_BUFFER);
		return Result::OK;
	}

	void sigh(Signal_context_capability sigh) override { _sigh = sigh; }

	Event pop_event() override
	{
		if (!_events.count) return Event { };
		Event const e = _events.take();
		if (e.type == Event::FLUSHED) _flushing = false;
		return e;
	}
};


struct Vdec_dummy::Root : Root_component<Session_component>
{
	Env    &_env;
	Stream &_stream;

	Create_result _create_session(char const *) override
	{
		return *new (md_alloc()) Session_component(_env, _stream);
	}

	Root(Env &env, Allocator &alloc, Stream &stream)
	: Root_component<Session_component>(env.ep(), alloc), _env(env), _stream(stream) { }
};


struct Vdec_dummy::Main
{
	Env   &_env;
	Heap   _heap   { _env.ram(), _env.rm() };
	Stream _stream { _env };
	Root   _root   { _env, _heap, _stream };

	Main(Env &env) : _env(env)
	{
		if (!_stream.frame_size) {
			error("no size in the config");
			return;
		}
		_env.parent().announce(_env.ep().manage(_root));
	}
};


void Component::construct(Genode::Env &env) { static Vdec_dummy::Main main(env); }
