# SPDX-License-Identifier: Apache-2.0
LOCAL_PATH := device/samsung/gtactivexl

# launched with Android 9; vendor built from this tree (no VNDK)
PRODUCT_SHIPPING_API_LEVEL := 28
PRODUCT_OTA_ENFORCE_VINTF_KERNEL_REQUIREMENTS := false
PRODUCT_CHARACTERISTICS := tablet
PRODUCT_AAPT_CONFIG := normal large xlarge
PRODUCT_AAPT_PREF_CONFIG := hdpi
TARGET_SCREEN_HEIGHT := 1920
TARGET_SCREEN_WIDTH := 1200

# Static framework overlay (power_profile.xml is not overlayable via RRO)
DEVICE_PACKAGE_OVERLAYS += $(LOCAL_PATH)/overlay

# 4 GB tablet Dalvik heap (replaces 2 GB tablet-10in-xhdpi-2048-dalvik-heap.mk)
PRODUCT_VENDOR_PROPERTIES += \
    dalvik.vm.heapstartsize=16m \
    dalvik.vm.heapgrowthlimit=256m \
    dalvik.vm.heapsize=512m \
    dalvik.vm.heaptargetutilization=0.6 \
    dalvik.vm.heapminfree=4m \
    dalvik.vm.heapmaxfree=16m

# 4 GB HWUI caches & SurfaceFlinger triple-buffering (system properties; vendor_init cannot set default_prop/surfaceflinger_prop)
PRODUCT_SYSTEM_PROPERTIES += \
    ro.hwui.texture_cache_size=96 \
    ro.hwui.layer_cache_size=64 \
    ro.hwui.r_buffer_cache_size=12 \
    ro.hwui.path_cache_size=32 \
    ro.hwui.drop_shadow_cache_size=8 \
    ro.hwui.texture_cache_flushrate=0.4 \
    ro.surface_flinger.max_frame_buffer_acquired_buffers=3

PRODUCT_SOONG_NAMESPACES += \
    $(LOCAL_PATH) \
    hardware/google/interfaces \
    hardware/google/pixel/power-libperfmgr \
    hardware/lineage/interfaces/power-libperfmgr

# Boot glue: fstab, init, bring-up script
PRODUCT_COPY_FILES += \
    $(LOCAL_PATH)/rootdir/etc/fstab.qcom:$(TARGET_COPY_OUT_VENDOR)/etc/fstab.qcom \
    $(LOCAL_PATH)/rootdir/etc/init.qcom.rc:$(TARGET_COPY_OUT_VENDOR)/etc/init/hw/init.qcom.rc \
    $(LOCAL_PATH)/rootdir/etc/init.qcom.usb.rc:$(TARGET_COPY_OUT_VENDOR)/etc/init/hw/init.qcom.usb.rc \
    $(LOCAL_PATH)/rootdir/etc/ueventd.qcom.rc:$(TARGET_COPY_OUT_VENDOR)/etc/ueventd.rc \
    $(LOCAL_PATH)/rootdir/etc/task_profiles.json:$(TARGET_COPY_OUT_VENDOR)/etc/task_profiles.json \
    $(LOCAL_PATH)/rootdir/etc/display_settings.xml:$(TARGET_COPY_OUT_VENDOR)/etc/display_settings.xml \
    $(LOCAL_PATH)/power/powerhint.json:$(TARGET_COPY_OUT_VENDOR)/etc/powerhint.json \
    $(LOCAL_PATH)/rootdir/bin/t545-setup.sh:$(TARGET_COPY_OUT_VENDOR)/bin/t545-setup.sh

# Graphics: Mesa 26.2.5 freedreno/turnip for the Adreno 615 (NDK cross build from /build2/mesa, prebuilt: the AOSP 17 Mesa tree
# has no freedreno; lib32 = the same tree built for armv7 by /build2/mesa/build32.sh, for 32-bit apps), minigbm msm (allocator + stable-C mapper), drm_hwcomposer (hwc3). Mesa uses the AOSP vendor libdrm.
$(call soong_config_set,minigbm,platform,msm)
MESA_PREBUILT := vendor/samsung/gtactivexl/mesa
PRODUCT_COPY_FILES += \
    $(MESA_PREBUILT)/egl/libEGL_mesa.so:$(TARGET_COPY_OUT_VENDOR)/lib64/egl/libEGL_mesa.so \
    $(MESA_PREBUILT)/egl/libGLESv1_CM_mesa.so:$(TARGET_COPY_OUT_VENDOR)/lib64/egl/libGLESv1_CM_mesa.so \
    $(MESA_PREBUILT)/egl/libGLESv2_mesa.so:$(TARGET_COPY_OUT_VENDOR)/lib64/egl/libGLESv2_mesa.so \
    $(MESA_PREBUILT)/libgallium_dri.so:$(TARGET_COPY_OUT_VENDOR)/lib64/libgallium_dri.so \
    $(MESA_PREBUILT)/hw/vulkan.adreno.so:$(TARGET_COPY_OUT_VENDOR)/lib64/hw/vulkan.freedreno.so \
    $(MESA_PREBUILT)/lib32/egl/libEGL_mesa.so:$(TARGET_COPY_OUT_VENDOR)/lib/egl/libEGL_mesa.so \
    $(MESA_PREBUILT)/lib32/egl/libGLESv1_CM_mesa.so:$(TARGET_COPY_OUT_VENDOR)/lib/egl/libGLESv1_CM_mesa.so \
    $(MESA_PREBUILT)/lib32/egl/libGLESv2_mesa.so:$(TARGET_COPY_OUT_VENDOR)/lib/egl/libGLESv2_mesa.so \
    $(MESA_PREBUILT)/lib32/libgallium_dri.so:$(TARGET_COPY_OUT_VENDOR)/lib/libgallium_dri.so \
    $(MESA_PREBUILT)/lib32/hw/vulkan.freedreno.so:$(TARGET_COPY_OUT_VENDOR)/lib/hw/vulkan.freedreno.so
# gralloc.minigbm (gralloc0, ro.hardware.gralloc=minigbm): Mesa's u_gralloc reads buffer layouts through its "CrOS Gralloc" perform();
# without it Mesa fell back to a path that cannot import YUV, and SurfaceFlinger aborted on the first camera preview frame
PRODUCT_PACKAGES += \
    libdrm \
    libsync \
    android.hardware.graphics.allocator-service.minigbm \
    mapper.minigbm \
    gralloc.minigbm \
    android.hardware.composer.hwc3-service.drm \
    T545FrameworkOverlay \
    T545SettingsProviderOverlay \
    T545WifiOverlay \
    T545SystemUIOverlay
PRODUCT_VENDOR_PROPERTIES += \
    ro.hardware.egl=mesa \
    ro.hardware.vulkan=freedreno \
    ro.hardware.gralloc=minigbm \
    ro.opengles.version=196610 \
    ro.sf.lcd_density=240 \
    vendor.hwc.drm.device=/dev/dri/card1 \
    debug.hwui.renderer=skiavk \
    debug.renderengine.backend=skiavkthreaded
# HWUI on Vulkan (turnip): notification shade at 60 Hz, 4 runs each with a fresh SystemUI (09.11): skiavk 4.5-8.7 % jank, p50 15 ms;
# skiagl 9-16 %, p50 17-18 ms. 8 apps launched on skiavk without crashes. (GL apps still use Mesa freedreno GL.)
PRODUCT_COPY_FILES += \
    frameworks/native/data/etc/android.hardware.opengles.aep.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.opengles.aep.xml \
    frameworks/native/data/etc/android.hardware.vulkan.level-1.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.vulkan.level.xml \
    frameworks/native/data/etc/android.hardware.vulkan.version-1_3.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.vulkan.version.xml \
    frameworks/native/data/etc/android.hardware.vulkan.compute-0.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.vulkan.compute.xml

# GPU microcode (Qualcomm files from the stock vendor partition, kept on the build server only); the Samsung-signed
# zap shader stays on the apnhlos partition and t545-setup.sh links it into /dev/t545fw
PRODUCT_COPY_FILES += \
    vendor/samsung/gtactivexl/firmware/a630_sqe.fw:$(TARGET_COPY_OUT_VENDOR)/firmware/a630_sqe.fw \
    vendor/samsung/gtactivexl/firmware/a630_gmu.bin:$(TARGET_COPY_OUT_VENDOR)/firmware/a630_gmu.bin

# Software KeyMint (+ SecureClock, SharedSecret) + T545 TZ-backed Gatekeeper (skeymast + SoftSharedSecret dual-signer)
PRODUCT_PACKAGES += \
    android.hardware.security.keymint-service.nonsecure \
    android.hardware.gatekeeper-service.t545

# Health (power_supply class of the SM5705 drivers), power, audio (AIDL default HAL: its primary module plays/records on ALSA card 0,
# the q6 card of the ADSP; routes and amp gain by "t545-setup.sh adsp" with tinymix)
PRODUCT_PACKAGES += \
    android.hardware.health-service.example \
    android.hardware.power-service.lineage-libperfmgr \
    android.hardware.thermal-service.t545 \
    com.android.hardware.audio \
    tinymix.vendor
# Power HAL (libperfmgr) interaction tuning: no downstream fb idle_state sysfs node on mainline DRM
PRODUCT_VENDOR_PROPERTIES += \
    vendor.powerhal.disp.idle_support=false \
    vendor.powerhal.interaction.min=500 \
    vendor.powerhal.interaction.max=2500 \
    vendor.powerhal.interaction.offset=200
# (the HAL fills its whole ALSA buffer before the start: needs the kernel's q6asm-dai prefill fix, boot image A1710 and later;
# with older kernels playback stalled after two periods)
# audio configs as on cuttlefish: without audio_effects_config.xml the effect HAL died, audioserver kept restarting and system_server
# aborted in soundtrigger ExternalCaptureStateTracker.connect ("status != NO_ERROR"). The bluetooth module must stay: audioserver opens
# every IModule instance the HAL APEX declares in VINTF and waited forever for IModule/bluetooth when the XML (= the modules the
# example HAL registers) had none.
PRODUCT_COPY_FILES += \
    $(LOCAL_PATH)/configs/audio/bluetooth_audio_policy_configuration_7_0.xml:$(TARGET_COPY_OUT_VENDOR)/etc/bluetooth_with_le_audio_policy_configuration_7_0.xml \
    $(LOCAL_PATH)/configs/audio/audio_policy_configuration.xml:$(TARGET_COPY_OUT_VENDOR)/etc/audio_policy_configuration.xml \
    $(LOCAL_PATH)/configs/audio/primary_audio_policy_configuration.xml:$(TARGET_COPY_OUT_VENDOR)/etc/primary_audio_policy_configuration.xml \
    hardware/interfaces/audio/aidl/default/audio_effects_config.xml:$(TARGET_COPY_OUT_VENDOR)/etc/audio_effects_config.xml \
    frameworks/av/media/libeffects/data/audio_effects.xml:$(TARGET_COPY_OUT_VENDOR)/etc/audio_effects.xml \
    frameworks/av/services/audiopolicy/config/audio_policy_volumes.xml:$(TARGET_COPY_OUT_VENDOR)/etc/audio_policy_volumes.xml \
    frameworks/av/services/audiopolicy/config/default_volume_tables.xml:$(TARGET_COPY_OUT_VENDOR)/etc/default_volume_tables.xml \
    frameworks/av/services/audiopolicy/config/r_submix_audio_policy_configuration.xml:$(TARGET_COPY_OUT_VENDOR)/etc/r_submix_audio_policy_configuration.xml \
    frameworks/av/services/audiopolicy/config/usb_audio_policy_configuration.xml:$(TARGET_COPY_OUT_VENDOR)/etc/usb_audio_policy_configuration.xml

# Wi-Fi: WCN3990 through ath10k_snoc (the modem runs its firmware, see t545-setup.sh modem). No vendor Wi-Fi HAL: wificond +
# wpa_supplicant over nl80211 with the stub driver-command libs, as AOSP db845c (same chip). rmtfs/tqftpserv: static linux-msm
# builds of the A16 image (they follow firmware_class.path), firmware-5.bin from linux-firmware (server-only vendor dir)
PRODUCT_PACKAGES += \
    wpa_supplicant \
    hostapd \
    libwpa_client
# (A17 has no wpa_supplicant.conf module any more: the template is the config the supplicant copies to /data on first start)
PRODUCT_COPY_FILES += \
    external/wpa_supplicant_8/wpa_supplicant/wpa_supplicant_template.conf:$(TARGET_COPY_OUT_VENDOR)/etc/wifi/wpa_supplicant.conf \
    frameworks/native/data/etc/android.hardware.wifi.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.wifi.xml \
    $(LOCAL_PATH)/configs/wifi/wpa_supplicant_overlay.conf:$(TARGET_COPY_OUT_VENDOR)/etc/wifi/wpa_supplicant_overlay.conf \
    vendor/samsung/gtactivexl/firmware/firmware-5.bin:$(TARGET_COPY_OUT_VENDOR)/firmware/ath10k/WCN3990/hw1.0/firmware-5.bin \
    vendor/samsung/gtactivexl/bin/t545-rmtfs:$(TARGET_COPY_OUT_VENDOR)/bin/t545-rmtfs \
    vendor/samsung/gtactivexl/bin/t545-tqftpserv:$(TARGET_COPY_OUT_VENDOR)/bin/t545-tqftpserv
PRODUCT_VENDOR_PROPERTIES += \
    wifi.interface=wlan0

# Bluetooth: WCN3990 on uart6 driven by the kernel (hci_qca); the AOSP default HAL uses the HCI user channel (as the A16 image's
# t545_bluetooth_hal, which is the same code). Patch + NVM from the stock vendor (server-only vendor dir).
PRODUCT_PACKAGES += \
    android.hardware.bluetooth-service.default
# Bluetooth profiles (since Android 13 the stack enables only what these props list: without them only GATT ran, Settings showed
# "No profiles" for paired headphones and A2DP Source was disabled). Wi-Fi-only tablet: no PBAP / MAP.
# HFP AG (headset mic + voice for VoIP apps) over the software datapath: SCO PCM goes over HCI to the stack, the audio HAL
# (HFP_SOFTWARE_*_DATAPATH sessions) moves it; sco.managed_by_audio = AudioDeviceBroker opens SCO itself (AMSCO). The lfw controller
# turns transparent/mSBC SCO into 16 kHz PCM in 240-byte packets, which the stack drops (it only takes 60-byte mSBC frames), so
# hf_features.config = the default AG feature mask without BTA_AG_FEAT_CODEC (0x20D67): no codec negotiation, CVSD 8 kHz for every headset.
PRODUCT_PRODUCT_PROPERTIES += \
    bluetooth.profile.a2dp.source.enabled=true \
    bluetooth.profile.avrcp.target.enabled=true \
    bluetooth.profile.gatt.enabled=true \
    bluetooth.profile.hfp.ag.enabled=true \
    bluetooth.profile.hid.host.enabled=true \
    bluetooth.profile.opp.enabled=true \
    bluetooth.profile.pan.nap.enabled=true \
    bluetooth.profile.pan.panu.enabled=true \
    bluetooth.hfp.software_datapath.enabled=true \
    bluetooth.sco.managed_by_audio=true \
    bluetooth.hfp.hf_features.config=134503
# WCN3990 patch + NVM = the linux-firmware pair (crbtfw21.tlv + crnv21.bin, must stay a matched pair): with the stock Samsung pair
# the controller routes SCO to SLIMbus (0 SCO packets over HCI), which mainline does not drive. Samsung pair kept as crbtfw21.tlv /
# crnv21.bin in the vendor dir for rollback.
PRODUCT_COPY_FILES += \
    frameworks/native/data/etc/android.hardware.bluetooth.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.bluetooth.xml \
    frameworks/native/data/etc/android.hardware.bluetooth_le.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.bluetooth_le.xml \
    vendor/samsung/gtactivexl/firmware/crbtfw21_lfw.tlv:$(TARGET_COPY_OUT_VENDOR)/firmware/qca/crbtfw21.tlv \
    vendor/samsung/gtactivexl/firmware/crnv21_lfw.bin:$(TARGET_COPY_OUT_VENDOR)/firmware/qca/crnv21.bin

# Cameras: libcamera Android HAL (t545-isp branch, NDK build: CAMSS raw sensors + the BPS hardware ISP of t545-icp.ko) served by the
# AOSP 64-bit legacy HIDL provider 2.4 (FCM 7 still lists it), see zz_t545_camera.rc. HAL set, ISP module and ICP firmware = the
# everyday A16 set (server-only vendor dir). The HAL reads /cache/t545/etc/libcamera: "t545-setup.sh camera" binds /vendor/etc/libcamera there.
T545_CAM := vendor/samsung/gtactivexl/camera
PRODUCT_PACKAGES += \
    android.hardware.camera.provider@2.4-service_64 \
    android.hardware.camera.provider@2.4-impl
PRODUCT_COPY_FILES += \
    $(call find-copy-subdir-files,*,$(T545_CAM)/lib64,$(TARGET_COPY_OUT_VENDOR)/lib64) \
    $(call find-copy-subdir-files,*,$(T545_CAM)/etc/libcamera,$(TARGET_COPY_OUT_VENDOR)/etc/libcamera) \
    $(T545_CAM)/modules/t545-icp.ko:$(TARGET_COPY_OUT_VENDOR)/lib/modules/t545-icp.ko \
    vendor/samsung/gtactivexl/firmware/CAMERA_ICP.elf:$(TARGET_COPY_OUT_VENDOR)/firmware/CAMERA_ICP.elf \
    $(LOCAL_PATH)/rootdir/etc/zz_t545_camera.rc:$(TARGET_COPY_OUT_VENDOR)/etc/init/zz_t545_camera.rc \
    frameworks/native/data/etc/android.hardware.camera.flash-autofocus.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.camera.flash-autofocus.xml \
    frameworks/native/data/etc/android.hardware.camera.front.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.camera.front.xml
PRODUCT_VENDOR_PROPERTIES += \
    ro.hardware.camera=libcamera

# Sensors: the ADSP sensor hub (SSC: ICM-4x6xx accel/gyro, AK0991x mag, LPS22HH baro, VCNL36658 light/prox) through the stock
# Qualcomm sub-HALs sensors.ssc.so + sensors.grip.so (and their stock libs, server-only vendor dir) under the AOSP AIDL multihal.
# The hub reads its registry/config through FastRPC: hexagonrpcd (linux-msm, NDK build, as the A16 image; the stock sscrpcd speaks
# the downstream adsprpc ABI) serves /dev/t545hrpc, see "t545-setup.sh adsp". ICM/AK configs rotated 180 degrees (A16 sensors_cfg).
T545_SNS := vendor/samsung/gtactivexl/sensors
# (the stock libs' remaining deps are built here: copying them conflicts with the install rules soong already has for them)
PRODUCT_PACKAGES += \
    android.hardware.sensors-service.multihal \
    libion.vendor \
    libhidltransport.vendor \
    libprotobuf-cpp-lite-3.9.1-vendorcompat \
    vendor.qti.hardware.display.mapper@1.0.vendor \
    vendor.qti.hardware.display.mapper@1.1.vendor \
    vendor.qti.hardware.display.mapper@3.0.vendor \
    vendor.qti.hardware.display.mapperextensions@1.0.vendor
PRODUCT_COPY_FILES += \
    $(call find-copy-subdir-files,*,$(T545_SNS)/lib64,$(TARGET_COPY_OUT_VENDOR)/lib64) \
    $(call find-copy-subdir-files,*,$(T545_SNS)/etc/sensors,$(TARGET_COPY_OUT_VENDOR)/etc/sensors) \
    $(T545_SNS)/rfsa/libsns_device_mode_skel.so:$(TARGET_COPY_OUT_VENDOR)/lib/rfsa/adsp/libsns_device_mode_skel.so \
    $(T545_SNS)/rfsa/libsns_low_lat_stream_skel.so:$(TARGET_COPY_OUT_VENDOR)/lib/rfsa/adsp/libsns_low_lat_stream_skel.so \
    $(T545_SNS)/bin/t545-hexagonrpcd:$(TARGET_COPY_OUT_VENDOR)/bin/t545-hexagonrpcd \
    frameworks/native/data/etc/android.hardware.sensor.accelerometer.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.sensor.accelerometer.xml \
    frameworks/native/data/etc/android.hardware.sensor.gyroscope.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.sensor.gyroscope.xml \
    frameworks/native/data/etc/android.hardware.sensor.compass.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.sensor.compass.xml \
    frameworks/native/data/etc/android.hardware.sensor.barometer.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.sensor.barometer.xml \
    frameworks/native/data/etc/android.hardware.sensor.light.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.sensor.light.xml \
    frameworks/native/data/etc/android.hardware.sensor.proximity.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.sensor.proximity.xml

# No ashmem driver (memfd, with the ASHMEM_GET_SIZE shim in the kernel)
PRODUCT_SYSTEM_PROPERTIES += \
    sys.use_memfd=true
# Release builds (T545_RELEASE=true in the build environment): no author adb key, adb off until the user enables it, no
# bring-up logging (init.t545.debug.rc) and no root adbd (init.t545.debug.system_ext.rc).
ifeq ($(T545_RELEASE),true)
PRODUCT_SYSTEM_PROPERTIES += \
    persist.sys.usb.config=mtp
else
# (bring-up) adb survives provisioning: Settings' adb_enabled starts from this, else UsbDeviceManager switched to MTP once the
# device was provisioned and adb was gone until the next boot
PRODUCT_SYSTEM_PROPERTIES += \
    persist.sys.usb.config=adb
PRODUCT_COPY_FILES += \
    $(LOCAL_PATH)/rootdir/etc/init.t545.debug.rc:$(TARGET_COPY_OUT_VENDOR)/etc/init/init.t545.debug.rc \
    $(LOCAL_PATH)/rootdir/etc/init.t545.debug.system_ext.rc:$(TARGET_COPY_OUT_SYSTEM_EXT)/etc/init/init.t545.debug.system_ext.rc
endif

# /data on the userdata partition (f2fs with project quota + casefold): emulated storage with per-app project IDs and a casefolded
# /data/media, as a current Android (the A16 image set the same props)
$(call inherit-product, $(SRC_TARGET_DIR)/product/emulated_storage.mk)
PRODUCT_SYSTEM_PROPERTIES += \
    dalvik.vm.dex2oat-threads=4

PRODUCT_COPY_FILES += \
    frameworks/native/data/etc/tablet_core_hardware.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/tablet_core_hardware.xml \
    frameworks/native/data/etc/android.hardware.touchscreen.multitouch.jazzhand.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.touchscreen.multitouch.jazzhand.xml \
    frameworks/native/data/etc/android.hardware.usb.accessory.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.usb.accessory.xml \
    frameworks/native/data/etc/android.hardware.usb.host.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.usb.host.xml

# Venus hardware video encoder (A17 port of the A16 setup): out-of-tree videobuf2-dma-contig / v4l2-mem2mem / venus modules built for
# this kernel (#73) with patches 0001 (sdm670 resources) and 0002 (venc stop_streaming powers the core: a teardown after >2 s idle
# reset the SoC), loaded by "t545-setup.sh venus" (kill switch /data/cache/t545/venus/disable). Codec2 HAL = external/v4l2_codec2
# with the t545 patch (Venus nodes only, components only for formats a node supports, write-combined stripe copy, soft drain),
# HIDL @1.2 IComponentStore/default1 (the platform Codec2 client stays HIDL here; an AIDL store is invisible). Only the H.264 encoder is enabled; decoders were never verified on this SoC.
PRODUCT_SOONG_NAMESPACES += external/v4l2_codec2
# GNSS (A17N23): own AIDL IGnss HAL in gnss/hal. It talks QMI LOC (service 16) to the modem over QRTR, with no stock daemon
# and no kernel change. Standalone only: no XTRA/SUPL, no setting is written to the modem.
PRODUCT_PACKAGES += android.hardware.gnss-service.t545
PRODUCT_COPY_FILES += \
    frameworks/native/data/etc/android.hardware.location.gps.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.location.gps.xml
# Vibrator (A17N25): the built-in t545-vibrator driver (coin DC motor on pm660l L8, 100 mA load = HPM) exposes the downstream
# /sys/class/timed_output/vibrator/enable (AOSP init.rc chowns it to system). LineageOS legacy AIDL IVibrator V2 over the
# libhardware vibrator.default timed_output backend: on/off only, no amplitude control.
PRODUCT_PACKAGES += \
    android.hardware.vibrator-service.legacy \
    vibrator.default

PRODUCT_PACKAGES += android.hardware.media.c2@1.2-service-v4l2
# H.264 decoder (A17N19): needs the V4L2Decoder changes in external/v4l2_codec2 (no CAPTURE setup before the first source change,
# csd buffers merged into the next frame for firmware VIDEO.VE.5.0, crop read before S_FMT) and venus patch 0004 (all sessions on
# core 1, else an encoder next to a decoder fails).
# HEVC and VP9 decoders (A17N20): need the input dmabuf sync before QBUF (also fixes H.264 B-frame streams), NV12 output for
# 10-bit streams and the VP9 key frame crop.
# VP8 decoder and encoder (A17N21): the firmware does not stop on a VP8 frame tag it cannot parse, it sends a "sufficient"
# source change with 96x96, and continuing that session takes the SoC down (CPUs stop one by one, reset). Needs BOTH venus
# patch 0005 (driver stops such a session) and the VP8 header check in V4L2Decoder. The VP8 encoder needs the IVF frame
# header removed and the output dmabuf synced in V4L2Encoder.
PRODUCT_VENDOR_PROPERTIES += \
    ro.vendor.v4l2_codec2.encoder.supported.h264=true \
    ro.vendor.v4l2_codec2.encoder.supported.hevc=true \
    ro.vendor.v4l2_codec2.encoder.supported.vp8=true \
    ro.vendor.v4l2_codec2.decoder.supported.h264=true \
    ro.vendor.v4l2_codec2.decoder.supported.hevc=true \
    ro.vendor.v4l2_codec2.decoder.supported.vp9=true \
    ro.vendor.v4l2_codec2.decoder.supported.vp8=true
T545_VENUS := vendor/samsung/gtactivexl/venus
PRODUCT_COPY_FILES += \
    $(T545_VENUS)/modules/videobuf2-dma-contig.ko:$(TARGET_COPY_OUT_VENDOR)/lib/modules/videobuf2-dma-contig.ko \
    $(T545_VENUS)/modules/v4l2-mem2mem.ko:$(TARGET_COPY_OUT_VENDOR)/lib/modules/v4l2-mem2mem.ko \
    $(T545_VENUS)/modules/venus-core.ko:$(TARGET_COPY_OUT_VENDOR)/lib/modules/venus-core.ko \
    $(T545_VENUS)/modules/venus-dec.ko:$(TARGET_COPY_OUT_VENDOR)/lib/modules/venus-dec.ko \
    $(T545_VENUS)/modules/venus-enc.ko:$(TARGET_COPY_OUT_VENDOR)/lib/modules/venus-enc.ko \
    $(LOCAL_PATH)/configs/media/media_codecs_c2.xml:$(TARGET_COPY_OUT_VENDOR)/etc/media_codecs_c2.xml \
    $(LOCAL_PATH)/configs/media/android.hardware.media.c2-extended-seccomp_policy:$(TARGET_COPY_OUT_VENDOR)/etc/seccomp_policy/android.hardware.media.c2-extended-seccomp_policy

# NFC (A17N28): NXP PN80T = PN553 NFCC (silicon FW 11.01.21, = the stock FW library) on QUP i2c3 0x2b, DT node in the boot image
# (A1711). pn547-t545.ko (/dev/pn547, Samsung pn547 ioctls, pn8x HAL ioctl sizes normalised) loaded by "t545-setup.sh nfc" (kill
# switch /data/cache/t545/nfc/disable); open-source NXP pn8x HIDL HAL with the stock confs. libpn553_fw.so is NOT shipped: no FW
# download path. The P73 eSE sits on TZ-protected SPI: not supported (eSE ioctls are state-only stubs in the driver).
T545_NFC := vendor/samsung/gtactivexl/nfc
PRODUCT_COPY_FILES += \
    $(T545_NFC)/modules/pn547-t545.ko:$(TARGET_COPY_OUT_VENDOR)/lib/modules/pn547-t545.ko \
    $(T545_NFC)/libnfc-nxp.conf:$(TARGET_COPY_OUT_VENDOR)/etc/libnfc-nxp.conf \
    $(T545_NFC)/libnfc-nci.conf:$(TARGET_COPY_OUT_VENDOR)/etc/libnfc-nci.conf \
    frameworks/native/data/etc/android.hardware.nfc.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.nfc.xml \
    frameworks/native/data/etc/android.hardware.nfc.hce.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.nfc.hce.xml \
    frameworks/native/data/etc/android.hardware.nfc.hcef.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.nfc.hcef.xml \
    frameworks/native/data/etc/com.nxp.mifare.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/com.nxp.mifare.xml
PRODUCT_PACKAGES += \
    android.hardware.nfc@1.2-service

# Stage1 boot counter (A17N32): cleared by init at boot_completed through this module instead of devmem from the vendor script.
PRODUCT_COPY_FILES += \
    vendor/samsung/gtactivexl/bootcount/t545-bootcount.ko:$(TARGET_COPY_OUT_VENDOR)/lib/modules/t545-bootcount.ko

# A17N33 (SELinux): adb host keys through the build (debuggable builds read /product/etc/security/adb_keys) instead of a vendor
# rc copy into /data/misc/adb; system-side properties from a system_ext rc (vendor_init may not set them).
ifneq ($(T545_RELEASE),true)
PRODUCT_ADB_KEYS := $(LOCAL_PATH)/rootdir/etc/adb_keys
endif
PRODUCT_COPY_FILES += \
    $(LOCAL_PATH)/rootdir/etc/init.t545.system_ext.rc:$(TARGET_COPY_OUT_SYSTEM_EXT)/etc/init/init.t545.system_ext.rc

# A17N35: the fstab also in /system/etc for A17 first stage (searched after /odm/etc and the not yet mounted /vendor/etc), so the
# stage-1 initramfs no longer needs its tmpfs /odm copy (vold, misctrl and kcmdlinectrl may not read tmpfs files when enforcing)
PRODUCT_COPY_FILES += \
    $(LOCAL_PATH)/rootdir/etc/fstab.qcom:$(TARGET_COPY_OUT_SYSTEM)/etc/fstab.qcom

# A17N36: mount points of the vfat firmware partitions inside /vendor (the kernel may not search /mnt/vendor when enforcing)
PRODUCT_COPY_FILES += \
    $(LOCAL_PATH)/rootdir/etc/firmware_mnt.keep:$(TARGET_COPY_OUT_VENDOR)/firmware/apnhlos/mountpoint.txt \
    $(LOCAL_PATH)/rootdir/etc/firmware_mnt.keep:$(TARGET_COPY_OUT_VENDOR)/firmware/modem/mountpoint.txt

# Fingerprint (A17N42): Goodix GW32J1 home-button capacitive sensor via out-of-tree t545-qseecom.ko (/dev/qseecom, /dev/ion)
# + t545-goodix-fp.ko (/dev/goodix_fp, Netlink route 25, gpio_exp 6/15 + TLMM 5; SPI15 stays XPU-locked to TrustZone),
# stock Samsung BAuth/QSEECom libraries (securefp + authhat + skeymast TAs from /vendor/firmware/apnhlos/image via
# /vendor/firmware_mnt symlink), LineageOS AIDL IFingerprint V4 wrapper, and android.hardware.gatekeeper-service.t545.
T545_FP := vendor/samsung/gtactivexl/fp
$(call soong_config_set,lineage_hardware_biometrics,fpdata_path,/data/vendor/biometrics/fp/User_{})
PRODUCT_PACKAGES += \
    vendor_firmware_mnt_symlink \
    android.hardware.biometrics.fingerprint-service.t545
PRODUCT_COPY_FILES += \
    $(T545_FP)/modules/t545-qseecom.ko:$(TARGET_COPY_OUT_VENDOR)/lib/modules/t545-qseecom.ko \
    $(T545_FP)/modules/t545-goodix-fp.ko:$(TARGET_COPY_OUT_VENDOR)/lib/modules/t545-goodix-fp.ko \
    $(call find-copy-subdir-files,*,$(T545_FP)/lib64,$(TARGET_COPY_OUT_VENDOR)/lib64) \
    frameworks/native/data/etc/android.hardware.fingerprint.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.fingerprint.xml
PRODUCT_VENDOR_PROPERTIES += \
    ro.hardware.fingerprint=goodix \
    ro.hardware.keystore=mdfpp \
    persist.vendor.fingerprint.type=home \
    persist.vendor.fingerprint.sensor_strength=1

# USB gadget reconnect daemon after host PC sleep/wake
PRODUCT_PACKAGES += \
    t545-usb-recover

# LTE + SMS + CSFB Voice (A17N46): custom AIDL V4 QMI-over-QRTR Radio HAL + OOT IPA/rmnet/q6voice modules
T545_LTE := vendor/samsung/gtactivexl/lte
PRODUCT_PACKAGES += \
    android.hardware.radio-service.t545 \
    CarrierDefaultApp
PRODUCT_COPY_FILES += \
    $(T545_LTE)/modules/ipa.ko:$(TARGET_COPY_OUT_VENDOR)/lib/modules/ipa.ko \
    $(T545_LTE)/modules/rmnet.ko:$(TARGET_COPY_OUT_VENDOR)/lib/modules/rmnet.ko \
    $(T545_LTE)/modules/q6voice-common.ko:$(TARGET_COPY_OUT_VENDOR)/lib/modules/q6voice-common.ko \
    $(T545_LTE)/modules/q6cvp.ko:$(TARGET_COPY_OUT_VENDOR)/lib/modules/q6cvp.ko \
    $(T545_LTE)/modules/q6cvs.ko:$(TARGET_COPY_OUT_VENDOR)/lib/modules/q6cvs.ko \
    $(T545_LTE)/modules/q6mvm.ko:$(TARGET_COPY_OUT_VENDOR)/lib/modules/q6mvm.ko \
    $(T545_LTE)/modules/q6voice.ko:$(TARGET_COPY_OUT_VENDOR)/lib/modules/q6voice.ko \
    $(T545_LTE)/modules/q6voice-dai.ko:$(TARGET_COPY_OUT_VENDOR)/lib/modules/q6voice-dai.ko \
    frameworks/native/data/etc/android.hardware.telephony.gsm.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.telephony.gsm.xml \
    frameworks/native/data/etc/android.hardware.telephony.radio.access.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.telephony.radio.access.xml \
    frameworks/native/data/etc/android.hardware.telephony.subscription.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.telephony.subscription.xml \
    frameworks/native/data/etc/android.hardware.telephony.data.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.telephony.data.xml \
    frameworks/native/data/etc/android.hardware.telephony.messaging.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.telephony.messaging.xml \
    frameworks/native/data/etc/android.hardware.telephony.calling.xml:$(TARGET_COPY_OUT_VENDOR)/etc/permissions/android.hardware.telephony.calling.xml
PRODUCT_VENDOR_PROPERTIES += \
    ro.telephony.default_network=9 \
    telephony.lteOnCdmaDevice=0 \
    ro.telephony.call_ring.multiple=false \
    keyguard.no_require_sim=true
