#
# Video codec driver for the Pixel 7: the vendor's driver for the Samsung
# Multi-Format Codec (MFC v15, google_soc_gs port) with the V4L2 core and
# videobuf2 of the kernel (pixel_linux port). The power domain and the
# codec's SysMMUs are handled by gs201_platform.
#

TARGET   = exynos_mfc
REQUIRES = arm_v8a
LIBS     = base jitterentropy pixel_lx_emul

INC_DIR += $(PRG_DIR)
INC_DIR += $(LX_SRC_DIR)/scripts/dtc/libfdt

SRC_CC  += main.cc
SRC_C   += lx_user.c lx_emul.c dummies.c
SRC_C   += $(notdir $(wildcard $(PRG_DIR)/generated_dummies.c))
SRC_C   += lx_emul/shadow/drivers/clk/clkdev.c
SRC_C   += lx_emul/shadow/drivers/clk/clk-devres.c
SRC_C   += lx_emul/gs201/common_dummies.c
SRC_C   += lx_emul/gs201/rom_firmware_lx.c
SRC_CC  += lx_emul/gs201/rom_firmware.cc

vpath %.c  $(PRG_DIR)
vpath %.cc $(PRG_DIR)
vpath lx_emul/gs201/%.c  $(REP_DIR)/src/lib
vpath lx_emul/gs201/%.cc $(REP_DIR)/src/lib

#
# The video nodes are used from inside the kernel (lx_user.c), "user"
# pointers of an ioctl are kernel pointers: arm64's raw_copy_to/from_user
# become plain copies (dummies.c). The common dummies define the two
# functions as trace-and-stop and keep their names.
#
CC_OPT += -D__arch_copy_to_user=lx_emul_mfc_copy_to_user \
          -D__arch_copy_from_user=lx_emul_mfc_copy_from_user
CC_OPT_lx_emul/gs201/common_dummies += -U__arch_copy_to_user \
                                       -U__arch_copy_from_user

# PM_SLEEP changes the layout of 'struct dev_pm_info' (embedded in 'struct
# device'): define it for every unit of this driver
CC_OPT += -DCONFIG_PM_SLEEP

#
# Vendor MFC driver (google_soc_gs port), the objects of its Kbuild
#
GS_DIR  := $(call select_from_ports,google_soc_gs)/src/google_soc_gs
MFC_DIR := $(GS_DIR)/drivers/media/platform/exynos/mfc

MFC_SRC := mfc_perf_measure.c mfc_dec_ctrl.c mfc_enc_ctrl.c mfc_debugfs.c \
           mfc_core_otf.c mfc_llc.c mfc_slc.c mfc_meminfo.c mfc_memlog.c \
           mfc_sysevent.c mfc.c mfc_dec_v4l2.c mfc_dec_vb2.c mfc_enc_v4l2.c \
           mfc_enc_vb2.c mfc_rm.c mfc_meerkat.c mfc_sync.c mfc_qos.c \
           mfc_core.c mfc_core_ops.c mfc_core_nal_q.c mfc_core_isr.c \
           mfc_core_hwlock.c mfc_core_intlock.c mfc_core_pm.c mfc_core_qos.c \
           mfc_core_run.c mfc_core_meerkat.c mfc_core_enc_param.c \
           mfc_core_cmd.c mfc_core_hw_reg_api.c mfc_core_reg_api.c \
           mfc_queue.c mfc_buf.c mfc_utils.c mfc_mem.c

SRC_C   += $(MFC_SRC)
vpath %.c $(MFC_DIR)

INC_DIR += $(MFC_DIR)
INC_DIR += $(GS_DIR)/include

$(foreach f,$(MFC_SRC) lx_user.c lx_emul.c dummies.c,\
  $(eval CC_OPT_$(basename $(f)) += \
    -DKBUILD_MODNAME='"exynos_mfc"' -DKBUILD_MODFILE='"exynos_mfc"' \
    -DCONFIG_SOC_GS201 -DCONFIG_SOC_GOOGLE -DCONFIG_SLC_PARTITION_MANAGER))

#
# The driver's code for the system-level cache is not guarded by the
# partition manager's configuration everywhere. With it defined, the
# registration with the partition manager fails (lx_emul.c), which turns
# the cache off.
#

#
# The vendor's firmware mapping at a fixed device address is replaced by
# lx_emul.c. The core sees the declarations of the kernel's IOMMU API, whose
# stubs fail the registration of the SysMMU fault handler: lx_emul.c
# defines the three functions it calls. Registers of the SysMMUs are dummies
# (lx_emul.c).
#
CC_OPT_mfc_mem  += -Dmfc_iommu_map_firmware=mfc_iommu_map_firmware_vendor
CC_OPT_mfc_core += -DCONFIG_IOMMU_API -Dof_iomap=lx_emul_mfc_of_iomap
CC_OPT_lx_emul  += -DCONFIG_IOMMU_API

#
# Device tree, see google_pixel7.dts
#
$(call check_tool,dtc)

MFC_DTB := $(TARGET)-google_pixel7.dtb

CUSTOM_TARGET_DEPS += $(INSTALL_DIR)/$(MFC_DTB)
BUILD_ARTIFACTS    := $(TARGET) $(MFC_DTB)

$(INSTALL_DIR)/$(MFC_DTB): $(MFC_DTB)
	$(VERBOSE)cp -f $< $@

$(MFC_DTB): $(PRG_DIR)/google_pixel7.dts
	$(MSG_CONVERT)$@
	$(VERBOSE)dtc -q -I dts -O dtb -o $@ $<
