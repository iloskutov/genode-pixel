/*
 * \brief  Value of an option of the boot loader's bootconfig
 * \author Ivan Loskutov
 * \date   2027-01-02
 *
 * The bootconfig is text with one option per line, 'key = value' or
 * 'key := value', the value maybe in quotes. The boot loader of the Pixel 7
 * writes the serial number as 'androidboot.serialno:=<number>'. The text
 * ends at the first null. No Genode dependencies.
 */

/*
 * SPDX-License-Identifier: MIT
 */

#ifndef _INCLUDE__USB_GADGET__BOOTCONFIG_H_
#define _INCLUDE__USB_GADGET__BOOTCONFIG_H_

namespace Usb_gadget {

	/**
	 * Call 'fn' with start and length of the value of 'key'
	 *
	 * \return false if there is no such option or its value is empty
	 */
	static inline bool with_bootconfig_value(char const *text, unsigned long size,
	                                         char const *key, auto const &fn)
	{
		char const *p = text, *end = text;
		while (end < text + size && *end) end++;

		auto blank = [] (char c) { return c == ' ' || c == '\t' || c == '\r'; };

		while (p < end) {
			char const *eol = p;
			while (eol < end && *eol != '\n') eol++;

			char const *s = p;
			p = eol + 1;

			while (s < eol && blank(*s)) s++;

			char const *k = key;
			while (s < eol && *k && *s == *k) { s++; k++; }
			if (*k) continue;

			while (s < eol && blank(*s)) s++;
			if (s < eol && *s == ':') s++;
			if (s == eol || *s != '=') continue;
			s++;

			while (s < eol && blank(*s)) s++;
			while (eol > s && blank(eol[-1])) eol--;
			if (eol - s >= 2 && (*s == '"' || *s == '\'') && eol[-1] == *s) { s++; eol--; }
			if (s == eol) continue;

			fn(s, (unsigned long)(eol - s));
			return true;
		}
		return false;
	}
}

#endif /* _INCLUDE__USB_GADGET__BOOTCONFIG_H_ */
