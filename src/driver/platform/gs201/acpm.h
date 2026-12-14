/*
 * \brief  Access to the PMICs, the CPU clocks, and the temperatures of the
 *         GS201 via the ACPM firmware
 * \author Ivan Loskutov
 * \date   2026-02-08
 *
 * The ACPM firmware runs on a Cortex-M core in the ALIVE domain and manages
 * all communication with the PMICs (S2MPG12 and S2MPG13), the voltages and
 * PLLs of the DVFS domains, and the thermal sensors. The application
 * processor talks to it via ring buffers in a shared SRAM and a mailbox as
 * doorbell, one channel per service.
 *
 * The IPC protocol is taken from the vendor's Linux driver
 * drivers/soc/google/acpm/ (acpm_ipc.c, acpm_mfd.c), the PMIC registers from
 * include/linux/mfd/samsung/s2mpg12-register.h and s2mpg13-register.h, the
 * DVFS commands from drivers/soc/google/cal-if/acpm_dvfs.c, the thermal
 * commands from drivers/thermal/samsung/exynos_acpm_tmu.c
 * (google-modules/soc/gs).
 */

/*
 * SPDX-License-Identifier: MIT
 */

#ifndef _SRC__DRIVER__PLATFORM__GS201__ACPM_H_
#define _SRC__DRIVER__PLATFORM__GS201__ACPM_H_

#include <base/attached_io_mem_dataspace.h>
#include <cpu/mmio_access.h>
#include <power.h>
#include <timer_session/connection.h>

namespace Driver { struct Acpm; }


struct Driver::Acpm : private Noncopyable
{
	Genode::Env &_env;
	Powers      &_powers;

	enum : addr_t {
		/* mailbox between the application processor and the firmware */
		MBOX_BASE = 0x18210000,
		MBOX_SIZE = 0x1000,

		/* SRAM shared with the firmware */
		SRAM_BASE = 0x18500000,
		SRAM_SIZE = 0x48000,
	};

	enum {
		/* mailbox registers */
		MBOX_INTGR1      = 0x0040,  /* doorbell to the firmware */
		MBOX_INTCR0      = 0x0024,  /* interrupt clear */

		/* init data of the firmware within the SRAM */
		ACPM_INITDATA_OFF = 0xA000,

		/* fields of the firmware's framework structure */
		FW_IPC_CHANNELS  = 8,
		FW_IPC_AP_MAX    = 24,

		/* sanity limit for the number of channels found in the SRAM */
		MAX_IPC_CHANNELS = 32,

		/* IPC-channel structure, 72 bytes each */
		IPC_CH_SIZE      = 72,
		IPC_CH_ID        = 0,
		IPC_CH_RX_REAR   = 16,
		IPC_CH_RX_FRONT  = 20,
		IPC_CH_RX_BASE   = 24,
		IPC_CH_TX_REAR   = 40,
		IPC_CH_TX_FRONT  = 44,
		IPC_CH_TX_BASE   = 48,
		IPC_CH_Q_LEN     = 52,
		IPC_CH_Q_ELEM_SZ = 56,

		/* IPC protocol: 6-bit sequence number in the first command word */
		ACPM_SEQ_NUM_SHIFT = 16,
		ACPM_SEQ_NUM_MASK  = 0x3f,
		ACPM_SEQ_NUM_FIRST = 1,
		ACPM_SEQ_NUM_LIMIT = 64,
		ACPM_PMIC_IPC_CH   = 2,
		ACPM_CMD_WORDS     = 4,

		/*
		 * DVFS channel ('acpm-ipc-channel = <0>' of acpm_dvfs in
		 * gs201.dtsi), commands and domain ids of cal-if/acpm_dvfs.c
		 */
		ACPM_DVFS_IPC_CH   = 0,
		DVFS_FREQ_REQ      = 0,
		DVFS_FREQ_GET      = 1,
		DVFS_MIF           = 0,   /* memory interface */
		DVFS_INT           = 1,   /* internal bus */
		DVFS_CPUCL0        = 2,   /* CPUs 0-3, Cortex-A55 */
		DVFS_CPUCL1        = 3,   /* CPUs 4-5, Cortex-A78 */
		DVFS_CPUCL2        = 4,   /* CPUs 6-7, Cortex-X1  */
		DVFS_G3D           = 5,   /* GPU */
		DVFS_G3DL2         = 6,   /* L2 of the GPU */
		DVFS_DISP          = 12,  /* display */

		/*
		 * Thermal channel ('acpm_tmu' in gs201.dtsi), request type and
		 * zone ids of thermal/samsung/exynos_acpm_tmu.h and gs201-b0.dts
		 */
		ACPM_TMU_IPC_CH    = 9,
		TMU_IPC_READ_TEMP  = 0x02,
		TMU_ZONE_BIG       = 0,   /* CPUs 6-7 */
		TMU_ZONE_MID       = 1,   /* CPUs 4-5 */
		TMU_ZONE_LITTLE    = 2,   /* CPUs 0-3 */

		/*
		 * Number of times the receive queue is polled for the response to
		 * a command. It is a bound for the busy waiting, not a time: a
		 * firmware that does not answer must not block the driver forever.
		 */
		MAX_RESPONSE_POLLS = 500000,

		/* PMIC access */
		PMIC_TYPE_PM     = 0x01,
		PMIC_CHANNEL     = 0,       /* S2MPG12, main PMIC */
		PMIC_CHANNEL_SUB = 1,       /* S2MPG13, sub PMIC  */
		ACPM_FUNC_UPDATE = 2,
		ACPM_FUNC_BULK_READ = 3,
		ACPM_BULK_COUNT_SHIFT = 8,
		ACPM_BULK_DATA_WORD   = 2,
		ACPM_BULK_MAX         = 8,

		/*
		 * Layout of a PMIC command. First word: register in bits 0..7,
		 * PMIC type in bits 8..11, PMIC channel in bits 12..15. Second
		 * word of an update: function in bits 0..7, value in bits 8..15,
		 * mask in bits 16..23.
		 */
		PMIC_TYPE_SHIFT         = 8,
		PMIC_CHANNEL_SHIFT      = 12,
		PMIC_CHANNEL_MASK       = 0xf,
		ACPM_UPDATE_VALUE_SHIFT = 8,
		ACPM_UPDATE_MASK_SHIFT  = 16,

		/* response: status in the topmost byte of the second word, 0 is ok */
		ACPM_STATUS_SHIFT = 24,
		ACPM_STATUS_MASK  = 0xff,
	};

	Attached_io_mem_dataspace _mbox_ds { _env, MBOX_BASE, MBOX_SIZE, false };
	Attached_io_mem_dataspace _sram_ds { _env, SRAM_BASE, SRAM_SIZE, false };

	addr_t const _mbox_base = (addr_t)_mbox_ds.local_addr<void>();
	addr_t const _sram_base = (addr_t)_sram_ds.local_addr<void>();

	struct Ipc_channel
	{
		addr_t   tx_front    = 0;
		addr_t   tx_rear     = 0;
		addr_t   tx_base     = 0;
		addr_t   rx_front    = 0;
		addr_t   rx_rear     = 0;
		addr_t   rx_base     = 0;
		unsigned q_len       = 0;
		unsigned q_elem_size = 0;
		unsigned id          = 0;
		bool     valid       = false;
	};

	Ipc_channel _pmic_ch { };
	Ipc_channel _dvfs_ch { };
	Ipc_channel _tmu_ch  { };
	uint8_t     _seq = ACPM_SEQ_NUM_FIRST;

	uint32_t _sram_read32(unsigned off)
	{
		return Hw::mmio_read<uint32_t>(_sram_base + off);
	}

	/*
	 * Reads of the firmware's data within the SRAM, 0 outside of it
	 */
	uint32_t sram_read32(unsigned off)
	{
		return (off + 4 <= SRAM_SIZE) ? _sram_read32(off) : 0;
	}

	uint16_t sram_read16(unsigned off)
	{
		return (off + 2 <= SRAM_SIZE) ? Hw::mmio_read<uint16_t>(_sram_base + off) : 0;
	}

	uint8_t sram_read8(unsigned off)
	{
		return (off + 1 <= SRAM_SIZE) ? Hw::mmio_read<uint8_t>(_sram_base + off) : 0;
	}

	void _mbox_write(unsigned off, uint32_t val)
	{
		Hw::mmio_write<uint32_t>(_mbox_base + off, val);
	}

	void _init_ipc()
	{
		unsigned const channels_off = _sram_read32(ACPM_INITDATA_OFF
		                                           + FW_IPC_CHANNELS);
		unsigned const num_channels = _sram_read32(ACPM_INITDATA_OFF
		                                           + FW_IPC_AP_MAX);

		if (!channels_off || num_channels > MAX_IPC_CHANNELS)
			return;

		for (unsigned i = 0; i < num_channels; i++) {

			unsigned const ch_off = channels_off + i*IPC_CH_SIZE;
			unsigned const id     = _sram_read32(ch_off + IPC_CH_ID);

			if (id != ACPM_PMIC_IPC_CH && id != ACPM_DVFS_IPC_CH
			 && id != ACPM_TMU_IPC_CH)
				continue;

			Ipc_channel &ch = (id == ACPM_PMIC_IPC_CH) ? _pmic_ch
			                : (id == ACPM_DVFS_IPC_CH) ? _dvfs_ch : _tmu_ch;

			/* the firmware's receive queue is our transmit queue */
			ch.tx_front    = _sram_base + _sram_read32(ch_off + IPC_CH_RX_FRONT);
			ch.tx_rear     = _sram_base + _sram_read32(ch_off + IPC_CH_RX_REAR);
			ch.tx_base     = _sram_base + _sram_read32(ch_off + IPC_CH_RX_BASE);

			ch.rx_front    = _sram_base + _sram_read32(ch_off + IPC_CH_TX_FRONT);
			ch.rx_rear     = _sram_base + _sram_read32(ch_off + IPC_CH_TX_REAR);
			ch.rx_base     = _sram_base + _sram_read32(ch_off + IPC_CH_TX_BASE);

			ch.q_len       = _sram_read32(ch_off + IPC_CH_Q_LEN);
			ch.q_elem_size = _sram_read32(ch_off + IPC_CH_Q_ELEM_SZ);
			ch.id          = id;
			ch.valid       = ch.q_len > 0;
		}

		if (!_pmic_ch.valid)
			Genode::error("ACPM firmware provides no PMIC channel");
	}

	/**
	 * Send a command and wait for its response, which replaces 'cmd'
	 *
	 * \param response  false for a command the firmware does not answer
	 */
	bool _send(Ipc_channel const &ch, uint32_t cmd[ACPM_CMD_WORDS],
	           bool const response = true)
	{
		if (!ch.valid) return false;

		auto read32  = [] (addr_t va) {
			return Hw::mmio_read<uint32_t>(va); };
		auto write32 = [] (addr_t va, uint32_t v) {
			Hw::mmio_write<uint32_t>(va, v); };

		uint8_t const seq = _seq;
		if (++_seq >= ACPM_SEQ_NUM_LIMIT) _seq = ACPM_SEQ_NUM_FIRST;

		cmd[0] |= ((uint32_t)seq & ACPM_SEQ_NUM_MASK) << ACPM_SEQ_NUM_SHIFT;

		unsigned const tx_front = read32(ch.tx_front);
		unsigned const tx_rear  = read32(ch.tx_rear);
		unsigned const next     = (tx_front + 1) % ch.q_len;

		if (next == tx_rear)
			return false;

		addr_t const slot = ch.tx_base + ch.q_elem_size*tx_front;
		for (unsigned w = 0; w < ACPM_CMD_WORDS; w++)
			write32(slot + w*sizeof(uint32_t), cmd[w]);

		write32(ch.tx_front, next);
		_mbox_write(MBOX_INTGR1, 1u << ch.id);

		if (!response)
			return true;

		for (unsigned poll = 0; poll < MAX_RESPONSE_POLLS; poll++) {

			unsigned const rx_front = read32(ch.rx_front);
			unsigned       rx_rear  = read32(ch.rx_rear);

			if (rx_rear == rx_front)
				continue;

			while (rx_rear != rx_front) {

				addr_t   const rslot   = ch.rx_base + ch.q_elem_size*rx_rear;
				uint32_t const w0      = read32(rslot);
				unsigned const rsp_seq = (w0 >> ACPM_SEQ_NUM_SHIFT)
				                       & ACPM_SEQ_NUM_MASK;

				if (rsp_seq == seq) {
					cmd[0] = w0;
					for (unsigned w = 1; w < ACPM_CMD_WORDS; w++)
						cmd[w] = read32(rslot + w*sizeof(uint32_t));

					rx_rear = (rx_rear + 1) % ch.q_len;
					write32(ch.rx_rear, rx_rear);
					write32(ch.rx_rear, rx_front);
					_mbox_write(MBOX_INTCR0, 1u << ch.id);
					return true;
				}
				rx_rear = (rx_rear + 1) % ch.q_len;
			}
			write32(ch.rx_rear, rx_front);
			_mbox_write(MBOX_INTCR0, 1u << ch.id);
		}

		return false;
	}

	bool dvfs_available() const { return _dvfs_ch.valid; }
	bool tmu_available()  const { return _tmu_ch.valid; }

	/**
	 * Current rate of a DVFS domain in kHz as the firmware knows it, 0 if
	 * the request failed
	 */
	uint32_t dvfs_rate(unsigned domain)
	{
		uint32_t cmd[ACPM_CMD_WORDS] = { domain, 0, DVFS_FREQ_GET,
		                                 (uint32_t)_timer.elapsed_ms() };

		return _send(_dvfs_ch, cmd) ? cmd[1] : 0;
	}

	/**
	 * Ask the firmware to set the rate of a DVFS domain, it does not answer
	 * for the CPU clusters
	 *
	 * \return false if the channel's queue is full
	 */
	bool dvfs_request(unsigned domain, uint32_t khz)
	{
		uint32_t cmd[ACPM_CMD_WORDS] = { domain, khz, DVFS_FREQ_REQ,
		                                 (uint32_t)_timer.elapsed_ms() };

		return _send(_dvfs_ch, cmd, false);
	}

	struct Tmu_reading { bool ok; int ret; unsigned temp_c; };

	/**
	 * Temperature of a thermal zone as the firmware measures it
	 *
	 * Request: word 1 = type | zone << 16. Reply: word 1 = type | ret << 8 |
	 * zone << 16 | temperature << 24 (degrees Celsius).
	 */
	Tmu_reading tmu_temp(unsigned zone)
	{
		uint32_t cmd[ACPM_CMD_WORDS] = { 0, TMU_IPC_READ_TEMP | (zone << 16), 0, 0 };

		if (!_send(_tmu_ch, cmd))
			return { false, 0, 0 };

		return { true, (int)(int8_t)((cmd[1] >> 8) & 0xff), (cmd[1] >> 24) & 0xff };
	}

	/**
	 * Update the bits of a PMIC register that are selected by 'mask'
	 */
	bool _pmic_update(uint8_t reg, uint8_t val, uint8_t mask, uint8_t channel,
	                  uint8_t type = PMIC_TYPE_PM)
	{
		uint32_t cmd[ACPM_CMD_WORDS] = { 0 };

		cmd[0] = ((uint32_t)reg)
		       | ((uint32_t)type << PMIC_TYPE_SHIFT)
		       | ((uint32_t)(channel & PMIC_CHANNEL_MASK) << PMIC_CHANNEL_SHIFT);
		cmd[1] = (uint32_t)ACPM_FUNC_UPDATE
		       | ((uint32_t)val  << ACPM_UPDATE_VALUE_SHIFT)
		       | ((uint32_t)mask << ACPM_UPDATE_MASK_SHIFT);

		if (!_send(_pmic_ch, cmd))
			return false;

		return ((cmd[1] >> ACPM_STATUS_SHIFT) & ACPM_STATUS_MASK) == 0;
	}

	/**
	 * Read up to 'ACPM_BULK_MAX' consecutive registers of a PMIC block
	 */
	bool _pmic_bulk_read(uint8_t type, uint8_t reg, unsigned count, uint8_t *buf,
	                     uint8_t channel = PMIC_CHANNEL)
	{
		if (count > ACPM_BULK_MAX)
			return false;

		uint32_t cmd[ACPM_CMD_WORDS] = { 0 };

		cmd[0] = ((uint32_t)reg)
		       | ((uint32_t)type << PMIC_TYPE_SHIFT)
		       | ((uint32_t)(channel & PMIC_CHANNEL_MASK) << PMIC_CHANNEL_SHIFT);
		cmd[1] = (uint32_t)ACPM_FUNC_BULK_READ | (count << ACPM_BULK_COUNT_SHIFT);

		if (!_send(_pmic_ch, cmd))
			return false;

		if (((cmd[1] >> ACPM_STATUS_SHIFT) & ACPM_STATUS_MASK) != 0)
			return false;

		for (unsigned i = 0; i < count; i++)
			buf[i] = (uint8_t)(cmd[ACPM_BULK_DATA_WORD + i/4] >> (8*(i % 4)));

		return true;
	}

	/*
	 * Supplies of the panel: vci is LDO27 of the S2MPG12, vddi is BUCKA of
	 * the S2MPG13. The boot loader leaves both on. They are never switched
	 * off here because BUCKA may supply more than the panel, and switching
	 * it off would blank the display.
	 */
	struct Panel_power : Driver::Power
	{
		Acpm &_acpm;

		enum {
			S2MPG12_L27M_CTRL  = 0x46, L27M_EN_MASK  = 0x80,
			S2MPG13_BUCKA_CTRL = 0x26, BUCKA_EN_MASK = 0xC0,
		};

		Panel_power(Powers &powers, Acpm &acpm)
		:
			Driver::Power(powers, "panel-power"), _acpm(acpm)
		{ }

		void _on() override
		{
			bool const ok =
				_acpm._pmic_update(S2MPG12_L27M_CTRL, L27M_EN_MASK,
				                   L27M_EN_MASK, PMIC_CHANNEL)
			 && _acpm._pmic_update(S2MPG13_BUCKA_CTRL, BUCKA_EN_MASK,
				                   BUCKA_EN_MASK, PMIC_CHANNEL_SUB);
			if (!ok)
				Genode::warning("could not switch on the panel supplies");
		}

		void _off() override { }
	};

	Panel_power _panel_power { _powers, *this };

	/*
	 * Supplies of the touchscreen: LDO25 and LDO26 of the S2MPG12, given
	 * 5 ms to settle after switching them on
	 */
	struct Touch_power : Driver::Power
	{
		Acpm &_acpm;

		enum {
			S2MPG12_L25M_CTRL = 0x44, L25M_EN_MASK = 0x80,
			S2MPG12_L26M_CTRL = 0x45, L26M_EN_MASK = 0xC0,
			SETTLE_MS = 5,
		};

		Touch_power(Powers &powers, Acpm &acpm)
		:
			Driver::Power(powers, "touch-power"), _acpm(acpm)
		{ }

		void _on() override
		{
			bool const ok =
				_acpm._pmic_update(S2MPG12_L25M_CTRL, L25M_EN_MASK,
				                   L25M_EN_MASK, PMIC_CHANNEL)
			 && _acpm._pmic_update(S2MPG12_L26M_CTRL, L26M_EN_MASK,
				                   L26M_EN_MASK, PMIC_CHANNEL);
			if (!ok)
				Genode::warning("could not switch on the touchscreen supplies");

			_acpm._timer.msleep(SETTLE_MS);
		}

		void _off() override
		{
			_acpm._pmic_update(S2MPG12_L26M_CTRL, 0, L26M_EN_MASK, PMIC_CHANNEL);
			_acpm._pmic_update(S2MPG12_L25M_CTRL, 0, L25M_EN_MASK, PMIC_CHANNEL);
		}
	};

	/*
	 * Supplies of the USB PHYs: LDO7M to LDO10M of the S2MPG12, switched in
	 * LDO_CTRL1 with two mode bits each, 1 (on while awake) for LDO7M and
	 * LDO8M and 3 (on) for LDO9M and LDO10M, as the vendor's device tree
	 * sets them up. They stay on, the boot loader leaves them on as well.
	 */
	struct Usb_rails : Driver::Power
	{
		Acpm &_acpm;

		enum { S2MPG12_LDO_CTRL1 = 0x48, LDO_CTRL1_ON = 0xf5, SETTLE_MS = 1 };

		Usb_rails(Powers &powers, Acpm &acpm)
		:
			Driver::Power(powers, "usb-rails"), _acpm(acpm)
		{ }

		void _on() override
		{
			if (!_acpm._pmic_update(S2MPG12_LDO_CTRL1, LDO_CTRL1_ON, 0xff,
			                        PMIC_CHANNEL))
				Genode::warning("could not switch on the USB supplies");

			_acpm._timer.msleep(SETTLE_MS);
		}

		void _off() override { }
	};

	/*
	 * Sensor rails of the AoC: LDO7S (sensor_1v8) and LDO5S (sensor_3v3) of
	 * the S2MPG13, the 'sensor_power_list' of its device-tree node. The
	 * vendor's AoC driver switches them on at probe. They stay on while the
	 * AoC runs.
	 */
	struct Sensor_power : Driver::Power
	{
		Acpm &_acpm;

		enum {
			S2MPG13_L5S_CTRL = 0x30, S2MPG13_L7S_CTRL = 0x32, EN_MASK = 0x80,
			SETTLE_MS = 10,
		};

		Sensor_power(Powers &powers, Acpm &acpm)
		:
			Driver::Power(powers, "sensor-power"), _acpm(acpm)
		{ }

		void _on() override
		{
			bool const ok =
				_acpm._pmic_update(S2MPG13_L7S_CTRL, EN_MASK, EN_MASK,
				                   PMIC_CHANNEL_SUB)
			 && _acpm._pmic_update(S2MPG13_L5S_CTRL, EN_MASK, EN_MASK,
				                   PMIC_CHANNEL_SUB);
			if (!ok)
				Genode::warning("could not switch on the sensor supplies of the AoC");

			_acpm._timer.msleep(SETTLE_MS);
		}

		void _off() override { }
	};

	/*
	 * Supplies of the three PDM microphones: LDO20M (DMIC1) of the S2MPG12,
	 * LDO20S (DMIC2) and LDO19S (DMIC3) of the S2MPG13, mode 3 (on) in the
	 * enable field. On Android the regulator core switches them on as
	 * 'regulator-always-on', no audio driver touches them; the boot loader
	 * leaves them off, and unpowered microphones make the AoC capture
	 * digital silence. The voltage code (1.8 V) stays as it is.
	 */
	struct Dmic_power : Driver::Power
	{
		Acpm &_acpm;

		enum {
			S2MPG12_L20M_CTRL = 0x3f, S2MPG13_L19S_CTRL = 0x3e,
			S2MPG13_L20S_CTRL = 0x3f, EN_MASK = 0xc0, SETTLE_MS = 10,
		};

		Dmic_power(Powers &powers, Acpm &acpm)
		:
			Driver::Power(powers, "dmic-power"), _acpm(acpm)
		{ }

		void _on() override
		{
			bool const ok =
				_acpm._pmic_update(S2MPG12_L20M_CTRL, EN_MASK, EN_MASK,
				                   PMIC_CHANNEL)
			 && _acpm._pmic_update(S2MPG13_L20S_CTRL, EN_MASK, EN_MASK,
				                   PMIC_CHANNEL_SUB)
			 && _acpm._pmic_update(S2MPG13_L19S_CTRL, EN_MASK, EN_MASK,
				                   PMIC_CHANNEL_SUB);
			if (!ok)
				Genode::warning("could not switch on the microphone supplies");

			_acpm._timer.msleep(SETTLE_MS);
		}

		void _off() override { }
	};

	/*
	 * Supplies of the GNSS receiver: LDO9S (core), LDO10S (RF), and LDO11S
	 * (aux) of the S2MPG13, the enable bit 7 of each. On Android the
	 * regulator core switches them on as 'regulator-always-on', the GNSS
	 * driver does not touch them; without them the receiver never answers
	 * its MCU request. The voltage codes stay as they are.
	 */
	struct Gnss_power : Driver::Power
	{
		Acpm &_acpm;

		enum {
			S2MPG13_L9S_CTRL = 0x34, S2MPG13_L10S_CTRL = 0x35,
			S2MPG13_L11S_CTRL = 0x36, EN_MASK = 0x80, SETTLE_MS = 10,
		};

		Gnss_power(Powers &powers, Acpm &acpm)
		:
			Driver::Power(powers, "gnss-power"), _acpm(acpm)
		{ }

		void _on() override
		{
			bool const ok =
				_acpm._pmic_update(S2MPG13_L9S_CTRL, EN_MASK, EN_MASK,
				                   PMIC_CHANNEL_SUB)
			 && _acpm._pmic_update(S2MPG13_L10S_CTRL, EN_MASK, EN_MASK,
				                   PMIC_CHANNEL_SUB)
			 && _acpm._pmic_update(S2MPG13_L11S_CTRL, EN_MASK, EN_MASK,
				                   PMIC_CHANNEL_SUB);
			if (!ok)
				Genode::warning("could not switch on the GNSS supplies");

			_acpm._timer.msleep(SETTLE_MS);
		}

		void _off() override { }
	};

	Timer::Connection _timer { _env };

	Touch_power  _touch_power  { _powers, *this };
	Usb_rails    _usb_rails    { _powers, *this };
	Sensor_power _sensor_power { _powers, *this };
	Dmic_power   _dmic_power   { _powers, *this };
	Gnss_power   _gnss_power   { _powers, *this };

	Acpm(Genode::Env &env, Powers &powers) : _env(env), _powers(powers)
	{
		_init_ipc();
	}
};

#endif /* _SRC__DRIVER__PLATFORM__GS201__ACPM_H_ */
