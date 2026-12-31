/*
 * \brief  Test of the Vdec service: decode streams of several codecs
 * \author Ivan Loskutov
 * \date   2026-12-14
 *
 * Decodes the streams of the config, one after the other, each in a session
 * of its own, then those with 'concurrent: yes' anew, all at the same time.
 * A stream consists of three ROMs made by make_stream.py: "x.stream" has the
 * access units, "x.units" the size and the timestamp of each, and "x.frames"
 * the expected CRC-32 and timestamp of each frame in display order. A frame's
 * CRC covers its visible bytes as NV12: the luma rows, then the rows of the
 * chroma plane, as zlib's crc32. The buffers are memory of this component,
 * which the codec reads and writes in place.
 *
 * With 'flush_at' N, the test does what Android does: the first 'header'
 * bytes (SPS, PPS) come in a buffer of their own, and after N frames the
 * decoder is flushed and decodes the stream anew from its key frame, without
 * the header.
 *
 * Logs "vdec test: PASS" when all streams are decoded as expected.
 */

/*
 * SPDX-License-Identifier: MIT
 */

#include <base/attached_ram_dataspace.h>
#include <base/attached_rom_dataspace.h>
#include <base/component.h>
#include <base/heap.h>
#include <cpu/cache.h>
#include <util/construct_at.h>
#include <vdec_session/connection.h>

namespace Test_vdec {
	using namespace Genode;
	using Vdec = Vdec_session::Session;
	using Name = String<64>;
	struct Pairs;
	struct Round;
	struct Main;
}


/*
 * ROM with two decimal values per line
 */
struct Test_vdec::Pairs : Noncopyable
{
	enum { MAX = 1024 };

	struct { uint64_t first, second; } values[MAX] { };

	unsigned count { 0 };

	Pairs(Env &env, Name const &name)
	{
		Attached_rom_dataspace rom { env, name.string() };

		char const *       p   = rom.local_addr<char const>();
		char const * const end = p + rom.size();

		auto number = [&] {
			uint64_t v = 0;
			for (; p < end && *p >= '0' && *p <= '9'; p++)
				v = v*10 + uint64_t(*p - '0');
			p++;   /* the blank or the newline */
			return v;
		};

		while (count < MAX && p < end && *p >= '0' && *p <= '9') {
			values[count].first  = number();
			values[count].second = number();
			count++;
		}
	}
};


struct Test_vdec::Round : Noncopyable
{
	enum { NUM_INPUTS = 4, MIN_INPUT_SIZE = 256*1024, MAX_FRAMES = 32 };

	struct Params
	{
		Name        name;
		Vdec::Codec codec;
		size_t      header;
		unsigned    flush_at;
		bool        concurrent;
	};

	Env &_env;

	Params const _params;

	Signal_context_capability const _finished_sigh;

	Attached_rom_dataspace _stream_rom { _env, Name(_params.name, ".stream").string() };

	Pairs const _units    { _env, Name(_params.name, ".units")  };
	Pairs const _expected { _env, Name(_params.name, ".frames") };

	/* the next access unit */
	unsigned _unit { 0 };
	size_t   _pos  { 0 };

	bool _flushing { false };
	bool _flushed  { false };

	size_t _max_unit() const
	{
		size_t result = MIN_INPUT_SIZE;
		for (unsigned i = 0; i < _units.count; i++)
			result = max(result, (size_t)_units.values[i].first);
		return _round(result);
	}

	size_t const _input_size { _max_unit() };

	Signal_handler<Round> _handler { _env.ep(), *this, &Round::_handle_events };

	struct Input
	{
		Attached_ram_dataspace ds;
		Vdec::Buffer_id        id { };
		bool                   busy { false };

		Input(Env &env, size_t size)
		: ds(env.ram(), env.rm(), size, Cache::WRITE_COMBINED) { }
	};

	Constructible<Input> _inputs[NUM_INPUTS] { };

	/*
	 * Cached, as reading uncached memory is more than ten times as slow. The
	 * CPU only reads the frames: no line is dirty after the first cleaning,
	 * and what the cache holds is dropped once a new frame is there.
	 */
	struct Frame
	{
		Attached_ram_dataspace luma, chroma;
		Vdec::Buffer_id        luma_id { }, chroma_id { };

		Frame(Env &env, size_t luma_size, size_t chroma_size)
		:
			luma  (env.ram(), env.rm(), luma_size),
			chroma(env.ram(), env.rm(), chroma_size)
		{
			_for_each_plane([&] (addr_t base, size_t size) {
				cache_clean_invalidate_data(base, size); });
		}

		void _for_each_plane(auto const &fn)
		{
			fn((addr_t)luma.local_addr<void>(),   luma.size());
			fn((addr_t)chroma.local_addr<void>(), chroma.size());
		}

		void invalidate()
		{
			_for_each_plane([&] (addr_t base, size_t size) {
				cache_invalidate_data(base, size); });
		}
	};

	Constructible<Frame> _frames[MAX_FRAMES] { };
	unsigned _num_frames { 0 };

	/* closed before the buffers above are freed */
	Vdec_session::Connection _vdec { _env };

	Vdec::Event _format { };
	bool        _have_format { false };
	bool        _drained     { false };
	bool        _failed      { false };
	bool        _done        { false };
	unsigned    _decoded     { 0 };
	unsigned    _mismatches  { 0 };
	unsigned    _wrong_times { 0 };

	/* zlib's crc32 by the instructions of the CPU */
	static uint32_t _crc(uint32_t crc, uint8_t const *p, size_t n)
	{
		for (; n >= 8; n -= 8, p += 8)
			asm (".arch_extension crc\n crc32x %w0, %w0, %x1"
			     : "+r" (crc) : "r" (*(uint64_t const *)p));
		for (; n; n--, p++)
			asm (".arch_extension crc\n crc32b %w0, %w0, %w1"
			     : "+r" (crc) : "r" (*p));
		return crc;
	}

	static size_t _round(size_t size) { return (size + 4095) & ~size_t(4095); }

	bool ok { false };

	void _finish(bool result)
	{
		if (_done) return;
		_done = true;
		ok = result;

		log("vdec test: ", _params.name, ": ", _decoded, " of ", _expected.count,
		    " frames decoded, ", _mismatches, " mismatches, ",
		    _wrong_times, " wrong timestamps", _flushed ? ", flushed" : "");
		Signal_transmitter(_finished_sigh).submit();
	}

	void _fail(char const *what, int code = 0)
	{
		error("vdec test: ", _params.name, ": ", what, " (", code, ")");
		_failed = true;
		_finish(false);
	}

	bool _add(Attached_ram_dataspace &ds, size_t size, Vdec::Buffer_id &id)
	{
		Vdec::Add_result const r = _vdec.add_buffer(ds.cap(), 0, size);
		id = r.id;
		return r.result == Vdec::Result::OK;
	}

	bool _exhausted() const { return _unit == _units.count; }

	void _queue_unit(Input &in)
	{
		size_t const size = (size_t)_units.values[_unit].first;

		/* the first one without the header, if that went ahead */
		size_t const skip = _unit == 0 && _params.flush_at ? _params.header : 0;

		_queue_input(in, _pos + skip, size - skip, _units.values[_unit].second);
		_pos += size;
		_unit++;
	}

	void _queue_input(Input &in, size_t pos, size_t size, uint64_t timestamp_us)
	{
		if (pos + size > _stream_rom.size() || size > _input_size) {
			_fail("invalid access unit");
			return;
		}
		memcpy(in.ds.local_addr<void>(), _stream_rom.local_addr<char const>() + pos, size);
		in.busy = true;
		if (_vdec.queue_input(in.id, (uint32_t)size, timestamp_us) != Vdec::Result::OK)
			_fail("queue_input refused");
	}

	/* feed the bitstream, and end it with its last access unit */
	void _feed()
	{
		/* the first access unit is in, the rest follows the format */
		if (!_have_format || _flushing)
			return;

		for (auto &in : _inputs)
			if (in.constructed() && !in->busy && !_exhausted() && !_failed)
				_queue_unit(*in);

		if (_exhausted() && !_drained && !_failed) {
			_drained = true;
			if (_vdec.drain() != Vdec::Result::OK)
				_fail("drain refused");
		}
	}

	void _handle_format(Vdec::Event const &e)
	{
		log("vdec test: ", _params.name, ": ", e.width, "x", e.height, ", strides ", e.stride0, " ",
		    e.stride1, ", plane sizes ", e.size0, " ", e.size1,
		    ", frames: at least ", e.min_frames, ", at most ", e.max_frames);

		_format      = e;
		_have_format = true;
		_num_frames  = min((unsigned)MAX_FRAMES, e.max_frames);

		for (unsigned i = 0; i < _num_frames; i++) {
			_frames[i].construct(_env, _round(e.size0), _round(e.size1));
			Frame &f = *_frames[i];
			if (!_add(f.luma, _round(e.size0), f.luma_id) ||
			    !_add(f.chroma, _round(e.size1), f.chroma_id)) {
				_fail("add_buffer of a frame refused");
				return;
			}
		}

		_queue_first_frames();
		_feed();
	}

	/* the decoder starts with 'min_frames', the others stay with us */
	void _queue_first_frames()
	{
		for (unsigned i = 0; i < _format.min_frames && i < _num_frames; i++)
			if (_vdec.queue_frame(_frames[i]->luma_id, _frames[i]->chroma_id)
			    != Vdec::Result::OK)
				_fail("queue_frame refused");
	}

	/* all buffers are ours again: start anew at the key frame */
	void _handle_flushed()
	{
		log("vdec test: ", _params.name, ": flushed after ", _decoded, " frames");

		for (auto &in : _inputs)
			if (in.constructed())
				in->busy = false;

		_flushing = false;
		_flushed  = true;
		_drained  = false;
		_decoded  = 0;
		_unit     = 0;
		_pos      = 0;

		_queue_first_frames();
		_feed();
	}

	Frame *_frame_of(Vdec::Buffer_id luma_id)
	{
		for (unsigned i = 0; i < _num_frames; i++)
			if (_frames[i].constructed() && _frames[i]->luma_id == luma_id)
				return &*_frames[i];
		return nullptr;
	}

	void _handle_frame(Vdec::Event const &e)
	{
		/* completed before the flush took effect */
		if (_flushing) return;

		Frame * const f = _frame_of(e.id0);
		if (!f) { _fail("unknown frame"); return; }

		f->invalidate();

		uint32_t crc = ~0u;
		uint8_t const *luma   = f->luma.local_addr<uint8_t>();
		uint8_t const *chroma = f->chroma.local_addr<uint8_t>();
		for (unsigned y = 0; y < _format.height; y++)
			crc = _crc(crc, luma + y*_format.stride0, _format.width);
		for (unsigned y = 0; y < _format.height/2; y++)
			crc = _crc(crc, chroma + y*_format.stride1, _format.width);
		crc = ~crc;

		bool const known = _decoded < _expected.count;
		bool const ok      = known && crc == _expected.values[_decoded].first;
		bool const time_ok = known && e.timestamp_us == _expected.values[_decoded].second;

		if (!ok)      _mismatches++;
		if (!time_ok) _wrong_times++;

		if (!ok || !time_ok)
			log("vdec test: ", _params.name, ": frame ", _decoded,
			    ok ? "" : " MISMATCH", ", timestamp ", e.timestamp_us,
			    time_ok ? "" : " WRONG");
		_decoded++;

		if (_params.flush_at && !_flushed && _decoded == _params.flush_at) {
			_flushing = true;
			if (_vdec.flush() != Vdec::Result::OK)
				_fail("flush refused");
			return;
		}

		/* the frame is free again */
		if (_vdec.queue_frame(f->luma_id, f->chroma_id) != Vdec::Result::OK)
			_fail("queue_frame refused");
	}

	void _handle_events()
	{
		for (;;) {
			Vdec::Event const e = _vdec.pop_event();
			if (e.type == Vdec::Event::NONE)
				break;

			switch (e.type) {

			case Vdec::Event::INPUT_DONE:
				for (auto &in : _inputs)
					if (in.constructed() && in->id == e.id0)
						in->busy = false;
				_feed();
				break;

			case Vdec::Event::FORMAT: _handle_format(e); break;
			case Vdec::Event::FRAME:  _handle_frame(e);  break;

			case Vdec::Event::FLUSHED: _handle_flushed(); break;

			case Vdec::Event::EOS:
				if (_flushing) break;
				_finish(!_failed && _decoded == _expected.count && _decoded
				        && !_mismatches && !_wrong_times
				        && _flushed == (_params.flush_at != 0));
				break;

			case Vdec::Event::ERROR:
				_fail("the decoder reports an error", e.code);
				break;

			default: break;
			}
		}
	}

	Round(Env &env, Signal_context_capability finished, Params const &params)
	:
		_env(env), _params(params), _finished_sigh(finished)
	{
		log("vdec test: ", _params.name, ": ", _units.count, " access units, ",
		    _expected.count, " frames expected");

		_vdec.sigh(_handler);

		if (_vdec.start(_params.codec, (uint32_t)_input_size) != Vdec::Result::OK) {
			_fail("start refused");
			return;
		}

		for (auto &in : _inputs) {
			in.construct(_env, _input_size);
			if (!_add(in->ds, _input_size, in->id)) {
				_fail("add_buffer of a bitstream buffer refused");
				return;
			}
		}

		/* the header gives the format, alone or with the first picture */
		if (_params.flush_at && _params.header)
			_queue_input(*_inputs[0], 0, _params.header, 0);
		else
			_queue_unit(*_inputs[0]);
	}

	bool done() const { return _done; }
};


struct Test_vdec::Main
{
	enum { MAX_STREAMS = 16 };

	Env &_env;

	Attached_rom_dataspace _config { _env, "config" };

	Constructible<Round::Params> _streams[MAX_STREAMS] { };

	unsigned _num_streams { 0 };
	unsigned _next        { 0 };
	bool     _all_ok      { true };

	Signal_handler<Main> _finished_handler {
		_env.ep(), *this, &Main::_handle_finished };

	/* one after the other in the first element, or the concurrent ones */
	Constructible<Round> _rounds[MAX_STREAMS] { };

	void _start_next()
	{
		_rounds[0].construct(_env, _finished_handler, *_streams[_next]);
		_next++;
	}

	bool _start_concurrent()
	{
		unsigned count = 0;
		for (unsigned i = 0; i < _num_streams; i++)
			if (_streams[i]->concurrent) {
				_rounds[i].construct(_env, _finished_handler, *_streams[i]);
				count++;
			}
		return count > 0;
	}

	void _handle_finished()
	{
		for (auto const &round : _rounds)
			if (round.constructed() && !round->done())
				return;

		bool any = false;
		for (auto &round : _rounds)
			if (round.constructed()) {
				_all_ok &= round->ok;
				round.destruct();
				any = true;
			}

		/* a second signal of rounds that finished together */
		if (!any)
			return;

		if (_next < _num_streams) {
			_start_next();
			return;
		}

		if (_next == _num_streams) {
			_next++;
			log("vdec test: concurrent sessions");
			if (_start_concurrent())
				return;
		}

		log("vdec test: ", _all_ok ? "PASS" : "FAIL");
	}

	static Vdec::Codec _codec(Node const &node)
	{
		Name const name = node.attribute_value("codec", Name());

		return name == "hevc" ? Vdec::Codec::HEVC
		     : name == "vp8"  ? Vdec::Codec::VP8
		     : name == "vp9"  ? Vdec::Codec::VP9
		     :                  Vdec::Codec::H264;
	}

	Main(Env &env) : _env(env)
	{
		_config.node().for_each_sub_node("stream", [&] (Node const &node) {
			if (_num_streams < MAX_STREAMS)
				_streams[_num_streams++].construct(Round::Params {
					.name       = node.attribute_value("name", Name()),
					.codec      = _codec(node),
					.header     = node.attribute_value("header", 0UL),
					.flush_at   = node.attribute_value("flush_at", 0U),
					.concurrent = node.attribute_value("concurrent", false) }); });

		if (!_num_streams) {
			error("vdec test: no stream in the config");
			return;
		}
		_start_next();
	}
};


void Component::construct(Genode::Env &env) { static Test_vdec::Main main(env); }
