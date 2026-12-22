/*
 * \brief  Rtc service of the RTC in the S2MPG12 PMIC
 * \author Ivan Loskutov
 * \date   2026-09-30
 *
 * The RTC is a function of the PMIC behind the ACPM firmware, whose mailbox
 * this driver owns, so that a separate RTC driver could not map it. The
 * service is read-only: the time is latched by toggling RTC_UPDATE.RUDR, then
 * the seven counter registers are read in one ACPM bulk transfer. The register
 * layout is from the vendor's rtc-s2mpg12.c.
 *
 * With 'allow_setting_rtc', the ROM 'set_rtc' (UTC, the attributes of
 * system_rtc's) sets the counters: written one by one, then taken over by
 * toggling RTC_UPDATE.WUDR, as the vendor's s2m_rtc_set_time does. The
 * RTC loses its 24-hour mode with an empty battery (17:34 then reads as 5:34
 * with the PM bit): it is set again at the start, as s2m_rtc_init_reg does.
 */

/*
 * SPDX-License-Identifier: MIT
 */

#ifndef _SRC__DRIVER__PLATFORM__GS201__RTC_H_
#define _SRC__DRIVER__PLATFORM__GS201__RTC_H_

#include <base/attached_rom_dataspace.h>
#include <base/heap.h>
#include <root/component.h>
#include <rtc_session/rtc_session.h>

#include <acpm.h>

namespace Driver { struct Pmic_rtc; }


struct Driver::Pmic_rtc
{
	enum {
		TYPE_RTC     = 0x02,   /* block of the RTC in the S2MPG12 */
		RTC_CTRL     = 0x00,
		MODEL24      = 1u << 1,
		RTC_UPDATE   = 0x01,
		RTC_SEC      = 0x06,   /* SEC MIN HOUR WEEK DAY MON YEAR */
		NUM_COUNTERS = 7,
		RUDR         = 1u << 0,
		WUDR         = 1u << 1,
		HOUR_PM      = 1u << 6,   /* the hour stays 0..23, PM marks 12..23 */
	};

	struct Session_component : Rpc_object<Rtc::Session>
	{
		Pmic_rtc &_rtc;

		Session_component(Pmic_rtc &rtc) : _rtc(rtc) { }

		void set_sigh(Signal_context_capability) override { }

		Rtc::Timestamp current_time() override { return _rtc._current_time(); }
	};

	struct Root : Root_component<Session_component>
	{
		Pmic_rtc &_rtc;

		Create_result _create_session(char const *) override {
			return *new (md_alloc()) Session_component(_rtc); }

		Root(Env &env, Allocator &md_alloc, Pmic_rtc &rtc)
		:
			Root_component<Session_component>(&env.ep().rpc_ep(), &md_alloc),
			_rtc(rtc)
		{ }
	};

	Env  &_env;
	Acpm &_acpm;

	Sliced_heap _sliced_heap { _env.ram(), _env.rm() };
	Root        _root        { _env, _sliced_heap, *this };

	/* latch the counters into the readable shadow registers */
	bool _latch()
	{
		using A = Acpm;

		if (!_acpm._pmic_update(RTC_UPDATE, 0, RUDR, A::PMIC_CHANNEL, TYPE_RTC))
			return false;
		_acpm._timer.usleep(50);

		if (!_acpm._pmic_update(RTC_UPDATE, RUDR, RUDR, A::PMIC_CHANNEL, TYPE_RTC))
			return false;
		_acpm._timer.usleep(1000);
		return true;
	}

	Rtc::Timestamp _current_time()
	{
		uint8_t c[NUM_COUNTERS] { };

		if (!_latch() || !_acpm._pmic_bulk_read(TYPE_RTC, RTC_SEC, NUM_COUNTERS, c)) {
			error("RTC: reading the PMIC counters failed");
			return { };
		}

		/* c[3] is the one-hot weekday */
		return Rtc::Timestamp { .microsecond = 0,
		                        .second      = c[0] & 0x7fu,
		                        .minute      = c[1] & 0x7fu,
		                        .hour        = c[2] & 0x1fu,
		                        .day         = c[4] & 0x1fu,
		                        .month       = c[5] & 0x0fu,
		                        .year        = (c[6] & 0x7fu) + 2000u };
	}

	/* weekday 0 (Sunday) .. 6 of a date, Sakamoto's method */
	static unsigned _weekday(unsigned y, unsigned m, unsigned d)
	{
		static unsigned const t[] { 0, 3, 2, 5, 0, 3, 5, 1, 4, 6, 2, 4 };
		if (m < 3) y -= 1;
		return (y + y/4 - y/100 + y/400 + t[m - 1] + d) % 7;
	}

	bool _write(Rtc::Timestamp const &ts)
	{
		using A = Acpm;

		uint8_t const c[NUM_COUNTERS] {
			(uint8_t)ts.second, (uint8_t)ts.minute,
			(uint8_t)(ts.hour | (ts.hour >= 12 ? HOUR_PM : 0)),
			(uint8_t)(1u << _weekday(ts.year, ts.month, ts.day)),
			(uint8_t)ts.day, (uint8_t)ts.month, (uint8_t)(ts.year - 2000) };

		for (unsigned i = 0; i < NUM_COUNTERS; i++)
			if (!_acpm._pmic_update((uint8_t)(RTC_SEC + i), c[i], 0xff,
			                        A::PMIC_CHANNEL, TYPE_RTC))
				return false;

		if (!_acpm._pmic_update(RTC_UPDATE, 0, WUDR, A::PMIC_CHANNEL, TYPE_RTC))
			return false;
		_acpm._timer.usleep(50);

		if (!_acpm._pmic_update(RTC_UPDATE, WUDR, WUDR, A::PMIC_CHANNEL, TYPE_RTC))
			return false;
		_acpm._timer.usleep(1000);
		return true;
	}

	/* 24-hour mode, the time that the 12-hour mode counted is kept */
	void _ensure_24h_mode()
	{
		using A = Acpm;

		uint8_t ctrl = 0, hour = 0;
		if (!_acpm._pmic_bulk_read(TYPE_RTC, RTC_CTRL, 1, &ctrl) || (ctrl & MODEL24))
			return;

		Rtc::Timestamp ts = _current_time();
		if (!_acpm._pmic_bulk_read(TYPE_RTC, RTC_SEC + 2, 1, &hour))
			return;
		ts.hour = ts.hour % 12 + ((hour & HOUR_PM) ? 12 : 0);

		if (_acpm._pmic_update(RTC_CTRL, MODEL24, 0xff, A::PMIC_CHANNEL, TYPE_RTC)
		 && _write(ts))
			log("RTC: 24-hour mode set, ", ts);
		else
			error("RTC: setting the 24-hour mode failed");
	}

	Constructible<Attached_rom_dataspace> _set_rtc_rom { };

	Signal_handler<Pmic_rtc> _set_rtc_handler {
		_env.ep(), *this, &Pmic_rtc::_handle_set_rtc };

	void _handle_set_rtc()
	{
		_set_rtc_rom->update();
		Node const node = _set_rtc_rom->node();

		Rtc::Timestamp const ts {
			.microsecond = 0,
			.second = node.attribute_value("second", 60u),
			.minute = node.attribute_value("minute", 60u),
			.hour   = node.attribute_value("hour",   24u),
			.day    = node.attribute_value("day",    0u),
			.month  = node.attribute_value("month",  0u),
			.year   = node.attribute_value("year",   0u) };

		/* the counters hold the years 2000..2099 */
		if (ts.second > 59 || ts.minute > 59 || ts.hour > 23
		 || ts.day < 1 || ts.day > 31 || ts.month < 1 || ts.month > 12
		 || ts.year < 2000 || ts.year > 2099)
			return;

		if (_write(ts))
			log("RTC: PMIC set to ", ts);
		else
			error("RTC: writing the PMIC counters failed");
	}

	Pmic_rtc(Env &env, Acpm &acpm, bool allow_setting)
	:
		_env(env), _acpm(acpm)
	{
		if (allow_setting) {
			_ensure_24h_mode();
			_set_rtc_rom.construct(_env, "set_rtc");
			_set_rtc_rom->sigh(_set_rtc_handler);
			_handle_set_rtc();
		}
		_env.parent().announce(_env.ep().manage(_root));
	}
};

#endif /* _SRC__DRIVER__PLATFORM__GS201__RTC_H_ */
