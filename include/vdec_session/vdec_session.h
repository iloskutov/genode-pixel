/*
 * \brief  Vdec session: video decoder with buffers of the client
 * \author Ivan Loskutov
 * \date   2026-12-14
 *
 * A session is one decoder context. The client hands over bitstream
 * buffers and frame buffers, the decoder reads and writes them in place:
 * a buffer is a range of a dataspace of the client, which the server
 * imports into the codec's address space ('add_buffer'). Nothing is copied.
 *
 * All operations return at once, the work is done in the background and
 * reported by events:
 *
 *   start (codec)
 *   add_buffer, queue_input (first access unit)
 *   --> FORMAT: the header of the stream is parsed, the frames have a size
 *   add_buffer, queue_frame, ... (at least 'min_frames' frames)
 *   queue_input, ...   <-- INPUT_DONE
 *   --> FRAME, FRAME, ...
 *   drain
 *   --> EOS
 *
 * To seek, or to go on after EOS, the client calls 'flush' and waits for
 * FLUSHED. The decoder then has none of the buffers, keeps the format, and
 * goes on with a key frame, the header needs no repetition.
 *
 * A bitstream buffer holds one access unit (all NAL units of a picture),
 * which the decoder takes whole. The header (SPS, PPS) may come in a buffer
 * of its own before the first picture. 'queue_input' of a buffer that is queued
 * already, and 'queue_frame' likewise, is refused. The buffer is the
 * client's again with the event that names it.
 *
 * The decoder may read a frame it has output for later pictures: the client
 * does not write to frames. The memory of the buffers stays in use until the
 * session is closed, the client frees it after that. The close returns when
 * the codec has stopped.
 *
 * Frames are NV12 in two planes (luma, interleaved chroma), each in a buffer
 * of its own. The memory is not cached by the server: the server does no
 * cache maintenance, a client uses uncached or write-combined dataspaces
 * (or cleans before 'queue_input' and invalidates after FRAME).
 *
 * The size of a buffer is a multiple of the page size, so is its offset.
 * The device addresses of the buffers lie within the first 4 GiB.
 */

/*
 * SPDX-License-Identifier: MIT
 */

#ifndef _INCLUDE__VDEC_SESSION__VDEC_SESSION_H_
#define _INCLUDE__VDEC_SESSION__VDEC_SESSION_H_

#include <base/rpc_client.h>
#include <base/signal.h>
#include <dataspace/capability.h>
#include <session/session.h>

namespace Vdec_session {

	using namespace Genode;

	struct Session;
	struct Session_client;
}


struct Vdec_session::Session : Genode::Session
{
	static char const *service_name() { return "Vdec"; }

	enum { CAP_QUOTA = 4, RAM_QUOTA = 64*1024 };

	enum { MAX_BUFFERS = 64 };

	enum class Codec : uint32_t { H264, HEVC, VP8, VP9 };

	enum class Result : int32_t {
		OK,
		INVALID,      /* unknown buffer, buffer queued already, wrong state */
		UNSUPPORTED,  /* codec */
		NO_BUFFERS    /* 'MAX_BUFFERS' are added, or all slots of a queue are in use */
	};

	using Buffer_id = uint32_t;

	/* in events that name no buffer, or only one */
	static constexpr Buffer_id NO_BUFFER = ~0u;

	struct Add_result { Result result; Buffer_id id; };

	struct Event
	{
		enum Type : uint32_t {
			NONE,        /* no event, 'pop_event' has returned all */
			INPUT_DONE,  /* bitstream buffer 'id0' is the client's again */
			FORMAT,      /* header parsed, see below */
			FRAME,       /* a decoded frame in display order in 'id0', 'id1' */
			EOS,         /* after 'drain': all frames are out, the frame
			                buffers 'id0', 'id1' (if any) are the client's
			                again, comes once for each unused frame */
			ERROR,       /* 'code' is a negative Linux errno. With buffers in
			                'id0', 'id1': they are the client's again, -EIO
			                stands for a damaged picture, the decoder goes on.
			                Without: an operation failed for good, the client
			                closes the session. */
			FLUSHED      /* after 'flush': all buffers are the client's again */
		};

		Type     type;
		Buffer_id id0, id1;

		/* FORMAT: visible size, stride and size of each plane in bytes */
		uint32_t width, height;
		uint32_t stride0, stride1;
		uint32_t size0, size1;

		/* FORMAT: frames to queue before the decoder starts, and at most */
		uint32_t min_frames, max_frames;

		int32_t  code;

		/* FRAME: the value given with the access unit of the frame */
		uint64_t timestamp_us;
	};

	virtual ~Session() { }

	/**
	 * Open the decoder for a stream
	 *
	 * \param input_size  size of the largest access unit
	 *
	 * The bitstream buffers are at least that large.
	 */
	virtual Result start(Codec, uint32_t input_size) = 0;

	/**
	 * Make a range of a dataspace a buffer of the session
	 *
	 * It is imported at its first use, a failure is reported by ERROR.
	 */
	virtual Add_result add_buffer(Dataspace_capability, addr_t offset, size_t size) = 0;

	/**
	 * Decode the access unit in a buffer, 'bytes' of it
	 *
	 * \param timestamp_us  returned with the frame, which tells the client
	 *                      the access unit it stems from (below 2^53, as
	 *                      the decoder counts nanoseconds in 63 bits)
	 */
	virtual Result queue_input(Buffer_id, uint32_t bytes, uint64_t timestamp_us) = 0;

	/**
	 * Offer buffers for a frame, luma and chroma
	 */
	virtual Result queue_frame(Buffer_id luma, Buffer_id chroma) = 0;

	/**
	 * Output all frames the decoder holds back, EOS follows the last
	 */
	virtual Result drain() = 0;

	/**
	 * Drop all queued buffers and the frames the decoder holds back
	 *
	 * Nothing can be queued until the event FLUSHED. Frames reported before
	 * it are valid.
	 */
	virtual Result flush() = 0;

	/**
	 * Signal on events
	 */
	virtual void sigh(Signal_context_capability) = 0;

	/**
	 * Take the oldest event, or one of type NONE
	 */
	virtual Event pop_event() = 0;

	GENODE_RPC(Rpc_start, Result, start, Codec, uint32_t);
	GENODE_RPC(Rpc_add_buffer, Add_result, add_buffer, Dataspace_capability,
	           addr_t, size_t);
	GENODE_RPC(Rpc_queue_input, Result, queue_input, Buffer_id, uint32_t, uint64_t);
	GENODE_RPC(Rpc_queue_frame, Result, queue_frame, Buffer_id, Buffer_id);
	GENODE_RPC(Rpc_drain, Result, drain);
	GENODE_RPC(Rpc_flush, Result, flush);
	GENODE_RPC(Rpc_sigh, void, sigh, Signal_context_capability);
	GENODE_RPC(Rpc_pop_event, Event, pop_event);

	GENODE_RPC_INTERFACE(Rpc_start, Rpc_add_buffer, Rpc_queue_input,
	                     Rpc_queue_frame, Rpc_drain, Rpc_flush, Rpc_sigh,
	                     Rpc_pop_event);
};


struct Vdec_session::Session_client : Rpc_client<Session>
{
	explicit Session_client(Capability<Session> cap) : Rpc_client<Session>(cap) { }

	Result start(Codec codec, uint32_t input_size) override {
		return call<Rpc_start>(codec, input_size); }

	Add_result add_buffer(Dataspace_capability ds, addr_t offset, size_t size) override {
		return call<Rpc_add_buffer>(ds, offset, size); }

	Result queue_input(Buffer_id id, uint32_t bytes, uint64_t timestamp_us) override {
		return call<Rpc_queue_input>(id, bytes, timestamp_us); }

	Result queue_frame(Buffer_id luma, Buffer_id chroma) override {
		return call<Rpc_queue_frame>(luma, chroma); }

	Result drain() override { return call<Rpc_drain>(); }

	Result flush() override { return call<Rpc_flush>(); }

	void sigh(Signal_context_capability sigh) override { call<Rpc_sigh>(sigh); }

	Event pop_event() override { return call<Rpc_pop_event>(); }
};

#endif /* _INCLUDE__VDEC_SESSION__VDEC_SESSION_H_ */
