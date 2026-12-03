#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
# Out-of-tree build of mainline 6.19 q6voice modules for SM-T545 kernel #73
# Strictly read-only on /build2/mainline/linux (zero in-tree edits).
set -euo pipefail

KDIR=/build2/mainline/linux
SRC=$KDIR/sound/soc/qcom/qdsp6
OUT=/build3/lte-a17/voice/q6voice_oot
PATCH=/build3/lte-a17/voice/q6voice_oot_fixes.patch

rm -rf "$OUT"
mkdir -p "$OUT"

cp "$SRC/q6voice.c" "$SRC/q6voice.h" \
   "$SRC/q6voice-common.c" "$SRC/q6voice-common.h" \
   "$SRC/q6voice-dai.c" \
   "$SRC/q6mvm.c" "$SRC/q6mvm.h" \
   "$SRC/q6cvs.c" "$SRC/q6cvs.h" \
   "$SRC/q6cvp.c" "$SRC/q6cvp.h" \
   "$OUT/"

patch -d "$OUT" -p1 < "$PATCH"

cat << "KBUILD" > "$OUT/Kbuild"
ccflags-y += -I$(srctree)/sound/soc/qcom/qdsp6
obj-m += q6voice-common.o q6cvp.o q6cvs.o q6mvm.o q6voice.o q6voice-dai.o
KBUILD

export PATH=/build/lineage/prebuilts/clang/host/linux-x86/clang-r547379/bin:$PATH
make -C "$KDIR" M="$OUT" ARCH=arm64 LLVM=1 KBUILD_MODPOST_WARN=1 -j8 modules

echo "=== VERMAGIC & SHA256 ==="
for k in "$OUT"/*.ko; do
  printf "%-20s %s\n" "$(basename "$k")" "$(strings "$k" | grep -m1 vermagic)"
done
sha256sum "$OUT"/*.ko

echo "=== SYMBOL VERIFICATION AGAINST $KDIR/System.map ==="
python3 - "$KDIR/System.map" "$OUT" << "PYEOF"
import subprocess, glob, os, sys

sysmap, outdir = sys.argv[1], sys.argv[2]
ksymtab = set()
with open(sysmap) as f:
    for line in f:
        parts = line.strip().split()
        if len(parts) >= 3 and parts[2].startswith("__ksymtab_"):
            ksymtab.add(parts[2][len("__ksymtab_"):])

exports, undefs = {}, {}
for ko in sorted(glob.glob(os.path.join(outdir, "*.ko"))):
    name = os.path.basename(ko)
    out = subprocess.check_output(["llvm-nm", ko], text=True)
    u, e = set(), set()
    for line in out.splitlines():
        p = line.split()
        if len(p) == 2 and p[0] == "U":
            u.add(p[1])
        elif len(p) == 3 and p[2].startswith("__ksymtab_"):
            e.add(p[2][len("__ksymtab_"):])
    exports[name], undefs[name] = e, u

all_syms = set(ksymtab)
for e in exports.values():
    all_syms |= e

missing_total = 0
for name, u in undefs.items():
    missing = sorted(u - all_syms)
    peer = sorted(u - ksymtab - set(missing))
    print(f"{name:20s} undef={len(u):2d} peer={len(peer):2d} missing={len(missing)}")
    if missing:
        print(f"  MISSING: {missing}")
    missing_total += len(missing)

if missing_total:
    sys.exit(1)
print("PASS: 0 missing symbols across all 6 OOT q6voice modules.")
PYEOF
