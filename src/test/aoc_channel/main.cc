/*
 * \brief  Test of the channel nodes of the AoC driver
 * \date   2026-12-15
 *
 * Opens the nodes of the 'config', each a channel of its own, sends a
 * HubInfoRequest of the CHRE host protocol (system/chre, host_messages.fbs)
 * on the nodes marked 'chre', and logs every message read until 'seconds'
 * passed:
 *
 * ! config | seconds: 20
 * ! + node acd-com.google.chre | chre: yes
 * ! + node acd-com.google.usf
 *
 * All channels of the AoC, CHRE included, carry the vendor's USF
 * transport, whose framing is not public. The firmware creates a transport
 * per channel opened and rejects the bare CHRE message as a malformed USF
 * message; both show in its log (AoC driver setting 'aoc_log'). So the
 * test shows that opens and writes reach the AoC, and what the firmware
 * sends by itself.
 */

/*
 * SPDX-License-Identifier: MIT
 */

#include <base/attached_dataspace.h>
#include <base/attached_rom_dataspace.h>
#include <base/component.h>
#include <util/reconstructible.h>
#include <timer_session/connection.h>
#include <android_chardev_session/connection.h>

namespace Test {
	using namespace Genode;
	struct Channel;
	struct Main;
	using Node_name = String<64>;
	using Chardev   = Android_chardev_session::Session;
}


struct Test::Channel : Noncopyable
{
	Env            &_env;
	Node_name const _name;

	Android_chardev_session::Connection _dev { _env, _name.string() };

	Attached_dataspace _buf { _env.rm(), _dev.dataspace() };

	unsigned _messages = 0;
	size_t   _bytes    = 0;

	Channel(Env &env, Node_name const &name, Signal_context_capability sigh)
	:
		_env(env), _name(name)
	{
		_dev.readiness_sigh(sigh);
		log(_name, ": open, ready ", Hex(_dev.ready()));
	}

	/*
	 * MessageContainer { message: HubInfoRequest {}, host_addr: { 1 } },
	 * a FlatBuffer laid out by hand
	 */
	void send_hub_info_request()
	{
		static uint8_t const msg[] = {
			0x10, 0x00, 0x00, 0x00,              /* root table at 16 */
			0x0a, 0x00, 0x0c, 0x00,              /* vtable: 10 bytes, table 12 bytes */
			0x0a, 0x00, 0x04, 0x00, 0x08, 0x00,  /* message_type, message, host_addr */
			0x00, 0x00,
			0x0c, 0x00, 0x00, 0x00,              /* table: vtable at 16 - 12 */
			0x08, 0x00, 0x00, 0x00,              /* message: table at 20 + 8 */
			0x01, 0x00,                          /* host_addr.client_id */
			0x02,                                /* message_type: HubInfoRequest */
			0x00,
			0xfc, 0xff, 0xff, 0xff,              /* HubInfoRequest: vtable at 28 + 4 */
			0x04, 0x00, 0x04, 0x00,              /* vtable: 4 bytes, table 4 bytes */
		};

		memcpy(_buf.local_addr<void>(), msg, sizeof(msg));
		Chardev::Io_result const r = _dev.write(sizeof(msg));
		log(_name, ": HubInfoRequest written: result ", r.result,
		    " err ", r.err, " count ", r.count);
	}

	void _dump(uint8_t const *b, size_t len)
	{
		/* hex of the start, then the printable characters of all of it */
		String<3*48 + 1> hex { };
		for (size_t i = 0; i < len && i < 48; i++)
			hex = String<3*48 + 1>(hex, Hex(b[i], Hex::OMIT_PREFIX, Hex::PAD), " ");

		char text[257] { };
		size_t n = 0;
		for (size_t i = 0; i < len && n < sizeof(text) - 1; i++)
			text[n++] = (b[i] >= 0x20 && b[i] < 0x7f) ? char(b[i]) : '.';

		log(_name, ": message ", _messages, ", ", len, " bytes: ", hex);
		log(_name, ":   text: ", Cstring(text));
	}

	void read_all()
	{
		for (;;) {
			Chardev::Io_result const r = _dev.read(Chardev::BUFFER_SIZE);
			if (r.result == Chardev::WOULD_BLOCK)
				return;
			if (r.result == Chardev::ERROR) {
				error(_name, ": read failed: err ", r.err);
				return;
			}

			/* aoc_channel_dev.c counts the 4 bytes of the channel index in */
			size_t const len = min(size_t(r.count), size_t(Chardev::BUFFER_SIZE));

			_messages++;
			_bytes += len;
			if (_messages <= 16)
				_dump(_buf.local_addr<uint8_t>(), len);
		}
	}

	void summary()
	{
		log(_name, ": ", _messages, " messages, ", _bytes, " bytes");
	}
};


struct Test::Main
{
	Env &_env;

	Attached_rom_dataspace _config { _env, "config" };

	Timer::Connection _timer { _env };

	Signal_handler<Main> _ready_handler   { _env.ep(), *this, &Main::_handle_ready };
	Signal_handler<Main> _timeout_handler { _env.ep(), *this, &Main::_handle_timeout };

	enum { MAX_CHANNELS = 8 };

	Constructible<Channel> _channels[MAX_CHANNELS] { };

	bool _done = false;

	void _handle_ready()
	{
		if (_done) return;
		for (Constructible<Channel> &c : _channels)
			if (c.constructed()) c->read_all();
	}

	void _handle_timeout()
	{
		_handle_ready();
		_done = true;
		for (Constructible<Channel> &c : _channels)
			if (c.constructed()) c->summary();
		log("test-aoc_channel: done");
	}

	Main(Env &env) : _env(env)
	{
		Genode::Node const config = _config.node();

		unsigned i = 0;
		config.for_each_sub_node("node", [&] (Genode::Node const &node) {
			if (i == MAX_CHANNELS) return;
			Node_name const name = node.attribute_value("name", Node_name());
			Constructible<Channel> &c = _channels[i++];
			c.construct(_env, name, _ready_handler);
			if (node.attribute_value("chre", false))
				c->send_hub_info_request();
		});

		_handle_ready();

		_timer.sigh(_timeout_handler);
		_timer.trigger_once(1000*1000ULL*config.attribute_value("seconds", 20u));
	}
};


void Component::construct(Genode::Env &env) { static Test::Main main(env); }
