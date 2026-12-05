/*
 * \brief  Test whether the ramoops memory of the Pixel 7 outlives a reset
 * \author Ivan Loskutov
 * \date   2026-12-05
 *
 * At each boot the test looks for its header at the end of the ramoops
 * region (0xfd3ff000, 4 MiB, reserved by bootstrap). With a header, it
 * checks the pattern the previous boot wrote and reports how many 8-byte
 * words differ, and how many of those are zero. Then it writes a new
 * pattern and header with the next boot number. Without a header, it shows
 * the first words that are there (e.g. Android's ramoops signature "DBGC").
 * It also shows the start of the boot loader's log region (bldr_log).
 */

/*
 * SPDX-License-Identifier: MIT
 */

#include <base/component.h>
#include <base/attached_io_mem_dataspace.h>
#include <base/log.h>

namespace Test {
	using namespace Genode;
	struct Main;
}


struct Test::Main
{
	static constexpr addr_t RAMOOPS_BASE  = 0xfd3ff000, BLDR_LOG_BASE = 0xfd800000;
	static constexpr size_t RAMOOPS_SIZE  = 0x400000,   BLDR_LOG_SIZE = 0x100000;

	static constexpr uint64_t MAGIC = 0x52505f494c534555;  /* "UESLI_PR" */

	struct Header
	{
		uint64_t magic;
		uint64_t boot;
		uint64_t seed;
		uint64_t check;   /* magic ^ boot ^ seed ^ constant */
	};

	static uint64_t _check(Header const &h) {
		return h.magic ^ h.boot ^ h.seed ^ 0x5a5a5a5a5a5a5a5aULL; }

	static uint64_t _next(uint64_t &x)
	{
		x ^= x << 13; x ^= x >> 7; x ^= x << 17;
		return x;
	}

	static uint64_t _counter()
	{
		uint64_t v;
		asm volatile ("isb; mrs %0, cntpct_el0" : "=r"(v));
		return v;
	}

	Env &_env;

	Attached_io_mem_dataspace _ramoops  { _env, RAMOOPS_BASE,  RAMOOPS_SIZE };
	Attached_io_mem_dataspace _bldr_log { _env, BLDR_LOG_BASE, BLDR_LOG_SIZE };

	uint64_t volatile *_words() { return _ramoops.local_addr<uint64_t volatile>(); }

	size_t const _num_words = RAMOOPS_SIZE / sizeof(uint64_t);
	/* the header is at the end, where the boot loader did not write */
	size_t const _hdr       = _num_words - sizeof(Header) / sizeof(uint64_t);

	void _show_bldr_log()
	{
		char const *s = _bldr_log.local_addr<char const>();

		size_t printable = 0;
		for (size_t i = 0; i < BLDR_LOG_SIZE; i++)
			if ((s[i] >= 0x20 && s[i] < 0x7f) || s[i] == '\n')
				printable++;

		log("bldr_log: ", printable, " of ", BLDR_LOG_SIZE, " bytes printable");

		/* the first 4 lines, at most 400 bytes */
		char line[101] { };
		size_t n = 0, lines = 0;
		for (size_t i = 0; i < 400 && lines < 4; i++) {
			char const c = s[i];
			if (c == '\n' || n == 100) {
				line[n] = 0;
				log("bldr_log: '", Cstring(line), "'");
				n = 0; lines++;
				continue;
			}
			line[n++] = (c >= 0x20 && c < 0x7f) ? c : '.';
		}
	}

	void _check_previous()
	{
		uint64_t volatile *w = _words();
		uint64_t volatile *hw = w + _hdr;
		Header const h { hw[0], hw[1], hw[2], hw[3] };

		if (h.magic != MAGIC || h.check != _check(h)) {
			log("ramoops: no header of a previous boot, first words: ",
			    Hex(w[0]), " ", Hex(w[1]), " ", Hex(w[2]), " ", Hex(w[3]));
			return;
		}

		uint64_t x = h.seed;
		size_t differ = 0, zero = 0, first_differ = ~0UL, bits = 0;
		size_t run_start = 0, run_len = 0, runs = 0;

		size_t last_start = 0, last_len = 0;

		auto show_run = [&] {
			if (!run_len) return;
			runs++;
			last_start = run_start; last_len = run_len;
			if (runs > 16) return;

			/* the first 48 bytes of the run as text */
			char text[49] { };
			char const *b = (char const *)(w + run_start);
			for (unsigned j = 0; j < 48 && j < run_len * 8; j++)
				text[j] = (b[j] >= 0x20 && b[j] < 0x7f) ? b[j] : '.';
			log("ramoops: differ at ", Hex(run_start * 8), " ", run_len,
			    " words: ", Hex(w[run_start]), " '", Cstring(text), "'");
		};

		for (size_t i = 0; i < _hdr; i++) {
			uint64_t const expected = _next(x);
			uint64_t const v        = w[i];
			if (v == expected) {
				show_run(); run_len = 0;
				continue;
			}
			if (!run_len) run_start = i;
			run_len++;
			if (!differ) first_differ = i * sizeof(uint64_t);
			differ++;
			if (!v) zero++;
			bits += __builtin_popcountll(v ^ expected);
		}
		show_run();

		if (differ)
			log("ramoops: ", runs, " ranges differ, ", bits, " bits flipped, "
			    "the last at ", Hex(last_start * 8), " ", last_len, " words");

		if (!differ)
			log("ramoops: pattern of boot ", h.boot, " intact (",
			    _hdr, " words)");
		else
			log("ramoops: pattern of boot ", h.boot, ": ", differ, " of ",
			    _hdr, " words differ, ", zero, " of them zero, "
			    "first at offset ", Hex(first_differ));
	}

	void _write(uint64_t boot)
	{
		uint64_t volatile *w = _words();

		/* invalidate the header first, write it last */
		uint64_t volatile *hw = w + _hdr;
		hw[0] = 0;

		Header h { MAGIC, boot, _counter() | 1, 0 };
		h.check = _check(h);

		uint64_t x = h.seed;
		for (size_t i = 0; i < _hdr; i++)
			w[i] = _next(x);

		asm volatile ("dsb sy" ::: "memory");
		hw[1] = h.boot; hw[2] = h.seed; hw[3] = h.check;
		asm volatile ("dsb sy" ::: "memory");
		hw[0] = h.magic;
		asm volatile ("dsb sy" ::: "memory");

		log("ramoops: pattern of boot ", boot, " written");
	}

	Main(Env &env) : _env(env)
	{
		log("--- persistent RAM test ---");

		_show_bldr_log();

		uint64_t volatile *hw = _words() + _hdr;
		Header const h { hw[0], hw[1], hw[2], hw[3] };
		bool const valid = (h.magic == MAGIC && h.check == _check(h));

		_check_previous();
		_write(valid ? h.boot + 1 : 1);

		log("--- persistent RAM test finished, waiting for the reset ---");
	}
};


void Component::construct(Genode::Env &env) { static Test::Main main(env); }
