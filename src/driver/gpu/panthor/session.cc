/*
 * \brief  Gpu session of the panthor GPU driver
 * \author Ivan Loskutov
 * \date   2026-10-08
 *
 * Structure of the lima port (repos/allwinner/src/driver/gpu/lima): one
 * pseudo DRM file and one Linux task per session; the entrypoint hands a
 * request to the task and runs the scheduler; a request whose task blocked
 * is reported as pending and completed with the session's completion
 * signal.
 *
 * Unlike lima, the requests are not bent onto the session's RPC functions
 * one by one: a client composes the argument structure of the DRM ioctl in
 * an exchange buffer and passes it through 'execute'. The protocol is
 * described in include/gpu/panthor_session.h.
 *
 *   alloc_vram / free_vram   exchange buffers (plain RAM)
 *   execute / complete       one message = one ioctl
 *   map_cpu                  dataspace of a buffer object (GEM handle)
 *   import_vram              dataspace of the client for Op::BO_IMPORT,
 *                            which the session serves itself (import at
 *                            the platform driver, then 'lx_drm_bo_import')
 */

/*
 * SPDX-License-Identifier: MIT
 */

/* Genode includes */
#include <base/attached_ram_dataspace.h>
#include <base/heap.h>
#include <base/id_space.h>
#include <base/log.h>
#include <base/session_object.h>
#include <base/signal.h>
#include <gpu/panthor_session.h>
#include <gpu_session/gpu_session.h>
#include <root/component.h>
#include <util/reconstructible.h>

/* emulation includes */
#include <lx_emul/task.h>
#include <lx_kit/env.h>

/* local includes */
#include "emul.h"
#include "lx_drm.h"
#include "session.h"
#include "shared_buffer.h"
#include "tunnel.h"

namespace Gpu {

	using namespace Genode;

	struct Worker;
	struct Import;
	struct Imported_vram;
	class  Session_component;
	class  Root;

	using Imported_vram_space = Id_space<Imported_vram>;

	using Root_component = Genode::Root_component<Session_component,
	                                              Genode::Multiple_clients>;
}


/*
 * The request numbers of the C side are the ones of the protocol
 */
#define ASSERT_SAME_OP(name) \
	static_assert((unsigned)Gpu::Panthor::Op::name == (unsigned)LX_DRM_##name, \
	              "request number of " #name " differs");

ASSERT_SAME_OP(NOP)                   ASSERT_SAME_OP(DEV_QUERY)
ASSERT_SAME_OP(VM_CREATE)             ASSERT_SAME_OP(VM_DESTROY)
ASSERT_SAME_OP(VM_BIND)               ASSERT_SAME_OP(VM_GET_STATE)
ASSERT_SAME_OP(BO_CREATE)             ASSERT_SAME_OP(GROUP_CREATE)
ASSERT_SAME_OP(GROUP_DESTROY)         ASSERT_SAME_OP(GROUP_SUBMIT)
ASSERT_SAME_OP(GROUP_GET_STATE)       ASSERT_SAME_OP(TILER_HEAP_CREATE)
ASSERT_SAME_OP(TILER_HEAP_DESTROY)    ASSERT_SAME_OP(BO_SET_LABEL)
ASSERT_SAME_OP(GEM_CLOSE)             ASSERT_SAME_OP(SYNCOBJ_CREATE)
ASSERT_SAME_OP(SYNCOBJ_DESTROY)       ASSERT_SAME_OP(SYNCOBJ_HANDLE_TO_FD)
ASSERT_SAME_OP(SYNCOBJ_FD_TO_HANDLE)  ASSERT_SAME_OP(SYNCOBJ_WAIT)
ASSERT_SAME_OP(SYNCOBJ_RESET)         ASSERT_SAME_OP(SYNCOBJ_SIGNAL)
ASSERT_SAME_OP(SYNCOBJ_TIMELINE_WAIT) ASSERT_SAME_OP(SYNCOBJ_QUERY)
ASSERT_SAME_OP(SYNCOBJ_TRANSFER)      ASSERT_SAME_OP(SYNCOBJ_TIMELINE_SIGNAL)
ASSERT_SAME_OP(FD_CLOSE)              ASSERT_SAME_OP(BO_SYNC)
ASSERT_SAME_OP(TEST_SLEEP)            ASSERT_SAME_OP(BO_QUERY_INFO)
ASSERT_SAME_OP(BO_MMAP_OFFSET)        ASSERT_SAME_OP(BO_IMPORT)

static_assert((unsigned)Gpu::Panthor::Header::FLAG_SAMPLE_FLUSH_ID
           == (unsigned)LX_DRM_FLAG_SAMPLE_FLUSH_ID);

static Gpu::Panthor::Op const _ops[] = {
	Gpu::Panthor::Op::NOP,                   Gpu::Panthor::Op::DEV_QUERY,
	Gpu::Panthor::Op::VM_CREATE,             Gpu::Panthor::Op::VM_DESTROY,
	Gpu::Panthor::Op::VM_BIND,               Gpu::Panthor::Op::VM_GET_STATE,
	Gpu::Panthor::Op::BO_CREATE,             Gpu::Panthor::Op::GROUP_CREATE,
	Gpu::Panthor::Op::GROUP_DESTROY,         Gpu::Panthor::Op::GROUP_SUBMIT,
	Gpu::Panthor::Op::GROUP_GET_STATE,       Gpu::Panthor::Op::TILER_HEAP_CREATE,
	Gpu::Panthor::Op::TILER_HEAP_DESTROY,    Gpu::Panthor::Op::BO_SET_LABEL,
	Gpu::Panthor::Op::GEM_CLOSE,             Gpu::Panthor::Op::SYNCOBJ_CREATE,
	Gpu::Panthor::Op::SYNCOBJ_DESTROY,       Gpu::Panthor::Op::SYNCOBJ_HANDLE_TO_FD,
	Gpu::Panthor::Op::SYNCOBJ_FD_TO_HANDLE,  Gpu::Panthor::Op::SYNCOBJ_WAIT,
	Gpu::Panthor::Op::SYNCOBJ_RESET,         Gpu::Panthor::Op::SYNCOBJ_SIGNAL,
	Gpu::Panthor::Op::SYNCOBJ_TIMELINE_WAIT, Gpu::Panthor::Op::SYNCOBJ_QUERY,
	Gpu::Panthor::Op::SYNCOBJ_TRANSFER,      Gpu::Panthor::Op::SYNCOBJ_TIMELINE_SIGNAL,
	Gpu::Panthor::Op::FD_CLOSE,              Gpu::Panthor::Op::BO_SYNC,
	Gpu::Panthor::Op::TEST_SLEEP,            Gpu::Panthor::Op::BO_QUERY_INFO,
	Gpu::Panthor::Op::BO_MMAP_OFFSET,        Gpu::Panthor::Op::BO_IMPORT,
};


/* implemented in 'lx_user.c' */
extern "C" struct task_struct *lx_user_task;
extern "C" void               *lx_user_task_args;
extern "C" struct task_struct *lx_user_new_gpu_task(int (*func)(void *), void *args);
extern "C" void                lx_user_destroy_gpu_task(struct task_struct *);


/**
 * Dataspace of a client, registered with 'import_vram' for Op::BO_IMPORT
 *
 * Allocated from the driver's heap. Destroyed when the buffer object made
 * of it is gone (the client's id is forgotten then) or with the session.
 */
struct Gpu::Imported_vram
{
	Imported_vram(Imported_vram const &) = delete;
	Imported_vram &operator = (Imported_vram const &) = delete;

	Dataspace_capability const ds;

	Imported_vram_space::Element const elem;

	/* import of the dataspace while its buffer object exists */
	Import *import { nullptr };

	Imported_vram(Imported_vram_space &space, Vram_id id, Dataspace_capability ds)
	:
		ds(ds), elem(*this, space, Imported_vram_space::Id { .value = id.value })
	{ }
};


/**
 * Range of a client's dataspace imported at the platform driver
 *
 * Owned by the buffer object made of it ('lx_drm_bo_import'), which may
 * outlive the session: a mapping in a VM that is destroyed later, a task
 * that is blocked when the session is closed.
 */
struct Gpu::Import
{
	Genode::addr_t const bus_addr;

	/* registration in the session, cut when the session is closed */
	Imported_vram *vram;
};


/**
 * Import the first 'size' bytes of a client's dataspace
 *
 * As 'Dma::Connection::import', which upgrades the Dma session until the
 * import is paid for. The session pays for the whole dataspace, whose size
 * the driver does not know, and the size of the request is the client's
 * claim: the upgrades start small and double, so that the donation stays
 * below twice the real cost, and stop when the driver cannot spare the
 * next step. They are not repeated forever ('Env::upgrade' does not report
 * an upgrade that the parent refused, the doubling ends the loop then).
 */
static Dma::Session::Import_result _dma_import(Genode::Dataspace_capability ds,
                                               Genode::size_t size)
{
	using namespace Genode;
	using Error = Dma::Session::Import_error;

	enum : size_t {
		RAM_RESERVE  = 4*1024*1024, RAM_FIRST_STEP  = 64*1024,
		CAPS_RESERVE = 50,          CAPS_FIRST_STEP = 2,
	};

	Env             &env = Lx_kit::env().env;
	Dma::Connection &dma = Lx_kit::env().dma;

	size_t ram_step  = RAM_FIRST_STEP;
	size_t caps_step = CAPS_FIRST_STEP;

	for (;;) {
		Dma::Session::Import_result const result =
			dma.call<Dma::Session::Rpc_import>(ds, (addr_t)0, size);

		Error error = Error::DENIED;
		result.with_error([&] (Error e) { error = e; });

		if (!result.failed()
		 || (error != Error::OUT_OF_RAM && error != Error::OUT_OF_CAPS))
			return result;

		Pd_session::Stats const stats = env.pd().stats();

		if (error == Error::OUT_OF_RAM) {
			if (stats.ram.avail().value < ram_step + RAM_RESERVE)
				return result;

			dma.upgrade_ram(ram_step);
			ram_step *= 2;
		} else {
			if (stats.caps.avail().value < caps_step + CAPS_RESERVE)
				return result;

			dma.upgrade_caps(caps_step);
			caps_step *= 2;
		}
	}
}


/**
 * State shared by a session and its Linux task
 *
 * Allocated from the driver's heap and destroyed by the task when it
 * exits: a task that is blocked inside the kernel when its session is
 * closed finishes later and must find its request and its message intact.
 */
struct Gpu::Worker
{
	enum class Local { NONE, OPEN, BO_DATASPACE };

	struct Notifier : Interface { virtual void notify() = 0; };

	/* cleared when the session is destroyed */
	Notifier *notifier { nullptr };

	/* the session is gone: close the DRM file and exit as soon as possible */
	bool orphan { false };

	struct task_struct *task { nullptr };
	void               *drm  { nullptr };

	/* pays for the client's GPU memory, used by 'open' only */
	emul_buffer_payer  *payer { nullptr };

	/*
	 * Request of the session itself
	 */
	Local                local      { Local::NONE };
	bool                 local_done { false };
	uint32_t             bo_handle  { 0 };
	Dataspace_capability bo_cap     { };
	Panthor::Info        info       { };

	/* dataspaces registered by the session, null once it is closed */
	Imported_vram_space *vrams { nullptr };

	/*
	 * Message of the client: the task executes it while 'busy && !done'
	 */
	bool     busy     { false };
	bool     done     { false };
	bool     canceled { false };
	int      result   { 0 };
	uint32_t flush_id { 0 };

	/* quota the client has to add for the message, in KiB */
	uint32_t quota_missing { 0 };

	/* private, relocated copy of the message */
	alignas(16) char msg[Panthor::MAX_MESSAGE_SIZE];

	void open()
	{
		using namespace Panthor;

		drm = lx_drm_open(payer);

		info = { };
		info.magic                    = MAGIC;
		info.version                  = VERSION;
		info.bo_cached                = 0;
		info.max_message_size         = MAX_MESSAGE_SIZE;
		info.max_exchange_buffer_size = MAX_EXCHANGE_BUFFER_SIZE;
		info.max_exchange_buffers     = MAX_EXCHANGE_BUFFERS;

		if (!drm)
			return;

		/* DRIVER_SYNCOBJ | DRIVER_SYNCOBJ_TIMELINE */
		info.drm_core             = 1;
		info.cap_syncobj          = 1;
		info.cap_syncobj_timeline = 1;

		int const err = lx_drm_info(drm, &info.drm_version_major,
		                            &info.drm_version_minor,
		                            &info.drm_version_patch,
		                            &info.gpu,  sizeof(info.gpu),
		                            &info.csif, sizeof(info.csif));
		if (err) {
			error("device query for the session info failed: ", err);
			lx_drm_close(drm);
			drm  = nullptr;
			info.drm_core = info.cap_syncobj = info.cap_syncobj_timeline = 0;
			return;
		}

		info.device = 1;

		/* cached buffer objects on request (WB_MMAP), BO_SYNC, BO_QUERY_INFO */
		info.bo_cached = emul_config_bo_cached();
	}

	void lookup_bo()
	{
		unsigned long size = 0;

		struct genode_shared_dataspace * const ds =
			lx_drm_bo_dataspace(drm, bo_handle, &size);

		bo_cap = ds ? genode_shared_dataspace_capability(ds)
		            : Dataspace_capability();
	}

	/**
	 * Op::BO_IMPORT: import the range at the platform driver, then make it
	 * a buffer object
	 */
	int bo_import(Panthor::Bo_import &args)
	{
		using namespace Panthor;
		using Error = Dma::Session::Import_error;

		enum : uint64_t { PAGE_MASK = 0xfff, MAX_SIZE = 0xfffff000 };

		if (args.pad || args.pad1)
			return -LX_EINVAL;

		if (!drm)
			return -LX_ENODEV;

		if (!args.size || (args.size & PAGE_MASK) || args.size > MAX_SIZE)
			return -LX_EINVAL;

		Imported_vram *vram_ptr = nullptr;

		if (vrams)
			vrams->apply<Imported_vram>(
				Imported_vram_space::Id { .value = args.vram_id },
				[&] (Imported_vram &vram) { vram_ptr = &vram; },
				[&] { });

		if (!vram_ptr)
			return -LX_ENOENT;

		Imported_vram &vram = *vram_ptr;

		if (vram.import)
			return -LX_EBUSY;

		Genode::addr_t bus_addr = 0;
		int            err      = -LX_EINVAL;

		try {
			_dma_import(vram.ds, (size_t)args.size).with_result(
				[&] (Dma::Session::Import import) {
					bus_addr = import.bus_addr;
					err      = 0;
				},
				[&] (Error e) {
					switch (e) {
					case Error::DENIED:
						{
							static bool warned = false;
							if (!warned)
								warning("import of a client's dataspace denied by "
								        "the platform driver (policy without "
								        "dma_import: yes?)");
							warned = true;
						}
						[[fallthrough]];
					case Error::INVALID:
						err = -LX_EINVAL; break;
					case Error::OUT_OF_RAM:
					case Error::OUT_OF_CAPS:
						err = -LX_ENOMEM; break;
					}
				});
		} catch (...) {
			error("import of a client's dataspace failed");
		}

		if (err)
			return err;

		Import *import = nullptr;

		try {
			import = new (Lx_kit::env().heap)
				Import { .bus_addr = bus_addr, .vram = &vram };
		} catch (...) {
			Lx_kit::env().dma.release(bus_addr);
			return -LX_ENOMEM;
		}

		vram.import = import;

		unsigned handle = 0;
		err = lx_drm_bo_import(drm, bus_addr, (unsigned long)args.size,
		                       import, &handle);
		if (err) {
			/* the session may have been closed meanwhile */
			if (import->vram)
				import->vram->import = nullptr;

			Lx_kit::env().dma.release(bus_addr);
			destroy(Lx_kit::env().heap, import);
			return err;
		}

		args.handle = handle;
		return 0;
	}

	void execute_message()
	{
		Panthor::Header const &header = *(Panthor::Header const *)msg;

		char * const payload = msg + sizeof(Panthor::Header);

		unsigned const pool       = lx_drm_pool(drm);
		bool     const quota_asks = (header.version & 0xffff) >= 4;
		unsigned long  missing    = 0;

		emul_buffer_pool_begin(pool);

		/* the job may make the client's tiler heaps grow */
		if (quota_asks && header.op == (uint32_t)Panthor::Op::GROUP_SUBMIT)
			missing = emul_buffer_pool_low_headroom(pool);

		if (!missing) {
			if (header.op == (uint32_t)Panthor::Op::BO_IMPORT)
				result = bo_import(*(Panthor::Bo_import *)payload);
			else
				result = lx_drm_tunnel(drm, header.op, header.flags,
				                       header.version, payload);

			if (result < 0)
				missing = emul_buffer_pool_missing(pool);

			if (missing && !quota_asks) {
				static bool warned = false;
				if (!warned)
					warning("client of protocol 1.", header.version & 0xffff,
					        " cannot pay for its GPU memory");
				warned  = true;
				missing = 0;
			}
		}

		quota_missing = (uint32_t)((missing + 1023)/1024);
		if (quota_missing)
			result = -Panthor::LX_EDQUOT;

		if (canceled) {
			lx_drm_cancel_done();
			canceled = false;
		}

		flush_id = lx_drm_flush_id(drm);
		done     = true;

		if (notifier)
			notifier->notify();
	}
};


/**
 * The buffer object of an import is gone (lx_drm.c): its GPU mappings are
 * removed, so the range is released, then the client's id is forgotten
 */
extern "C" void lx_drm_import_released(void *p)
{
	Gpu::Import &import = *static_cast<Gpu::Import *>(p);

	Lx_kit::env().dma.release(import.bus_addr);

	if (import.vram)
		Genode::destroy(Lx_kit::env().heap, import.vram);

	Genode::destroy(Lx_kit::env().heap, &import);
}


/**
 * Function executed by the task of a session
 */
extern "C" int gpu_task_func(void *p)
{
	Gpu::Worker &worker = *static_cast<Gpu::Worker *>(p);

	for (;;) {

		switch (worker.local) {
		case Gpu::Worker::Local::OPEN:         worker.open();      break;
		case Gpu::Worker::Local::BO_DATASPACE: worker.lookup_bo(); break;
		case Gpu::Worker::Local::NONE:                             break;
		}

		if (worker.local != Gpu::Worker::Local::NONE) {
			worker.local      = Gpu::Worker::Local::NONE;
			worker.local_done = true;
		}

		if (worker.busy && !worker.done)
			worker.execute_message();

		if (worker.orphan)
			break;

		lx_emul_task_schedule(true);
	}

	lx_drm_close(worker.drm);

	struct task_struct * const task = worker.task;

	Genode::destroy(Lx_kit::env().heap, &worker);

	lx_user_destroy_gpu_task(task);
	return 0;
}


/*
 * The session tasks are created by the 'lx_user' task, i.e., from within
 * the kernel context (as in the lima port)
 */
struct Lx_user_task_args
{
	bool  create_task;
	void *args;

	struct task_struct *new_gpu_task;
};

static Lx_user_task_args _lx_user_task_args { };


extern "C" int lx_user_task_func(void *p)
{
	Lx_user_task_args &args = *static_cast<Lx_user_task_args *>(p);

	while (true) {
		if (args.create_task) {
			args.new_gpu_task = lx_user_new_gpu_task(gpu_task_func, args.args);
			args.create_task  = false;
		}

		lx_emul_task_schedule(true);
	}
}


static struct task_struct *create_gpu_task(void *args)
{
	if (_lx_user_task_args.create_task || !lx_user_task)
		return nullptr;

	_lx_user_task_args.args         = args;
	_lx_user_task_args.new_gpu_task = nullptr;
	_lx_user_task_args.create_task  = true;

	lx_emul_task_unblock(lx_user_task);
	Lx_kit::env().scheduler.execute();

	return _lx_user_task_args.new_gpu_task;
}


class Gpu::Session_component : public  Genode::Session_object<Gpu::Session>,
                               private emul_buffer_payer
{
	private:

		Session_component(Session_component const &) = delete;
		Session_component &operator = (Session_component const &) = delete;

		struct Exchange_buffer;
		using Buffer_space = Id_space<Exchange_buffer>;

		struct Exchange_buffer
		{
			Attached_ram_dataspace ds;

			Buffer_space::Element const elem;

			Exchange_buffer(Env &env, Buffer_space &space, Vram_id id, size_t size)
			:
				ds(env.ram(), env.rm(), size),
				elem(*this, space, Buffer_space::Id { .value = id.value })
			{ }
		};

		enum { CLOSE_TIMEOUT_US = 1000*1000 };

		Env &_env;

		Heap _heap { _env.ram(), _env.rm() };

		Buffer_space _buffers      { };
		unsigned     _buffer_count { 0 };

		/* dataspaces of the client registered with 'import_vram' */
		Imported_vram_space _vrams { };

		Attached_ram_dataspace _info_ds { _env.ram(), _env.rm(), 4096 };

		Signal_context_capability _completion_sigh { };

		struct Notifier : Worker::Notifier
		{
			Session_component &_session;

			Signal_handler<Notifier> _handler;

			void _handle() { _session._handle_worker(); }

			Notifier(Entrypoint &ep, Session_component &session)
			:
				_session(session), _handler(ep, *this, &Notifier::_handle)
			{ }

			void notify() override { _handler.local_submit(); }
		};

		Notifier _notifier { _env.ep(), *this };

		/* owned by its task */
		Worker &_worker { *new (Lx_kit::env().heap) Worker() };

		/*
		 * The message in flight
		 */
		struct Pending
		{
			Vram_id  id;
			size_t   offset;
			uint32_t size;
			uint64_t seqno;
		};

		Pending  _pending     { };
		uint64_t _seqno       { 0 };
		bool     _signal_owed { false };

		void _run_worker()
		{
			lx_emul_task_unblock(_worker.task);
			Lx_kit::env().scheduler.execute();
		}

		/**
		 * Let the task do something for the session itself
		 *
		 * \return false if the task is occupied or blocked on the way
		 */
		bool _local(Worker::Local local)
		{
			if (_worker.busy)
				return false;

			_worker.local      = local;
			_worker.local_done = false;

			_run_worker();

			return _worker.local_done;
		}

		void _with_buffer(Vram_id id, auto const &fn)
		{
			try {
				_buffers.apply<Exchange_buffer>(Buffer_space::Id { .value = id.value }, fn);
			} catch (Buffer_space::Unknown_id) { }
		}

		/**
		 * Hand the response of a completed message to the client
		 *
		 * \return true if a message was completed
		 */
		bool _finish()
		{
			using namespace Panthor;

			if (!_worker.busy || !_worker.done)
				return false;

			char   * const msg    = _worker.msg;
			Header &header        = *(Header *)msg;
			uint32_t const size   = _pending.size;

			Tunnel::unrelocate(msg, (uint64_t)msg);

			header.size     = size;
			header.result   = _worker.result;
			header.flush_id = _worker.quota_missing ? _worker.quota_missing
			                                        : _worker.flush_id;
			header.state    = Header::DONE;

			/* the client may have freed the buffer meanwhile */
			_with_buffer(_pending.id, [&] (Exchange_buffer &buffer) {

				if (_pending.offset > buffer.ds.size()
				 || size > buffer.ds.size() - _pending.offset)
					return;

				char * const shared = buffer.ds.local_addr<char>() + _pending.offset;

				/*
				 * The state last: the client may poll it. A message that
				 * lacks quota stays as it is, the client sends it again.
				 */
				if (!_worker.quota_missing)
					memcpy(shared + sizeof(Header), msg + sizeof(Header),
					       size - sizeof(Header));

				Header &shared_header = *(Header *)shared;

				shared_header.size     = header.size;
				shared_header.result   = header.result;
				shared_header.flush_id = header.flush_id;

				/* a client that polls the state reads the response then */
				__atomic_thread_fence(__ATOMIC_RELEASE);
				shared_header.state    = header.state;
			});

			_worker.busy = false;
			_worker.done = false;
			return true;
		}

		void _handle_worker()
		{
			(void)_finish();

			if (!_signal_owed || _worker.busy)
				return;

			_signal_owed = false;

			if (_completion_sigh.valid())
				Signal_transmitter(_completion_sigh).submit();
		}

		/*
		 * emul_buffer_payer interface
		 */
		bool try_withdraw_gpu_quota(size_t amount) override
		{
			return _ram_quota_guard().try_withdraw(Ram_quota { amount });
		}

		size_t avail_gpu_quota() const override
		{
			return const_cast<Session_component &>(*this)._ram_quota_guard().avail().value;
		}

		/**
		 * Wait until the GPU memory of the closed DRM file is free
		 *
		 * The parent takes the session's quota back once the session is
		 * closed, the driver must have it by then. The groups of a client
		 * that was drawing leave the GPU only after an interrupt.
		 */
		void _wait_for_gpu_memory()
		{
			struct Limit
			{
				bool reached = false;
				void handle(Duration) { reached = true; }
			} limit { };

			Timer::One_shot_io_timeout<Limit> timeout {
				Lx_kit::env().timer, limit, &Limit::handle };

			timeout.schedule(Microseconds { CLOSE_TIMEOUT_US });

			while (gpu_memory() && !limit.reached) {
				_env.ep().wait_and_dispatch_one_io_signal();
				Lx_kit::env().scheduler.execute();
			}

			if (gpu_memory())
				warning("Gpu session '", label(), "' closed, ",
				        Number_of_bytes(gpu_memory()), " of GPU memory still in use");

			leave();
		}

		void _unused(char const *name)
		{
			warning(name, " is not used by the panthor driver's Gpu session");
		}

	public:

		/**
		 * Constructor
		 *
		 * \throw Service_denied
		 */
		Session_component(Env             &env,
		                  Resources const &resources,
		                  Label     const &label)
		:
			Session_object(env.ep(), resources, label), _env(env)
		{
			_worker.notifier = &_notifier;
			_worker.payer    = this;
			_worker.task     = create_gpu_task(&_worker);

			if (!_worker.task) {
				error("could not create the task of a Gpu session");
				destroy(Lx_kit::env().heap, &_worker);
				throw Service_denied();
			}

			bool const opened = _local(Worker::Local::OPEN);

			if (!opened || !_worker.drm) {
				error("Gpu session '", label, "' denied: ",
				      opened ? "no DRM device" : "opening the DRM device blocked");

				/* the task closes what it opened and frees the worker */
				_worker.notifier = nullptr;
				_worker.orphan   = true;
				_run_worker();
				_wait_for_gpu_memory();
				throw Service_denied();
			}

			*_info_ds.local_addr<Panthor::Info>() = _worker.info;

			_worker.vrams = &_vrams;
		}

		~Session_component()
		{
			_worker.notifier = nullptr;
			_worker.vrams    = nullptr;

			/* interrupt a wait of the task */
			if (_worker.busy && !_worker.done) {
				_worker.canceled = true;
				lx_drm_cancel(_worker.task);
				Lx_kit::env().scheduler.execute();
			}

			if (_worker.busy && !_worker.done)
				warning("Gpu session '", label(), "' closed while its task is "
				        "blocked, the DRM file is closed when the task returns");

			/*
			 * The task closes the DRM file (groups, VMs, buffer objects,
			 * syncobjs, file descriptors) and destroys the worker, now or,
			 * if it is blocked, once it gets there.
			 */
			_worker.orphan = true;
			_run_worker();
			_wait_for_gpu_memory();

			/*
			 * Buffer objects that outlive the session (blocked task,
			 * mappings released later) release their imports themselves
			 */
			while (_vrams.apply_any<Imported_vram>([&] (Imported_vram &vram) {
				if (vram.import)
					vram.import->vram = nullptr;
				destroy(Lx_kit::env().heap, &vram); })) { }

			while (_buffers.apply_any<Exchange_buffer>([&] (Exchange_buffer &buffer) {
				destroy(_heap, &buffer); })) { }
		}


		void gpu_quota_upgraded() { upgraded(); }


		/***************************
		 ** Gpu session interface **
		 ***************************/

		Dataspace_capability info_dataspace() const override
		{
			return _info_ds.cap();
		}

		Sequence_number execute(Vram_id id, off_t offset) override
		{
			using namespace Panthor;

			(void)_finish();

			if (_worker.busy)
				throw Invalid_state();

			char  *shared = nullptr;
			size_t avail  = 0;

			_with_buffer(id, [&] (Exchange_buffer &buffer) {

				size_t const size = buffer.ds.size();

				if (offset < 0 || (offset & 7) || (size_t)offset > size
				 || size - (size_t)offset < sizeof(Header))
					return;

				shared = buffer.ds.local_addr<char>() + offset;
				avail  = min(size - (size_t)offset, (size_t)MAX_MESSAGE_SIZE);
			});

			if (!shared)
				throw Invalid_state();

			Sequence_number const seqno { .value = ++_seqno };

			auto respond = [&] (int32_t result) {
				Header &header  = *(Header *)shared;
				header.result   = result;
				header.flush_id = 0;
				header.state    = Header::DONE;
				return seqno;
			};

			/* read once, the buffer is shared with the client */
			uint32_t const size = ((Header const volatile *)shared)->size;

			if (size < sizeof(Header) || size > avail)
				return respond(-LX_EPROTO);

			char * const msg = _worker.msg;

			memcpy(msg, shared, size);
			((Header *)msg)->size = size;

			switch (Tunnel::check(msg, size)) {
			case Tunnel::Check::OK:         break;
			case Tunnel::Check::UNKNOWN_OP: return respond(-LX_ENOSYS);
			default:                        return respond(-LX_EPROTO);
			}

			Tunnel::relocate(msg, (uint64_t)msg);

			_pending = { .id     = id,
			             .offset = (size_t)offset,
			             .size   = size,
			             .seqno  = seqno.value };

			_worker.result = 0;
			_worker.done   = false;
			_worker.busy   = true;

			_run_worker();

			if (!_finish()) {
				((Header *)shared)->state = Header::PENDING;
				_signal_owed = true;
			}

			return seqno;
		}

		bool complete(Sequence_number seqno) override
		{
			(void)_finish();

			return !(_worker.busy && _pending.seqno == seqno.value);
		}

		void completion_sigh(Signal_context_capability sigh) override
		{
			_completion_sigh = sigh;
		}

		Dataspace_capability alloc_vram(Vram_id id, size_t size) override
		{
			if (!size || size > Panthor::MAX_EXCHANGE_BUFFER_SIZE
			 || _buffer_count >= Panthor::MAX_EXCHANGE_BUFFERS) {
				warning("exchange buffer of ", size, " bytes refused (",
				        _buffer_count, " buffers)");
				return Dataspace_capability();
			}

			if (!try_withdraw_gpu_quota(size)) {
				warning("exchange buffer of ", size, " bytes exceeds the "
				        "session's quota");
				return Dataspace_capability();
			}

			try {
				Exchange_buffer &buffer =
					*new (_heap) Exchange_buffer(_env, _buffers, id, size);

				_buffer_count++;
				return buffer.ds.cap();

			} catch (...) {
				warning("exchange buffer ", id.value, " could not be created");
				_ram_quota_guard().replenish(Ram_quota { size });
				return Dataspace_capability();
			}
		}

		void free_vram(Vram_id id) override
		{
			Exchange_buffer *buffer_ptr = nullptr;

			_with_buffer(id, [&] (Exchange_buffer &buffer) {
				buffer_ptr = &buffer; });

			if (!buffer_ptr)
				return;

			_ram_quota_guard().replenish(Ram_quota { buffer_ptr->ds.size() });
			destroy(_heap, buffer_ptr);
			_buffer_count--;
		}

		Dataspace_capability map_cpu(Vram_id id, Mapping_attributes) override
		{
			(void)_finish();

			_worker.bo_handle = (uint32_t)id.value;
			_worker.bo_cap    = Dataspace_capability();

			if (!_worker.drm || !_local(Worker::Local::BO_DATASPACE))
				return Dataspace_capability();

			return _worker.bo_cap;
		}

		void unmap_cpu(Vram_id) override { }

		bool map_gpu(Vram_id, size_t, off_t, Virtual_address) override
		{
			_unused("map_gpu");
			return false;
		}

		void unmap_gpu(Vram_id, off_t, Virtual_address) override
		{
			_unused("unmap_gpu");
		}

		bool set_tiling_gpu(Vram_id, off_t, unsigned) override
		{
			_unused("set_tiling_gpu");
			return false;
		}

		Vram_capability export_vram(Vram_id) override
		{
			_unused("export_vram");
			return Vram_capability();
		}

		/**
		 * Register a dataspace of the client for Op::BO_IMPORT
		 *
		 * No RPC to the capability: it is the client's and may refer to
		 * nothing. The platform driver checks it at the import.
		 */
		void import_vram(Vram_capability cap, Vram_id id) override
		{
			Dataspace_capability const ds = reinterpret_cap_cast<Dataspace>(cap);

			if (!ds.valid())
				throw Invalid_state();

			bool const used = _vrams.apply<Imported_vram>(
				Imported_vram_space::Id { .value = id.value },
				[] (Imported_vram &) { return true; },
				[]                   { return false; });

			if (used)
				throw Conflicting_id();

			unsigned count = 0;
			_vrams.for_each<Imported_vram>([&] (Imported_vram &) { count++; });

			if (count >= Panthor::MAX_IMPORTED_VRAMS) {
				warning("import_vram refused: ", count, " dataspaces registered");
				throw Invalid_state();
			}

			new (Lx_kit::env().heap) Imported_vram(_vrams, id, ds);
		}
};


class Gpu::Root : public Gpu::Root_component
{
	private:

		Root(Root const &) = delete;
		Root &operator = (Root const &) = delete;

		Env &_env;

	protected:

		Create_result _create_session(char const *args) override
		{
			return *new (md_alloc())
				Session_component(_env,
				                  session_resources_from_args(args),
				                  session_label_from_args(args));
		}

		void _upgrade_session(Session_component &session, char const *args) override
		{
			session.upgrade(ram_quota_from_args(args));
			session.upgrade(cap_quota_from_args(args));
			session.gpu_quota_upgraded();
		}

		void _destroy_session(Session_component &session) override
		{
			Genode::destroy(md_alloc(), &session);
		}

	public:

		Root(Env &env, Allocator &alloc)
		:
			Root_component(env.ep(), alloc), _env(env)
		{ }
};


void Gpu::prepare()
{
	_lx_user_task_args = { };
	lx_user_task_args  = &_lx_user_task_args;
}


/**
 * Called by 'lx_user_init' (a kernel task) once the initcalls, and with
 * them panthor's probe function, are done
 */
extern "C" void lx_emul_announce_gpu_session(void)
{
	using namespace Genode;

	static Constructible<Gpu::Root> root { };

	if (root.constructed())
		return;

	/* the kernel's argument structures must be the ones of the protocol */
	for (Gpu::Panthor::Op const op : _ops) {
		unsigned const kernel   = lx_drm_payload_size((unsigned)op);
		unsigned const protocol = Gpu::Panthor::Tunnel::payload_size(op);

		if (kernel != protocol) {
			error("Gpu service not announced: argument size of request ",
			      Hex((unsigned)op), " is ", kernel, " in the kernel, ",
			      protocol, " in the protocol");
			return;
		}
	}

	void * const drm     = lx_drm_open(nullptr);
	bool   const present = (drm != nullptr);

	lx_drm_close(drm);

	if (!present) {
		error("Gpu service not announced: no DRM device, the probe of the "
		      "GPU driver failed");
		return;
	}

	root.construct(Lx_kit::env().env, Lx_kit::env().heap);

	Lx_kit::env().env.parent().announce(
		Lx_kit::env().env.ep().manage(*root));

	log("Gpu service announced (protocol ",
	    (unsigned)Gpu::Panthor::VERSION_MAJOR, ".",
	    (unsigned)Gpu::Panthor::VERSION_MINOR,
	    present ? ")" : ", without device)");
}
