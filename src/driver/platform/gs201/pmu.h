/*
 * \brief  Power domains of the GS201 power-management unit
 * \author Ivan Loskutov
 * \date   2026-02-08
 *
 * The register offsets of the domains are taken from the vendor's device
 * tree for the GS201 (nodes pd-disp, pd-dpu, and pd-hsi0).
 *
 * The PMU's registers are read-only for the normal world: a write ends in
 * an SError. The secure monitor writes them for us (SMC_CMD_PRIV_REG, as
 * the vendor's 'pmucal_write_reg' does).
 */

/*
 * SPDX-License-Identifier: MIT
 */

#ifndef _SRC__DRIVER__PLATFORM__GS201__PMU_H_
#define _SRC__DRIVER__PLATFORM__GS201__PMU_H_

#include <os/attached_mmio.h>
#include <base/rpc_client.h>
#include <pd_session/pd_session.h>
#include <power.h>

namespace Driver { struct Pmu; }


struct Driver::Pmu : private Noncopyable
{
	Genode::Env &_env;
	Powers      &_powers;

	enum : addr_t {
		/* register block of the power-management unit */
		PMU_BASE = 0x18060000,
		PMU_SIZE = 0x4000,

		/* offsets of the power domains within the register block */
		PD_G3D_OFFSET          = 0x1e00,
		PD_EMBEDDED_G3D_OFFSET = 0x2000,
		PD_HSI0_OFFSET = 0x2080,
		PD_HSI1_OFFSET = 0x2100,
		PD_DPU_OFFSET  = 0x2200,
		PD_DISP_OFFSET = 0x2280,
		PD_MFC_OFFSET  = 0x2380,
	};

	/*
	 * Calls of the secure monitor (vendor SiP services), issued by core's
	 * system-control interface on the boot CPU, a little core, the only
	 * cores on which the GS201's vendor calls return
	 */
	struct Secure_monitor : Noncopyable
	{
		struct System_control : Genode::Rpc_client<Genode::Pd_session::System_control>
		{
			using State = Genode::Pd_session::Managing_system_state;

			explicit System_control(Genode::Capability<Genode::Pd_session::System_control> cap)
			: Rpc_client<Genode::Pd_session::System_control>(cap) { }

			State system_control(State const &state) override {
				return call<Rpc_system_control>(state); }
		};

		enum : unsigned long {
			SMC_CMD_PREPARE_PD_ONOFF = 0x82000410,
			SMC_CMD_PRIV_REG         = 0x82000504,
			EXYNOS_GET_IN_PD_DOWN    = 0,
			EXYNOS_WAKEUP_PD_DOWN    = 1,
			RUNTIME_PM_TZPC_GROUP    = 2,
			PRIV_REG_OPTION_WRITE    = 1,
		};

		System_control _control;

		Secure_monitor(Genode::Env &env)
		: _control(env.pd().system_control_cap(Genode::Affinity::Location())) { }

		/* returns x0 of the call, 0 on success */
		unsigned long _call(unsigned long a0, unsigned long a1,
		                    unsigned long a2, unsigned long a3)
		{
			System_control::State in { };
			in.r[0] = a0; in.r[1] = a1; in.r[2] = a2; in.r[3] = a3;
			return _control.system_control(in).r[0];
		}

		bool write(addr_t phys, uint32_t value) {
			return _call(SMC_CMD_PRIV_REG, phys, PRIV_REG_OPTION_WRITE, value) == 0; }

		/*
		 * Save the TZPC settings of a domain before it goes off, restored
		 * by the secure monitor when it comes back (EXYNOS_WAKEUP_PD_DOWN)
		 */
		bool save_tzpc(addr_t id) {
			return _call(SMC_CMD_PREPARE_PD_ONOFF, EXYNOS_GET_IN_PD_DOWN, id,
			             RUNTIME_PM_TZPC_GROUP) == 0; }

		/* restore the TZPC settings after the domain came back on */
		bool restore_tzpc(addr_t id) {
			return _call(SMC_CMD_PREPARE_PD_ONOFF, EXYNOS_WAKEUP_PD_DOWN, id,
			             RUNTIME_PM_TZPC_GROUP) == 0; }
	};

	Secure_monitor _monitor { _env };

	/*
	 * Power domain of the PMU
	 *
	 * The CONFIGURATION register (offset 0) switches the domain on by its
	 * bit 0, the STATUS register (offset 4) reflects the state in its bit 0.
	 *
	 * Powering up a domain from off additionally requires a call of the
	 * secure monitor to restore the domain's TZPC settings, which only
	 * 'Saved_domain' below does. The boot loader leaves the display domains on, and
	 * switching them off would blank the panel. Hence, '_off' leaves a
	 * domain as it is, unless the domain has no TZPC and no clock state
	 * to keep ('switchable', the GPU's shader cores), as in the vendor's
	 * PMU tables (empty 'save' sequence, no 'need_smc').
	 */
	struct Power_domain : Power, private Genode::Mmio<0x8>
	{
		struct Config : Register<0x0, 32> { struct Enable : Bitfield<0, 1> { }; };
		struct Status : Register<0x4, 32> { struct Active : Bitfield<0, 1> { }; };

		/*
		 * Number of times the status is polled after a domain got switched
		 * on. It is a bound for the busy waiting, not a time.
		 */
		enum { MAX_STATUS_POLLS = 10000 };

		Secure_monitor &_monitor;
		addr_t   const  _phys;   /* physical address of CONFIGURATION */
		Power          *_parent;
		bool     const  _switchable;

		Power_domain(Power_domain const &) = delete;
		Power_domain &operator = (Power_domain const &) = delete;

		Power_domain(Powers &powers, Name const &name, Secure_monitor &monitor,
		             addr_t phys, Byte_range_ptr const &range, Power *parent,
		             bool switchable = false)
		:
			Power(powers, name), Mmio(range), _monitor(monitor), _phys(phys),
			_parent(parent), _switchable(switchable)
		{ }

		bool _set(bool on)
		{
			uint32_t config = read<Config>();
			Config::Enable::set(config, on);
			if (!_monitor.write(_phys, config)) {
				Genode::warning("power domain ", name, ": write refused");
				return false;
			}

			for (unsigned i = 0; i < MAX_STATUS_POLLS; i++)
				if (read<Status::Active>() == on)
					return true;

			Genode::warning("power domain ", name, " did not go ", on ? "on" : "off");
			return false;
		}

		void _on() override
		{
			if (_parent) _parent->on();

			if (read<Status::Active>())
				return;

			if (!_switchable)
				Genode::warning("power domain ", name, " is off, powering it up "
				                "without the TZPC restore of the secure monitor");

			_set(true);
		}

		void _off() override
		{
			if (!_switchable)
				return;

			_set(false);

			if (_parent) _parent->off();
		}
	};

	/*
	 * Power domain that is switched off and on at run time with the
	 * vendor's complete sequences (flexpmu_cal_local_gs201.h)
	 *
	 * Off: the registers of the domain's 'save' list (CMU and sysreg of the
	 * block) are saved, the secure monitor saves the TZPC settings
	 * ('need_smc' id: CMU base + 0x10204), bit 24 of the CMU's
	 * CONTROLLER_OPTION is cleared, CONFIGURATION 0, wait for the STATUS.
	 * On: CONFIGURATION 1, wait for the STATUS, the secure monitor restores
	 * the TZPC settings (without, the block's registers are not accessible
	 * from the normal world), the saved registers are written back.
	 *
	 * A domain that the boot loader left on is switched off at start, so
	 * that it is off while no device of it is in use.
	 */
	struct Saved_domain : Power, private Genode::Mmio<0x8>
	{
		struct Config : Register<0x0, 32> { struct Enable : Bitfield<0, 1> { }; };
		struct Status : Register<0x4, 32> { struct Active : Bitfield<0, 1> { }; };

		/* register of the save list: block (0: CMU, 1: sysreg) and offset */
		struct Saved_reg { unsigned block; addr_t offset; };

		enum { MAX_SAVED = 32, CMU_SIZE = 0x4000, SYSREG_SIZE = 0x1000,
		       CONTROLLER_OPTION = 0x800, TZPC_ID_OFFSET = 0x10204,
		       MAX_S2MPUS = 2, S2MPU_SIZE = 0x1000, S2MPU_CTRL0 = 0x0 };

		Secure_monitor   &_monitor;
		addr_t     const  _phys;     /* physical address of CONFIGURATION */
		addr_t     const  _cmu_phys;
		Saved_reg  const *_regs;
		unsigned   const  _count;

		/* attached at the first switch: at start if the domain is on then */
		Genode::Env   &_env;
		addr_t   const _sysreg_phys;
		addr_t         _s2mpu_phys[MAX_S2MPUS] { };

		Genode::Constructible<Attached_mmio<0>> _cmu    { };
		Genode::Constructible<Attached_mmio<0>> _sysreg { };

		/*
		 * Stage-2 protection units of the domain's masters (S2MPU)
		 *
		 * Each power-on resets them to "enabled, no access" for every VID
		 * and region: the masters' reads, the page-table walks of their
		 * SysMMUs included, return zeros. On Android, pKVM programs them
		 * after each power-on. Here they are switched to bypass: the
		 * SysMMUs of the platform driver confine the masters to the
		 * buffers mapped for them.
		 */
		Genode::Constructible<Attached_mmio<0>> _s2mpus[MAX_S2MPUS] { };

		uint32_t _saved[MAX_SAVED] { };
		bool     _have_saved = false;

		Saved_domain(Saved_domain const &) = delete;
		Saved_domain &operator = (Saved_domain const &) = delete;

		void _attach()
		{
			if (_cmu.constructed())
				return;

			_cmu   .construct(_env, Byte_range_ptr { (char *)_cmu_phys,    CMU_SIZE });
			_sysreg.construct(_env, Byte_range_ptr { (char *)_sysreg_phys, SYSREG_SIZE });

			for (unsigned i = 0; i < MAX_S2MPUS; i++)
				if (_s2mpu_phys[i])
					_s2mpus[i].construct(_env, Byte_range_ptr {
						(char *)_s2mpu_phys[i], S2MPU_SIZE });
		}

		uint32_t volatile *_reg(Saved_reg const &r)
		{
			Attached_mmio<0> &block = r.block ? *_sysreg : *_cmu;
			return (uint32_t volatile *)(block.base() + r.offset);
		}

		bool _wait(bool on)
		{
			for (unsigned i = 0; i < Power_domain::MAX_STATUS_POLLS; i++)
				if (read<Status::Active>() == on)
					return true;

			Genode::warning("power domain ", name, " did not go ", on ? "on" : "off");
			return false;
		}

		bool _write_config(bool on)
		{
			uint32_t config = read<Config>();
			Config::Enable::set(config, on);
			if (_monitor.write(_phys, config))
				return true;

			Genode::warning("power domain ", name, ": write refused");
			return false;
		}

		void _switch_off()
		{
			_attach();

			for (unsigned i = 0; i < _count; i++)
				_saved[i] = *_reg(_regs[i]);
			_have_saved = true;

			/* without the settings the domain would come back unusable */
			if (!_monitor.save_tzpc(_cmu_phys + TZPC_ID_OFFSET)) {
				Genode::warning("power domain ", name, ": TZPC save refused, stays on");
				return;
			}

			uint32_t volatile *option =
				(uint32_t volatile *)(_cmu->base() + CONTROLLER_OPTION);
			*option = *option & ~(1u << 24);

			if (_write_config(false))
				_wait(false);
		}

		void _on() override
		{
			if (read<Status::Active>())
				return;

			_attach();

			if (!_write_config(true) || !_wait(true))
				return;

			/* the block's registers are not accessible then */
			if (!_monitor.restore_tzpc(_cmu_phys + TZPC_ID_OFFSET)) {
				Genode::warning("power domain ", name, ": TZPC restore refused");
				return;
			}

			if (_have_saved)
				for (unsigned i = 0; i < _count; i++)
					*_reg(_regs[i]) = _saved[i];

			for (auto &s2mpu : _s2mpus)
				if (s2mpu.constructed())
					*(uint32_t volatile *)(s2mpu->base() + S2MPU_CTRL0) = 0;

			Genode::log("power domain ", name, " on");
		}

		void _off() override
		{
			if (!read<Status::Active>())
				return;

			_switch_off();
			if (!read<Status::Active>())
				Genode::log("power domain ", name, " off");
		}

		Saved_domain(Genode::Env &env, Powers &powers, Name const &name,
		             Secure_monitor &monitor, addr_t phys,
		             Byte_range_ptr const &range, addr_t cmu_phys,
		             addr_t sysreg_phys, Saved_reg const *regs, unsigned count,
		             addr_t const (&s2mpu_phys)[MAX_S2MPUS])
		:
			Power(powers, name), Mmio(range), _monitor(monitor), _phys(phys),
			_cmu_phys(cmu_phys), _regs(regs),
			_count(count < (unsigned)MAX_SAVED ? count : (unsigned)MAX_SAVED),
			_env(env), _sysreg_phys(sysreg_phys)
		{
			for (unsigned i = 0; i < MAX_S2MPUS; i++)
				_s2mpu_phys[i] = s2mpu_phys[i];

			if (read<Status::Active>())
				_switch_off();
		}
	};

	Attached_mmio<0> _pmu { _env, {(char *)PMU_BASE, PMU_SIZE} };

	/* display: pd_disp, and pd_dpu with pd_disp as parent */
	Power_domain _disp_power {
		_powers, "disp-power", _monitor, PMU_BASE + PD_DISP_OFFSET,
		_pmu.range_at(PD_DISP_OFFSET), nullptr };
	Power_domain _dpu_power {
		_powers, "dpu-power", _monitor, PMU_BASE + PD_DPU_OFFSET,
		_pmu.range_at(PD_DPU_OFFSET), &_disp_power };

	/* USB controller and PHYs: pd_hsi0, left on by the boot loader */
	Power_domain _usb_power {
		_powers, "usb-power", _monitor, PMU_BASE + PD_HSI0_OFFSET,
		_pmu.range_at(PD_HSI0_OFFSET), nullptr };

	/* PCIe channel 0, the link to the modem: pd_hsi1 */
	Power_domain _hsi1_power {
		_powers, "hsi1-power", _monitor, PMU_BASE + PD_HSI1_OFFSET,
		_pmu.range_at(PD_HSI1_OFFSET), nullptr };

	/* GPU: pd_g3d, and pd_embedded_g3d with pd_g3d as parent */
	Power_domain _g3d_power {
		_powers, "g3d-power", _monitor, PMU_BASE + PD_G3D_OFFSET,
		_pmu.range_at(PD_G3D_OFFSET), nullptr };
	Power_domain _g3d_cores_power {
		_powers, "g3d-cores-power", _monitor, PMU_BASE + PD_EMBEDDED_G3D_OFFSET,
		_pmu.range_at(PD_EMBEDDED_G3D_OFFSET), &_g3d_power, true };

	/*
	 * Video codec: pd_mfc, the save list of the vendor's 'mfc_save'
	 * (CMU_MFC at 0x1c800000, SYSREG_MFC at 0x1c820000)
	 */
	static constexpr Saved_domain::Saved_reg _mfc_saved[] = {
		{ 0, 0x1800 }, { 0, 0x0600 },
		{ 0, 0x3010 }, { 0, 0x3014 }, { 0, 0x3018 }, { 0, 0x301c },
		{ 0, 0x3024 }, { 0, 0x3028 }, { 0, 0x302c }, { 0, 0x3030 },
		{ 0, 0x3034 }, { 0, 0x3038 }, { 0, 0x303c }, { 0, 0x3040 },
		{ 0, 0x3044 }, { 0, 0x3048 }, { 0, 0x304c }, { 0, 0x3050 },
		{ 0, 0x3054 }, { 0, 0x0800 },
		{ 1, 0x0104 }, { 1, 0x0108 },
	};

	Saved_domain _mfc_power {
		_env, _powers, "mfc-power", _monitor, PMU_BASE + PD_MFC_OFFSET,
		_pmu.range_at(PD_MFC_OFFSET), 0x1c800000, 0x1c820000, _mfc_saved,
		sizeof(_mfc_saved)/sizeof(_mfc_saved[0]),
		{ 0x1c890000, 0x1c8c0000 } /* s2mpu_mfc0, s2mpu_mfc1 */ };

	/*
	 * The domains of the vendor's PMU tables (flexpmu_cal_local_gs201.h),
	 * by the offset of their CONFIGURATION register
	 */
	struct Known_domain { char const *name; addr_t offset; };

	static constexpr Known_domain _known[] = {
		{ "aoc", 0x1880 }, { "nocl1b", 0x1a00 }, { "nocl2a", 0x1a80 },
		{ "nocl1a", 0x1b00 }, { "nocl0", 0x1b80 }, { "eh", 0x1c00 },
		{ "g3d", 0x1e00 }, { "embedded_g3d", 0x2000 }, { "hsi0", 0x2080 },
		{ "hsi1", 0x2100 }, { "hsi2", 0x2180 }, { "dpu", 0x2200 },
		{ "disp", 0x2280 }, { "g2d", 0x2300 }, { "mfc", 0x2380 },
		{ "csis", 0x2400 }, { "pdp", 0x2480 }, { "dns", 0x2500 },
		{ "g3aa", 0x2580 }, { "ipp", 0x2600 }, { "itp", 0x2680 },
		{ "mcsc", 0x2700 }, { "gdc", 0x2780 }, { "tnr", 0x2800 },
		{ "bo", 0x2880 }, { "tpu", 0x2900 }, { "aur", 0x2980 },
	};

	/*
	 * Domains of blocks no driver of the system uses, left on by the boot
	 * loader and switched off at start, as Linux's genpd does with unused
	 * domains: camera (csis, pdp, ipp, g3aa, itp, dns, mcsc, gdc, tnr),
	 * 2D engine (g2d), AV1 decoder (bo), tpu, aur, and
	 * the compression engine (eh, kept on by Linux for zram only).
	 * Children before their parents (ipp below pdp, dns below itp). Each
	 * takes the vendor's off sequence (flexpmu_cal_local_gs201.h): TZPC
	 * save by the secure monitor (id: CMU base + 0x10204, 'need_smc' of the
	 * device tree), bit 24 of the CMU's CONTROLLER_OPTION cleared,
	 * CONFIGURATION 0, wait for the STATUS.
	 */
	struct Unused_domain { char const *name; addr_t offset; addr_t cmu; };

	static constexpr Unused_domain _unused[] = {
		{ "ipp",  0x2600, 0x1ac00000 }, { "pdp",  0x2480, 0x1aa00000 },
		{ "dns",  0x2500, 0x1b000000 }, { "itp",  0x2680, 0x1b400000 },
		{ "csis", 0x2400, 0x1a400000 }, { "g3aa", 0x2580, 0x1a800000 },
		{ "mcsc", 0x2700, 0x1b700000 }, { "gdc",  0x2780, 0x1d000000 },
		{ "tnr",  0x2800, 0x1bc00000 },
		{ "g2d",  0x2300, 0x1c600000 }, { "bo",   0x2880, 0x1ca00000 },
		{ "tpu",  0x2900, 0x1cc00000 }, { "aur",  0x2980, 0x25a00000 },
		{ "eh",   0x1c00, 0x17000000 },
	};

	void _switch_off_unused()
	{
		struct Cmu : Genode::Attached_mmio<0x804>
		{
			struct Controller_option : Register<0x800, 32>
			{
				struct Bit_24 : Bitfield<24, 1> { };
			};

			Cmu(Genode::Env &env, addr_t base)
			: Attached_mmio(env, {(char *)base, 0x1000}) { }
		};

		struct Domain : Genode::Mmio<0x8>
		{
			struct Config : Register<0x0, 32> { struct Enable : Bitfield<0, 1> { }; };
			struct Status : Register<0x4, 32> { struct Active : Bitfield<0, 1> { }; };
			using Mmio::Mmio;
		};

		for (Unused_domain const &u : _unused) {
			Domain domain(_pmu.range_at(u.offset));
			if (!domain.read<Domain::Status::Active>())
				continue;

			if (!_monitor.save_tzpc(u.cmu + 0x10204)) {
				Genode::warning("power domain ", u.name, ": TZPC save refused");
				continue;
			}

			Cmu(_env, u.cmu).write<Cmu::Controller_option::Bit_24>(0);

			uint32_t config = domain.read<Domain::Config>();
			Domain::Config::Enable::set(config, 0);
			if (!_monitor.write(PMU_BASE + u.offset, config)) {
				Genode::warning("power domain ", u.name, ": write refused");
				continue;
			}

			bool off = false;
			for (unsigned i = 0; i < Power_domain::MAX_STATUS_POLLS && !off; i++)
				off = !domain.read<Domain::Status::Active>();

			if (!off)
				Genode::warning("power domain ", u.name, " did not go off");
		}
	}

	/* log the domains that are on */
	void _log_domains()
	{
		struct Status : Genode::Mmio<0x8>
		{
			struct Reg : Register<0x4, 32> { struct Active : Bitfield<0, 1> { }; };
			using Mmio::Mmio;
		};

		Genode::String<512> on { };
		for (Known_domain const &d : _known)
			if (Status(_pmu.range_at(d.offset)).read<Status::Reg::Active>())
				on = Genode::String<512>(on, on.length() > 1 ? " " : "", d.name);

		Genode::log("power domains on: ", on);
	}

	Pmu(Genode::Env &env, Powers &powers) : _env(env), _powers(powers)
	{
		_switch_off_unused();
		_log_domains();
	}
};

#endif /* _SRC__DRIVER__PLATFORM__GS201__PMU_H_ */
