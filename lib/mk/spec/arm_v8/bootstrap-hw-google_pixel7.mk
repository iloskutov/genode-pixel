REQUIRES = hw

REP_INC_DIR += src/bootstrap/board/google_pixel7

SRC_CC  += bootstrap/spec/arm/gicv3.cc
SRC_CC  += bootstrap/spec/arm_64/cortex_a53_mmu.cc
SRC_CC  += bootstrap/board/google_pixel7/platform.cc
SRC_S   += bootstrap/board/google_pixel7/handoff.s

vpath bootstrap/board/google_pixel7/% $(REP_DIR)/src

#
# Watchdog: the timer of cluster 0, which the boot loader leaves running,
# keeps running and the platform driver (gs201_platform) restarts it. With
# 'WATCHDOG=off', bootstrap stops it, only for images without the platform
# driver, e.g. 'WATCHDOG=off repos/pixel/tool/device_test log'.
#
# The stamp file lets platform.cc be compiled again whenever the argument
# changes.
#
WATCHDOG ?= on

ifeq ($(filter $(WATCHDOG),on off),)
$(error WATCHDOG must be 'on' or 'off' (is '$(WATCHDOG)'))
endif

ifeq ($(WATCHDOG),off)
CC_OPT_bootstrap/board/google_pixel7/platform += -DPIXEL7_WATCHDOG_OFF
endif

WATCHDOG_STAMP := watchdog.$(WATCHDOG)

$(WATCHDOG_STAMP):
	$(VERBOSE)rm -f watchdog.*
	$(VERBOSE)touch $@

bootstrap/board/google_pixel7/platform.o: $(WATCHDOG_STAMP)

include $(call select_from_repositories,lib/mk/spec/arm_v8/bootstrap-hw.inc)
