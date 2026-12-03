#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
set -euo pipefail
export PATH=$HOME/.local/bin:$PATH
cd /build2/mesa

COMMON_OPTS=(
  -Dbuildtype=release
  -Db_ndebug=true
  -Db_lto=true
  -Db_lto_mode=thin
  -Dallow-broken-lto=true
  -Dstrip=true
  -Dforce_fallback_for=libdrm
  -Dallow-fallback-for=libdrm
  -Dplatforms=android
  -Dplatform-sdk-version=34
  -Dandroid-stub=true
  -Dandroid-libbacktrace=disabled
  -Dgallium-drivers=freedreno
  -Dvulkan-drivers=freedreno
  -Dfreedreno-kmds=msm
  -Degl=enabled
  -Dgles1=enabled
  -Dgles2=enabled
  -Dglx=disabled
  -Dgbm=disabled
  -Dllvm=disabled
  -Degl-lib-suffix=_mesa
  -Dgles-lib-suffix=_mesa
  -Dxmlconfig=disabled
  -Dzstd=enabled
  -Dvalgrind=disabled
  -Dlibunwind=disabled
  -Dbuild-tests=false
  -Dtools=
  -Dvulkan-layers=
  --prefix=/vendor
)

echo "=== [1/2] Configuring & building 64-bit Mesa (build_opt64) ==="
rm -rf build_opt64 stage_opt64
meson setup build_opt64 mesa-26.2.5 "${COMMON_OPTS[@]}" --cross-file=/build2/mesa/android-aarch64-opt.cross
ninja -C build_opt64 -j6
meson install -C build_opt64 --destdir=/build2/mesa/stage_opt64

echo "=== [2/2] Configuring & building 32-bit Mesa (build_opt32) ==="
rm -rf build_opt32 stage_opt32
meson setup build_opt32 mesa-26.2.5 "${COMMON_OPTS[@]}" --cross-file=/build2/mesa/android-armv7-opt.cross
ninja -C build_opt32 -j6
meson install -C build_opt32 --destdir=/build2/mesa/stage_opt32

echo "=== Mesa opt64 + opt32 build complete ==="
find /build2/mesa/stage_opt64 /build2/mesa/stage_opt32 -type f -name "*.so" -ls
