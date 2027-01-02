/*
 * \brief  Test that the clients of the GPU driver pay for their GPU memory
 *
 * Opens a Gpu session, creates buffer objects, cached and uncached in turn,
 * and a tiler heap, closes the session, several times. The RAM quota of the
 * component must drop by the size of the objects while they exist, and must
 * be back once the session is closed. Several instances run at the same
 * time (run/gpu_quota_pixel).
 *
 *   config | objects: 20 | object_size: 2M | rounds: 5 | hold_ms: 500
 *
 * An instance with 'refuse: yes' does not pay more than its initial donation:
 * its request must fail without harm for the others.
 */

/*
 * SPDX-License-Identifier: MIT
 */

/* Genode includes */
#include <base/attached_dataspace.h>
#include <base/attached_rom_dataspace.h>
#include <base/component.h>
#include <gpu/panthor_session.h>
#include <gpu_session/connection.h>
#include <timer_session/connection.h>

namespace Test {

	using namespace Genode;
	using namespace Gpu::Panthor;

	using Genode::uint32_t;
	using Genode::int32_t;
	using Genode::uint64_t;

	struct Client;
	struct Main;
}


struct Test::Client
{
	struct Failed : Exception { };

	enum { EXCHANGE_BUFFER_SIZE = 16*1024 };

	Env &_env;

	Gpu::Connection _gpu { _env };

	Gpu::Vram_id const _exchange_id { .value = 1 };

	Attached_dataspace _exchange {
		_env.rm(), _gpu.alloc_vram(_exchange_id, EXCHANGE_BUFFER_SIZE) };

	size_t paid = 0;

	Client(Env &env) : _env(env) { }

	Header volatile &_header() { return *_exchange.local_addr<Header volatile>(); }

	Message message(Op op)
	{
		return Message(_exchange.local_addr<void>(), EXCHANGE_BUFFER_SIZE, op, 0);
	}

	int32_t execute(Message &msg, bool pay = true)
	{
		if (!msg.finish())
			throw Failed();

		for (;;) {
			Gpu::Sequence_number const seqno = _gpu.execute(_exchange_id, 0);

			while (!_gpu.complete(seqno)) { }

			if (_header().result != -LX_EDQUOT || !pay)
				return _header().result;

			size_t const missing = (size_t)_header().flush_id*1024;
			_gpu.upgrade_ram(missing);
			paid += missing;
			_header().state = Header::NEW;
		}
	}

	int32_t create_bo(size_t size, bool cached, uint32_t &handle, bool pay = true)
	{
		Message    msg = message(Op::BO_CREATE);
		Bo_create &bo  = msg.payload<Bo_create>();

		bo.size  = size;
		bo.flags = cached ? (uint32_t)BO_WB_MMAP : 0u;

		int32_t const result = execute(msg, pay);
		handle = bo.handle;
		return result;
	}

	/* the dataspace of the object and its offset therein */
	void with_bo(uint32_t handle, auto const &fn)
	{
		Message         msg = message(Op::BO_MMAP_OFFSET);
		Bo_mmap_offset &arg = msg.payload<Bo_mmap_offset>();

		arg.handle = handle;
		if (execute(msg))
			throw Failed();

		size_t const offset = (size_t)arg.offset;

		Attached_dataspace ds { _env.rm(),
			_gpu.map_cpu(Gpu::Vram_id { .value = handle }, { true, true }) };

		fn(ds.local_addr<uint64_t>() + offset/sizeof(uint64_t));
	}

	int32_t create_heap()
	{
		uint32_t vm_id = 0;
		{
			Message    msg = message(Op::VM_CREATE);
			Vm_create &vm  = msg.payload<Vm_create>();
			if (int32_t const err = execute(msg))
				return err;
			vm_id = vm.id;
		}
		Message            msg  = message(Op::TILER_HEAP_CREATE);
		Tiler_heap_create &heap = msg.payload<Tiler_heap_create>();

		heap.vm_id               = vm_id;
		heap.initial_chunk_count = 5;
		heap.chunk_size          = 2*1024*1024;
		heap.max_chunks          = 64;
		heap.target_in_flight    = 65535;
		return execute(msg);
	}
};


struct Test::Main
{
	Env &_env;

	Timer::Connection _timer { _env };

	Attached_rom_dataspace _config { _env, "config" };

	unsigned const _objects     = _config.node().attribute_value("objects", 20u);
	size_t   const _object_size = _config.node().attribute_value("object_size", Number_of_bytes(2*1024*1024));
	unsigned const _rounds      = _config.node().attribute_value("rounds",  5u);
	unsigned const _hold_ms     = _config.node().attribute_value("hold_ms", 500u);

	enum { MAX_OBJECTS = 256, HEAP_SIZE = 5*2*1024*1024,

	       /* metadata of the component that stays allocated */
	       TOLERANCE = 256*1024 };

	size_t _avail() { return _env.pd().stats().ram.avail().value; }

	bool _round(unsigned round)
	{
		size_t const before = _avail(),
		             gpu    = _objects*_object_size + HEAP_SIZE;
		size_t during = 0, paid = 0;
		{
			Client client { _env };

			uint32_t handles[MAX_OBJECTS] { };

			for (unsigned i = 0; i < _objects; i++)
				if (int32_t const err = client.create_bo(_object_size, i & 1, handles[i])) {
					error("object ", i, " not created: ", err);
					return false;
				}

			if (int32_t const err = client.create_heap()) {
				error("tiler heap not created: ", err);
				return false;
			}

			/* each object is the client's own, and fresh */
			bool ok = true;
			for (unsigned i = 0; i < _objects; i++)
				client.with_bo(handles[i], [&] (uint64_t *data) {
					uint64_t &last = data[_object_size/sizeof(uint64_t) - 1];
					if (data[0] || last) ok = false;
					data[0] = last = ((uint64_t)round << 32) + i + 1; });

			_timer.msleep(_hold_ms);

			for (unsigned i = 0; i < _objects; i++)
				client.with_bo(handles[i], [&] (uint64_t *data) {
					uint64_t const expected = ((uint64_t)round << 32) + i + 1;
					if (data[0] != expected
					 || data[_object_size/sizeof(uint64_t) - 1] != expected) ok = false; });

			if (!ok) {
				error("content of an object is wrong");
				return false;
			}
			during = _avail();
			paid   = client.paid;
		}
		size_t const after = _avail();

		log("round ", round, ": ", Number_of_bytes(gpu/1024/1024), "M of objects, paid ",
		    (before - during)/1024, "K, back ", (after - during)/1024, "K, asked for ",
		    paid/1024, "K");

		if (before < during + gpu) {
			error("the objects are not paid by this component");
			return false;
		}
		/* the first round allocates metadata that stays */
		if (round > 1 && after + TOLERANCE < before) {
			error((before - after)/1024, "K are lost after the session");
			return false;
		}
		return true;
	}

	/* a client that does not pay gets an error and can go on */
	bool _refuse()
	{
		for (unsigned i = 0; i < _rounds; i++) {
			Client client { _env };

			uint32_t handle = 0;
			if (client.create_bo(_object_size, false, handle, false) != -LX_EDQUOT) {
				error("object without quota created");
				return false;
			}
			Message msg = client.message(Op::NOP);
			if (client.execute(msg)) {
				error("session unusable after the refused object");
				return false;
			}
			_timer.msleep(_hold_ms);
		}
		return true;
	}

	Main(Env &env) : _env(env)
	{
		bool ok = _objects <= MAX_OBJECTS;

		if (_config.node().attribute_value("refuse", false))
			ok = _refuse();
		else
			for (unsigned i = 1; ok && i <= _rounds; i++)
				ok = _round(i);

		log("gpu_quota: ", ok ? "passed" : "FAILED");
		_env.parent().exit(ok ? 0 : 1);
	}
};


void Component::construct(Genode::Env &env) { static Test::Main main(env); }
