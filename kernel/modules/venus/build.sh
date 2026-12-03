#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
# Rebuild the T545 Venus out-of-tree modules (A16 copies with patches 0001 sdm670 + 0002 venc stop_streaming + 0003 venc capture size + 0004 sdm670 single core) against kernel #73
set -e
mkdir -p /build3/venus-a17
rm -rf /build3/venus-a17/mod
cp -a /build2/venus/mod /build3/venus-a17/mod
patch -d /build3/venus-a17/mod -p1 < /build3/venus-a17/0003-media-venus-venc-queue_setup-aligned-size.patch
patch -d /build3/venus-a17/mod -p1 < /build3/venus-a17/0004-media-venus-sdm670-single-core.patch
patch -d /build3/venus-a17/mod -p1 < /build3/venus-a17/0005-media-venus-vdec-reject-bogus-sufficient-event.patch
patch -d /build3/venus-a17/mod -p1 < /build3/venus-a17/0006-media-venus-vdec-hevc-profile-ctrl.patch
patch -d /build3/venus-a17/mod -p1 < /build3/venus-a17/0007-media-venus-sdm670-freq-table.patch
cd /build3/venus-a17/mod
find . \( -name '*.o' -o -name '*.ko' -o -name '*.mod' -o -name '*.mod.c' -o -name '.*.cmd' -o -name modules.order -o -name Module.symvers \) -delete
export PATH=/build/lineage/prebuilts/clang/host/linux-x86/clang-r547379/bin:$PATH
make -C /build2/mainline/linux M=/build3/venus-a17/mod ARCH=arm64 LLVM=1 KBUILD_MODPOST_WARN=1 -j8 modules 2>&1 | tail -12
for k in $(find . -name '*.ko'); do echo "$k $(strings $k | grep -m1 vermagic)"; done
echo "sdm670 refs in core.c: $(grep -c sdm670 venus/core.c)"
grep -n 'stop_streaming' venus/venc.c | head -4
