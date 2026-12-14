#
# GNSS driver for the Pixel 7 (README): the vendor's driver for the Broadcom
# BCM47765 (google_gps port) over the vendor's Exynos SPI controller driver
# (google_soc_gs port), in CPU (FIFO) mode. The device nodes of the driver
# are provided as Android_chardev sessions (lx_user.c, main.cc). Pins and
# the clocks of the SPI controller are provided by gs201_pio and
# gs201_platform.
#

TARGET   = bcm47765_gnss
REQUIRES = arm_v8a
LIBS     = base jitterentropy pixel_lx_emul android_chardev_server

INC_DIR += $(PRG_DIR)
INC_DIR += $(LX_SRC_DIR)/scripts/dtc/libfdt

SRC_CC  += main.cc
SRC_CC  += lx_emul/pin.cc
SRC_C   += lx_user.c dummies.c
SRC_C   += $(notdir $(wildcard $(PRG_DIR)/generated_dummies.c))
SRC_C   += lx_emul/shadow/drivers/clk/clkdev.c
SRC_C   += lx_emul/shadow/drivers/clk/clk-devres.c

# GPIO banks and pin interrupts backed by gs201_pio sessions
SRC_C   += lx_emul/gs201/pio.c
SRC_C   += lx_emul/gs201/common_dummies.c

vpath %.c  $(PRG_DIR)
vpath %.cc $(PRG_DIR)
vpath lx_emul/gs201/%.c $(REP_DIR)/src/lib

#
# The device nodes are used from inside the kernel (lx_user.c), "user"
# pointers of a read or write are kernel pointers: arm64's raw_copy_to/
# from_user become plain copies (dummies.c). The common dummies define the
# two functions as trace-and-stop and keep their names.
#
CC_OPT += -D__arch_copy_to_user=lx_emul_gnss_copy_to_user \
          -D__arch_copy_from_user=lx_emul_gnss_copy_from_user
CC_OPT_lx_emul/gs201/common_dummies += -U__arch_copy_to_user \
                                       -U__arch_copy_from_user

# PM_SLEEP changes the layout of 'struct dev_pm_info' (embedded in 'struct
# device'): define it for every unit of this driver
CC_OPT += -DCONFIG_PM_SLEEP

#
# Vendor SPI controller driver (google_soc_gs port)
#
GS_DIR := $(call select_from_ports,google_soc_gs)/src/google_soc_gs

SRC_C += spi-s3c64xx.c
vpath spi-s3c64xx.c $(GS_DIR)/drivers/spi

INC_DIR += $(GS_DIR)/include

CC_OPT_spi-s3c64xx += -DKBUILD_MODNAME='"spi_s3c64xx"' \
                      -DKBUILD_MODFILE='"spi_s3c64xx"' -DCONFIG_SOC_GS201 \
                      -DCONFIG_SOC_GOOGLE

#
# Vendor GNSS driver (google_gps port). Its character devices and sysfs
# attributes are recorded as device nodes by lx_user.c.
#
GPS_DIR := $(call select_from_ports,google_gps)/src/google_gps/bcm47765

GPS_SRC := bcm_gps_regs.c bcm_gps_spi.c bbd.c

SRC_C   += $(GPS_SRC)
vpath %.c $(GPS_DIR)
INC_DIR += $(GPS_DIR)

$(foreach f,$(GPS_SRC),\
  $(eval CC_OPT_$(basename $(f)) += \
    -DKBUILD_MODNAME='"bcm47765"' -DKBUILD_MODFILE='"bcm47765"' \
    -DCONFIG_BCM_GPS_SPI_DRIVER \
    -Ddevice_create=bridge_device_create \
    -Ddevice_create_file=bridge_device_create_file))

#
# Device tree, see google_pixel7.dts
#
$(call check_tool,dtc)

GNSS_DTB := $(TARGET)-google_pixel7.dtb

CUSTOM_TARGET_DEPS += $(INSTALL_DIR)/$(GNSS_DTB)
BUILD_ARTIFACTS    := $(TARGET) $(GNSS_DTB)

$(INSTALL_DIR)/$(GNSS_DTB): $(GNSS_DTB)
	$(VERBOSE)cp -f $< $@

$(GNSS_DTB): $(PRG_DIR)/google_pixel7.dts
	$(MSG_CONVERT)$@
	$(VERBOSE)dtc -q -I dts -O dtb -o $@ $<
