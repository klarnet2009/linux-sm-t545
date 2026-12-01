#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
# Assemble a wuotan/Odin AP tar for the SM-T545 native build: boot.img (stage-1 boot tar) + system.img.ext4 + vendor.img.ext4 (Android sparse)
# usage: t545-mk-ap.sh <tree> <boot tar> <name>
set -e
T=$1; B=$2; N=$3
P=$T/out/target/product/gtactivexl
O=/build3/ap/$N; rm -rf $O; mkdir -p $O; cd $O
tar -xf $B boot.img
SIMG2IMG=$T/out/host/linux-x86/bin/simg2img; IMG2SIMG=$T/out/host/linux-x86/bin/img2simg
for p in system vendor; do
  m=$(od -An -tx1 -N4 $P/$p.img | tr -d " ")
  if [ "$m" = 3aff26ed ]; then ln -f $P/$p.img $p.img.ext4 2>/dev/null || cp $P/$p.img $p.img.ext4; else $IMG2SIMG $P/$p.img $p.img.ext4; fi
  echo "$p: $(od -An -tx1 -N4 $p.img.ext4 | tr -d " ") $(stat -c%s $p.img.ext4)"
done
tar --format=ustar -cf ../T545_${N}_AP.tar boot.img system.img.ext4 vendor.img.ext4
ls -l ../T545_${N}_AP.tar; sha256sum ../T545_${N}_AP.tar
