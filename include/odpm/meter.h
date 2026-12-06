/*
 * \brief  On-device power meters (ODPM) of the PMICs S2MPG12 and S2MPG13
 * \author Ivan Loskutov
 * \date   2026-12-06
 *
 * Each PMIC accumulates the power of 12 channels (rails), sampled at an
 * internal rate for its regulators and at an external rate for the rails
 * measured by a shunt resistor. Writing ASYNC_RD to CTRL2 moves the
 * accumulators and the count of samples to readable registers and starts
 * them anew. Energy of a channel: accumulator * resolution * sampling
 * period, as in the vendor's drivers/iio/power/odpm-whi.c. The registers
 * are from include/linux/mfd/samsung/s2mpg1x-meter.h, s2mpg1x-register.h,
 * s2mpg12-register.h, s2mpg13-register.h (google-modules/soc/gs), the rails
 * and rates from the device tree of the Pixel 7 (LineageOS, 'odpm' nodes
 * of both PMICs). No Genode dependencies.
 */

/*
 * SPDX-License-Identifier: MIT
 */

#ifndef _INCLUDE__ODPM__METER_H_
#define _INCLUDE__ODPM__METER_H_

namespace Odpm {

	using uint8_t  = unsigned char;
	using uint16_t = unsigned short;
	using uint32_t = unsigned int;
	using uint64_t = unsigned long long;

	enum {
		CHANNELS = 12,

		/* I2C addresses within each PMIC, the 'type' of an ACPM command */
		ADDR_METER   = 0x0a,
		ADDR_MT_TRIM = 0x0e,

		/* meter registers, the same in both PMICs */
		CTRL1     = 0x08,
		CTRL2     = 0x09,
		CTRL4     = 0x0b,   /* accumulator mode, channels 0..7; CTRL5: 8..11 */
		BUCKEN1   = 0x0f,   /* BUCKEN2 follows */
		MUXSEL0   = 0x11,   /* one register per channel */
		ACC_DATA  = 0x63,   /* 6 bytes per channel, 41 bits */
		ACC_COUNT = 0xab,   /* 3 bytes, 20 bits */

		ACC_BYTES   = 6,
		COUNT_BYTES = 3,

		/* CTRL1 */
		METER_EN       = 1 << 0,
		EXT_METER_EN   = 1 << 1,
		INT_RATE_SHIFT = 2,
		INT_RATE_MASK  = 0x7 << INT_RATE_SHIFT,

		/* CTRL2 */
		ASYNC_RD         = 1 << 7,
		EXT_CHANNELS_ALL = 0x7 << 3,
		EXT_CHANNEL_MASK = 0x7 << 3,
		EXT_RATE_MASK    = 0x7,

		MUXSEL_MASK = 0x7f,

		/* MT_TRIM register of the chip: the meter restarts on a rising edge */
		SW_RESET = 1 << 7,

		/*
		 * Rates of the device tree: 'sample-rate-uhz' 125 Hz (INT_125HZ),
		 * 'sample-rate-external-uhz' 31.25 Hz (EXT_31P_25HZ)
		 */
		INT_RATE = 4,
		EXT_RATE = 2,

		/*
		 * Time the meter takes to move the accumulators at INT_RATE, and
		 * the steps of the poll for ASYNC_RD to clear (gs201)
		 */
		ACQUISITION_US = 8000,
		ACQUISITION_POLLS = 16,

		/* a refresh that takes longer makes the measured rate unreliable */
		MAX_REFRESH_MS = 100,

		/* fewer samples give too coarse an estimate of the rate */
		MIN_COUNT = 10,
	};

	static constexpr uint32_t INT_RATE_UHZ = 125000000;

	/* unsigned IQ30 of a resolution in mW per LSB */
	static constexpr uint32_t iq30(double v) { return uint32_t(v * (1u << 30)); }

	/* resolutions of the regulators (s2mpg1x-register.h, gs201) */
	static constexpr uint32_t CMS_BUCK  = iq30(0.006105006),
	                          CMD_BUCK  = iq30(0.012210012),
	                          CMT_BUCK  = iq30(0.018315018),
	                          DVS_NLDO_150 = iq30(0.000457875),
	                          PLDO_150  = iq30(0.000915751),
	                          PLDO_300  = iq30(0.001831502),
	                          NLDO_800  = iq30(0.002442002),
	                          DVS_NLDO_800 = iq30(0.001221001);

	/* external rails: voltage and shunt resolution, trim (gs201) */
	static constexpr uint32_t EXT_VRAIL  = iq30(2.1978021),
	                          EXT_VSHUNT = iq30(0.7935698),
	                          EXT_TRIM   = 1 << 3;

	/**
	 * Resolution of an external rail with the shunt 'shunt_uohm'
	 * (odpm_get_resolution_milli_iq30, with its rounding)
	 */
	static constexpr uint32_t external_resolution(uint32_t shunt_uohm)
	{
		uint64_t const raw_iq60 = (uint64_t)EXT_VRAIL * EXT_VSHUNT * EXT_TRIM
		                        / shunt_uohm;
		return uint32_t((raw_iq60 * 10) >> 30);
	}

	struct Rail
	{
		char const *name;         /* 'schematic-name' */
		char const *subsys;       /* 'subsys-name' */
		uint8_t     mux;          /* 'channel-mux-selection' */
		uint32_t    resolution;   /* mW per LSB, IQ30 */
		uint8_t     bucken_byte;  /* 'channel-en-byte-offset' of a buck */
		uint8_t     bucken_bit;   /* 'channel-en-index' of a buck, else 0 */
	};

	struct Chip
	{
		char const *name;
		uint8_t     acpm_channel;   /* 0: S2MPG12 (main), 1: S2MPG13 (sub) */
		uint8_t     mt_trim;        /* register of the meter reset */
		Rail        rails[CHANNELS];

		/* BUCKEN1 and BUCKEN2: the bucks of the channels */
		uint8_t bucken(unsigned byte) const
		{
			uint8_t v = 0;
			for (Rail const &r : rails)
				if (r.bucken_bit && r.bucken_byte == byte)
					v = uint8_t(v | r.bucken_bit);
			return v;
		}
	};

	/* the channels of the Pixel 7, in the order of the device tree */
	static Chip const CHIPS[2] = {
		{ "S2MPG12", 0, 0x29, {
			{ "VSYS_PWR_MMWAVE", "Cellular",    0x5c, external_resolution(10000), 0, 0 },
			{ "VSYS_PWR_MODEM",  "Modem",       0x5d, external_resolution(5000),  0, 0 },
			{ "VSYS_PWR_RFFE",   "Cellular",    0x5e, external_resolution(5000),  0, 0 },
			{ "S1M_VDD_MIF",     "MIF",         0x01, CMS_BUCK,     0, 0x01 },
			{ "S2M_VDD_CPUCL2",  "CPU(BIG)",    0x02, CMT_BUCK,     0, 0x02 },
			{ "S3M_VDD_CPUCL1",  "CPU(MID)",    0x03, CMD_BUCK,     0, 0x04 },
			{ "S4M_VDD_CPUCL0",  "CPU(LITTLE)", 0x04, CMS_BUCK,     0, 0x08 },
			{ "S5M_VDD_INT",     "INT",         0x05, CMT_BUCK,     0, 0x10 },
			{ "S8M_LLDO2",       "LDO",         0x08, CMS_BUCK,     0, 0x80 },
			{ "L15M_VDD_SLC_M",  "SLC",         0x2f, DVS_NLDO_800, 0, 0 },
			{ "S10M_VDD_TPU",    "TPU",         0x0a, CMT_BUCK,     1, 0x02 },
			{ "S6M_LLDO1",       "LDO",         0x06, CMS_BUCK,     0, 0x20 } } },
		{ "S2MPG13", 1, 0x34, {
			{ "VSYS_PWR_DISPLAY", "Display",    0x5c, external_resolution(10000), 0, 0 },
			{ "VSYS_PWR_WLAN_BT", "WLAN-BT",    0x5d, external_resolution(10000), 0, 0 },
			{ "L9S_GNSS_CORE",    "GPS",        0x29, DVS_NLDO_150, 0, 0 },
			{ "S1S_VDD_CAM",      "Multimedia", 0x01, CMT_BUCK,     0, 0x01 },
			{ "S2S_VDD_G3D",      "GPU",        0x02, CMT_BUCK,     0, 0x02 },
			{ "S4S_VDD2H_MEM",    "DDR",        0x04, CMS_BUCK,     0, 0x08 },
			{ "S5S_VDDQ_MEM",     "DDR",        0x05, CMS_BUCK,     0, 0x10 },
			{ "S8S_VDD_G3D_L2",   "GPU",        0x08, CMS_BUCK,     0, 0x80 },
			{ "S9S_VDD_AOC",      "AOC",        0x09, CMS_BUCK,     1, 0x01 },
			{ "L7S_SENSORS",      "Sensors",    0x27, PLDO_150,     0, 0 },
			{ "L14S_ALIVE",       "Alive",      0x2e, PLDO_300,     0, 0 },
			{ "L2S_PLL_MIPI_UFS", "PLL",        0x22, NLDO_800,     0, 0 } } },
	};

	static inline uint64_t acc_value(uint8_t const b[ACC_BYTES])
	{
		return  (uint64_t)b[0]        | (uint64_t)b[1] << 8
		     | (uint64_t)b[2] << 16   | (uint64_t)b[3] << 24
		     | (uint64_t)b[4] << 32   | (uint64_t)(b[5] & 1) << 40;
	}

	static inline uint32_t count_value(uint8_t const b[COUNT_BYTES])
	{
		return (uint32_t)b[0] | (uint32_t)b[1] << 8 | (uint32_t)(b[2] & 0xf) << 16;
	}

	/**
	 * Sampling rate from the count of samples over 'elapsed_ms', the
	 * configured one if the estimate is implausible (more than 12.5 % off,
	 * a slow refresh, too few samples)
	 */
	static inline uint32_t sampling_rate_uhz(uint32_t count, uint64_t elapsed_ms,
	                                         uint64_t refresh_ms)
	{
		if (count < MIN_COUNT || elapsed_ms == 0 || refresh_ms >= MAX_REFRESH_MS)
			return INT_RATE_UHZ;

		uint64_t const estimate = (uint64_t)count * 1000000000ull / elapsed_ms;

		if (estimate < (uint64_t)INT_RATE_UHZ*7/8 || estimate > (uint64_t)INT_RATE_UHZ*9/8)
			return INT_RATE_UHZ;

		return uint32_t(estimate);
	}

	/**
	 * Energy in uW*s of an accumulator (odpm_calculate_uW_sec)
	 */
	static inline uint64_t uw_s(uint64_t acc, uint32_t resolution, uint32_t rate_uhz)
	{
		uint64_t const period_ms_iq30 = (1000000000ull << 30) / rate_uhz;
		uint32_t const period_ms_iq22 = uint32_t(period_ms_iq30 >> 8);

		unsigned __int128 const mw_iq30   = (unsigned __int128)acc * resolution;
		unsigned __int128 const uw_s_iq52 = mw_iq30 * period_ms_iq22;

		return uint64_t(uw_s_iq52 >> 52);
	}
}

#endif /* _INCLUDE__ODPM__METER_H_ */
