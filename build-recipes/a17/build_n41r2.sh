#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
# A17N41R (2nd run): installclean first, so that no stale files of earlier builds (e.g. system/app/T545GnssTest) end up in the
# release images; boot BOOT_A1714R.tar from the 1st run (26f82a30...)
export T545_RELEASE=true
LOG=/build3/selinux-a17/build_n41r2.log
cd /build3/t545-los24
( export BUILD_USERNAME=t545 BUILD_HOSTNAME=t545-build; source build/envsetup.sh >/dev/null 2>&1; source vendor/lineage/vars/aosp_target_release
  lunch lineage_gtactivexl-$aosp_target_release-userdebug >/dev/null 2>&1; m installclean ) > /build3/selinux-a17/build_ic_n41r2.log 2>&1
echo "=== installclean rc=$? leftover: $(ls out/target/product/gtactivexl/system 2>/dev/null | wc -l)" >> $LOG
/build3/t545-a17-build.sh > /build3/selinux-a17/build_img_n41r2.log 2>&1
rc=$(grep -o "BUILD_EXIT=[0-9]*" /build3/selinux-a17/build_img_n41r2.log | tail -1)
echo "=== build $rc" >> $LOG
if [ "$rc" = "BUILD_EXIT=0" ]; then
  /build3/t545-mk-ap.sh /build3/t545-los24 /build2/mainline/stage1/BOOT_A1714R.tar A17N41R >> $LOG 2>&1
  echo "=== ap rc=$?" >> $LOG
fi
echo "=== end" >> $LOG
