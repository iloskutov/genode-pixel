/*
 * \brief  MAX77759 fuel gauge: load the battery's model after a reset
 * \author Ivan Loskutov
 * \date   2026-12-22
 *
 * No Genode dependency, covered by the host tests in test/.
 *
 * A gauge that lost its power (STATUS_POR, an empty battery) runs a default
 * model of another battery. The sequence below is the one of the reference
 * driver (google-modules/bms max_m5.c, max_m5_load_gauge_model): the model
 * table, the parameters, then Config2.LdMdl. What the gauge had learned
 * about the battery is restored from the pack's EEPROM, where Android saves
 * it. STATUS_POR is cleared last, so a load that fails halfway is repeated.
 *
 * 'Io' provides
 *
 *   bool read (uint8 reg, uint16 &value);
 *   bool write(uint8 reg, uint16 value);
 *   void sleep_ms(unsigned);
 */

/*
 * SPDX-License-Identifier: MIT
 */

#ifndef _MODEL_H_
#define _MODEL_H_

#include <gauge.h>

namespace Max77759_gauge {

	using U8  = unsigned char;
	using U16 = unsigned short;

	/* the registers of 'params' are those of the comments in 'load_model' */
	struct Params
	{
		U16 relax_cfg, learn_cfg, config, config2, full_soc_thr, full_cap_rep,
		    design_cap, dpacc, dqacc, full_cap_nom, v_empty,
		    qr_table00, qr_table10, qr_table20, qr_table30, rcomp0, temp_co,
		    ichg_term, tgain, toff, tcurve, misc_cfg, at_rate, convg_cfg,
		    filter_cfg, task_period;
	};

	struct Model
	{
		enum { TABLE_START = 0x80, TABLE_SIZE = 48 };

		char const *name;
		U8          battery_id;
		U8          version;
		U16         table[TABLE_SIZE];
		Params      params;
	};

	/* the EEPROM of the battery pack (google_eeprom.c) */
	enum Eeprom : U8 {
		EEPROM_BATTERY_ID = 0x17,   /* tag BRID, 1 byte */
		EEPROM_LEARNED    = 0x42,   /* tag GMSR, 'Learned::SIZE' bytes */
		EEPROM_CYCLES     = 0x5a,   /* tag CNHS, 2 bytes, units of 2 % */
	};

	struct Learned;

	enum class Load { OK, IO_ERROR, BUSY, TABLE_MISMATCH, VERIFY_FAILED,
	                  NOT_LOCKED, TIMEOUT };

	static inline char const *name(Load);

	template <typename IO>
	static inline Load load_model(IO &, Model const &, Params const &);

	template <typename IO>
	static inline Load finish_load(IO &, unsigned eeprom_cycles);
}


/**
 * What the gauge had learned, as Android saves it (struct model_state_save)
 */
struct Max77759_gauge::Learned
{
	enum { SIZE = 23, NUM_WORDS = 11 };

	/*
	 * rcomp0, tempco, fullcaprep, cycles, fullcapnom, qresidual00..30,
	 * cv_mixcap, halftime
	 */
	U16  word[NUM_WORDS] { };
	bool crc_ok = false;

	/* CRC-8, polynomial 0x07, most significant bit first, initially 0xff */
	static U8 crc8(U8 const *data, unsigned len)
	{
		unsigned crc = 0xff;
		for (unsigned i = 0; i < len; i++) {
			crc ^= data[i];
			for (unsigned bit = 0; bit < 8; bit++)
				crc = ((crc << 1) ^ ((crc & 0x80) ? 0x07 : 0)) & 0xff;
		}
		return (U8)crc;
	}

	Learned() { }

	explicit Learned(U8 const (&bytes)[SIZE])
	:
		crc_ok(crc8(bytes, SIZE - 1) == bytes[SIZE - 1])
	{
		for (unsigned i = 0; i < NUM_WORDS; i++)
			word[i] = (U16)(bytes[2*i] | (bytes[2*i + 1] << 8));
	}

	/* the checks of max_m5_check_state_data, and no zero capacity */
	bool valid(Params const &p) const
	{
		unsigned const max_cap = p.design_cap * 110u / 100;

		bool const residuals = word[5] != 0xffff || word[6] != 0xffff
		                    || word[7] != 0xffff || word[8] != 0xffff;

		return crc_ok && word[0] != 0xff && word[1] != 0xffff && residuals
		    && word[2] && word[2] <= max_cap
		    && word[4] && word[4] <= max_cap;
	}

	Params applied_to(Params p) const
	{
		p.rcomp0       = word[0];
		p.temp_co      = word[1];
		p.full_cap_rep = word[2];
		p.full_cap_nom = word[4];
		p.qr_table00   = word[5];
		p.qr_table10   = word[6];
		p.qr_table20   = word[7];
		p.qr_table30   = word[8];

		/* dQAcc belongs to FullCapNom (351 ms task period) */
		if (p.task_period == TASK_PERIOD_351MS) {
			if (p.dpacc == 0x3200) p.dqacc = (U16)(p.full_cap_nom >> 2);
			if (p.dpacc == 0x0c80) p.dqacc = (U16)(p.full_cap_nom >> 4);
		}
		return p;
	}
};


char const *Max77759_gauge::name(Load load)
{
	switch (load) {
	case Load::OK:             return "ok";
	case Load::IO_ERROR:       return "bus error";
	case Load::BUSY:           return "gauge busy";
	case Load::TABLE_MISMATCH: return "model table reads back different";
	case Load::VERIFY_FAILED:  return "parameter reads back different";
	case Load::NOT_LOCKED:     return "model table not locked";
	case Load::TIMEOUT:        return "model load did not finish";
	}
	return "unknown";
}


/**
 * Write the model and its parameters and let the gauge take them over
 */
template <typename IO>
Max77759_gauge::Load
Max77759_gauge::load_model(IO &io, Model const &model, Params const &p)
{
	enum : U8 {
		R_REP_CAP = 0x05, R_FULL_CAP_REP = 0x35, R_CONFIG2 = 0xbb, R_FSTAT = 0x3d,
		R_UNLOCK_CONFIG = 0x60, R_UNLOCK_TABLE = 0x62, R_VFSOC0 = 0x48,
		R_TALRT_TH = 0x02,
	};
	enum : U16 { UNLOCK_CONFIG = 0x80, FSTAT_DNR = 1u << 0, CONFIG2_LDMDL = 1u << 5,
	             CGAIN_DEFAULT = 0x0400 };

	U16 v = 0;

	/* the gauge has to have measured the cell */
	bool ready = false;
	for (unsigned i = 0; i < 20 && !ready; i++) {
		if (!io.read(R_FSTAT, v)) return Load::IO_ERROR;
		ready = !(v & FSTAT_DNR);
		if (!ready) io.sleep_ms(50);
	}
	if (!ready) return Load::BUSY;

	if (!io.read(R_CONFIG2, v)) return Load::IO_ERROR;
	if (v & CONFIG2_LDMDL)      return Load::BUSY;

	/*
	 * Model table
	 */
	auto lock_table = [&] (bool lock) {
		return io.write(R_UNLOCK_TABLE,     lock ? 0 : 0x59)
		    && io.write(R_UNLOCK_TABLE + 1, lock ? 0 : 0xc4); };

	/* true if each word of the table reads as 'expected(i)' */
	bool io_ok = true;
	auto table_is = [&] (auto const &expected) {
		bool same = true;
		for (unsigned i = 0; i < Model::TABLE_SIZE; i++) {
			U16 word = 0;
			io_ok &= io.read((U8)(Model::TABLE_START + i), word);
			same  &= (word == expected(i));
		}
		return io_ok && same; };

	bool written = false;
	for (unsigned attempt = 0; attempt < 3 && !written; attempt++) {
		io_ok = lock_table(false);
		for (unsigned i = 0; i < Model::TABLE_SIZE; i++)
			io_ok &= io.write((U8)(Model::TABLE_START + i), model.table[i]);
		written = table_is([&] (unsigned i) { return model.table[i]; });
	}
	bool const write_io_ok = io_ok;

	/* a locked table reads as all ones, lock it even if the write failed */
	bool locked = false;
	for (unsigned attempt = 0; attempt < 3 && !locked; attempt++) {
		io_ok  = lock_table(true);
		locked = table_is([] (unsigned) { return (U16)0xffff; });
	}
	if (!written) return write_io_ok ? Load::TABLE_MISMATCH : Load::IO_ERROR;
	if (!locked)  return io_ok       ? Load::NOT_LOCKED     : Load::IO_ERROR;

	/*
	 * Parameters, the first failure ends the sequence
	 */
	Load result = Load::OK;

	auto write = [&] (U8 reg, U16 value) {
		if (result == Load::OK && !io.write(reg, value))
			result = Load::IO_ERROR; };

	auto write_verify = [&] (U8 reg, U16 value) {
		for (unsigned attempt = 0; result == Load::OK && attempt < 3; attempt++) {
			U16 back = 0;
			if (!io.write(reg, value) || !io.read(reg, back))
				result = Load::IO_ERROR;
			else if (back == value)
				return;
		}
		if (result == Load::OK)
			result = Load::VERIFY_FAILED; };

	write_verify(R_REP_CAP, 0);
	write_verify(0x2a, p.relax_cfg);

	write_verify(R_UNLOCK_CONFIG, UNLOCK_CONFIG);

	U16 vfsoc = 0;
	if (result == Load::OK && !io.read(VF_SOC, vfsoc))
		result = Load::IO_ERROR;
	write_verify(R_VFSOC0, vfsoc);

	write_verify(0x28, p.learn_cfg);
	write       (0x1d, p.config);
	write       (R_CONFIG2, p.config2);
	write       (0x13, p.full_soc_thr);
	write_verify(R_FULL_CAP_REP, p.full_cap_rep);
	write_verify(0x18, p.design_cap);
	write_verify(0x46, p.dpacc);
	write_verify(0x45, p.dqacc);
	write_verify(0x23, p.full_cap_nom);
	write       (0x3a, p.v_empty);
	write_verify(0x12, p.qr_table00);
	write_verify(0x22, p.qr_table10);
	write_verify(0x32, p.qr_table20);
	write_verify(0x42, p.qr_table30);
	write_verify(0x38, p.rcomp0);
	write_verify(0x39, p.temp_co);
	write       (0x3c, p.task_period);
	write       (0x1e, p.ichg_term);
	write       (0x2c, p.tgain);
	write       (0x2d, p.toff);
	write       (0x2b, p.misc_cfg);

	write_verify(R_UNLOCK_CONFIG, UNLOCK_CONFIG);
	write       (0x04, p.at_rate);
	write_verify(0xb6, (U16)(p.full_cap_nom * 75u / 100));   /* CV_MixCap */
	write_verify(0xb7, 0x600);                               /* CV_HalfTime */
	write       (0x49, p.convg_cfg);

	/* lock the configuration in any case */
	bool const config_locked = io.write(R_UNLOCK_CONFIG, 0);
	if (result != Load::OK) return result;
	if (!config_locked)     return Load::IO_ERROR;

	write(0xb9, p.tcurve);
	write(0x29, p.filter_cfg);
	write(0x2e, CGAIN_DEFAULT);

	/* let the gauge load the model, usually 400 ms */
	if (result == Load::OK && !io.read(R_CONFIG2, v))
		result = Load::IO_ERROR;
	write(R_CONFIG2, (U16)(v | CONFIG2_LDMDL));
	if (result != Load::OK) return result;

	bool loaded = false;
	for (unsigned i = 0; i < 20 && !loaded; i++) {
		io.sleep_ms(50);
		U16 config2 = 0, rep_cap = 0;
		if (!io.read(R_CONFIG2, config2) || !io.read(R_REP_CAP, rep_cap))
			return Load::IO_ERROR;
		loaded = !(config2 & CONFIG2_LDMDL) && rep_cap;
	}
	if (!loaded) return Load::TIMEOUT;

	/* the version, by which Android recognizes its model */
	if (!io.read(R_TALRT_TH, v)) return Load::IO_ERROR;
	write_verify(R_TALRT_TH, (U16)((v & 0xff) | (model.version << 8)));

	return result;
}


/**
 * Restore the cycle count and mark the model as loaded
 *
 * \param eeprom_cycles  value of EEPROM_CYCLES, 0xffff if there is none
 */
template <typename IO>
Max77759_gauge::Load
Max77759_gauge::finish_load(IO &io, unsigned eeprom_cycles)
{
	enum : U8 { R_CYCLES = 0x17 };

	U16 v = 0;

	if (eeprom_cycles != 0xffff) {
		U16 const saved = (U16)((eeprom_cycles & 0x7fff) << 1);
		if (!io.read(R_CYCLES, v))                    return Load::IO_ERROR;
		if (saved > v && !io.write(R_CYCLES, saved))  return Load::IO_ERROR;
	}

	if (!io.read(STATUS, v))                          return Load::IO_ERROR;
	if (!io.write(STATUS, (U16)(v & ~STATUS_POR)))    return Load::IO_ERROR;
	if (!io.read(STATUS, v))                          return Load::IO_ERROR;

	return (v & STATUS_POR) ? Load::VERIFY_FAILED : Load::OK;
}

#endif /* _MODEL_H_ */
