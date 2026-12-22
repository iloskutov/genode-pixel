/*
 * \brief  Clocks of the GS201 clock-management units
 * \author Ivan Loskutov
 * \date   2026-02-08
 *
 * The register offsets are taken from the vendor's clock description of the
 * GS201 (cmucal-sfr.c) and its device tree. All clocks are fed by the
 * 26 MHz oscillator. Only the clocks of the drivers of this repository are
 * described: the bus clocks of the PERIC0 and PERIC1 blocks, the USI5
 * serial interface in SPI mode (GNSS receiver), the USI7
 * serial interface in SPI mode (speaker amplifiers), the USI0 serial
 * interface in SPI mode (touchscreen), the USI13 serial interface in I2C
 * mode (Type-C controller), the USI15 serial interface in I2C mode (EEPROM
 * of the battery), the UFS host controller, PCIe channel 1
 * (WiFi), and the USB controller.
 */

/*
 * SPDX-License-Identifier: MIT
 */

#ifndef _SRC__DRIVER__PLATFORM__GS201__CMU_H_
#define _SRC__DRIVER__PLATFORM__GS201__CMU_H_

#include <os/attached_mmio.h>
#include <clock.h>

namespace Driver { struct Cmu; }


struct Driver::Cmu : private Noncopyable
{
	Genode::Env &_env;
	Clocks      &_clocks;
	Clock       &_osc_clk;

	/*
	 * Number of times a busy bit is polled after a change. It is a bound for
	 * the busy waiting, not a time.
	 */
	enum { MAX_BUSY_POLLS = 1000 };

	/*
	 * Clock gate
	 *
	 * Enabling sets the manual mode (bit 20) and the gate value (bit 21), and
	 * clears the automatic gating (bit 28). The gate passes the rate of its
	 * parent.
	 */
	struct Gate : Clock, private Genode::Mmio<0x4>
	{
		enum : uint32_t { MANUAL = 1u << 20, CG_VAL = 1u << 21, AUTO = 1u << 28 };

		struct Reg : Register<0x0, 32> { };

		Clock &_parent;

		Gate(Clocks &clocks, Name const &name, Clock &parent,
		     Byte_range_ptr const &range)
		:
			Clock(clocks, name), Mmio(range), _parent(parent)
		{ }

		void _enable() override
		{
			write<Reg>((read<Reg>() | MANUAL | CG_VAL) & ~AUTO);
		}

		void _disable() override
		{
			write<Reg>(read<Reg>() & ~(MANUAL | CG_VAL));
		}

		Rate rate() const override { return _parent.rate(); }
	};

	/*
	 * User multiplexer of a clock-management unit (PLL_CON0 register)
	 *
	 * Enabling selects the oscillator (bit 4 cleared), so that the rate does
	 * not depend on what the boot loader left in the top clock-management
	 * unit, and waits until the busy bit 16 is cleared.
	 */
	struct Mux : Clock, private Genode::Mmio<0x4>
	{
		struct Reg : Register<0x0, 32>
		{
			struct Sel  : Bitfield<4,  1> { };
			struct Busy : Bitfield<16, 1> { };
		};

		Mux(Clocks &clocks, Name const &name, Byte_range_ptr const &range)
		:
			Clock(clocks, name), Mmio(range)
		{ }

		void _enable() override
		{
			write<Reg::Sel>(0);
			for (unsigned i = 0; i < MAX_BUSY_POLLS; i++)
				if (!read<Reg::Busy>())
					break;
		}
	};

	/*
	 * Clock divider (CLK_CON_DIV register)
	 *
	 * Enabling writes the ratio (bits 3:0, the clock is divided by ratio
	 * + 1) and waits until the busy bit 16 is cleared, so that the rate
	 * does not depend on what the boot loader left in the register.
	 */
	struct Div : Clock, private Genode::Mmio<0x4>
	{
		struct Reg : Register<0x0, 32>
		{
			struct Ratio : Bitfield<0,  4> { };
			struct Busy  : Bitfield<16, 1> { };
		};

		Clock         &_parent;
		unsigned const _divider;   /* 1..16 */

		Div(Clocks &clocks, Name const &name, Clock &parent, unsigned divider,
		    Byte_range_ptr const &range)
		:
			Clock(clocks, name), Mmio(range), _parent(parent), _divider(divider)
		{ }

		void _enable() override
		{
			write<Reg::Ratio>(_divider - 1);
			for (unsigned i = 0; i < MAX_BUSY_POLLS; i++)
				if (!read<Reg::Busy>())
					break;
		}

		Rate rate() const override { return Rate { _parent.rate().value / _divider }; }
	};

	/*
	 * Protocol of a universal serial interface (USI), selected in the
	 * system registers of its block: 1 = UART, 2 = SPI, 4 = I2C
	 */
	struct Usi_mode : Clock, private Genode::Mmio<0x4>
	{
		enum Mode : unsigned { UART = 1, SPI = 2, I2C = 4 };

		struct Reg : Register<0x0, 32> { struct Sw_conf : Bitfield<0, 3> { }; };

		Mode const _mode;

		Usi_mode(Clocks &clocks, Name const &name,
		         Byte_range_ptr const &range, Mode mode)
		:
			Clock(clocks, name), Mmio(range), _mode(mode)
		{ }

		void _enable() override { write<Reg::Sw_conf>(_mode); }
	};

	/*
	 * Bits of a system register, set to 'value' within 'mask' on enable
	 *
	 * The platform driver owns the system-register page, so a driver does
	 * not need a mapping of it. The bits are left alone on disable.
	 */
	struct Sysreg_bits : Clock, private Genode::Mmio<0x4>
	{
		struct Reg : Register<0x0, 32> { };

		uint32_t const _mask;
		uint32_t const _value;

		Sysreg_bits(Clocks &clocks, Name const &name,
		            Byte_range_ptr const &range, uint32_t mask, uint32_t value)
		:
			Clock(clocks, name), Mmio(range), _mask(mask), _value(value & mask)
		{ }

		void _enable() override
		{
			write<Reg>((read<Reg>() & ~_mask) | _value);
		}
	};

	enum : addr_t {
		CMU_TOP_BASE       = 0x1e080000,
		CMU_PERIC0_BASE    = 0x10800000,
		CMU_PERIC1_BASE    = 0x10c00000,
		CMU_HSI1_BASE      = 0x11800000,
		CMU_HSI2_BASE      = 0x14400000,
		CMU_SIZE           = 0x4000,
		SYSREG_PERIC0_BASE = 0x10821000,
		SYSREG_PERIC1_BASE = 0x10c21000,
		SYSREG_HSI2_BASE   = 0x14420000,
		SYSREG_SIZE        = 0x1000,

		/* CMU_TOP: gates of the clocks that feed the PERIC0 and PERIC1 blocks */
		TOP_PERIC0_IP_OFFSET  = 0x2108,
		TOP_PERIC0_NOC_OFFSET = 0x210c,
		TOP_PERIC1_IP_OFFSET  = 0x2110,
		TOP_PERIC1_NOC_OFFSET = 0x2114,

		/* CMU_PERIC0: USI5 user multiplexer, divider, SPI5 IP and bus clock */
		USI5_MUX_OFFSET   = 0x0690,
		USI5_DIV_OFFSET   = 0x1820,
		SPI5_IPCLK_OFFSET = 0x2088,
		SPI5_PCLK_OFFSET  = 0x208c,

		/* CMU_PERIC0: USI7 user multiplexer, divider, SPI7 IP and bus clock */
		USI7_MUX_OFFSET   = 0x06b0,
		USI7_DIV_OFFSET   = 0x1828,
		SPI7_IPCLK_OFFSET = 0x2098,
		SPI7_PCLK_OFFSET  = 0x209c,

		/* CMU_PERIC1: USI0 user multiplexer, SPI0 IP and bus clock */
		USI0_MUX_OFFSET   = 0x0620,
		SPI0_IPCLK_OFFSET = 0x2030,
		SPI0_PCLK_OFFSET  = 0x2034,

		/* CMU_PERIC1: USI13 user multiplexer, divider, IP and bus clock */
		USI13_MUX_OFFSET   = 0x0660,
		USI13_DIV_OFFSET   = 0x1818,
		USI13_IPCLK_OFFSET = 0x2050,
		USI13_PCLK_OFFSET  = 0x2054,

		/* CMU_PERIC1: USI15 user multiplexer, divider, IP and bus clock */
		USI15_MUX_OFFSET   = 0x0670,
		USI15_DIV_OFFSET   = 0x181c,
		USI15_IPCLK_OFFSET = 0x2058,
		USI15_PCLK_OFFSET  = 0x205c,

		/* CMU_TOP: gates of the clocks that feed the PCIe parts of HSI1 and HSI2 */
		TOP_HSI1_PCIE_OFFSET = 0x20bc,
		TOP_HSI2_PCIE_OFFSET = 0x20c8,

		/* CMU_HSI1: PCIe user multiplexer and the gates of PCIe channel 0 */
		HSI1_PCIE_MUX_OFFSET   = 0x0610,
		PCIE0_DBI_ACLK_OFFSET  = 0x203c,
		PCIE0_MSTR_ACLK_OFFSET = 0x2040,
		PCIE0_SLV_ACLK_OFFSET  = 0x2044,
		PCIE0_DRV_APB_OFFSET   = 0x2048,
		PCIE0_PHY_APB_OFFSET   = 0x2024,

		/* CMU_HSI2: PCIe user multiplexer and the gates of PCIe channel 1 */
		HSI2_PCIE_MUX_OFFSET   = 0x0620,
		PCIE1_DBI_ACLK_OFFSET  = 0x2050,
		PCIE1_MSTR_ACLK_OFFSET = 0x2054,
		PCIE1_SLV_ACLK_OFFSET  = 0x2058,
		PCIE1_DRV_APB_OFFSET   = 0x205c,
		PCIE1_PHY_APB_OFFSET   = 0x2074,

		/* SYSREG_PERIC0: protocol of USI5 and USI7 */
		USI5_SW_CONF_OFFSET = 0x10,
		USI7_SW_CONF_OFFSET = 0x18,

		/* SYSREG_PERIC1: protocol of USI0, USI13, and USI15 */
		USI0_SW_CONF_OFFSET  = 0x0,
		USI13_SW_CONF_OFFSET = 0x14,
		USI15_SW_CONF_OFFSET = 0x18,

		/* SYSREG_HSI2: I/O coherency of the UFS host and of PCIe channel 1 */
		UFS_IOCC_OFFSET   = 0x710,
		PCIE1_IOCC_OFFSET = 0x730,
		IOCC_MASK         = 0x3,
	};

	Attached_mmio<0> _cmu_top       { _env, {(char *)CMU_TOP_BASE,       CMU_SIZE} };
	Attached_mmio<0> _cmu_peric0    { _env, {(char *)CMU_PERIC0_BASE,    CMU_SIZE} };
	Attached_mmio<0> _cmu_peric1    { _env, {(char *)CMU_PERIC1_BASE,    CMU_SIZE} };
	Attached_mmio<0> _cmu_hsi1      { _env, {(char *)CMU_HSI1_BASE,      CMU_SIZE} };
	Attached_mmio<0> _cmu_hsi2      { _env, {(char *)CMU_HSI2_BASE,      CMU_SIZE} };
	Attached_mmio<0> _sysreg_peric0 { _env, {(char *)SYSREG_PERIC0_BASE, SYSREG_SIZE} };
	Attached_mmio<0> _sysreg_peric1 { _env, {(char *)SYSREG_PERIC1_BASE, SYSREG_SIZE} };
	Attached_mmio<0> _sysreg_hsi2   { _env, {(char *)SYSREG_HSI2_BASE,   SYSREG_SIZE} };

	Gate _top_peric0_ip  { _clocks, "top-peric0-ip",  _osc_clk,
	                       _cmu_top.range_at(TOP_PERIC0_IP_OFFSET) };
	Gate _top_peric0_noc { _clocks, "top-peric0-noc", _osc_clk,
	                       _cmu_top.range_at(TOP_PERIC0_NOC_OFFSET) };
	Gate _top_peric1_ip  { _clocks, "top-peric1-ip",  _osc_clk,
	                       _cmu_top.range_at(TOP_PERIC1_IP_OFFSET) };
	Gate _top_peric1_noc { _clocks, "top-peric1-noc", _osc_clk,
	                       _cmu_top.range_at(TOP_PERIC1_NOC_OFFSET) };

	/* USI0 in SPI mode (touchscreen) */
	Mux      _usi0_mux      { _clocks, "usi0-mux",
	                          _cmu_peric1.range_at(USI0_MUX_OFFSET) };
	Gate     _spi0_ipclk    { _clocks, "spi0-ipclk", _osc_clk,
	                          _cmu_peric1.range_at(SPI0_IPCLK_OFFSET) };
	Gate     _spi0_pclk     { _clocks, "spi0-pclk",  _osc_clk,
	                          _cmu_peric1.range_at(SPI0_PCLK_OFFSET) };
	Usi_mode _usi0_spi_mode { _clocks, "usi0-spi-mode",
	                          _sysreg_peric1.range_at(USI0_SW_CONF_OFFSET),
	                          Usi_mode::SPI };

	/*
	 * USI5 in SPI mode (GNSS receiver). The oscillator divided by 1, the
	 * SPI controller divides it by 4: a bus clock of 6.5 MHz.
	 */
	Mux      _usi5_mux      { _clocks, "usi5-mux",
	                          _cmu_peric0.range_at(USI5_MUX_OFFSET) };
	Div      _usi5_div      { _clocks, "usi5-div", _osc_clk, 1,
	                          _cmu_peric0.range_at(USI5_DIV_OFFSET) };
	Gate     _spi5_ipclk    { _clocks, "spi5-ipclk", _usi5_div,
	                          _cmu_peric0.range_at(SPI5_IPCLK_OFFSET) };
	Gate     _spi5_pclk     { _clocks, "spi5-pclk",  _osc_clk,
	                          _cmu_peric0.range_at(SPI5_PCLK_OFFSET) };
	Usi_mode _usi5_spi_mode { _clocks, "usi5-spi-mode",
	                          _sysreg_peric0.range_at(USI5_SW_CONF_OFFSET),
	                          Usi_mode::SPI };

	/*
	 * USI7 in SPI mode (speaker amplifiers). The oscillator divided by 2
	 * gives 13 MHz, the SPI controller divides it by 4: a bus clock of
	 * 3.25 MHz, below the 4 MHz limit of the CS35L41's OTP read, which the
	 * amplifier driver does not enforce itself.
	 */
	Mux      _usi7_mux      { _clocks, "usi7-mux",
	                          _cmu_peric0.range_at(USI7_MUX_OFFSET) };
	Div      _usi7_div      { _clocks, "usi7-div", _osc_clk, 2,
	                          _cmu_peric0.range_at(USI7_DIV_OFFSET) };
	Gate     _spi7_ipclk    { _clocks, "spi7-ipclk", _usi7_div,
	                          _cmu_peric0.range_at(SPI7_IPCLK_OFFSET) };
	Gate     _spi7_pclk     { _clocks, "spi7-pclk",  _osc_clk,
	                          _cmu_peric0.range_at(SPI7_PCLK_OFFSET) };
	Usi_mode _usi7_spi_mode { _clocks, "usi7-spi-mode",
	                          _sysreg_peric0.range_at(USI7_SW_CONF_OFFSET),
	                          Usi_mode::SPI };

	/*
	 * USI13 in I2C mode (Type-C controller). The I2C driver derives its
	 * timing from the rate of the IP clock: the oscillator, divided by 1.
	 */
	Mux      _usi13_mux      { _clocks, "usi13-mux",
	                           _cmu_peric1.range_at(USI13_MUX_OFFSET) };
	Div      _usi13_div      { _clocks, "usi13-div", _osc_clk, 1,
	                           _cmu_peric1.range_at(USI13_DIV_OFFSET) };
	Gate     _usi13_ipclk    { _clocks, "usi13-ipclk", _usi13_div,
	                           _cmu_peric1.range_at(USI13_IPCLK_OFFSET) };
	Gate     _usi13_pclk     { _clocks, "usi13-pclk",  _osc_clk,
	                           _cmu_peric1.range_at(USI13_PCLK_OFFSET) };
	Usi_mode _usi13_i2c_mode { _clocks, "usi13-i2c-mode",
	                           _sysreg_peric1.range_at(USI13_SW_CONF_OFFSET),
	                           Usi_mode::I2C };

	/* USI15 in I2C mode (EEPROM of the battery), clocked as USI13 */
	Mux      _usi15_mux      { _clocks, "usi15-mux",
	                           _cmu_peric1.range_at(USI15_MUX_OFFSET) };
	Div      _usi15_div      { _clocks, "usi15-div", _osc_clk, 1,
	                           _cmu_peric1.range_at(USI15_DIV_OFFSET) };
	Gate     _usi15_ipclk    { _clocks, "usi15-ipclk", _usi15_div,
	                           _cmu_peric1.range_at(USI15_IPCLK_OFFSET) };
	Gate     _usi15_pclk     { _clocks, "usi15-pclk",  _osc_clk,
	                           _cmu_peric1.range_at(USI15_PCLK_OFFSET) };
	Usi_mode _usi15_i2c_mode { _clocks, "usi15-i2c-mode",
	                           _sysreg_peric1.range_at(USI15_SW_CONF_OFFSET),
	                           Usi_mode::I2C };

	/*
	 * UFS host controller. Its clock is set up by the boot loader and stays
	 * untouched, the rate is the one Android reports for it. The vendor's
	 * driver derives the timing of the PHY from it. The coherency bits make
	 * the DMA of the controller coherent with the CPU caches, as the
	 * driver's 'dma-coherent' device-tree property expects.
	 */
	Fixed_clock _ufs_embd { _clocks, "ufs-embd", Clock::Rate { 177664000 } };

	/*
	 * USB controller and its PHYs. CMU_HSI0 is left as the boot loader set
	 * it up for its own USB stack. The PHY's reference clock runs at 19.2
	 * MHz, the link clock is only named, as the vendor's drivers ask for it.
	 */
	Fixed_clock _usb20_ref { _clocks, "usb20-ref", Clock::Rate { 19200000 } };
	Fixed_clock _usb_link  { _clocks, "usb-link",  Clock::Rate { 0 } };

	Sysreg_bits _ufs_iocc { _clocks, "ufs-iocc",
	                        _sysreg_hsi2.range_at(UFS_IOCC_OFFSET),
	                        IOCC_MASK, IOCC_MASK };

	/*
	 * PCIe channel 1, the link to the WiFi chip. The vendor's driver does not
	 * manage these clocks (its device tree lists none), they are enabled when
	 * the device is acquired. The coherency bits serve the 'dma-coherent'
	 * device-tree property, as for the UFS host.
	 */
	Gate _top_hsi2_pcie  { _clocks, "top-hsi2-pcie",   _osc_clk,
	                       _cmu_top.range_at(TOP_HSI2_PCIE_OFFSET) };
	Mux  _hsi2_pcie_mux  { _clocks, "hsi2-pcie-mux",
	                       _cmu_hsi2.range_at(HSI2_PCIE_MUX_OFFSET) };
	Gate _pcie1_dbi_aclk  { _clocks, "pcie1-dbi-aclk",  _osc_clk,
	                        _cmu_hsi2.range_at(PCIE1_DBI_ACLK_OFFSET) };
	Gate _pcie1_mstr_aclk { _clocks, "pcie1-mstr-aclk", _osc_clk,
	                        _cmu_hsi2.range_at(PCIE1_MSTR_ACLK_OFFSET) };
	Gate _pcie1_slv_aclk  { _clocks, "pcie1-slv-aclk",  _osc_clk,
	                        _cmu_hsi2.range_at(PCIE1_SLV_ACLK_OFFSET) };
	Gate _pcie1_drv_apb   { _clocks, "pcie1-drv-apb",   _osc_clk,
	                        _cmu_hsi2.range_at(PCIE1_DRV_APB_OFFSET) };
	Gate _pcie1_phy_apb   { _clocks, "pcie1-phy-apb",   _osc_clk,
	                        _cmu_hsi2.range_at(PCIE1_PHY_APB_OFFSET) };

	Sysreg_bits _pcie1_iocc { _clocks, "pcie1-iocc",
	                          _sysreg_hsi2.range_at(PCIE1_IOCC_OFFSET),
	                          IOCC_MASK, IOCC_MASK };

	/*
	 * PCIe channel 0, the link to the modem, as channel 1. The vendor's
	 * driver sets the coherency bits of SYSREG_HSI1 itself.
	 */
	Gate _top_hsi1_pcie   { _clocks, "top-hsi1-pcie",   _osc_clk,
	                        _cmu_top.range_at(TOP_HSI1_PCIE_OFFSET) };
	Mux  _hsi1_pcie_mux   { _clocks, "hsi1-pcie-mux",
	                        _cmu_hsi1.range_at(HSI1_PCIE_MUX_OFFSET) };
	Gate _pcie0_dbi_aclk  { _clocks, "pcie0-dbi-aclk",  _osc_clk,
	                        _cmu_hsi1.range_at(PCIE0_DBI_ACLK_OFFSET) };
	Gate _pcie0_mstr_aclk { _clocks, "pcie0-mstr-aclk", _osc_clk,
	                        _cmu_hsi1.range_at(PCIE0_MSTR_ACLK_OFFSET) };
	Gate _pcie0_slv_aclk  { _clocks, "pcie0-slv-aclk",  _osc_clk,
	                        _cmu_hsi1.range_at(PCIE0_SLV_ACLK_OFFSET) };
	Gate _pcie0_drv_apb   { _clocks, "pcie0-drv-apb",   _osc_clk,
	                        _cmu_hsi1.range_at(PCIE0_DRV_APB_OFFSET) };
	Gate _pcie0_phy_apb   { _clocks, "pcie0-phy-apb",   _osc_clk,
	                        _cmu_hsi1.range_at(PCIE0_PHY_APB_OFFSET) };

	Cmu(Genode::Env &env, Clocks &clocks, Clock &osc_clk)
	:
		_env(env), _clocks(clocks), _osc_clk(osc_clk)
	{ }
};

#endif /* _SRC__DRIVER__PLATFORM__GS201__CMU_H_ */
