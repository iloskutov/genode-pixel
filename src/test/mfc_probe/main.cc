/*
 * \brief  Test of the video codec's power domain and SysMMUs
 * \author Ivan Loskutov
 * \date   2026-12-14
 *
 * Acquires the device 'mfc' of the platform driver twice. Each time, the
 * platform driver switches the codec's power domain on (TZPC restore by
 * the secure monitor included) and translation of the codec's SysMMUs on.
 * The test writes a pattern to the codec's register of the firmware base
 * and reads it back, which works only if the domain is on and its TZPC
 * settings let the normal world in (the codec does not run), and
 * allocates a DMA buffer, whose bus address is a device address of the
 * SysMMUs (low, page aligned), not a physical one. Releasing the device
 * switches both off again.
 */

/*
 * SPDX-License-Identifier: MIT
 */

#include <base/component.h>
#include <dma_session/buffer.h>
#include <platform_session/device.h>

namespace Test {

	using namespace Genode;

	struct Main;
}


struct Test::Main
{
	enum : unsigned { RISC_NONSECURE_BASE_ADDR = 0x68 };

	Env &_env;

	Platform::Connection _platform { _env };
	Dma::Connection      _dma      { _env };

	bool _round(unsigned n)
	{
		Platform::Device mfc { _platform, Platform::Device::Name { "mfc" } };
		Platform::Device::Mmio<0x10000> regs { mfc };

		uint32_t volatile &base = *(uint32_t volatile *)
			(regs.local_addr<char>() + RISC_NONSECURE_BASE_ADDR);

		uint32_t const pattern = 0x12340000 | (n << 12);
		uint32_t const before  = base;
		base = pattern;
		uint32_t const after   = base;

		Dma::Buffer buffer { _dma, 0x10000, UNCACHED };

		log("round ", n, ": RISC_NONSECURE_BASE_ADDR ", Hex(before), " -> ",
		    Hex(after), ", DMA buffer at bus ", Hex(buffer.bus_addr()));

		if (after != pattern) {
			error("FAIL: register not writable");
			return false;
		}
		if (buffer.bus_addr() >= 0x80000000) {
			error("FAIL: bus address is physical, not a device address");
			return false;
		}
		return true;
	}

	Main(Env &env) : _env(env)
	{
		if (_round(1) && _round(2))
			log("PASS");
	}
};


void Component::construct(Genode::Env &env) { static Test::Main main(env); }
