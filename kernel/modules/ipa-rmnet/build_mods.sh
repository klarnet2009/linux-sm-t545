#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
# Build unmodified mainline 6.19.10 qcom IPA (ipa.ko) and rmnet (rmnet.ko)
# out-of-tree against SM-T545 kernel #73 (6.19.10-t545-poc-gf82d19cf0dc9-dirty).
# STRICTLY does not modify /build2/mainline/linux.
set -euo pipefail

KDIR=/build2/mainline/linux
CLANG=/build/lineage/prebuilts/clang/host/linux-x86/clang-r547379/bin
BASE=/build3/lte-a17/dataplane
MOD_IPA="$BASE/mod/ipa"
MOD_RMNET="$BASE/mod/rmnet"
OUT="$BASE/out"

rm -rf "$MOD_IPA" "$MOD_RMNET" "$OUT"
mkdir -p "$MOD_IPA" "$MOD_RMNET" "$OUT"

cp -a "$KDIR/drivers/net/ipa/." "$MOD_IPA/"
cp -a "$KDIR/drivers/net/ethernet/qualcomm/rmnet/." "$MOD_RMNET/"

cat > "$MOD_IPA/Kbuild" << "KBUILD_EOF"
IPA_REG_VERSIONS	:=	3.1 3.5.1 4.2 4.5 4.7 4.9 4.11 5.0 5.5
GSI_REG_VERSIONS	:=	3.1 3.5.1 4.0 4.5 4.9 4.11 5.0
IPA_DATA_VERSIONS	:=	3.1 3.5.1 4.2 4.5 4.7 4.9 4.11 5.0 5.5

obj-m			+=	ipa.o

ipa-y			:=	ipa_main.o ipa_power.o ipa_reg.o ipa_mem.o \
				ipa_table.o ipa_interrupt.o gsi.o gsi_reg.o \
				gsi_trans.o ipa_gsi.o ipa_smp2p.o ipa_uc.o \
				ipa_endpoint.o ipa_cmd.o ipa_modem.o \
				ipa_resource.o ipa_qmi.o ipa_qmi_msg.o \
				ipa_sysfs.o

ipa-y			+=	$(IPA_REG_VERSIONS:%=reg/ipa_reg-v%.o)
ipa-y			+=	$(GSI_REG_VERSIONS:%=reg/gsi_reg-v%.o)
ipa-y			+=	$(IPA_DATA_VERSIONS:%=data/ipa_data-v%.o)
KBUILD_EOF

cat > "$MOD_RMNET/Kbuild" << "KBUILD_EOF"
obj-m			+=	rmnet.o

rmnet-y			:=	rmnet_config.o \
				rmnet_vnd.o \
				rmnet_handlers.o \
				rmnet_map_data.o \
				rmnet_map_command.o
KBUILD_EOF

export PATH="$CLANG:$PATH"
make -C "$KDIR" M="$MOD_IPA" ARCH=arm64 LLVM=1 KBUILD_MODPOST_WARN=1 -j8 modules
make -C "$KDIR" M="$MOD_RMNET" ARCH=arm64 LLVM=1 KBUILD_MODPOST_WARN=1 -j8 modules

cp "$MOD_IPA/ipa.ko" "$OUT/ipa.ko"
cp "$MOD_RMNET/rmnet.ko" "$OUT/rmnet.ko"
"$CLANG/llvm-strip" --strip-debug "$OUT/ipa.ko" "$OUT/rmnet.ko"

for k in "$OUT/ipa.ko" "$OUT/rmnet.ko"; do
  echo "$k: $(strings "$k" | grep -m1 "^vermagic=")"
done
sha256sum "$OUT/ipa.ko" "$OUT/rmnet.ko"
