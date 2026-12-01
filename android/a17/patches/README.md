# LineageOS 24 (Android 17) tree patches for SM-T545 (A17N41R)

Patches applied on top of LineageOS 24 repositories when building `A17N41R`.
Licence: Apache-2.0 (matching AOSP/LineageOS; `v4l2_codec2` carries Chromium's BSD-style licence).

| Directory | Target repo | What |
|---|---|---|
| `external_v4l2_codec2/` | `external/v4l2_codec2` (base `6685af1`) | `external_v4l2_codec2-a17n41r.diff` + `service/{service_hidl.cpp,android.hardware.media.c2@1.2-service-v4l2.{rc,xml}}`: complete cumulative diff for Venus HW H.264/HEVC/VP8/VP9 decode and H.264/HEVC/VP8 encode on HIDL `@1.2` (`default1`). `series/` preserves the individual incremental diffs from bring-up (`n20` through `n40`). |
| `external_drm_hwcomposer/` | `external/drm_hwcomposer` | `0001-flattening-deadlock.diff`: unlock before calling refresh callback in `FlatteningController::ThreadFn` to avoid AB/BA deadlock. `0002-drm-mode-nominal-vrefresh.patch`: round kHz-quantised 60.0025 Hz mode to nominal 60 Hz when within 0.01 Hz so SurfaceFlinger does not drop to 30 Hz. |
| `hardware_interfaces/` | `hardware/interfaces` | `0001-audio-keep-xml-mic-address.diff`: preserve explicit XML `CARD_0_DEV_2` address on `IN_MICROPHONE`. `0002-bluetooth-audio-hfp-deadlock.diff`: drop `mLock` across blocking FMQ write/read in `StreamBluetooth::transfer` and handle SCO teardown cleanly to prevent audioserver TimeCheck aborts. |
| `system_core/` | `system/core` | `0001-cgroups_28-no-schedtune.diff`: drop `schedtune` from `cgroups_28.json` (absent on mainline 6.19; otherwise A17 `CgroupSetup` aborts before creating `/sys/fs/cgroup/system`). |
| `frameworks_av/` | `frameworks/av` | `0001-mediaswcodec-seccomp-fcntl.patch`: allow `fcntl`/`fcntl64` in `mediaswcodec` seccomp policy for memfd/ashmem buffer handling. |
| `packages_modules_Wifi/` | `packages/modules/Wifi` | `0001-wifi-no-vendor-hal-notify-mode-managers.patch`: propagate interface teardown to mode managers when no vendor Wi-Fi HAL is present so STA reconnects after SoftAP stops. `0002-wifi-software-pno-default-on.patch`: default `software_pno_enabled` to `true` (`ath10k_snoc` lacks HW `sched_scan`). |
