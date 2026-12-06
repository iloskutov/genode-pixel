/*
 * \brief  Host test of the ODPM arithmetic (registers -> energy)
 * \author Ivan Loskutov
 * \date   2026-12-06
 */

/*
 * SPDX-License-Identifier: MIT
 */

#include <odpm/meter.h>
#include <cstdio>

static int failures = 0, checks = 0;
#define CHECK(c) do { checks++; if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

using namespace Odpm;

static bool near(double v, double expected, double rel) {
	return v > expected*(1 - rel) && v < expected*(1 + rel); }

int main()
{
	/* the external resolutions as the vendor's driver computes them */
	CHECK(external_resolution(10000) == 14981785);
	CHECK(external_resolution(5000)  == 29963570);

	/* a buck at 100 mW for 10 s at 125 Hz: 1250 samples, 1 J */
	{
		uint64_t const per_sample = uint64_t(100.0 / 0.006105006);
		uint64_t const e = uw_s(per_sample*1250, CMS_BUCK, INT_RATE_UHZ);
		CHECK(near(double(e), 1e6, 0.001));
	}

	/* an external rail of 10 mOhm at 279 mW for 10 s */
	{
		uint64_t const per_sample = uint64_t(279.0 / (14981785.0 / (1u << 30)));
		uint64_t const e = uw_s(per_sample*1250, external_resolution(10000), INT_RATE_UHZ);
		CHECK(near(double(e), 279e4, 0.001));
	}

	/* the largest accumulator does not overflow */
	CHECK(uw_s((1ull << 41) - 1, CMT_BUCK, INT_RATE_UHZ) > 0);

	/* register decoding: 41 and 20 bits */
	{
		uint8_t const acc[ACC_BYTES] { 0x01, 0x02, 0x03, 0x04, 0x05, 0xff };
		CHECK(acc_value(acc) == 0x10504030201ull);
		uint8_t const count[COUNT_BYTES] { 0xe2, 0x04, 0xf0 };
		CHECK(count_value(count) == 0x04e2);
	}

	/* the rate from the count, the configured one if implausible */
	CHECK(sampling_rate_uhz(1250, 10000, 1) == 125000000);
	CHECK(sampling_rate_uhz(1300, 10000, 1) == 130000000);
	CHECK(sampling_rate_uhz(2000, 10000, 1) == INT_RATE_UHZ);   /* +60 % */
	CHECK(sampling_rate_uhz(1300, 10000, 200) == INT_RATE_UHZ); /* slow */
	CHECK(sampling_rate_uhz(5, 40, 1) == INT_RATE_UHZ);         /* few */
	CHECK(sampling_rate_uhz(1250, 0, 1) == INT_RATE_UHZ);

	/* BUCKEN of the device tree: channel-en-index per byte offset */
	CHECK(CHIPS[0].bucken(0) == 0xbf && CHIPS[0].bucken(1) == 0x02);
	CHECK(CHIPS[1].bucken(0) == 0x9b && CHIPS[1].bucken(1) == 0x01);

	std::printf("%s: %d checks, %d failures\n", __FILE__, checks, failures);
	return failures ? 1 : 0;
}
