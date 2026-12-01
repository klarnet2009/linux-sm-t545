#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
# T545 NFC (PN80T): out-of-tree build of drivers/misc/pn547-t545.c from the periph2 patch (A16 in-tree driver, unchanged)
set -e
P=/build2/periph2/patches/nfc/0001-t545-NFC-PN80T-char-device-dev-pn547-for-the-stock-N.patch
M=/build3/nfc-a17/mod
rm -rf $M; mkdir -p $M
cd $M
git apply --include="drivers/misc/pn547-t545.c" --include="arch/arm64/boot/dts/qcom/t545-nfc.dtsi" $P
mv drivers/misc/pn547-t545.c . && mv arch/arm64/boot/dts/qcom/t545-nfc.dtsi /build3/nfc-a17/t545-nfc.dtsi && rm -rf drivers arch
python3 /build3/nfc-a17/nfc_ioctl_sizes.py $M/pn547-t545.c
echo "obj-m += pn547-t545.o" > Kbuild
export PATH=/build/lineage/prebuilts/clang/host/linux-x86/clang-r547379/bin:$PATH
make -C /build2/mainline/linux M=$M ARCH=arm64 LLVM=1 KBUILD_MODPOST_WARN=1 -j8 modules 2>&1 | tail -6
for k in $M/*.ko; do echo "$k $(strings $k | grep -m1 vermagic)"; done
md5sum $M/*.ko
