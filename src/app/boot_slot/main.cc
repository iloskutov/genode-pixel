/*
 * \brief  Boot slots of the Pixel 7: show, confirm, and switch them
 * \author Ivan Loskutov
 * \date   2027-01-02
 *
 * See README for the sessions, the request, and the report.
 */

/*
 * SPDX-License-Identifier: MIT
 */

/* Genode includes */
#include <base/attached_rom_dataspace.h>
#include <base/component.h>
#include <base/heap.h>
#include <block_session/connection.h>
#include <os/reporter.h>
#include <usb_gadget/bootconfig.h>

/* local includes */
#include <devinfo.h>

namespace Boot_slot {

	using namespace Genode;

	struct Main;
}


struct Boot_slot::Main
{
	using Block_connection = Block::Connection<>;
	using Operation        = Block::Operation;
	using Error            = String<64>;
	using Slot_name        = String<8>;

	Env &_env;

	Heap          _heap     { _env.ram(), _env.rm() };
	Allocator_avl _tx_alloc { &_heap };

	Block_connection _block { _env, &_tx_alloc, 64*1024 };

	Attached_rom_dataspace _boot_config { _env, "boot_config" };
	Attached_rom_dataspace _request     { _env, "request" };
	Attached_rom_dataspace _boot_unit   { _env, "boot_unit" };

	Expanding_reporter _reporter      { _env, "boot_slot", "state" };
	Expanding_reporter _unit_reporter { _env, "boot_unit", "boot_unit" };

	/* unblocks 'wait_and_dispatch_one_io_signal' */
	Io_signal_handler<Main> _io_handler { _env.ep(), *this, &Main::_handle_io };

	void _handle_io() { }

	Signal_handler<Main> _request_handler {
		_env.ep(), *this, &Main::_handle_request };

	Signal_handler<Main> _boot_unit_handler {
		_env.ep(), *this, &Main::_handle_boot_unit };

	/* block 0 of the partition */
	char _data[4096] { };

	/* read back after a write */
	char _check[sizeof(_data)] { };
	bool _checking = false;

	bool _ok = false;

	Devinfo _devinfo { _data };

	/* of the last request, the one found at the start is done already */
	unsigned _seq = _request.node().attribute_value("seq", 0u);

	/* boot unit the storage driver was asked for, 0 if it is done */
	unsigned _pending_unit = 0;

	Error _error { };


	/**************************************
	 ** Block::Connection update policy  **
	 **************************************/

	void produce_write_content(Block_connection::Job &, off_t offset, char *dst, size_t length)
	{
		memcpy(dst, _data + offset, length);
	}

	void consume_read_result(Block_connection::Job &, off_t offset, char const *src, size_t length)
	{
		memcpy((_checking ? _check : _data) + offset, src, length);
	}

	void completed(Block_connection::Job &, bool success) { _ok = success; }


	bool _perform(Operation::Type type)
	{
		_ok = false;
		Block_connection::Job job { _block, { .type = type, .block_number = 0, .count = 1 } };

		_block.update_jobs(*this);
		while (!job.completed()) {
			_env.ep().wait_and_dispatch_one_io_signal();
			_block.update_jobs(*this);
		}
		return _ok;
	}

	bool _read(bool checking)
	{
		_checking = checking;
		return _perform(Operation::Type::READ);
	}

	/**
	 * Slot the boot loader started, 'SLOTS' if it told none
	 */
	unsigned _running() const
	{
		unsigned slot = Devinfo::SLOTS;
		Usb_gadget::with_bootconfig_value(
			_boot_config.local_addr<char const>(), _boot_config.size(),
			"androidboot.slot_suffix", [&] (char const *s, size_t len) {
				if (len == 2 && s[0] == '_' && (s[1] == 'a' || s[1] == 'b'))
					slot = s[1] - 'a'; });
		return slot;
	}

	static char const *_name(unsigned slot) { return slot ? "b" : "a"; }

	Error _load()
	{
		size_t const block_size = _block.info().block_size;
		if (block_size < Devinfo::SIZE || block_size > sizeof(_data))
			return "unexpected block size";
		if (!_read(false))      return "cannot read devinfo";
		if (!_devinfo.valid())  return "no boot slots in devinfo";
		return { };
	}

	Error _store()
	{
		if (!_perform(Operation::Type::WRITE) || !_perform(Operation::Type::SYNC))
			return "cannot write devinfo";

		if (!_read(true) || memcmp(_check, _data, _block.info().block_size))
			return "devinfo differs from what was written";

		return { };
	}

	Error _confirm()
	{
		unsigned const slot = _running();
		if (slot == Devinfo::SLOTS)
			return "the boot loader told no slot";

		if (_devinfo.flag(slot, Devinfo::SUCCESSFUL))
			return { };

		log("confirm slot ", _name(slot));
		_devinfo.mark_successful(slot);
		return _store();
	}

	/**
	 * Make the boot loader start 'slot': devinfo first, then the unit with
	 * the slot's boot loader, as Android's boot control does
	 */
	Error _switch_to(Slot_name const &name)
	{
		if (name != "a" && name != "b")
			return "no such slot";

		unsigned const slot = (name == "b");

		if (!_devinfo.flag(slot, Devinfo::ACTIVE)) {
			log("switch to slot ", _name(slot));
			_devinfo.activate(slot);
			Error const error = _store();
			if (error.valid())
				return error;
		}

		_pending_unit = slot + 1;
		_unit_reporter.generate([&] (Generator &g) {
			g.attribute("enabled", _pending_unit); });
		return { };
	}

	unsigned _enabled_unit()
	{
		return _boot_unit.valid() ? _boot_unit.node().attribute_value("enabled", 0u) : 0;
	}

	/**
	 * Report the slots, a switch once the storage driver has done its part
	 */
	void _report()
	{
		unsigned const unit = _enabled_unit();
		if (_pending_unit && _pending_unit != unit)
			return;
		_pending_unit = 0;

		_reporter.generate([&] (Generator &g) {
			g.attribute("seq", _seq);
			if (_error.valid())
				g.attribute("error", _error);
			if (_running() < Devinfo::SLOTS)
				g.attribute("running", _name(_running()));
			if (unit == 1 || unit == 2)
				g.attribute("boot_unit", _name(unit - 1));
			for (unsigned i = 0; _devinfo.valid() && i < Devinfo::SLOTS; i++)
				g.node("slot", [&] {
					g.attribute("name",       _name(i));
					g.attribute("active",     _devinfo.flag(i, Devinfo::ACTIVE));
					g.attribute("successful", _devinfo.flag(i, Devinfo::SUCCESSFUL));
					g.attribute("unbootable", _devinfo.flag(i, Devinfo::UNBOOTABLE));
					g.attribute("tries",      _devinfo.tries(i)); }); });
	}

	void _update(Node const &request)
	{
		_pending_unit = 0;
		_error = _load();

		if (!_error.valid() && request.attribute_value("confirm", false))
			_error = _confirm();

		if (!_error.valid() && request.has_attribute("switch_to"))
			_error = _switch_to(request.attribute_value("switch_to", Slot_name()));

		if (_error.valid())
			warning(_error);

		_report();
	}

	void _handle_boot_unit()
	{
		_boot_unit.update();
		_report();
	}

	void _handle_request()
	{
		_request.update();

		unsigned const seq = _request.node().attribute_value("seq", 0u);
		if (seq == _seq)
			return;

		_seq = seq;
		_update(_request.node());
	}

	Main(Env &env) : _env(env)
	{
		_block.sigh(_io_handler);
		_request.sigh(_request_handler);
		_boot_unit.sigh(_boot_unit_handler);
		_boot_unit.update();
		_update(Node());
		_handle_request();
	}
};


void Component::construct(Genode::Env &env) { static Boot_slot::Main main(env); }
