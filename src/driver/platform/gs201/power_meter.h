/*
 * \brief  Energy of the rails from the power meters (ODPM) of both PMICs
 * \author Ivan Loskutov
 * \date   2026-12-06
 *
 * The meters sit behind the ACPM firmware like the rest of the PMICs. They
 * are configured as the vendor's probe does it (odpm_configure_chip,
 * s2mpg1x_meter_sw_reset, odpm_configure_start_measurement), then read
 * every period: ASYNC_RD, the 12 accumulators, the count of samples. The
 * accumulators hold up to two hours of samples ('max-refresh-time-ms' of
 * the device tree), far more than a period. Without the reset, a meter
 * that the boot before a warm reset left running gave the same counts in
 * every period.
 */

/*
 * SPDX-License-Identifier: MIT
 */

#ifndef _SRC__DRIVER__PLATFORM__GS201__POWER_METER_H_
#define _SRC__DRIVER__PLATFORM__GS201__POWER_METER_H_

#include <os/reporter.h>
#include <timer_session/connection.h>
#include <odpm/meter.h>

#include <acpm.h>

namespace Driver { struct Power_meter; }


struct Driver::Power_meter : private Noncopyable
{
	using Chip = Odpm::Chip;

	Genode::Env &_env;
	Acpm        &_acpm;

	Timer::Connection  _timer    { _env };
	Expanding_reporter _reporter { _env, "power", "power" };

	struct State
	{
		bool     ok;
		uint64_t last_us;                     /* time of the last ASYNC_RD */
		uint64_t elapsed_ms;                  /* of the last period */
		uint64_t uw_s[Odpm::CHANNELS];        /* since the start */
		uint64_t uw[Odpm::CHANNELS];          /* average of the last period */
	};

	State _state[2] { };

	/* the timer of the periods; the polls sleep on the timer of the ACPM */
	uint64_t _now_us() { return _timer.elapsed_us(); }

	bool _update(Chip const &c, uint8_t reg, uint8_t val, uint8_t mask) {
		return _acpm._pmic_update(reg, val, mask, c.acpm_channel, Odpm::ADDR_METER); }

	bool _read(Chip const &c, uint8_t reg, unsigned count, uint8_t *buf) {
		return _acpm._pmic_bulk_read(Odpm::ADDR_METER, reg, count, buf, c.acpm_channel); }

	bool _configure(Chip const &c)
	{
		using namespace Odpm;

		bool ok = _update(c, CTRL1, INT_RATE << INT_RATE_SHIFT, INT_RATE_MASK)
		       && _update(c, CTRL2, EXT_RATE, EXT_RATE_MASK);

		for (unsigned i = 0; ok && i < CHANNELS; i++)
			ok = _update(c, uint8_t(MUXSEL0 + i), c.rails[i].mux, MUXSEL_MASK);

		/* the external channels are enabled while the external meter is off */
		return ok
		    && _update(c, BUCKEN1,     c.bucken(0), 0xff)
		    && _update(c, BUCKEN1 + 1, c.bucken(1), 0xff)
		    && _update(c, CTRL1, 0, EXT_METER_EN)
		    && _update(c, CTRL2, EXT_CHANNELS_ALL, EXT_CHANNEL_MASK)
		    && _update(c, CTRL1, METER_EN, METER_EN)
		    && _update(c, CTRL1, EXT_METER_EN, EXT_METER_EN)
		    /* accumulate power, not current, on all channels */
		    && _update(c, CTRL4, 0, 0xff)
		    && _update(c, CTRL4 + 1, 0, 0x0f);
	}

	/* restart of the meter, the rates and channels stay */
	bool _sw_reset(Chip const &c)
	{
		using namespace Odpm;

		bool const ok =
			_acpm._pmic_update(c.mt_trim, 0, SW_RESET, c.acpm_channel, ADDR_MT_TRIM) &&
			_acpm._pmic_update(c.mt_trim, SW_RESET, SW_RESET, c.acpm_channel, ADDR_MT_TRIM);

		/* at least 2 us (SW_RESET_DELAYTIME_US) */
		_acpm._timer.usleep(100);

		return ok && _update(c, CTRL1, METER_EN, METER_EN);
	}

	/**
	 * Move the accumulators to the readable registers
	 *
	 * \param time_us  time of the move
	 */
	bool _async_read(Chip const &c, uint64_t &time_us)
	{
		using namespace Odpm;

		if (!_update(c, CTRL2, ASYNC_RD, ASYNC_RD))
			return false;

		time_us = _now_us();

		for (unsigned i = 0; i <= ACQUISITION_POLLS; i++) {
			uint8_t v = 0;
			if (!_read(c, CTRL2, 1, &v))
				return false;
			if (!(v & ASYNC_RD))
				return true;
			_acpm._timer.usleep(ACQUISITION_US / ACQUISITION_POLLS);
		}
		return false;
	}

	void _measure(Chip const &c, State &s)
	{
		using namespace Odpm;

		uint64_t const before_us = _now_us();
		uint64_t time_us = 0;

		uint8_t acc[CHANNELS][ACC_BYTES] { };
		uint8_t count[COUNT_BYTES] { };

		bool ok = _async_read(c, time_us);
		for (unsigned i = 0; ok && i < CHANNELS; i++)
			ok = _read(c, uint8_t(ACC_DATA + i*ACC_BYTES), ACC_BYTES, acc[i]);
		ok = ok && _read(c, ACC_COUNT, COUNT_BYTES, count);

		if (!ok) {
			error("power: reading the meter of ", c.name, " failed");
			return;
		}

		uint64_t const elapsed_ms = (time_us - s.last_us) / 1000;
		uint64_t const refresh_ms = (_now_us() - before_us) / 1000;
		uint32_t const rate_uhz   = sampling_rate_uhz(count_value(count),
		                                              elapsed_ms, refresh_ms);
		s.last_us    = time_us;
		s.elapsed_ms = elapsed_ms;

		for (unsigned i = 0; i < CHANNELS; i++) {
			uint64_t const e = uw_s(acc_value(acc[i]), c.rails[i].resolution, rate_uhz);
			s.uw_s[i] += e;
			s.uw[i]    = elapsed_ms ? e*1000/elapsed_ms : 0;
		}
	}

	void _report()
	{
		_reporter.generate([&] (Generator &g) {
			g.attribute("ms", _state[0].elapsed_ms);
			for (unsigned n = 0; n < 2; n++) {
				if (!_state[n].ok)
					continue;
				Chip const &c = Odpm::CHIPS[n];
				for (unsigned i = 0; i < Odpm::CHANNELS; i++)
					g.node("rail", [&] {
						g.attribute("name",   c.rails[i].name);
						g.attribute("subsys", c.rails[i].subsys);
						g.attribute("uw",     _state[n].uw[i]);
						g.attribute("uw_s",   _state[n].uw_s[i]);
					});
			}
		});
	}

	void _handle_period()
	{
		for (unsigned n = 0; n < 2; n++)
			if (_state[n].ok)
				_measure(Odpm::CHIPS[n], _state[n]);
		_report();
	}

	Signal_handler<Power_meter> _period_handler {
		_env.ep(), *this, &Power_meter::_handle_period };

	Power_meter(Genode::Env &env, Acpm &acpm, uint64_t period_ms)
	:
		_env(env), _acpm(acpm)
	{
		for (unsigned n = 0; n < 2; n++) {
			Chip const &c = Odpm::CHIPS[n];
			uint64_t time_us = 0;

			/* the first ASYNC_RD clears the accumulators */
			_state[n].ok = _configure(c) && _sw_reset(c) && _async_read(c, time_us);
			_state[n].last_us = time_us;

			if (!_state[n].ok)
				error("power: configuring the meter of ", c.name, " failed");
		}

		_timer.sigh(_period_handler);
		uint64_t const ms = Genode::min(Genode::max(period_ms, (uint64_t)1000),
		                                (uint64_t)3600*1000);
		_timer.trigger_periodic(ms*1000);
	}
};

#endif /* _SRC__DRIVER__PLATFORM__GS201__POWER_METER_H_ */
