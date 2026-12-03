#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
# A17N52R clean release build:
# mandatory installclean first so zero debug .rc, zero adb_keys, and zero test packages
# remain in out/; boot BOOT_A1718R.tar (kernel 6.19.10 #74, no debugshell).
export T545_RELEASE=true
export BUILD_USERNAME=t545 BUILD_HOSTNAME=t545-build
LOG=/build3/selinux-a17/build_n52r.log
: > "$LOG"
echo "=== start $(date -Iseconds) T545_RELEASE=$T545_RELEASE" >> "$LOG"
cd /build3/t545-los24
( export BUILD_USERNAME=t545 BUILD_HOSTNAME=t545-build
  export T545_RELEASE=true
  source build/envsetup.sh >/dev/null 2>&1
  source vendor/lineage/vars/aosp_target_release
  lunch lineage_gtactivexl-$aosp_target_release-userdebug >/dev/null 2>&1
  m installclean
) > /build3/selinux-a17/build_ic_n52r.log 2>&1
ic_rc=$?
echo "=== installclean rc=$ic_rc leftover: $(ls out/target/product/gtactivexl/system 2>/dev/null | wc -l)" >> "$LOG"
if [ "$ic_rc" -ne 0 ]; then
  echo "=== end" >> "$LOG"
  exit "$ic_rc"
fi
/build3/t545-a17-build.sh > /build3/selinux-a17/build_img_n52r.log 2>&1
rc=$(grep -o "BUILD_EXIT=[0-9]*" /build3/selinux-a17/build_img_n52r.log | tail -1)
echo "=== build $rc" >> "$LOG"
if [ "$rc" = "BUILD_EXIT=0" ]; then
  /build3/t545-mk-ap.sh /build3/t545-los24 /build2/mainline/stage1/BOOT_A1718R.tar A17N52R >> "$LOG" 2>&1
  echo "=== ap rc=$?" >> "$LOG"
fi
echo "=== end" >> "$LOG"
