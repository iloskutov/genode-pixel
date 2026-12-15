#
# DDE driver of the AoC of the Pixel 7 (README). One component on the 6.1
# lx_emul core (pixel_lx_emul) holds
#
#   - the Trusty client (google_trusty port: SMC core, virtio transport, TIPC),
#     with the 'smc' instruction, the forwarded-interrupt driver and the
#     scheduler-share page replaced (trusty_smc.c),
#   - the GSA client (google_soc_gs port: non-secure mailbox + TIPC channel to
#     the hardware manager),
#   - the AoC core (google_aoc port: aoc, mailbox-wc, service core, aoc_ipc),
#   - the Genode side: Aoc sessions for drivers of AoC services
#     (aoc_server.cc, aoc_session.c), and the channel nodes of the vendor's
#     aoc_channel_dev.c as Android_chardev sessions (acd.c, acd_server.cc).
#
# The bring-up is staged by the 'stage' attribute of the 'settings' ROM
# (lx_user.c, README).
#

TARGET   = pixel_aoc
REQUIRES = arm_v8a
LIBS     = base jitterentropy pixel_lx_emul android_chardev_server

INC_DIR += $(PRG_DIR)
INC_DIR += $(LX_SRC_DIR)/scripts/dtc/libfdt

SRC_CC  += main.cc aoc_server.cc acd_server.cc
SRC_C   += lx_user.c lx_emul.c trusty_smc.c s2mpu.c aoc_log.c aoc_session.c acd.c dummies.c
SRC_C   += $(notdir $(wildcard $(PRG_DIR)/generated_dummies.c))

# common 6.1 kernel dummies and the ROM-backed firmware loader
SRC_C   += lx_emul/gs201/common_dummies.c
SRC_C   += lx_emul/gs201/rom_firmware_lx.c
SRC_CC  += lx_emul/gs201/rom_firmware.cc

vpath %.c  $(PRG_DIR)
vpath %.cc $(PRG_DIR)
vpath lx_emul/gs201/%.c  $(REP_DIR)/src/lib
vpath lx_emul/gs201/%.cc $(REP_DIR)/src/lib

# PM_SLEEP changes the layout of 'struct dev_pm_info', as in all pixel DDEs
CC_OPT += -DCONFIG_PM_SLEEP

#
# Trusty client (google_trusty port). Not built: trusty-irq.c (forwarded
# interrupts cannot reach a component), trusty-log.c, trusty-test.c,
# trusty-sched-share.c (stubbed in trusty_smc.c) and trusty-smc-arm64.S
# (replaced by trusty_smc.c).
#
TRUSTY_DIR := $(call select_from_ports,google_trusty)/src/google_trusty
TRUSTY_SRC := trusty.c trusty-mem.c trusty-virtio.c trusty-ipc.c

SRC_C += $(TRUSTY_SRC)
vpath trusty%.c $(TRUSTY_DIR)/drivers/trusty

# public headers and the directory of the trace headers (TRACE_INCLUDE_PATH .)
INC_DIR += $(TRUSTY_DIR)/include $(TRUSTY_DIR)/drivers/trusty

TRUSTY_DEFS := -DCONFIG_TRUSTY=1 -DCONFIG_TRUSTY_VIRTIO=1 \
               -DCONFIG_TRUSTY_VIRTIO_IPC=1

$(foreach f,$(TRUSTY_SRC),\
  $(eval CC_OPT_$(basename $(f)) += \
    -DKBUILD_MODNAME='"$(subst -,_,$(basename $(f)))"' \
    -DKBUILD_MODFILE='"$(subst -,_,$(basename $(f)))"' $(TRUSTY_DEFS)))

#
# trusty.c: no DAIF masking at EL0 (trusty_shim.h); the CPU-hotplug state
# machine is the one of lx_emul.c, which calls the 'online' callback that
# unparks the NOP thread (the common dummy drops it)
#
CC_OPT_trusty += -include $(PRG_DIR)/trusty_shim.h \
                 -D__cpuhp_setup_state=pixel_aoc_cpuhp_setup_state \
                 -D__cpuhp_remove_state=pixel_aoc_cpuhp_remove_state \
                 -D__cpuhp_state_add_instance=pixel_aoc_cpuhp_state_add_instance \
                 -D__cpuhp_state_remove_instance=pixel_aoc_cpuhp_state_remove_instance

# trusty-mem.c: MAIR_EL1 cannot be read at EL0 (trusty_mem_shim.h)
CC_OPT_trusty-mem += -include $(PRG_DIR)/trusty_mem_shim.h

# trusty-virtio.c: per-device DMA ops are kept by lx_emul.c (no CONFIG_DMA_OPS)
CC_OPT_trusty-virtio += -include $(PRG_DIR)/trusty_virtio_shim.h

#
# virtio ring: map and unmap buffers through the DMA ops registered for the
# device (lx_emul.c), the shadow DMA code knows no per-device ops
#
CC_OPT_drivers/virtio/virtio_ring += \
	-Ddma_map_page_attrs=pixel_aoc_dma_map_page_attrs \
	-Ddma_unmap_page_attrs=pixel_aoc_dma_unmap_page_attrs

#
# GSA client (google_soc_gs port), without pKVM (no GSA wakelock / s2mpu_gsa
# resume around data transfers), without the log reader, GSC and TZ_PROT
#
GS_DIR  := $(call select_from_ports,google_soc_gs)/src/google_soc_gs
GSA_DIR := $(GS_DIR)/drivers/soc/google/gsa
GSA_SRC := gsa_core.c gsa_mbox.c gsa_tz.c

SRC_C += $(GSA_SRC)
vpath gsa_%.c $(GSA_DIR)

INC_DIR += $(GS_DIR)/include $(GS_DIR)/include/uapi

$(foreach f,$(GSA_SRC),\
  $(eval CC_OPT_$(basename $(f)) += \
    -DKBUILD_MODNAME='"gsa"' -DKBUILD_MODFILE='"gsa"' \
    -DCONFIG_GSA=1 $(TRUSTY_DEFS)))

# gsa_priv.h and gsa_mbox.h for the staged bring-up
CC_OPT_lx_user += -I$(GSA_DIR) $(TRUSTY_DEFS)
CC_OPT_lx_emul += -I$(GSA_DIR) $(TRUSTY_DEFS)

#
# AoC core (google_aoc port). Not built: the service drivers (char, control
# devices), ion_physical_heap.c (stubbed), aoc/alsa and usb. What
# aocd does with the character device of the service "logging" is done by
# aoc_log.c.
#
AOC_DIR     := $(call select_from_ports,google_aoc)/src/google_aoc
AOC_SRC     := aoc.c aoc_v1.c aoc_firmware.c aoc_service_core.c
AOC_IPC_SRC := aoc_ipc_core.c

SRC_C += $(AOC_SRC) $(AOC_IPC_SRC) mailbox-wc.c
vpath aoc.c              $(AOC_DIR)/aoc
vpath aoc_v1.c           $(AOC_DIR)/aoc
vpath aoc_firmware.c     $(AOC_DIR)/aoc
vpath aoc_service_core.c $(AOC_DIR)/aoc
vpath mailbox-wc.c       $(AOC_DIR)/aoc
vpath aoc_ipc_core.c     $(AOC_DIR)/aoc_ipc

AOC_DEFS := -DCONFIG_SOC_GS201=1 -DCONFIG_SOC_GOOGLE=1 \
            -I$(AOC_DIR)/aoc -I$(AOC_DIR)/aoc_ipc \
            -I$(GS_DIR)/drivers/dma-buf/heaps \
            -I$(call select_from_ports,pixel_linux)/src/linux/drivers/dma-buf

$(foreach f,$(AOC_SRC) $(AOC_IPC_SRC),\
  $(eval CC_OPT_$(basename $(f)) += \
    -DKBUILD_MODNAME='"aoc_core"' -DKBUILD_MODFILE='"aoc_core"' $(AOC_DEFS)))

CC_OPT_mailbox-wc += -DKBUILD_MODNAME='"mailbox_wc"' \
                     -DKBUILD_MODFILE='"mailbox_wc"' $(AOC_DEFS)

#
# aoc.c: IOMMU, I/O mapping, wakeup source and the two GSA calls of the
# firmware load go through lx_emul.c (aoc_shim.h)
#
CC_OPT_aoc += -include $(PRG_DIR)/aoc_shim.h

# aoc.h and the GSA interface for the staged bring-up
CC_OPT_lx_user += $(AOC_DEFS)
CC_OPT_lx_emul += $(AOC_DEFS)
CC_OPT_dummies += $(AOC_DEFS)
CC_OPT_aoc_log += $(AOC_DEFS)
CC_OPT_aoc_session += $(AOC_DEFS)

#
# Channel nodes (aoc_channel_dev.c of the google_aoc port): its character
# device and nodes are recorded by acd.c, and the "user" pointers of a read
# or write are the session buffer, a kernel pointer
#
SRC_C += aoc_channel_dev.c
vpath aoc_channel_dev.c $(AOC_DIR)/aoc

CC_OPT_aoc_channel_dev += -DKBUILD_MODNAME='"aoc_chan"' -DKBUILD_MODFILE='"aoc_chan"' \
                          $(AOC_DEFS) \
                          -D__register_chrdev=pixel_aoc_acd_register_chrdev \
                          -Ddevice_create=pixel_aoc_acd_device_create \
                          -D__arch_copy_to_user=pixel_aoc_acd_copy_to_user \
                          -D__arch_copy_from_user=pixel_aoc_acd_copy_from_user

#
# Device tree, see google_pixel7.dts
#
$(call check_tool,dtc)

AOC_DTB := $(TARGET)-google_pixel7.dtb

CUSTOM_TARGET_DEPS += $(INSTALL_DIR)/$(AOC_DTB)
BUILD_ARTIFACTS    := $(TARGET) $(AOC_DTB)

$(INSTALL_DIR)/$(AOC_DTB): $(AOC_DTB)
	$(VERBOSE)cp -f $< $@

$(AOC_DTB): $(PRG_DIR)/google_pixel7.dts
	$(MSG_CONVERT)$@
	$(VERBOSE)dtc -q -I dts -O dtb -o $@ $<
