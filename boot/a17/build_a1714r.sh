#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-only
# A1714R: A1713 for release AP tars: the fallback debug init gives no root shell on the USB serial console (no t545.debugshell=1)
# A1713: A1712 with androidboot.selinux=enforcing (A17N37+ policy: 0 denials in the permissive boot)
# A1712: A1711 without the tmpfs /system/etc/bpf copy and without the tmpfs /odm fstab when the system image has /system/etc/fstab.qcom (A17N35+); enforcing prep
# A1711: A1710 + NFC DT (i2c3 nfc@2b nxp,pn553-t545 for the out-of-tree pn547-t545.ko of /build3/nfc-a17)
# A1702: A1701 + androidboot.serialno=1234567 (the adb identity Windows already has a working driver for; without it the gadget had no serial)
# A1703: A1702 with t545.dl=3600 (60 min before the Download fallback: first boots with a RAM /data take long)
# A1704: A1703 + the A17 first-stage init in the initramfs (/bin/init_first_stage, run for SDK 37+: A17 /system/bin/init is second stage only)
# A1705: A1704 + /odm/etc/fstab.qcom for the A17 first stage (it reads no DT fstab any more)
# A1706: A1705 + cgroups_28.json without schedtune (A17 CgroupSetup stops at it: no /sys/fs/cgroup/system, no service starts)
# A1707: A1706 + tmpfs on /metadata (aconfig flag storage; needs a system image with BOARD_USES_METADATA_PARTITION)
# A1708: A1707 with t545.dl=0: A17 reaches the setup screen, no Download timer any more (watchdog feeding + boot-loop guard only, restarts reboot normally)
# A1710: A1708 + no-map mpss-metadata carveout for the MSS header authentication (the modem start reset the SoC at "loading mpss")
# A1701: first LineageOS 24 native boot image = LKM937 kernel (unchanged Image) + A17 initramfs init + DTS with an ext4 vendor and no product node;
# permissive, RAM /data (zram.num_devices=2), t545.dl=3600 in A1701-A1707 (Download after N s and on any restart: bring-up)
set -e
export PATH=/build/lineage/prebuilts/clang/host/linux-x86/clang-r547379/bin:$PATH
cd /build2/mainline/stage1 && INIT=/build2/mainline/a17/init DTS=/build2/mainline/a17/sdm670-samsung-gtactivexl.dts PROT=static DISABLE=t545-disable.k.dtsi BOOTARGS_EXTRA="t545.dl=0 t545.android=1 t545.a17=1 androidboot.serialno=1234567 zram.num_devices=2 hung_task_panic=1 panic=1 firmware_class.path=/km/regdb androidboot.wificountrycode=LV androidboot.hardware=qcom androidboot.boot_devices=soc@0/7c4000.mmc androidboot.bootdevice=7c4000.mmc androidboot.selinux=enforcing androidboot.verifiedbootstate=orange androidboot.veritymode=disabled printk.devkmsg=on fbcon=vc:2-6 logo.nologo vt.global_cursor_default=0 log_buf_len=8M cpufreq.default_governor=performance transparent_hugepage=madvise" EXTRA_CF="-DFORCE_A=0x77ffffu -DFORCE_B=0x77ffffu" FSINIT_BIN=/build3/t545-los24/out/target/product/gtactivexl/ramdisk/init ./build_stage1_a17.sh A1714R
ls -la BOOT_A1714R.tar; sha256sum BOOT_A1714R.tar
