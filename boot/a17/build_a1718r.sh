#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# A1718R (release): A1718 without t545.debugshell=1 (no fallback root shell on USB serial console)
set -e
export PATH=/build/lineage/prebuilts/clang/host/linux-x86/clang-r547379/bin:$PATH
FSINIT_BIN=""
for cand in \
  /build3/t545-los24/out/target/product/gtactivexl/ramdisk/init \
  /build3/t545-los24/out/target/product/gtactivexl/obj/EXECUTABLES/init_first_stage_intermediates/init \
  /build2/mainline/a17/init_first_stage; do
  if [ -x "$cand" ]; then FSINIT_BIN="$cand"; break; fi
done
[ -n "$FSINIT_BIN" ] || { echo "FATAL: init_first_stage binary not found" >&2; exit 1; }
echo "Using FSINIT_BIN=$FSINIT_BIN"
cd /build2/mainline/stage1 && INIT=/build2/mainline/a17/init DTS=/build2/mainline/a17/sdm670-samsung-gtactivexl.dts PROT=static DISABLE=t545-disable.k.dtsi BOOTARGS_EXTRA="t545.dl=0 t545.android=1 t545.a17=1 androidboot.serialno=1234567                  hung_task_panic=1 panic=1 firmware_class.path=/km/regdb androidboot.wificountrycode=00 androidboot.hardware=qcom androidboot.boot_devices=soc@0/7c4000.mmc androidboot.bootdevice=7c4000.mmc androidboot.selinux=enforcing androidboot.verifiedbootstate=orange androidboot.veritymode=disabled printk.devkmsg=on fbcon=vc:2-6 logo.nologo vt.global_cursor_default=0 log_buf_len=8M cpufreq.default_governor=performance cpuidle.governor=teo transparent_hugepage=madvise" EXTRA_CF="-DFORCE_A=0x77ffffu -DFORCE_B=0x77ffffu" FSINIT_BIN="$FSINIT_BIN" ./build_stage1_a17.sh A1718R
ls -la BOOT_A1718R.tar; sha256sum BOOT_A1718R.tar
