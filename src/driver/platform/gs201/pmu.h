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
	};

	Secure_monitor _monitor { _env };

	/*
	 * Power domain of the PMU
	 *
	 * The CONFIGURATION register (offset 0) switches the domain on by its
	 * bit 0, the STATUS register (offset 4) reflects the state in its bit 0.
	 *
	 * Powering up a domain from off additionally requires a call of the
	 * secure monitor to restore the domain's TZPC settings, which is not
	 * implemented. The boot loader leaves the display domains on, and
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
	 * video codec (mfc), 2D engine (g2d), AV1 decoder (bo), tpu, aur, and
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
		{ "tnr",  0x2800, 0x1bc00000 }, { "mfc",  0x2380, 0x1c800000 },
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
