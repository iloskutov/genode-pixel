/*
 * \brief  Host test of the fuel-gauge conversions, the monitor's rules, the
 *         percentage shown, and the load of the battery's model
 * \author Ivan Loskutov
 * \date   2026-10-07
 *
 *   make -C repos/pixel/src/driver/battery/max77759/test
 */

/*
 * SPDX-License-Identifier: MIT
 */

#include <cstdio>

#include <gauge.h>
#include <model.h>
#include <model_data.h>

using namespace Max77759_gauge;

static int failures = 0, checks = 0;

#define CHECK(c) do { checks++; if (!(c)) { \
	std::printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

#define CHECK_EQ(a, b) do { checks++; long long _a = (a); long long _b = (b); if (_a != _b) { \
	std::printf("FAIL %s:%d %s == %s  (%lld vs %lld)\n", __FILE__, __LINE__, #a, #b, \
	            _a, _b); failures++; } } while (0)

static Registers raw_of(unsigned soc, unsigned vcell, unsigned current, unsigned avg,
                  unsigned temp, unsigned status = 0)
{
	Registers raw;
	raw.set(REP_SOC,      (unsigned short)soc);
	raw.set(VCELL,        (unsigned short)vcell);
	raw.set(CURRENT,      (unsigned short)current);
	raw.set(AVG_CURRENT,  (unsigned short)avg);
	raw.set(TEMP,         (unsigned short)temp);
	raw.set(STATUS,       (unsigned short)status);
	raw.set(REP_CAP,      3800);
	raw.set(FULL_CAP_REP, 4355);
	raw.set(TASK_PERIOD,  0x1680);
	raw.set(DEV_NAME,     0x6200);
	raw.set(VF_SOC,       0x3000);
	return raw;
}

static unsigned q8(double percent) { return (unsigned)(percent*256); }

static void test_display()
{
	/* rounded, capped, the real value while charging */
	{
		Display d;
		d.update(q8(40.4), true, false); CHECK_EQ(d.percent(), 40);
		d.update(q8(40.6), true, false); CHECK_EQ(d.percent(), 41);
		d.update(q8(0),    true, false); CHECK_EQ(d.percent(), 0);
		d.update(0xffff,   true, false); CHECK_EQ(d.percent(), 100);
	}

	/* never rises without a charger, follows down */
	{
		Display d;
		d.update(q8(50), false, false); CHECK_EQ(d.percent(), 50);
		d.update(q8(52), false, false); CHECK_EQ(d.percent(), 50);
		d.update(q8(48), false, false); CHECK_EQ(d.percent(), 48);
	}

	/* full at 97 %: 100 until 94 %, then down to the real value at 15 % */
	{
		Display d;
		d.update(q8(96), true,  false); CHECK_EQ(d.percent(), 96);
		d.update(q8(97), true,  true);  CHECK_EQ(d.percent(), 100);
		d.update(q8(97), false, false); CHECK_EQ(d.percent(), 100);
		d.update(q8(94), false, false); CHECK_EQ(d.percent(), 100);
		unsigned last = 100;
		for (double soc = 94; soc >= 0; soc -= 0.25) {
			d.update(q8(soc), false, false);
			CHECK(d.percent() <= last && last - d.percent() <= 1);
			last = d.percent();
			if (soc <= 15) CHECK_EQ(d.percent(), (unsigned)(soc + 0.5));
		}
	}

	/* the full flag of a gauge that is not full does not count */
	{
		Display d;
		d.update(q8(60), true, true); CHECK_EQ(d.percent(), 60);
	}

	/* no jump when the charger comes and goes, at any level */
	for (double start = 1; start <= 99; start += 1) {
		Display d;
		d.update(q8(97), true, true);
		for (double soc = 97; soc > start; soc -= 0.25)
			d.update(q8(soc), false, false);
		unsigned const shown = d.percent();
		for (unsigned i = 0; i < 10; i++) {
			d.update(q8(start < 97 ? start : 97), i % 2 == 0, false);
			CHECK(d.percent() + 1 >= shown && d.percent() <= shown + 1);
		}
		/* and charging ends at 100 */
		unsigned last = d.percent();
		for (double soc = start; soc <= 100; soc += 0.25) {
			d.update(q8(soc), true, false);
			CHECK(d.percent() >= last);
			last = d.percent();
		}
		CHECK_EQ(last, 100);
	}
}


/*
 * A gauge with a lock of the model table and of the extra configuration
 */
struct Fake_gauge
{
	U16  reg[256] { };
	bool table_ok = true, loads = true, locks = true;
	int  io_left  = -1;     /* accesses until the bus fails */
	int  loading  = 0;
	unsigned loads_done = 0, slept = 0;

	Fake_gauge()
	{
		reg[STATUS] = 0x82; reg[VF_SOC] = 0x2a00; reg[0x02] = 0x7f80;
		reg[FULL_CAP_REP] = 0xbb8; reg[REP_CAP] = 0x4df;
	}

	bool _io() { return io_left < 0 || (io_left > 0 && io_left--); }
	bool _table(U8 r)       { return r >= 0x80 && r < 0xb0; }
	bool _table_unlocked()  { return !locks || (reg[0x62] == 0x59 && reg[0x63] == 0xc4); }

	bool read(U8 r, U16 &v)
	{
		if (!_io()) return false;
		v = (_table(r) && !_table_unlocked()) ? (U16)0xffff : reg[r];
		return true;
	}

	bool write(U8 r, U16 v)
	{
		if (!_io()) return false;
		if (_table(r) && !_table_unlocked()) return true;
		if ((r == 0x48 || r == 0x49 || r == 0xb6 || r == 0xb7) && reg[0x60] != 0x80)
			return true;
		reg[r] = v;
		if (_table(r) && !table_ok) reg[r] ^= 1;
		if (r == 0xbb && (v & 0x20)) loading = 8;
		return true;
	}

	void sleep_ms(unsigned ms)
	{
		slept += ms;
		if (loading && loads && --loading == 0) {
			reg[0xbb] = (U16)(reg[0xbb] & ~0x20);
			reg[REP_CAP] = 0x350;
			loads_done++;
		}
	}
};


static void test_model()
{
	Model const &atl = models[0];
	CHECK_EQ(atl.battery_id, 1);
	CHECK_EQ(models[1].battery_id, 3);

	/* CRC-8 with polynomial 0x07: check value of the initial value 0xff */
	U8 const digits[] = { '1','2','3','4','5','6','7','8','9' };
	CHECK_EQ(Learned::crc8(digits, 9), 0xfb);

	/* learned state */
	U8 bytes[Learned::SIZE] { };
	auto set = [&] (unsigned i, unsigned v) {
		bytes[2*i] = (U8)v; bytes[2*i + 1] = (U8)(v >> 8);
		bytes[Learned::SIZE - 1] = Learned::crc8(bytes, Learned::SIZE - 1); };
	unsigned const words[] = { 0x0750, 0x1a10, 0x0820, 0x0123, 0x0830, 0x1e00,
	                           0x0d00, 0x0470, 0x03f0, 0x0600, 0x0600 };
	for (unsigned i = 0; i < Learned::NUM_WORDS; i++) set(i, words[i]);

	CHECK(Learned(bytes).valid(atl.params));
	Params const p = Learned(bytes).applied_to(atl.params);
	CHECK_EQ(p.rcomp0, 0x0750);
	CHECK_EQ(p.temp_co, 0x1a10);
	CHECK_EQ(p.full_cap_rep, 0x0820);
	CHECK_EQ(p.full_cap_nom, 0x0830);
	CHECK_EQ(p.dqacc, 0x0830 >> 2);
	CHECK_EQ(p.qr_table30, 0x03f0);
	CHECK_EQ(p.design_cap, atl.params.design_cap);

	bytes[4] ^= 1; CHECK(!Learned(bytes).valid(atl.params)); bytes[4] ^= 1;   /* CRC */
	set(2, 0x0a00); CHECK(!Learned(bytes).valid(atl.params));   /* > 110 % */
	set(2, 0);      CHECK(!Learned(bytes).valid(atl.params));
	set(2, 0x0820); CHECK( Learned(bytes).valid(atl.params));
	U8 empty[Learned::SIZE]; for (U8 &b : empty) b = 0xff;
	CHECK(!Learned(empty).valid(atl.params));

	/* a load that succeeds */
	{
		Fake_gauge g;
		CHECK(load_model(g, atl, p) == Load::OK);
		CHECK_EQ(g.loads_done, 1);
		for (unsigned i = 0; i < Model::TABLE_SIZE; i++)
			CHECK_EQ(g.reg[0x80 + i], atl.table[i]);
		CHECK_EQ(g.reg[0x62], 0); CHECK_EQ(g.reg[0x63], 0); CHECK_EQ(g.reg[0x60], 0);
		CHECK_EQ(g.reg[0x48], 0x2a00);                /* VFSOC0 = VFSOC */
		CHECK_EQ(g.reg[0xb6], 0x0830*75/100);
		CHECK_EQ(g.reg[0x49], 0x2241);
		CHECK_EQ(g.reg[FULL_CAP_REP], 0x0820);
		CHECK_EQ(g.reg[TASK_PERIOD], 0x2d00);
		CHECK_EQ(g.reg[0x02], 0x0280);                /* version, low byte kept */
		CHECK(g.reg[STATUS] & STATUS_POR);            /* not before 'finish_load' */

		CHECK(finish_load(g, 0x0040) == Load::OK);
		CHECK_EQ(g.reg[STATUS], 0x80);
		CHECK_EQ(g.reg[0x17], 0x80);
		g.reg[0x17] = 0x100;
		CHECK(finish_load(g, 0x0040) == Load::OK && g.reg[0x17] == 0x100);
		CHECK(finish_load(g, 0xffff) == Load::OK && g.reg[0x17] == 0x100);
	}

	/* failures keep STATUS_POR, end, and leave the table locked */
	{
		Fake_gauge g; g.table_ok = false;
		CHECK(load_model(g, atl, p) == Load::TABLE_MISMATCH);
		CHECK_EQ(g.reg[0x62], 0);
		CHECK_EQ(g.reg[FULL_CAP_REP], 0xbb8);
	}
	{ Fake_gauge g; g.locks = false; CHECK(load_model(g, atl, p) == Load::NOT_LOCKED); }
	{ Fake_gauge g; g.loads = false; CHECK(load_model(g, atl, p) == Load::TIMEOUT);
	  CHECK(g.slept <= 1000 && (g.reg[STATUS] & STATUS_POR)); }
	{ Fake_gauge g; g.reg[FSTAT] = 1; CHECK(load_model(g, atl, p) == Load::BUSY); }
	{ Fake_gauge g; g.reg[0xbb] = 0x20; CHECK(load_model(g, atl, p) == Load::BUSY); }

	/* the bus fails at any access: an error, never a load taken as good */
	int total = 0;
	{ Fake_gauge g; g.io_left = 1000000; load_model(g, atl, p); total = 1000000 - g.io_left; }
	for (int n = 0; n < total; n++) {
		Fake_gauge g; g.io_left = n;
		CHECK(load_model(g, atl, p) != Load::OK);
		CHECK(g.reg[STATUS] & STATUS_POR);
	}
}


int main()
{
	test_display();
	test_model();

	/* cell voltage: 78.125 uV */
	CHECK_EQ(voltage_mv(0), 0);
	CHECK_EQ(voltage_mv(0xd2a4), 4212);    /* 53924 * 78.125 uV */
	CHECK_EQ(voltage_mv(0xb400), 3600);
	CHECK_EQ(voltage_mv(0xffff), 5119);

	/* current: 312.5 uA per LSB at 5 mOhm, signed, positive = charging */
	CHECK_EQ(current_ma(0, 500), 0);
	CHECK_EQ(current_ma(3200, 500), 1000);
	CHECK_EQ(current_ma(0xfc18, 500), -312);            /* -1000 LSB */
	CHECK_EQ(current_ma((unsigned)-3200 & 0xffff, 500), -1000);
	CHECK_EQ(current_ma(0x7fff, 500), 10239);
	CHECK_EQ(current_ma(0x8000, 500), -10240);
	CHECK_EQ(current_ma(3200, 1000), 500);              /* 10 mOhm */
	CHECK_EQ(current_ma(3200, 0), 0);                   /* no division by zero */

	/* temperature: 1/256 degree C, signed */
	CHECK_EQ(temp_c(0x1d80), 29);
	CHECK_EQ(temp_c(0x0000), 0);
	CHECK_EQ(temp_c(0xf600), -10);
	CHECK_EQ(temp_c(0x7fff), 127);

	/* capacity: 1 mAh per LSB at 5 mOhm, 2 mAh with the 351 ms task period */
	CHECK_EQ(capacity_mah(4355, 500, 0x1680), 4355);
	CHECK_EQ(capacity_mah(2177, 500, 0x2d00), 4354);
	CHECK_EQ(capacity_mah(4355, 1000, 0x1680), 2177);
	CHECK_EQ(capacity_mah(4355, 0, 0x1680), 0);

	/* charging hysteresis on the average current */
	CHECK(!next_charging(false, 0));
	CHECK(!next_charging(false, 49));
	CHECK( next_charging(false, 50));
	CHECK( next_charging(true,  11));
	CHECK(!next_charging(true,  10));
	CHECK(!next_charging(true, -300));
	CHECK(!next_charging(false, 30));
	CHECK( next_charging(true,  30));

	/* the raw set keeps the read order and finds every register */
	{
		Registers raw;
		for (unsigned i = 0; i < NUM_REGS; i++)
			raw.value[i] = (unsigned short)(i + 1);
		for (unsigned i = 0; i < NUM_REGS; i++)
			CHECK_EQ(raw.get(read_order[i]), i + 1);
		CHECK_EQ(NUM_REGS, 12);
		CHECK_EQ(raw.get((Reg)0x18), 0);   /* a register that is not read */
	}

	/* a reading */
	{
		Reading const r(raw_of(0x5780, 0xd2a4, 0xfc18, 0xfc18, 0x1d80), RSENSE_DEFAULT);
		CHECK(r.valid);
		CHECK_EQ(r.soc, 0x5780);
		CHECK_EQ(r.voltage_mv, 4212);
		CHECK_EQ(r.current_ma, -312);
		CHECK_EQ(r.temp_c, 29);
		CHECK_EQ(r.capacity_mah, 3800);
		CHECK_EQ(r.full_mah, 4355);
		CHECK(!r.gauge_reset && !r.battery_absent);
	}

	/* status flags */
	{
		Reading const r(raw_of(0x5780, 0xd2a4, 0, 0, 0x1d80, STATUS_POR | STATUS_BST),
		                RSENSE_DEFAULT);
		CHECK(r.gauge_reset && r.battery_absent);
		CHECK_EQ(r.soc, 0x3000);   /* VF_SOC, REP_SOC has the wrong model */
	}

	/* what a dead bus looks like is not a reading */
	{
		Registers ones, zeros;
		for (unsigned i = 0; i < NUM_REGS; i++) ones.value[i] = 0xffff;
		CHECK(!Reading(ones,  RSENSE_DEFAULT).valid);
		CHECK(!Reading(zeros, RSENSE_DEFAULT).valid);
		CHECK(!Reading().valid);
		CHECK(!Reading(raw_of(0x5780, 0x6000, 0, 0, 0), RSENSE_DEFAULT).valid);  /* 1.9 V */
		CHECK( Reading(raw_of(0x0100, 0x9000, 0, 0, 0), RSENSE_DEFAULT).valid);  /* 2.88 V */
	}

	/* monitor: first reading is logged, then only changes */
	{
		Monitor m;
		Reading const a(raw_of(0x5780, 0xd2a4, 0xfc18, 0xfc18, 0x1d80), RSENSE_DEFAULT);

		Monitor::Action act = m.good(a);
		CHECK(act.report && act.log_reading && !act.log_back);
		CHECK(!m.charging && !m.stale && m.have_reading);

		act = m.good(a);
		CHECK(act.report && !act.log_reading);

		/* voltage moves, percent does not: no line */
		act = m.good(Reading(raw_of(0x57a0, 0xd200, 0xfc00, 0xfc18, 0x1e00), RSENSE_DEFAULT));
		CHECK(act.report && !act.log_reading);

		/* percent drops */
		act = m.good(Reading(raw_of(0x5640, 0xd200, 0xfc00, 0xfc18, 0x1e00), RSENSE_DEFAULT));
		CHECK(act.log_reading);
		CHECK_EQ(m.display.percent(), 86);

		/* charger plugged: average current turns positive */
		act = m.good(Reading(raw_of(0x5640, 0xd300, 3200, 3200, 0x1e00), RSENSE_DEFAULT));
		CHECK(act.log_reading && m.charging);

		/* inside the hysteresis band: stays, no line */
		act = m.good(Reading(raw_of(0x5640, 0xd300, 64, 64, 0x1e00), RSENSE_DEFAULT));  /* 20 mA */
		CHECK(!act.log_reading && m.charging);

		/* unplugged */
		act = m.good(Reading(raw_of(0x5640, 0xd200, 0xfc18, 0xfc18, 0x1e00), RSENSE_DEFAULT));
		CHECK(act.log_reading && !m.charging);
	}

	/* monitor: the first reading with a charger attached */
	{
		Monitor m;
		Monitor::Action const act =
			m.good(Reading(raw_of(0x3200, 0xc800, 3200, 3200, 0x1900), RSENSE_DEFAULT));
		CHECK(act.log_reading && m.charging);
	}

	/* monitor: failures, stale after three periods, recovery */
	{
		Monitor m;
		Reading const a(raw_of(0x5780, 0xd2a4, 0xfc18, 0xfc18, 0x1d80), RSENSE_DEFAULT);
		m.good(a);

		Monitor::Action act = m.failed();
		CHECK(act.log_failure && !act.report && !act.log_stale && !m.stale);
		act = m.failed();
		CHECK(!act.log_failure && !act.report && !m.stale);
		act = m.failed();
		CHECK(!act.log_failure && act.report && act.log_stale && m.stale);
		CHECK_EQ(m.display.percent(), 88);      /* the last values are kept */
		act = m.failed();
		CHECK(!act.log_failure && !act.report && !act.log_stale && m.stale);

		act = m.good(a);
		CHECK(act.report && act.log_back && !m.stale);
		CHECK(!act.log_reading);           /* same percent, same charging */
		CHECK_EQ(m.failures, 0);

		/* a new row of failures is logged again */
		act = m.failed();
		CHECK(act.log_failure);
	}

	/* monitor: failures before any reading never produce a report */
	{
		Monitor m;
		for (unsigned i = 0; i < 10; i++) {
			Monitor::Action const act = m.failed();
			CHECK(!act.report && !act.log_stale);
			CHECK_EQ(act.log_failure, i == 0);
		}
		CHECK(!m.stale && !m.have_reading);
	}

	if (failures)
		std::printf("test_gauge: FAILED (%d of %d checks)\n", failures, checks);
	else
		std::printf("test_gauge: passed (%d checks)\n", checks);
	return failures ? 1 : 0;
}
