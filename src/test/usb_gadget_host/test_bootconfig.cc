/* Host test: Usb_gadget::with_bootconfig_value (option of the bootconfig) */
/* SPDX-License-Identifier: MIT */
#include <usb_gadget/bootconfig.h>
#include <cstdio>
#include <string>

static int failures = 0, checks = 0;
#define CHECK(c) do { checks++; if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

/* value of 'androidboot.serialno', "-" if there is none */
static std::string serial(std::string const &text)
{
	std::string result = "-";
	bool const found = Usb_gadget::with_bootconfig_value(
		text.data(), text.size(), "androidboot.serialno",
		[&] (char const *s, unsigned long len) { result = std::string(s, len); });
	return found == (result != "-") ? result : "inconsistent";
}

int main()
{
	/* as the boot loader of the Pixel 7 writes it */
	CHECK(serial("androidboot.hardware:=panther\nandroidboot.serialno:=TEST123\n") == "TEST123");

	/* the other forms of the syntax */
	CHECK(serial("androidboot.serialno=TEST")            == "TEST");
	CHECK(serial("androidboot.serialno = \"TEST\"\n")    == "TEST");
	CHECK(serial("  androidboot.serialno := 'TEST' \r\n") == "TEST");

	/* only the whole key counts */
	CHECK(serial("androidboot.serialno2=A\nmy.androidboot.serialno=B\n") == "-");
	CHECK(serial("androidboot.serialno2=A\nandroidboot.serialno=B\n")    == "B");

	/* missing, without value, cut off */
	CHECK(serial("")                            == "-");
	CHECK(serial("androidboot.serialno")        == "-");
	CHECK(serial("androidboot.serialno:")       == "-");
	CHECK(serial("androidboot.serialno=\n")     == "-");
	CHECK(serial("androidboot.serialno=\"\"\n") == "-");
	CHECK(serial("androidboot.serialno=\"")     == "\"");
	CHECK(serial("androidboot.ser")             == "-");

	/* the text ends at the first null, the ROM is page-sized */
	CHECK(serial(std::string("androidboot.serialno:=TEST\0\0\0", 29))        == "TEST");
	CHECK(serial(std::string("a=b\n\0androidboot.serialno:=TEST\n", 32)) == "-");

	std::printf("test_bootconfig: %d checks, %d failures\n", checks, failures);
	return failures ? 1 : 0;
}
