# SPDX-License-Identifier: Apache-2.0
DEVICE_PATH := device/samsung/gtactivexl

# SDM670: 2x Kryo 360 Gold (Cortex-A75) + 6x Kryo 360 Silver (Cortex-A55)
TARGET_ARCH := arm64
TARGET_ARCH_VARIANT := armv8-2a
TARGET_CPU_ABI := arm64-v8a
# Kryo 360 has no dot-product (no asimddp in /proc/cpuinfo): cortex-a75/a55 (-mcpu=cortex-a55) put udot into libc
# (__sched_cpucount) and init died with SIGILL; kryo385 = -mcpu=cortex-a53, as on db845c
TARGET_CPU_VARIANT := kryo385
TARGET_2ND_ARCH := arm
TARGET_2ND_ARCH_VARIANT := armv8-2a
TARGET_2ND_CPU_ABI := armeabi-v7a
TARGET_2ND_CPU_ABI2 := armeabi
TARGET_2ND_CPU_VARIANT := kryo385

TARGET_BOOTLOADER_BOARD_NAME := sdm670
TARGET_BOARD_PLATFORM := sdm670
TARGET_NO_BOOTLOADER := true

# The boot image (stage-1 stub + mainline 6.19 Image + DTB + initramfs) is built outside the Android tree (/build2/mainline).
# The initramfs mounts system and hands over to system's /init; first-stage init mounts /vendor from the DT fstab.
TARGET_NO_KERNEL := true
TARGET_NO_RECOVERY := true
BOARD_USES_RECOVERY_AS_BOOT :=
BOARD_AVB_ENABLE := false

# Fixed eMMC partitions (no super): system 4932501504 B (product and system_ext inside it), vendor 939524096 B
BOARD_SYSTEMIMAGE_PARTITION_SIZE := 4932501504
BOARD_VENDORIMAGE_PARTITION_SIZE := 939524096
BOARD_FLASH_BLOCK_SIZE := 131072
# /metadata mount point in the root (no metadata partition: the stage-1 initramfs mounts a tmpfs there). A17 aconfigd keeps the
# flag storage in /metadata/aconfig; without it every aconfig lookup fails and system_server dies in AdvancedProtectionService
BOARD_USES_METADATA_PARTITION := true

# Wi-Fi: no vendor Wi-Fi HAL, wificond + wpa_supplicant over nl80211 (no private driver-command lib: the stub one), as AOSP db845c
WPA_SUPPLICANT_VERSION := VER_0_8_X
BOARD_WPA_SUPPLICANT_DRIVER := NL80211
BOARD_HOSTAPD_DRIVER := NL80211
WIFI_HIDL_UNIFIED_SUPPLICANT_SERVICE_RC_ENTRY := true
BOARD_HAVE_BLUETOOTH := true
# EROFS (LZ4HC): faster random cold-read on eMMC HS400, smaller images & less pagecache pressure
BOARD_SYSTEMIMAGE_FILE_SYSTEM_TYPE := erofs
BOARD_VENDORIMAGE_FILE_SYSTEM_TYPE := erofs
BOARD_EROFS_COMPRESSOR := lz4hc,9
TARGET_COPY_OUT_VENDOR := vendor
TARGET_COPY_OUT_PRODUCT := system/product
TARGET_COPY_OUT_SYSTEM_EXT := system/system_ext
TARGET_USERIMAGES_USE_EXT4 := true
TARGET_USERIMAGES_USE_F2FS := true
BOARD_USERDATAIMAGE_FILE_SYSTEM_TYPE := f2fs

# Treble, vendor from this tree
PRODUCT_FULL_TREBLE_OVERRIDE := true
DEVICE_MANIFEST_FILE := $(DEVICE_PATH)/manifest.xml

# Graphics: drm_hwcomposer (hwc3), prebuilt Mesa freedreno (see device.mk), minigbm msm
BOARD_USES_DRM_HWCOMPOSER := true
NUM_FRAMEBUFFER_SURFACE_BUFFERS := 3
# the prebuilt Mesa libraries are ELF files in PRODUCT_COPY_FILES
BUILD_BROKEN_ELF_PREBUILT_PRODUCT_COPY_FILES := true

# SELinux (permissive at bring-up: androidboot.selinux=permissive in the boot args)
include device/lineage/sepolicy/libperfmgr/sepolicy.mk
BOARD_VENDOR_SEPOLICY_DIRS += $(DEVICE_PATH)/sepolicy
# system-side labels (A17N35: /data/nfc)
SYSTEM_EXT_PRIVATE_SEPOLICY_DIRS += $(DEVICE_PATH)/sepolicy_private

TARGET_RECOVERY_FSTAB := $(DEVICE_PATH)/rootdir/etc/fstab.qcom
