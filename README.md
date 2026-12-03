# Android 17 (LineageOS 24) & Android 16 on mainline Linux 6.19 for the Samsung Galaxy Tab Active Pro (SM-T545): sources

Sources for the SM-T545 mainline Linux 6.19 port:
- **Android 17 (LineageOS 24) native build (`A17N52R`, kernel `#74`, boot `A1718R`)**: full device tree (`device/samsung/gtactivexl`) including AIDL HALs for Fingerprint (Goodix + QSEECOM), Gatekeeper (TrustZone), Radio/Telephony (QMI LTE data, SMS, CS voice), GNSS (QMI LOC), Power (`lineage-libperfmgr` + ADPF), and Thermal (`IThermal` V3), plus USB runtime-PM recovery daemon, EROFS (`lz4hc,9`) system/vendor images, FBE v2 userdata encryption, RGB UBWC + Vulkan 1.3 + `skiavkthreaded` RenderEngine, LineageOS 24 & `libcamera` tree patches, stage-1 boot scripts and A17 initramfs `init`, kernel patches `0001`-`0025`, and the complete GPL-2.0 source of all **18** out-of-tree kernel modules shipped in `/vendor/lib/modules/`.
- **Android 16 GSI preview (`LKM935`-`LKM938`)**: earlier kernel patches, board DTS, stage-1 stub, initramfs `init`, Android-side glue, and build recipes.

Binary images, `INSTALL.md`, `RELEASE_NOTES.md`, and `SHA256SUMS` are published in GitHub Releases.

**State of this repository: a cleaned export of the author's build tree (no secrets, keys, backups, GApps, or proprietary blobs). It is not yet a turnkey build.**
Build scripts still reference local server paths (`/build2/...`, `/build3/...`), and proprietary firmware/prebuilts must come from your own device or upstream (see "Not included").

## Layout

| Path | What |
|---|---|
| `kernel/BASE.txt`, `kernel/BASE_COMMIT` | Base kernel: <https://gitlab.com/sdm670-mainline/linux> tag `sdm670-v6.19.10` (`f82d19cf0`) |
| `kernel/patches/` | 25 patches on top of the base: `0001`-`0014` (LKM935 bring-up), `0015`-`0016` (LKM937 quiet console & GPI IRQ cleanup), `0017`-`0018` (LKM938 / A1710 `mpss-metadata` carveout & `q6asm-dai` prefill/XRUN fix), `0019` (A17 vendor & PN80T NFC DT), `0020`-`0024` (kernel `#74`: Adreno 615 `HBB=14` for RGB UBWC, HX8279 DCS sleep in `.disable()`, SM5705 `CHARGE_FULL_DESIGN` 7600 mAh, Wacom W9019 & FTS1BA90 PM + `drm_panel_follower`), `0025` (`.config` delta: MGLRU, ZRAM LZ4/ZSTD, TEO cpuidle, `QCOM_STATS`) |
| `kernel/config/t545.config` | Kernel `.config` used for kernel `#74` / `A17N52R` (AOSP clang r547379, `LLVM=1`) |
| `kernel/modules/venus/` | Out-of-tree Qualcomm Venus video codec modules (`venus-core.ko`, `venus-dec.ko`, `venus-enc.ko`) plus `v4l2-mem2mem.ko` and `videobuf2-dma-contig.ko`, patched for SDM670 (`patches/0003`-`0007`, including HEVC `MAIN_10` profile control & 320/380 MHz SDM670 frequency table) |
| `kernel/modules/pn547-t545/` | Out-of-tree NXP PN80T/PN553 NFC char device driver (`pn547-t545.ko`, `/dev/pn547`) and `t545-nfc.dtsi` |
| `kernel/modules/t545-icp/` | Out-of-tree Titan 170 ICP/BPS hardware ISP driver (`t545-icp.ko`, `/dev/cvp-t545-isp`) with RAM-cached firmware ELF, DMA/HFI/IRQ hardening, per-fd LSC contexts, 2 s idle autosuspend, and UAPI header `t545-isp.h` |
| `kernel/modules/t545-bootcount/` | Out-of-tree stage-1 boot counter reset module (`t545-bootcount.ko`) loaded at `sys.boot_completed=1` |
| `kernel/modules/t545-qseecom/` | Out-of-tree Qualcomm QSEECOM / TrustZone SCM bridge module (`t545-qseecom.ko`) for Gatekeeper & Goodix securefp TA |
| `kernel/modules/t545-goodix-fp/` | Out-of-tree Goodix fingerprint power/reset/IRQ/netlink driver (`t545-goodix-fp.ko`, `/dev/goodix_fp`) |
| `kernel/modules/ipa-rmnet/` | Out-of-tree mainline 6.19.10 Qualcomm IPA & RmNet data-plane modules (`ipa.ko`, `rmnet.ko`) and `build_mods.sh` |
| `kernel/modules/q6voice/` | Out-of-tree mainline 6.19.10 Q6Voice CS voice call modules (`q6voice-common.ko`, `q6cvp.ko`, `q6cvs.ko`, `q6mvm.ko`, `q6voice.ko`, `q6voice-dai.ko`), `q6voice_oot_fixes.patch`, and `build_q6voice_oot.sh` |
| `boot/stage1/` | Stage-1 chain-loader stub (`stage1.c`, `groups.py`, `build_stage1.sh`, `build_stage1_a17.sh`, real hardware serial pass-through, DTB patching, boot counter, quiet-boot logic) |
| `boot/a17/` | A17 stage-1 initramfs `init` (EROFS/ext4 mount, USB runtime-PM release, release `A1718R` fallback debug shell gated on `t545.debugshell=1`), `build_a1718.sh`, `build_a1718r.sh` (plus earlier `A1713`/`A1714R` scripts), and complete A17 board DTS (`sdm670-samsung-gtactivexl.dts`) |
| `boot/initramfs/init`, `boot/kexec/` | A16 GSI initramfs `init` and bring-up kexec/reboot helpers |
| `android/a17/device/samsung/gtactivexl/` | LineageOS 24 (Android 17) device tree: `BoardConfig.mk` (EROFS `lz4hc,9`, triple-buffered SF), `device.mk` (RGB UBWC, Vulkan 1.3, `skiavkthreaded`, 4 GB Dalvik/HWUI), `lineage_gtactivexl.mk`, rootdir (`fstab.qcom` FBE v2, `task_profiles.json`, `display_settings.xml`, `init.qcom*.rc`, `t545-setup.sh`), AIDL HALs (`fingerprint/`, `gatekeeper/`, `radio/`, `gnss/hal/`, `thermal/`), `power/powerhint.json`, `usb-recover/`, audio/media/wifi configs, overlays (`overlay/`, `overlay-rro/`), enforcing SELinux policy (`sepolicy/`, `sepolicy_private/`), and `tools/vibtest/` |
| `android/a17/patches/` | LineageOS 24 & `libcamera` tree patches (`external/v4l2_codec2`, `external/drm_hwcomposer`, `external/minigbm`, `hardware/interfaces`, `packages/modules/Bluetooth`, `frameworks/base`, `system/core`, `frameworks/av`, `packages/modules/Wifi`, `libcamera`); see `android/a17/patches/README.md` |
| `android/{hal,patches,rc,rro,scripts,sepolicy,vintf}` | Earlier A16 GSI boot glue, SELinux CIL rules, VINTF fragments, light/vibrator HALs, and overlays |
| `build-recipes/a17/` | LineageOS 24 build & AP tar assembly scripts (`t545-a17-build.sh`, `t545-mk-ap.sh`, `build_n52r.sh`, `build_n41r2.sh`) |
| `build-recipes/mesa/` | Mesa 26.2.5 ThinLTO + static zstd 64-bit/32-bit Android build script (`build_opt.sh`) and Meson cross-files (`android-aarch64-opt.cross`, `android-armv7-opt.cross`) |
| `build-recipes/` | Earlier A16 userspace build recipes (`build_lkm935.sh`, `build_lkm938.sh`, KeyMint, Mesa/turnip, minigbm, hwc3-drm, gatekeeper, audio HAL) |
| `tools/` | Small on-device probes (`cntvct.c`, `memdump.c`) |

## Building the kernel and all 18 out-of-tree modules (outline)

```sh
git clone https://gitlab.com/sdm670-mainline/linux && cd linux && git checkout sdm670-v6.19.10
git am /path/to/kernel/patches/00{01..24}-*.patch
cp /path/to/kernel/config/t545.config .config
export PATH=<AOSP prebuilts>/clang/host/linux-x86/clang-r547379/bin:$PATH
make ARCH=arm64 LLVM=1 olddefconfig
make ARCH=arm64 LLVM=1 -j"$(nproc)" Image qcom/sdm670-samsung-gtactivexl.dtb
```

Note: `kernel/patches/0025-defconfig-mglru-zram-lz4-zstd-teo-qcom-stats.patch` documents the `.config` delta for kernel `#74` and is already reflected in `kernel/config/t545.config`.

Build all **18** out-of-tree GPL-2.0 modules shipped in `/vendor/lib/modules/` against the built kernel tree:

```sh
for mod in venus pn547-t545 t545-icp t545-bootcount t545-qseecom t545-goodix-fp ipa-rmnet/ipa ipa-rmnet/rmnet q6voice; do
  make -C /path/to/linux M="/path/to/kernel/modules/$mod" ARCH=arm64 LLVM=1 KBUILD_MODPOST_WARN=1 -j"$(nproc)" modules
done
```

This produces all **18** `.ko` modules shipped in `A17N52R`:
- **Venus video codecs (5):** `venus-core.ko`, `venus-dec.ko`, `venus-enc.ko`, `v4l2-mem2mem.ko`, `videobuf2-dma-contig.ko`
- **Camera ISP, NFC, Bootcount (3):** `t545-icp.ko`, `pn547-t545.ko`, `t545-bootcount.ko`
- **Fingerprint & TrustZone QSEECOM (2):** `t545-qseecom.ko`, `t545-goodix-fp.ko`
- **LTE Data Plane (2):** `ipa.ko`, `rmnet.ko`
- **Q6Voice CS Voice Calls (6):** `q6voice-common.ko`, `q6cvp.ko`, `q6cvs.ko`, `q6mvm.ko`, `q6voice.ko`, `q6voice-dai.ko`

## Building Android 17 (LineageOS 24) (outline)

1. Sync a LineageOS 24 source tree and copy `android/a17/device/samsung/gtactivexl/` into `device/samsung/gtactivexl/`.
2. Apply the patches under `android/a17/patches/` to their respective LineageOS repositories (see `android/a17/patches/README.md`), including copying the three `external_v4l2_codec2/service/` files into `external/v4l2_codec2/service/`.
3. Build Mesa 26.2.5 (`build-recipes/mesa/build_opt.sh`) and `libcamera` (upstream `v0.7.2` + `android/a17/patches/libcamera/libcamera-t545-isp-a17.diff`, configured with `--sysconfdir=/vendor/etc`).
4. Populate `vendor/samsung/gtactivexl/` with the 18 built `.ko` modules, Mesa 26.2.5 freedreno/turnip 64-bit/32-bit libraries, `libcamera` Android HAL, and firmware blobs extracted from your own SM-T545 (see `device.mk` for exact paths).
5. Build `systemimage` and `vendorimage` (EROFS `lz4hc,9`):
   - Set `T545_RELEASE=true` for release builds (omits `PRODUCT_ADB_KEYS`, `init.t545.debug*.rc`, and sets `persist.sys.usb.config=mtp`). Always run `m installclean` when switching between dev and release builds.
   - Set neutral build identity if publishing: `export BUILD_USERNAME=t545 BUILD_HOSTNAME=t545-build`.
6. Assemble the stage-1 boot image with `boot/a17/build_a1718r.sh` (which calls `boot/stage1/build_stage1_a17.sh` with `boot/a17/init`, `boot/a17/sdm670-samsung-gtactivexl.dts`, `ramdisk/init` from the LineageOS build output, and the **stock `dt0.dtb`** extracted from your own device's boot image). For development builds that need the fallback USB-ACM debug shell, use `boot/a17/build_a1718.sh` (`t545.debugshell=1`).
7. Package `boot.img`, `system.img.ext4`, and `vendor.img.ext4` into an AP `.tar` using `build-recipes/a17/t545-mk-ap.sh` (or run `build-recipes/a17/build_n52r.sh`).

## Release signing notes

* Generate your own signing keys in `vendor/lineage-priv/keys/` (included automatically by `vendor/lineage/config/common.mk`; **never commit or publish `vendor/lineage-priv/`**).
* Official `A17N52R` builds are signed with dedicated release keys (`ro.build.tags=release-keys`) across all system and vendor APKs (124/124) **and** all 38 source-built APEX/CAPEX payloads (37 distinct RSA-4096 AVB keypairs, with only the AOSP presigned `com.android.apex.cts.shim.apex` untouched).
* Release builds (`T545_RELEASE=true`) ship without `adb_keys` and default to `mtp`; enable USB debugging manually in Developer options after finishing Setup Wizard.
* Note on upgrades from `A17N41R` or earlier: `A17N52R` enables File-Based Encryption v2 (`fileencryption=aes-256-xts:aes-256-cts:v2`) and re-signed APEX payloads, requiring a userdata wipe when upgrading from unencrypted pre-N42 builds.

## Not included (on purpose)

* Private signing keys (`vendor/lineage-priv/keys/`), personal `adb_keys`, and Google Apps (`vendor/pixel/gms`, `gms_core.mk`).
* Samsung/Qualcomm proprietary or Samsung-derived files: the stock `dt0.dtb`, stock vendor VINTF `manifest.xml`, GPU microcode (`a630_sqe.fw`, `a630_gmu.bin`), modem/ADSP/Venus/ICP/IPA/Bluetooth/Goodix TA firmware blobs, and stock NFC `.conf` files. Extract them from your own device or firmware.
* `ath10k` firmware and the wireless regulatory database: obtain from `linux-firmware` / `wireless-regdb`.
* Prebuilt binaries (busybox, Mesa freedreno/turnip `.so`, libcamera Android HAL, `rmtfs`/`tqftpserv`/`hexagonrpcd`, APKs, compiled `.ko` modules).
* Intermediate bring-up scripts and build logs.

## Licences

Every source file carries an SPDX identifier or upstream licence header; the licence texts are in `LICENSES/`.

| Where | Licence | Why |
|---|---|---|
| `kernel/` (including `kernel/patches/` and `kernel/modules/`) | GPL-2.0 | Linux kernel patches and all 18 out-of-tree kernel modules (`venus-core`, `venus-dec`, `venus-enc`, `v4l2-mem2mem`, `videobuf2-dma-contig`, `pn547-t545`, `t545-icp`, `t545-bootcount`, `t545-qseecom`, `t545-goodix-fp`, `ipa`, `rmnet`, `q6voice-common`, `q6cvp`, `q6cvs`, `q6mvm`, `q6voice`, `q6voice-dai`; `t545-isp.h` uses `GPL-2.0 WITH Linux-syscall-note`) |
| `boot/` | GPL-2.0-only | The stage-1 stub embeds the Linux kernel VGA 8x16 font (`lib/fonts/font_8x16.c`), and the kexec helpers and initramfs scripts follow GPL-2.0-only |
| `android/`, `build-recipes/`, `tools/` | Apache-2.0 | Matches AOSP and LineageOS (`v4l2_codec2` patches/files keep Chromium's BSD-style licence; `libcamera` patches keep LGPL-2.1-or-later / Apache-2.0) |

Files that state their own SPDX or upstream licence keep it. Copyright 2026 klarnet2009. Third-party authorship is preserved in patches and headers. Not legal advice.

## Credits

Linux and the sdm670-mainline developers (Acayan, Purism, and the Pixel 3a mainline work the board DTS grew from), LineageOS and the TrebleDroid GSI work, Mesa (freedreno/turnip), libcamera, AOSP, and Chromium (`v4l2_codec2`).
