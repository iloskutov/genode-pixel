/*
 * \brief  The boot slots in the boot loader's 'devinfo'
 * \author Ivan Loskutov
 * \date   2027-01-02
 *
 * The first 128 bytes of the partition, as in the boot control of Google's
 * 'device/google/gs101' (DevInfo.h), little endian:
 *
 *   0   magic "DEVI"
 *   4   version, major and minor (16 bit each); slots since 3.3
 *   48  per slot (a, b) 4 bytes: the boots left to an unconfirmed slot,
 *       flags (bit 0 unbootable, 1 successful, 2 active), 2 unused
 *
 * No Genode dependencies.
 */

/*
 * SPDX-License-Identifier: MIT
 */

#ifndef _DEVINFO_H_
#define _DEVINFO_H_

namespace Boot_slot { struct Devinfo; }


struct Boot_slot::Devinfo
{
	enum { SIZE = 128, SLOTS = 2 };

	unsigned char * const bytes;

	Devinfo(char *base) : bytes(reinterpret_cast<unsigned char *>(base)) { }

	unsigned _u16(unsigned at) const { return bytes[at] | (bytes[at + 1] << 8); }

	bool valid() const
	{
		return bytes[0] == 'D' && bytes[1] == 'E' && bytes[2] == 'V' && bytes[3] == 'I'
		    && ((_u16(4) << 16) | _u16(6)) >= 0x30003;
	}

	enum Flag { UNBOOTABLE = 1, SUCCESSFUL = 2, ACTIVE = 4 };

	unsigned tries(unsigned slot) const { return bytes[48 + 4*slot]; }

	bool flag(unsigned slot, Flag f) const { return bytes[49 + 4*slot] & f; }

	void mark_successful(unsigned slot)
	{
		bytes[49 + 4*slot] = (unsigned char)(bytes[49 + 4*slot] | SUCCESSFUL);
	}

	/**
	 * Boot 'slot' next: unconfirmed with 3 tries, as Android's boot control
	 * and 'fastboot set_active' do
	 */
	void activate(unsigned slot)
	{
		unsigned const other = 1 - slot;
		bytes[49 + 4*other] = (unsigned char)(bytes[49 + 4*other] & ~ACTIVE);

		bytes[48 + 4*slot] = 3;
		bytes[49 + 4*slot] = (unsigned char)((bytes[49 + 4*slot] & 0xf0) | ACTIVE);
	}
};

#endif /* _DEVINFO_H_ */
