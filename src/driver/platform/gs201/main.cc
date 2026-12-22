/*
 * \brief  Platform driver for the Google GS201 SoC (Tensor G2)
 * \author Stefan Kalkowski
 * \author Ivan Loskutov
 * \date   2026-02-08
 *
 * Derived from the following file of the Genode OS framework and extended
 * by the power domains and clocks of the GS201 SoC:
 *
 *   repos/os/src/driver/platform/main.cc
 */

/*
 * Copyright (C) 2020 Genode Labs GmbH
 *
 * This file is distributed under the terms of the GNU Affero General Public
 * License version 3, see the file LICENSE.AGPL.
 *
 * SPDX-License-Identifier: AGPL-3.0-only
 */

#include <base/component.h>

#include <cmu.h>
#include <pmu.h>
#include <acpm.h>
#include <rtc.h>
#include <cpufreq.h>
#include <power_meter.h>
#include <watchdog.h>
#include <sysmmu.h>
#include <common.h>

namespace Driver { struct Main; };

struct Driver::Main
{
	Env                  & _env;
	Attached_rom_dataspace _config_rom     { _env, "config"        };
	Common                 _common         { _env, _config_rom     };
	Signal_handler<Main>   _config_handler { _env.ep(), *this,
	                                         &Main::_handle_config };
	void _handle_config();

	/*
	 * IOMMU backend of the display SysMMUs (device type "samsung,sysmmu-v8"
	 * of the devices ROM), config sysmmu_verbose="yes" logs the register
	 * writes of its enable sequence
	 */
	Sysmmu::Io_mmu_factory _sysmmu {
		_env, _common.devices()._io_mmu_factories,
		_config_rom.node().attribute_value("sysmmu_verbose", false) };

	Fixed_clock _osc_clk { _common.devices().clocks(), "oscclk",
	                       Clock::Rate { 26*1000*1000 } };

	Cmu  _cmu  { _env, _common.devices().clocks(), _osc_clk };
	Pmu  _pmu  { _env, _common.devices().powers() };
	Acpm _acpm { _env, _common.devices().powers() };

	/* RTC of the PMIC, served as Rtc with the config attribute 'rtc' */
	Constructible<Pmic_rtc> _rtc { };

	/*
	 * Rates of the CPU clusters from ROM 'cpufreq_request', state and
	 * temperatures as report 'cpufreq', with the config attribute 'cpufreq'
	 * ('thermal_period_ms' sets how often the temperatures are read,
	 * 'cpufreq_stats' logs the cost of the rate changes every 10 s)
	 */
	Constructible<Cpufreq_driver> _cpufreq { };

	/*
	 * Energy and power of the rails, from the meters of both PMICs, as
	 * report 'power' every 'power_period_ms', with the config attribute
	 * 'power'
	 */
	Constructible<Power_meter> _power { };

	/*
	 * Fixed rates of the DVFS domains besides the CPUs, '+ dvfs | domain:
	 * mif | khz: 2028000' (memory, 'int' bus, 'g3d' and 'g3dl2' GPU,
	 * 'disp'). The firmware takes the next level of its table. Without,
	 * the domains stay where the boot loader left them: all at their
	 * lowest level. With 'cpufreq', the requests set 'mif', 'int', 'g3d'
	 * and 'g3dl2', and 'min_khz' of their nodes is a floor.
	 */
	void _apply_dvfs(Node const &config);

	/*
	 * Restarts the watchdog of cluster 0 (watchdog.h), config attribute
	 * 'watchdog_period_ms' (default 5 s, the boot loader's timeout is
	 * about 30 s)
	 */
	Watchdog _watchdog { _env, _config_rom.node().attribute_value("watchdog_period_ms", 5000u) };

	Main(Genode::Env & env) : _env(env)
	{
		_config_rom.sigh(_config_handler);
		_handle_config();

		/*
		 * Acquire the IOMMU devices (their power domains and clocks exist
		 * by now) before the first session can ask for a device
		 */
		_common.devices().finalize_devices_preparation();
		_common.announce_service();
	}
};


void Driver::Main::_handle_config()
{
	_config_rom.update();
	_common.handle_config(_config_rom.node());

	if (_config_rom.node().attribute_value("rtc", false) && !_rtc.constructed())
		_rtc.construct(_env, _acpm,
		               _config_rom.node().attribute_value("allow_setting_rtc", false));

	if (_config_rom.node().attribute_value("power", false) && !_power.constructed())
		_power.construct(_env, _acpm,
		                 _config_rom.node().attribute_value("power_period_ms", 10000u));

	if (_config_rom.node().attribute_value("cpufreq", false) && !_cpufreq.constructed())
		_cpufreq.construct(_env, _acpm,
		                   _config_rom.node().attribute_value("thermal_period_ms", 250u),
		                   _config_rom.node().attribute_value("cpufreq_stats", false));

	_apply_dvfs(_config_rom.node());

	if (_cpufreq.constructed())
		_cpufreq->floors(_config_rom.node());
}


void Driver::Main::_apply_dvfs(Node const &config)
{
	struct Domain { char const *name; unsigned id; };
	static Domain const domains[] = {
		{ "mif", Acpm::DVFS_MIF }, { "int", Acpm::DVFS_INT },
		{ "g3d", Acpm::DVFS_G3D }, { "g3dl2", Acpm::DVFS_G3DL2 },
		{ "disp", Acpm::DVFS_DISP } };

	config.for_each_sub_node("dvfs", [&] (Node const &node) {
		using Name = String<8>;
		Name     const name = node.attribute_value("domain", Name());
		unsigned const khz  = node.attribute_value("khz", 0u);

		for (Domain const &d : domains) {
			if (name != d.name)
				continue;
			if (_cpufreq.constructed() && d.id != Acpm::DVFS_DISP)
				return;
			if (!khz)
				continue;
			if (_acpm.dvfs_rate(d.id) == khz)
				return;
			if (!_acpm.dvfs_request(d.id, khz)) {
				warning("dvfs: ", name, " request not sent");
				return;
			}
			/* the firmware changes voltage and PLL before the rate reads back */
			uint32_t rate = 0;
			for (unsigned i = 0; i < 20 && rate != khz; i++) {
				_acpm._timer.usleep(500);
				rate = _acpm.dvfs_rate(d.id);
			}
			log("dvfs: ", name, " at ", rate, " kHz (requested ", khz, ")");
			return;
		}
		warning("dvfs: unknown domain '", name, "' or no 'khz'");
	});
}


void Component::construct(Genode::Env &env) { static Driver::Main main(env); }
