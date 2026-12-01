# SPDX-License-Identifier: Apache-2.0
# Samsung Galaxy Tab Active Pro (SM-T545, SDM670) on mainline Linux 6.19: LineageOS 24 native build (no GSI)
# zygote64_32 (A17N26): 32-bit apps run on the armv7 Mesa build in vendor/lib (before it, ZYGOTE_FORCE_64: the 32-bit zygote aborted in
# EGL preload, "couldn't find an OpenGL ES implementation", and took zygote64/system_server down with it).
$(call inherit-product, $(SRC_TARGET_DIR)/product/core_64_bit.mk)
$(call inherit-product, $(SRC_TARGET_DIR)/product/full_base.mk)
$(call inherit-product, device/samsung/gtactivexl/device.mk)
$(call inherit-product, vendor/lineage/config/common_full_tablet_wifionly.mk)

PRODUCT_NAME := lineage_gtactivexl
PRODUCT_DEVICE := gtactivexl
PRODUCT_BRAND := samsung
PRODUCT_MODEL := SM-T545
PRODUCT_MANUFACTURER := samsung
PRODUCT_CHARACTERISTICS := tablet
PRODUCT_GMS_CLIENTID_BASE := android-samsung
