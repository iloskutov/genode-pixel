/*
 * \brief  Battery state from the MAX77759 fuel gauge
 * \author Ivan Loskutov
 * \date   2026-10-07
 *
 * Reads the gauge through an I2c session every 'period_ms' and writes the
 * report 'battery':
 *
 *   battery | percent: 87 | voltage_mv: 4212 | current_ma: -312
 *           | charging: no | temp_c: 29
 *
 * 'current_ma' is positive while current flows into the battery. After
 * three failed periods in a row the last values get 'stale: yes'.
 *
 * A gauge that lost its power has forgotten the model of the battery. With
 * 'load_model: yes', the component loads it again (model.h), chosen by the
 * battery ID in the EEPROM of the battery pack, with what Android saved
 * there about the battery's aging. The EEPROM is a second I2c session,
 * "eeprom", and never written. Without 'load_model', no register of the
 * gauge is written: every access is a transaction of a one-byte write (the
 * register pointer) and a two-byte read. The registers and their units are
 * in gauge.h.
 *
 * Config: config | period_ms: 5000 | rsense_uohm: 5000 | load_model: no
 */

/*
 * SPDX-License-Identifier: MIT
 */

/* Genode includes */
#include <base/attached_rom_dataspace.h>
#include <base/component.h>
#include <i2c_session/connection.h>
#include <os/reporter.h>
#include <timer_session/connection.h>

/* local includes */
#include <gauge.h>
#include <model.h>
#include <model_data.h>

namespace Max77759_battery {

	using namespace Genode;
	using namespace Max77759_gauge;

	struct Main;
}


struct Max77759_battery::Main
{
	Env &_env;

	Attached_rom_dataspace _config { _env, "config" };

	uint64_t const _period_ms =
		max(_config.node().attribute_value("period_ms", (uint64_t)5000), (uint64_t)100);

	/* the gauge's unit of the sense resistor is 10 uOhm */
	unsigned const _rsense =
		_config.node().attribute_value("rsense_uohm", RSENSE_DEFAULT * 10U) / 10;

	I2c::Connection   _i2c   { _env };
	Timer::Connection _timer { _env };

	Expanding_reporter _reporter { _env, "battery", "battery" };

	Monitor _monitor { };

	/* loading the model after a reset of the gauge */
	struct Loader
	{
		enum { MAX_ATTEMPTS = 3 };

		I2c::Connection   eeprom;
		Timer::Connection timer;   /* blocking waits only */
		unsigned          attempts = 0;

		Loader(Env &env) : eeprom(env, "eeprom"), timer(env) { }
	};

	Constructible<Loader> _loader { };

	/**
	 * Read one register: pointer write, repeated start, two bytes
	 *
	 * \throw I2c::Session::Bus_error
	 */
	uint16_t _read(uint8_t reg)
	{
		using Message = I2c::Session::Message;

		I2c::Session::Transaction t {
			Message(Message::WRITE, reg),
			Message(Message::READ,  (uint8_t)0, (uint8_t)0) };

		_i2c.transmit(t);

		Message &data = t.value(1);

		return (uint16_t)(data.value(0) | (data.value(1) << 8));
	}

	/* the gauge as 'load_model' accesses it */
	struct Gauge_io
	{
		Main &_main;

		bool read(uint8_t reg, uint16_t &value)
		{
			try { value = _main._read(reg); return true; }
			catch (I2c::Session::Bus_error) { return false; }
		}

		bool write(uint8_t reg, uint16_t value)
		{
			using Message = I2c::Session::Message;

			I2c::Session::Transaction t {
				Message(Message::WRITE, reg, (uint8_t)value, (uint8_t)(value >> 8)) };

			try { _main._i2c.transmit(t); return true; }
			catch (I2c::Session::Bus_error) { return false; }
		}

		void sleep_ms(unsigned ms) { _main._loader->timer.msleep(ms); }
	};

	bool _read_eeprom(uint8_t offset, uint8_t *dst, unsigned len)
	{
		using Message = I2c::Session::Message;

		try {
			for (unsigned i = 0; i < len; i++) {
				I2c::Session::Transaction t {
					Message(Message::WRITE, (uint8_t)(offset + i)),
					Message(Message::READ,  (uint8_t)0) };
				_loader->eeprom.transmit(t);
				dst[i] = t.value(1).value(0);
			}
			return true;
		}
		catch (I2c::Session::Bus_error) { return false; }
	}

	/**
	 * Load the battery's model into a gauge that was reset
	 *
	 * \return true if the gauge has its model now
	 */
	bool _load_model()
	{
		uint8_t id = 0, saved[Learned::SIZE] { }, cycles[2] { };

		if (!_read_eeprom(EEPROM_BATTERY_ID, &id, 1)
		 || !_read_eeprom(EEPROM_LEARNED, saved, sizeof(saved))
		 || !_read_eeprom(EEPROM_CYCLES, cycles, sizeof(cycles))) {
			error("EEPROM of the battery not readable");
			return false;
		}

		for (Model const &model : models) {

			if (model.battery_id != id)
				continue;

			Learned const learned(saved);
			bool    const use_learned = learned.valid(model.params);

			Params const params = use_learned ? learned.applied_to(model.params)
			                                  : model.params;

			Gauge_io io { *this };

			Load result = load_model(io, model, params);

			if (result == Load::OK)
				result = finish_load(io, cycles[0] | (cycles[1] << 8));

			if (result != Load::OK) {
				error("loading the battery model ", model.name, " failed: ",
				      name(result));
				return false;
			}

			log("battery model ", model.name, " loaded, ",
			    use_learned ? "with the learned state of the EEPROM"
			                : "without learned state (none valid in the EEPROM)",
			    ", FullCapRep=", Hex(params.full_cap_rep),
			    " cycles=", Hex(cycles[0] | (cycles[1] << 8)));
			return true;
		}

		error("no model for battery ID ", id);
		return false;
	}

	bool _read_all(Registers &regs)
	{
		try {
			for (unsigned i = 0; i < NUM_REGS; i++)
				regs.value[i] = _read(read_order[i]);
			return true;
		}
		catch (I2c::Session::Bus_error) { }

		return false;
	}

	void _report()
	{
		Reading const &r = _monitor.last;

		_reporter.generate([&] (Generator &g) {
			g.attribute("percent",    _monitor.display.percent());
			g.attribute("voltage_mv", r.voltage_mv);
			g.attribute("current_ma", r.current_ma);
			g.attribute("charging",   _monitor.charging ? "yes" : "no");
			g.attribute("temp_c",     r.temp_c);
			if (_monitor.stale)
				g.attribute("stale", "yes");
		});
	}

	void _log_reading(Registers const &regs)
	{
		Reading const &r = _monitor.last;

		log(_monitor.display.percent(), "% ", r.voltage_mv, " mV ", r.current_ma, " mA (avg ",
		    r.avg_current_ma, ") ", _monitor.charging ? "charging " : "", r.temp_c,
		    " C, ", r.capacity_mah, " of ", r.full_mah, " mAh"
		    " | raw Status=", Hex(regs.get(STATUS)),
		    " RepSOC=",       Hex(regs.get(REP_SOC)),
		    " VFSOC=",        Hex(regs.get(VF_SOC)),
		    " VCell=",        Hex(regs.get(VCELL)),
		    " Current=",      Hex(regs.get(CURRENT)),
		    " AvgCurrent=",   Hex(regs.get(AVG_CURRENT)),
		    " Temp=",         Hex(regs.get(TEMP)),
		    " RepCap=",       Hex(regs.get(REP_CAP)),
		    " FullCapRep=",   Hex(regs.get(FULL_CAP_REP)),
		    " TaskPeriod=",   Hex(regs.get(TASK_PERIOD)),
		    " DevName=",      Hex(regs.get(DEV_NAME)));
	}

	bool _flags_logged = false;
	bool _periodic     = false;

	void _handle_period()
	{
		if (!_periodic) {
			_periodic = true;
			_timer.trigger_periodic(1000 * _period_ms);
		}

		Registers regs { };

		bool read_ok = _read_all(regs);

		Reading reading = read_ok ? Reading(regs, _rsense) : Reading();

		if (reading.valid && reading.gauge_reset && !reading.battery_absent
		 && _loader.constructed() && _loader->attempts < Loader::MAX_ATTEMPTS) {

			_loader->attempts++;

			if (_load_model()) {
				_loader->attempts = 0;

				/* the values of the default model do not count */
				_monitor.display = Display();

				read_ok = _read_all(regs);
				reading = read_ok ? Reading(regs, _rsense) : Reading();
			}
		}

		if (!reading.valid) {

			Monitor::Action const action = _monitor.failed();

			if (action.log_failure) {
				if (read_ok)
					error("implausible reading, ignored: VCell=", Hex(regs.get(VCELL)),
					      " RepSOC=", Hex(regs.get(REP_SOC)),
					      " Status=", Hex(regs.get(STATUS)),
					      " DevName=", Hex(regs.get(DEV_NAME)));
				else
					error("gauge not readable (bus error)");
			}
			if (action.log_stale)
				warning("no reading for ", (unsigned)STALE_AFTER,
				        " periods, the report is marked stale");
			if (action.report)
				_report();
			return;
		}

		Monitor::Action const action = _monitor.good(reading);

		if (action.log_back)
			log("gauge readable again");
		if (action.log_reading)
			_log_reading(regs);
		if (action.report)
			_report();

		if (!_flags_logged && (reading.gauge_reset || reading.battery_absent)) {
			_flags_logged = true;
			warning("gauge status ", Hex(regs.get(STATUS)), ":",
			        reading.gauge_reset    ? " reset since its model was loaded"
			                                 " (values of the default model)" : "",
			        reading.battery_absent ? " battery absent" : "");
		}
	}

	Signal_handler<Main> _period_handler { _env.ep(), *this, &Main::_handle_period };

	Main(Env &env) : _env(env)
	{
		if (_config.node().attribute_value("load_model", false))
			_loader.construct(_env);

		/*
		 * The first reading is taken one second after the start, not in the
		 * constructor: the I2C driver may still come up
		 */
		_timer.sigh(_period_handler);
		_timer.trigger_once(1000 * 1000);
	}
};


void Component::construct(Genode::Env &env)
{
	static Max77759_battery::Main main(env);
}
