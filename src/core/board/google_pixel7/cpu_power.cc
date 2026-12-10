/*
 * \brief  Power-down of idle CPUs of the Google Pixel 7
 * \author Ivan Loskutov
 * \date   2026-12-09
 *
 * The CPUs of clusters 1 and 2 (CPUs 4-7) enter the power-down state c2
 * of the vendor device tree (PSCI CPU_SUSPEND, power state 0x10000) when
 * the idle time ahead covers the state's target residency plus its entry
 * and exit latency. They come back at bootstrap's '_pixel7_start_secondary',
 * which sets the CPU up as at its start, then at core's entry.
 *
 * Before CPU_SUSPEND, a CPU arms the PMU's interrupts for it, as the
 * vendor's 'cal_cpu_disable' does (flexpmu_cal_cpu_gs201.h, without
 * ACPM_FRAMEWORK), and disarms them when it is awake again
 * ('cal_cpu_enable'). The CPU's power mode for the PMU (CPU_INFORM) needs
 * no write of its own: the secure monitor's CPU_SUSPEND sets it.
 */

/*
 * SPDX-License-Identifier: MIT
 */

/* base-hw includes */
#include <hw/boot_info.h>
#include <hw/memory_map.h>
#include <hw/spec/arm_64/psci_call.h>

/* core includes */
#include <platform.h>
#include <kernel/cpu.h>
#include <kernel/cpu_power.h>
#include <kernel/cpu_stats.h>
#include <spec/arm_v8/kernel/fpu_owner.h>

using namespace Kernel;


namespace {

	/* c2: target residency plus entry and exit latency, 0 if never */
	unsigned min_idle_us(unsigned const cpu)
	{
		if (cpu < 4) return 0;          /* cluster 0 */
		if (cpu < 6) return 2500 + 150 + 190;
		return 3500 + 235 + 220;
	}

	Genode::addr_t resume_entry()
	{
		using Boot_info = Hw::Boot_info<Board::Boot_info>;
		return reinterpret_cast<Boot_info const *>(Hw::Mm::boot_info().base)
		       ->plat_info.resume_entry;
	}

	Genode::uint32_t sgi_ppi_enabled[Board::NR_OF_CPUS];

	struct Pmu_intr_gen : Genode::Mmio<0x210>
	{
		struct Grp1_pending : Register<0x108, 32> { };
		struct Grp1_clear   : Register<0x10c, 32> { };
		struct Grp2_enable  : Register<0x200, 32> { };
		struct Grp2_pending : Register<0x208, 32> { };
		struct Grp2_clear   : Register<0x20c, 32> { };

		Pmu_intr_gen()
		: Mmio({(char *)Core::Platform::mmio_to_virt(Board::PMU_INTR_GEN_BASE), 0x210}) { }
	};

	/*
	 * The CPUs arm the PMU with the kernel lock released, the interrupt
	 * enable is one register for all
	 */
	int volatile pmu_lock;

	void with_pmu(auto const &fn)
	{
		while (__atomic_exchange_n(&pmu_lock, 1, __ATOMIC_ACQUIRE)) { }
		static Pmu_intr_gen pmu { };
		fn(pmu);
		__atomic_store_n(&pmu_lock, 0, __ATOMIC_RELEASE);
	}

	void arm_pmu(unsigned const cpu)
	{
		with_pmu([&] (Pmu_intr_gen &pmu) {
			Genode::uint32_t const bit = 1u << cpu;
			pmu.write<Pmu_intr_gen::Grp2_enable>(pmu.read<Pmu_intr_gen::Grp2_enable>() | bit);
			pmu.write<Pmu_intr_gen::Grp1_clear>(pmu.read<Pmu_intr_gen::Grp1_pending>()
			                                    & (bit | bit << 8));
		});
	}

	void disarm_pmu(unsigned const cpu)
	{
		with_pmu([&] (Pmu_intr_gen &pmu) {
			Genode::uint32_t const bit = 1u << cpu;
			pmu.write<Pmu_intr_gen::Grp2_enable>(pmu.read<Pmu_intr_gen::Grp2_enable>() & ~bit);
			pmu.write<Pmu_intr_gen::Grp2_clear>(pmu.read<Pmu_intr_gen::Grp2_pending>() & bit);
		});
	}
}


bool Kernel::cpu_power_down_wanted(Cpu &cpu, time_t const idle_ticks)
{
	unsigned const us = min_idle_us(cpu.id().value);
	if (!us || !resume_entry())
		return false;

	/*
	 * The CPU's timer stops while it is down ('local-timer-stop' of the
	 * vendor's c2), nothing wakes it for a timeout: only an interrupt does
	 */
	if (idle_ticks != Timer::NO_TIMEOUT)
		return false;

	/* the FP registers are lost */
	Fpu_owner::of(cpu).save_and_drop();
	return true;
}


void Kernel::cpu_power_down(Cpu &cpu)
{
	unsigned const id = cpu.id().value;

	sgi_ppi_enabled[id] = cpu.pic().sgi_ppi_enabled();

	arm_pmu(id);

	/*
	 * An IPI sent before the PMU was armed may not wake the CPU: stay up,
	 * the IPI is taken at the return to the idle thread
	 */
	asm volatile ("dsb sy" ::: "memory");
	if (cpu.ipi_pending()) {
		disarm_pmu(id);
		return;
	}

	enum : Genode::umword_t { CPU_SUSPEND = 0xc4000001, POWER_DOWN = 0x10000 };

	Genode::umword_t r0, r1, r2, r3;
	Hw::Psci_smc_functor::call(CPU_SUSPEND, POWER_DOWN, resume_entry(), 0,
	                           0, 0, 0, 0, r0, r1, r2, r3);

	/* the firmware returned, the CPU did not power down */
	disarm_pmu(id);

	Genode::Cpu_control::Cpu_stats::Cpu &stats = cpu_stats().cpu[id];
	stats.power_down_returns = stats.power_down_returns + 1;

}


void Kernel::cpu_power_up(Cpu &cpu)
{
	unsigned const id = cpu.id().value;

	disarm_pmu(id);
	cpu.pic().power_up(sgi_ppi_enabled[id]);

	Genode::Cpu_control::Cpu_stats::Cpu &stats = cpu_stats().cpu[id];
	stats.power_downs = stats.power_downs + 1;
}

