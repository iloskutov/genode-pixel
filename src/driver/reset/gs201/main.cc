/*
 * \brief  Reset of the Google Pixel 7 as the ROM 'system' says
 * \author Ivan Loskutov
 * \date   2026-11-28
 *
 * The phone is reset once the ROM 'system' (Sculpt's system state) has
 * 'state: reset'. With 'reason: bootloader', the boot loader stays in
 * fastboot afterwards, otherwise it boots as after power-on.
 *
 * The boot loader takes the boot mode from two places, both written as by
 * the vendor kernel's reboot driver for the GS201 (pixel-reboot): the reboot
 * reason in a register of the PMU, writeable by the secure monitor only, and
 * the storage tag RSBM of the MAX77759's MAXQ controller, which is reached
 * via the registers of the PMIC (the I2c session, bus address 0x66). The
 * secure monitor is called via core's system control (managing_system: yes),
 * the reset is PSCI's SYSTEM_RESET.
 */

/*
 * SPDX-License-Identifier: MIT
 */

/* Genode includes */
#include <base/attached_rom_dataspace.h>
#include <base/component.h>
#include <base/rpc_client.h>
#include <i2c_session/connection.h>
#include <pd_session/pd_session.h>
#include <timer_session/connection.h>

namespace Gs201_reset {

	using namespace Genode;

	struct System_control;
	struct Main;
}


/**
 * Client of core's system-control interface, which issues an SMC with the
 * registers x0..x7 of the state and returns x0..x3
 */
struct Gs201_reset::System_control : Rpc_client<Pd_session::System_control>
{
	using State = Pd_session::Managing_system_state;

	explicit System_control(Capability<Pd_session::System_control> cap)
	: Rpc_client<Pd_session::System_control>(cap) { }

	State system_control(State const &state) override {
		return call<Rpc_system_control>(state); }

	void smc(addr_t func, addr_t a1, addr_t a2, addr_t a3)
	{
		State in { };
		in.r[0] = func; in.r[1] = a1; in.r[2] = a2; in.r[3] = a3;
		system_control(in);
	}
};


struct Gs201_reset::Main
{
	enum : addr_t {
		SMC_CMD_PRIV_REG  = 0x82000504,
		PRIV_REG_WRITE    = 1,
		PMU_REBOOT_REASON = 0x18060810,
		PSCI_SYSTEM_RESET = 0x84000009,
	};

	/* reboot reasons of pixel-reboot */
	enum : uint8_t { MODE_NORMAL = 0x00, MODE_BOOTLOADER = 0xfc };

	/* the PMIC's registers of a request to the MAXQ */
	enum : uint8_t {
		AP_DATAOUT0       = 0x81,   /* request, 32 bytes */
		AP_DATAOUT32      = 0xa1,   /* writing it starts the request */
		AP_DATAIN0        = 0xb1,   /* response */
		OPCODE_USER_WRITE = 0x82,   /* offset, length, data */
	};

	enum : unsigned {
		REQUEST_BYTES = 32,
		CHUNK_BYTES   = 7,     /* per message, after the register pointer */
		RESPONSE_MS   = 200,   /* the vendor driver's poll mode waits as long */
	};

	using Message     = I2c::Session::Message;
	using Transaction = I2c::Session::Transaction;

	Env &_env;

	Attached_rom_dataspace _system { _env, "system" };

	Timer::Connection _timer { _env };

	I2c::Connection _pmic { _env };

	Constructible<System_control> _system_control { };

	Signal_handler<Main> _system_handler {
		_env.ep(), *this, &Main::_handle_system };

	/**
	 * Write the boot mode to RSBM (user space offset 0, 4 bytes)
	 */
	bool _write_rsbm(uint8_t mode)
	{
		uint8_t const request[REQUEST_BYTES] {
			OPCODE_USER_WRITE, 0, 4, mode, 0, 0, 0x80 };

		try {
			for (unsigned i = 0; i < REQUEST_BYTES; i += CHUNK_BYTES) {
				Message m { Message::WRITE, uint8_t(AP_DATAOUT0 + i) };
				for (unsigned j = i; j < min(i + CHUNK_BYTES, REQUEST_BYTES); j++)
					m.add(request[j]);
				Transaction t { m };
				_pmic.transmit(t);
			}

			Transaction start { Message(Message::WRITE, AP_DATAOUT32, uint8_t(0)) };
			_pmic.transmit(start);

			_timer.msleep(RESPONSE_MS);

			Transaction response {
				Message(Message::WRITE, AP_DATAIN0),
				Message(Message::READ, uint8_t(0), uint8_t(0), uint8_t(0), uint8_t(0)) };
			_pmic.transmit(response);

			uint8_t const opcode = response.value(1).value(0);
			if (opcode != OPCODE_USER_WRITE) {
				warning("RSBM: response ", Hex(opcode), ", expected ",
				        Hex(OPCODE_USER_WRITE));
				return false;
			}
			return true;
		}
		catch (I2c::Session::Bus_error) {
			warning("RSBM: I2C transfer failed");
			return false;
		}
	}

	void _reset(bool bootloader)
	{
		uint8_t const mode = bootloader ? MODE_BOOTLOADER : MODE_NORMAL;

		log("reset", bootloader ? " into the boot loader" : "");

		_system_control->smc(SMC_CMD_PRIV_REG, PMU_REBOOT_REASON,
		                     PRIV_REG_WRITE, mode);

		if (!_write_rsbm(mode))
			warning("RSBM not written, the boot loader may boot as before");

		_system_control->smc(PSCI_SYSTEM_RESET, 0, 0, 0);

		error("PSCI SYSTEM_RESET returned");
	}

	void _handle_system()
	{
		_system.update();

		Node const &system = _system.node();

		if (system.attribute_value("state", String<16>()) != "reset")
			return;

		if (!_system_control.constructed()) {
			error("no reset without system control (managing_system: yes)");
			return;
		}

		_reset(system.attribute_value("reason", String<16>()) == "bootloader");
	}

	Main(Env &env) : _env(env)
	{
		Capability<Pd_session::System_control> const cap =
			_env.pd().system_control_cap(Affinity::Location());

		if (cap.valid())
			_system_control.construct(cap);
		else
			error("no system-control capability (managing_system missing?)");

		_system.sigh(_system_handler);
		_handle_system();
	}
};


void Component::construct(Genode::Env &env) { static Gs201_reset::Main main(env); }
