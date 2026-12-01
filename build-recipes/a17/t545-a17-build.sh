#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
# LineageOS 24 for SM-T545: system + vendor images
cd /build3/t545-los24
# neutral build user and host in build.prop and the fingerprint (the images get published)
export BUILD_USERNAME=t545 BUILD_HOSTNAME=t545-build
source build/envsetup.sh >/dev/null 2>&1
source vendor/lineage/vars/aosp_target_release
lunch lineage_gtactivexl-$aosp_target_release-userdebug >/dev/null 2>&1
echo "start $(date)"
m -j8 systemimage vendorimage "$@"
echo "BUILD_EXIT=$? $(date)"
