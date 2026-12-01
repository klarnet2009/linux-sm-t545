# Android 17 (LineageOS 24) & Android 16 on mainline Linux 6.19 for the Samsung Galaxy Tab Active Pro (SM-T545): sources

Sources for the SM-T545 mainline Linux 6.19 port:
- **Android 17 (LineageOS 24) native build (`A17N41R`, boot `A1714R`)**: full device tree (`device/samsung/gtactivexl`), LineageOS 24 repo patches (`v4l2_codec2`, `drm_hwcomposer`, `hardware/interfaces`, `system/core`, `frameworks/av`, `packages/modules/Wifi`), stage-1 boot scripts and A17 initramfs `init`, post-LKM935 kernel patches (`0015`-`0019`), and the complete source of every out-of-tree GPL-2.0 kernel module shipped in `/vendor/lib/modules/`.
- **Android 16 GSI preview (`LKM935`-`LKM938`)**: earlier kernel patches, board DTS, stage-1 stub, initramfs `init`, Android-side glue, and build recipes.

Binary images, `INSTALL.md`, `RELEASE_NOTES.md`, and `SHA256SUMS` are published in GitHub Releases.

**State of this repository: a cleaned export of the author's build tree (no secrets, keys, backups, or proprietary blobs). It is not yet a turnkey build.**
Build scripts still reference local server paths (`/build2/...`, `/build3/...`), and proprietary firmware/prebuilts must come from your own device or upstream (see "Not included").

## Layout

| Path | What |
|---|---|
| `kernel/BASE.txt`, `kernel/BASE_COMMIT` | Base kernel: <https://gitlab.com/sdm670-mainline/linux> tag `sdm670-v6.19.10` (`f82d19cf0`) |
| `kernel/patches/` | 19 patches on top of the base (`git am`): `0001`-`0014` (LKM935 bring-up), `0015`-`0016` (LKM937 quiet console & GPI IRQ log cleanup), `0017`-`0018` (LKM938 / A1710 `mpss-metadata` carveout and `q6asm-dai` prefill/XRUN fix), `0019` (A17 ext4 vendor and PN80T NFC DT node) |
| `kernel/config/t545.config` | Kernel `.config` used for both LKM935+ and A17N41R (AOSP clang r547379, `LLVM=1`) |
| `kernel/modules/venus/` | Out-of-tree Qualcomm Venus video codec modules (`venus-core.ko`, `venus-dec.ko`, `venus-enc.ko`) plus `v4l2-mem2mem.ko` and `videobuf2-dma-contig.ko`, patched for SDM670 (`patches/0003`-`0005` already applied to the tree) |
| `kernel/modules/pn547-t545/` | Out-of-tree NXP PN80T/PN553 NFC char device driver (`pn547-t545.ko`, `/dev/pn547`) and `t545-nfc.dtsi` |
| `kernel/modules/t545-icp/` | Out-of-tree Titan 170 ICP/BPS hardware ISP driver (`t545-icp.ko`, `/dev/t545-isp`) and UAPI header `t545-isp.h` |
| `kernel/modules/t545-bootcount/` | Out-of-tree stage-1 boot counter reset module (`t545-bootcount.ko`) loaded at `sys.boot_completed=1` |
| `boot/stage1/` | Stage-1 chain-loader stub (`stage1.c`, `build_stage1.sh`, `build_stage1_a17.sh`, DTB patching, boot counter, quiet-boot logic) |
| `boot/a17/` | A17 stage-1 initramfs `init` (release `A1714R`: fallback debug root shell gated on `t545.debugshell=1`), `build_a1714r.sh`, `build_a1713.sh`, and the complete A17 board DTS (`sdm670-samsung-gtactivexl.dts`) |
| `boot/initramfs/init`, `boot/kexec/` | A16 GSI initramfs `init` and bring-up kexec/reboot helpers |
| `android/a17/device/samsung/gtactivexl/` | LineageOS 24 (Android 17) device tree: `BoardConfig.mk`, `device.mk`, `lineage_gtactivexl.mk`, rootdir/rc/fstab/setup script, AIDL GNSS HAL (`gnss/hal/`), audio/media/wifi configs, RRO overlays (`overlay-rro/`), enforcing SELinux policy (`sepolicy/`, `sepolicy_private/`), and `tools/vibtest/` |
| `android/a17/patches/` | LineageOS 24 tree patches (`external/v4l2_codec2`, `external/drm_hwcomposer`, `hardware/interfaces`, `system/core`, `frameworks/av`, `packages/modules/Wifi`); see `android/a17/patches/README.md` |
| `android/{hal,patches,rc,rro,scripts,sepolicy,vintf}` | Earlier A16 GSI boot glue, SELinux CIL rules, VINTF fragments, light/vibrator HALs, and overlays |
| `build-recipes/a17/` | LineageOS 24 build & AP tar assembly scripts (`t545-a17-build.sh`, `t545-mk-ap.sh`, `build_n41r2.sh`) |
| `build-recipes/` | Earlier A16 userspace build recipes (`build_lkm935.sh`, `build_lkm938.sh`, KeyMint, Mesa/turnip, minigbm, hwc3-drm, gatekeeper, audio HAL) |
| `tools/` | Small on-device probes (`cntvct.c`, `memdump.c`) |

## Building the kernel and out-of-tree modules (outline)

```sh
git clone https://gitlab.com/sdm670-mainline/linux && cd linux && git checkout sdm670-v6.19.10
git am /path/to/kernel/patches/*.patch
cp /path/to/kernel/config/t545.config .config
export PATH=<AOSP prebuilts>/clang/host/linux-x86/clang-r547379/bin:$PATH
make ARCH=arm64 LLVM=1 olddefconfig
make ARCH=arm64 LLVM=1 -j"$(nproc)" Image qcom/sdm670-samsung-gtactivexl.dtb
```

Build the out-of-tree modules shipped in `/vendor/lib/modules/` against the built kernel tree:

```sh
for mod in venus pn547-t545 t545-icp t545-bootcount; do
  make -C /path/to/linux M="/path/to/kernel/modules/$mod" ARCH=arm64 LLVM=1 KBUILD_MODPOST_WARN=1 -j"$(nproc)" modules
done
```

This produces all 8 `.ko` modules shipped in `A17N41R`: `venus-core.ko`, `venus-dec.ko`, `venus-enc.ko`, `v4l2-mem2mem.ko`, `videobuf2-dma-contig.ko`, `pn547-t545.ko`, `t545-icp.ko`, and `t545-bootcount.ko`.

## Building Android 17 (LineageOS 24) (outline)

1. Sync a LineageOS 24 source tree and copy `android/a17/device/samsung/gtactivexl/` into `device/samsung/gtactivexl/`.
2. Apply the patches under `android/a17/patches/` to their respective LineageOS repositories (see `android/a17/patches/README.md`), including copying the three `external_v4l2_codec2/service/` files into `external/v4l2_codec2/service/`.
3. Populate `vendor/samsung/gtactivexl/` with the built `.ko` modules, Mesa 26.x freedreno/turnip libraries, libcamera Android HAL, and firmware blobs extracted from your own SM-T545 (see `device.mk` for exact paths).
4. Build `systemimage` and `vendorimage`:
   - Set `T545_RELEASE=true` for release builds (omits `PRODUCT_ADB_KEYS`, `init.t545.debug*.rc`, and sets `persist.sys.usb.config=mtp`). Always run `m installclean` when switching between dev and release builds.
   - Set neutral build identity if publishing: `export BUILD_USERNAME=t545 BUILD_HOSTNAME=t545-build`.
5. Assemble the stage-1 boot image with `boot/a17/build_a1714r.sh` (which calls `boot/stage1/build_stage1_a17.sh` with `boot/a17/init`, `boot/a17/sdm670-samsung-gtactivexl.dts`, `ramdisk/init` from the LineageOS build output, and the **stock `dt0.dtb`** extracted from your own device's boot image). For development builds that need the fallback USB-ACM debug shell, add `t545.debugshell=1` to `BOOTARGS_EXTRA`.
6. Package `boot.img`, `system.img.ext4`, and `vendor.img.ext4` into an AP `.tar` using `build-recipes/a17/t545-mk-ap.sh`.

## Release signing notes

* Generate your own signing keys in `vendor/lineage-priv/keys/` (included automatically by `vendor/lineage/config/common.mk`; **never commit or publish `vendor/lineage-priv/`**).
* Official `A17N41R` builds are signed with dedicated release keys (`ro.build.tags=release-keys`) across all system and vendor APKs. Note that inline LineageOS signing does not re-sign APEX payloads, which remain signed with AOSP test keys.
* Release builds (`T545_RELEASE=true`) ship without `adb_keys` and default to `mtp`; enable USB debugging manually in Developer options after finishing Setup Wizard.

## Not included (on purpose)

* Private signing keys (`vendor/lineage-priv/keys/`) and personal `adb_keys`.
* Samsung/Qualcomm proprietary or Samsung-derived files: the stock `dt0.dtb`, stock vendor VINTF `manifest.xml`, GPU microcode (`a630_sqe.fw`, `a630_gmu.bin`), modem/ADSP/Venus/ICP/Bluetooth firmware blobs, and stock NFC `.conf` files. Extract them from your own device or firmware.
* `ath10k` firmware and the wireless regulatory database: obtain from `linux-firmware` / `wireless-regdb`.
* Prebuilt binaries (busybox, Mesa freedreno/turnip `.so`, libcamera Android HAL, `rmtfs`/`tqftpserv`/`hexagonrpcd`, APKs, compiled `.ko` modules).
* Intermediate bring-up scripts and build logs.

## Licences

Every source file carries an SPDX identifier or upstream licence header; the licence texts are in `LICENSES/`.

| Where | Licence | Why |
|---|---|---|
| `kernel/` (including `kernel/patches/` and `kernel/modules/`) | GPL-2.0 | Linux kernel patches and out-of-tree kernel modules (`venus`, `v4l2-mem2mem`, `videobuf2-dma-contig`, `pn547-t545`, `t545-icp`, `t545-bootcount`; `t545-isp.h` uses `GPL-2.0 WITH Linux-syscall-note`) |
| `boot/` | GPL-2.0-only | The stage-1 stub embeds the Linux kernel VGA 8x16 font (`lib/fonts/font_8x16.c`), and the kexec helpers and initramfs scripts follow GPL-2.0-only |
| `android/`, `build-recipes/`, `tools/` | Apache-2.0 | Matches AOSP and LineageOS (`v4l2_codec2` patches/files keep Chromium's BSD-style licence) |

Files that state their own SPDX or upstream licence keep it. Copyright 2026 klarnet2009. Third-party authorship is preserved in patches and headers. Not legal advice.

## Credits

Linux and the sdm670-mainline developers (Acayan, Purism, and the Pixel 3a mainline work the board DTS grew from), LineageOS and the TrebleDroid GSI work, Mesa (freedreno/turnip), libcamera, AOSP, and Chromium (`v4l2_codec2`).
