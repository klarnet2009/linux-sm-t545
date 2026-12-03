#!/vendor/bin/sh
# SPDX-License-Identifier: Apache-2.0
# SM-T545 vendor bring-up helper, run by init (init.qcom.rc):
#   fw    (post-fs)  firmware directory /dev/t545fw: GPU microcode from /vendor/firmware + the Samsung-signed zap shader of the apnhlos partition
#   modem (post-fs-data) Wi-Fi: the modem (MSS) runs the WCN3990 firmware, ath10k_snoc (built in) creates wlan0 once its QMI service is
#           up. Firmware links, EFS copies for rmtfs, then the services below (as modem.sh of the A16 GSI image)
#   rmtfs | tqftpserv (services) the modem's EFS and TFTP servers (static linux-msm builds from the A16 image)
#   mss   (service vendor.t545_mss) boots the modem, once per boot
#   adsp  (service vendor.t545_adsp, post-fs) boots the audio DSP; once the sound card is up, speaker + main mic routes
#   camera (post-fs-data) BPS ISP module, torch for the camera HAL
#   venus (post-fs-data) Venus video codec modules + firmware links (before class hal starts the V4L2 Codec2 HAL)
#   nfc   (post-fs-data) NFC controller module (/dev/pn547) before class hal starts the NXP HAL
#   fp    (post-fs)      QSEECOM/ION + Goodix GW32J1 modules (/dev/qseecom, /dev/qio, /dev/goodix_fp) before early_hal gatekeeper
#   log     (service vendor.t545_log, post-fs) bring-up logs on the cache partition
log() { echo "t545-setup: $*" > /dev/kmsg; }

case "$1" in
fw)
  mkdir -p /dev/t545fw
  cp /vendor/firmware/a630_sqe.fw /vendor/firmware/a630_gmu.bin /dev/t545fw/ 2>/dev/null
  cp /vendor/firmware/apnhlos/image/a615_zap.* /dev/t545fw/ 2>/dev/null
  for f in /vendor/firmware/apnhlos/image/adsp.*; do ln -sf $f /dev/t545fw/; done
  # Bluetooth (WCN3990 on uart6): hci_qca loads qca/crbtfw21.tlv + crnv21.bin when the HAL opens hci0
  mkdir -p /dev/t545fw/qca
  ln -sf /vendor/firmware/qca/crbtfw21.tlv /vendor/firmware/qca/crnv21.bin /dev/t545fw/qca/
  echo -n /dev/t545fw > /sys/module/firmware_class/parameters/path
  log "firmware: $(ls /dev/t545fw | tr '\n' ' ')"
  ;;
modem)
  # MBA + MPSS from the modem partition, wlanmdsp.mbn (the modem fetches it over TFTP) and the board data from apnhlos,
  # firmware-5.bin = linux-firmware's ath10k/WCN3990/hw1.0 feature file (no code)
  F=/dev/t545fw
  for f in /vendor/firmware/modem/image/*; do ln -sf $f $F/; done
  ln -sf /vendor/firmware/apnhlos/image/wlanmdsp.mbn $F/
  W=$F/ath10k/WCN3990/hw1.0
  mkdir -p $W
  ln -sf /vendor/firmware/ath10k/WCN3990/hw1.0/firmware-5.bin $W/
  ln -sf /vendor/firmware/apnhlos/image/bdwlan.bin $W/board.bin
  # EFS: rmtfs serves file copies, read from the partitions; the modem never writes modemst1/modemst2/fsg/fsc themselves
  # (made once; they stay on /data)
  R=/data/vendor/t545rmtfs
  if [ ! -f $R/modem_fs1 ]; then
    rm -rf $R.new
    mkdir -p $R.new
    for p in modemst1:fs1 modemst2:fs2 fsg:fsg fsc:fsc; do
      dd if=/dev/block/by-name/${p%:*} of=$R.new/modem_${p#*:} bs=1M 2>/dev/null || { log "modem: reading ${p%:*} failed, modem not started"; exit 0; }
    done
    mv $R.new $R
    log "modem: EFS copies in $R"
  fi
  mkdir -p /data/vendor/tmp/tqftpserv
  # LTE data plane (IPA v3.5.1 + rmnet): symlink device-native apnhlos ipa_fws.* and load rmnet + ipa BEFORE MPSS starts.
  # Guarded by manual kill-switch (/mnt/vendor/t545cache/t545/lte/no_ipa) and crash-guard marker (ipa.probing).
  LTE_CACHE=/mnt/vendor/t545cache/t545/lte
  if [ -f $LTE_CACHE/no_ipa ]; then
    log "modem: IPA disabled by $LTE_CACHE/no_ipa"
  elif [ -f $LTE_CACHE/ipa.probing ]; then
    log "modem: previous IPA probe reset the tablet, skipped (rm $LTE_CACHE/ipa.probing to retry)"
  else
    for f in /vendor/firmware/apnhlos/image/ipa_fws.*; do [ -e "$f" ] && ln -sf "$f" $F/; done
    mkdir -p $LTE_CACHE 2>/dev/null
    insmod /vendor/lib/modules/rmnet.ko || log "modem: insmod rmnet failed"
    touch $LTE_CACHE/ipa.probing && sync
    if insmod /vendor/lib/modules/ipa.ko; then
      log "modem: rmnet + ipa loaded"
    else
      log "modem: insmod ipa failed"
    fi
    rm -f $LTE_CACHE/ipa.probing
  fi
  start vendor.t545_tqftpserv
  start vendor.t545_rmtfs
  start vendor.t545_mss
  ;;
rmtfs)
  exec /vendor/bin/t545-rmtfs -o /data/vendor/t545rmtfs
  ;;
tqftpserv)
  exec /vendor/bin/t545-tqftpserv
  ;;
mss)
  # A second MSS start in one boot resets the SoC ("port failed halt", then the MBA load). A start that resets the SoC must not repeat
  # on every boot: the marker lives on the cache partition (survives the reset and any /data wipe) and skips the next start.
  M=/mnt/vendor/t545cache/t545/native/mss.starting
  if [ -f $M ]; then
    log "mss: the previous start reset the tablet, skipped (rm $M to retry)"
    exit 0
  fi
  for r in /sys/class/remoteproc/remoteproc*; do
    [ "$(cat $r/name)" = 4080000.remoteproc ] || continue
    touch $M
    sync
    sleep 2   # rmtfs has to register its QMI service before the modem asks for it
    echo start > $r/state
    # still alive: whatever the state, this start did not reset the SoC
    rm -f $M
    log "mss: $(cat $r/state)"
  done
  ;;
adsp)
  # The q6 sound card (q6asm front ends, q6routing, CS35L41 amps on SEC_MI2S, LPASS digital codec) appears once the ADSP runs.
  # Routes as on the A16 image: MultiMedia1 (pcm C0D0, the AIDL primary module's default) -> SECONDARY_MI2S_RX -> two CS35L41, amp
  # gain 14/20; main mic AMIC1 -> ADC1 -> DEC1 -> INT3 MI2S TX -> MultiMedia2 (pcm C0D2), TX1 +18 dB (84 = 0 dB: a tone from the
  # speakers right next to the mic peaked at -30 dBFS)
  # CSFB voice (q6voice OOT): load before ADSP starts so VoiceMMode1 binds at pcmC0D5 on initial sound card probe
  if [ -f /mnt/vendor/t545cache/t545/lte/no_voice ]; then
    log "adsp: q6voice disabled by /mnt/vendor/t545cache/t545/lte/no_voice"
  else
    for m in q6voice-common q6cvp q6cvs q6mvm q6voice q6voice-dai; do
      insmod /vendor/lib/modules/$m.ko || log "adsp: insmod $m failed"
    done
    log "adsp: q6voice modules loaded"
  fi
  for r in /sys/class/remoteproc/remoteproc*; do
    case "$(cat $r/name 2>/dev/null)" in *62400000*|adsp*)
      [ "$(cat $r/state)" = running ] || echo start > $r/state
      log "adsp ($r): $(cat $r/state)";;
    esac
  done
  for i in $(seq 1 60); do [ -e /dev/snd/controlC0 ] && break; sleep 1; done
  M="/vendor/bin/tinymix -D 0"
  $M "SEC_MI2S_RX Audio Mixer MultiMedia1" 1
  $M "SpkL Analog PCM Volume" 14
  $M "SpkR Analog PCM Volume" 14
  $M "MultiMedia2 Mixer INT3_MI2S_TX" 1
  $M "Digital DEC1 MUX" ADC1
  $M "Analog ADC1 Volume" 4
  $M "Digital TX1 Digital Volume" 102
  log "audio: speaker $($M 'SEC_MI2S_RX Audio Mixer MultiMedia1' 2>&1 | tr '\n' ' '), mic $($M 'MultiMedia2 Mixer INT3_MI2S_TX' 2>&1 | tr '\n' ' ')"
  # Sensor hub on the ADSP: registry (persist partition, mounted read-only), configs and DSP skel libs through hexagonrpcd
  H=/dev/t545hrpc
  mkdir -p $H/sensors $H/dsp
  # hexagonrpcd runs as system (vendor.t545_hrpcd)
  chmod 755 $H $H/sensors $H/dsp
  ln -sf /mnt/vendor/persist/sensors/registry/registry $H/sensors/registry
  ln -sfn /vendor/etc/sensors/config $H/sensors/config
  ln -sf /vendor/etc/sensors/sns_reg_config $H/sensors/sns_reg.conf
  ln -sf /vendor/lib/rfsa/adsp $H/dsp/adsp
  start vendor.t545_hrpcd
  # the multihal enumerates the hub's sensors once at start; it came up before the hub (A16: 0 sensors until a restart)
  sleep 12
  setprop vendor.t545.sensors_restart $(date +%s)
  log "sensors: hexagonrpcd $(getprop init.svc.vendor.t545_hrpcd), multihal restarted"
  ;;
hrpcd)
  exec /vendor/bin/t545-hexagonrpcd -f /dev/fastrpc-adsp-secure -d adsp -s -R /dev/t545hrpc
  ;;
camera)
  # Titan 170 ICP/BPS (/dev/cvp-t545-isp), built out of tree for this kernel; CAMERA_ICP.elf through firmware_class.path
  ln -sf /vendor/firmware/CAMERA_ICP.elf /dev/t545fw/
  insmod /vendor/lib/modules/t545-icp.ko || log "camera: insmod t545-icp failed"
  # configs + LSC tables: /vendor/etc/libcamera (the path compiled into libcamera.so / camera.libcamera.so, patched from /cache/t545/...)
  C=/vendor/etc/libcamera
  # torch for the camera HAL (quick-settings flashlight): the SM5705 flash LED
  T=/sys/class/leds/white:torch/brightness
  chown cameraserver $T && chmod 664 $T
  log "camera: $(ls /dev/cvp-t545-isp 2>&1), configs $(ls $C | tr '\n' ' ')"
  ;;
venus)
  # Venus video codec (/dev/video* "qcom-venus-decoder" / "qcom-venus-encoder"): out-of-tree modules built for this kernel; venus-core
  # boots the Samsung-signed firmware (venus.mdt + .b00..b04 of the apnhlos partition, PAS id 9) through firmware_class.path.
  # /mnt/vendor/t545cache/t545/venus/disable skips it: the Codec2 HAL then offers no components and every codec stays software.
  if [ -f /mnt/vendor/t545cache/t545/venus/disable ]; then
    log "venus: disabled by /mnt/vendor/t545cache/t545/venus/disable"
  else
    for f in /vendor/firmware/apnhlos/image/venus.*; do ln -sf $f /dev/t545fw/; done
    for m in videobuf2-dma-contig v4l2-mem2mem venus-core venus-dec venus-enc; do
      insmod /vendor/lib/modules/$m.ko || log "venus: insmod $m failed"
    done
    n=0
    while [ $n -lt 20 ] && [ $(grep -l venus /sys/class/video4linux/video*/name 2>/dev/null | wc -l) -lt 2 ]; do
      sleep 0.1; n=$((n+1))
    done
    log "venus: $(grep -H venus /sys/class/video4linux/video*/name 2>/dev/null | tr '\n' ' ')"
  fi
  ;;
nfc)
  # NXP PN80T (PN553 NFCC) on i2c3 0x2b: /dev/pn547 for the pn8x HAL. /mnt/vendor/t545cache/t545/nfc/disable skips it (no NFC then).
  if [ -f /mnt/vendor/t545cache/t545/nfc/disable ]; then
    log "nfc: disabled by /mnt/vendor/t545cache/t545/nfc/disable"
  else
    insmod /vendor/lib/modules/pn547-t545.ko || log "nfc: insmod pn547-t545 failed"
    log "nfc: $(ls -l /dev/pn547 2>&1)"
  fi
  ;;
fp)
  # QSEECOM/ION (/dev/qseecom, /dev/qio) + Goodix GW32J1 GPIO/Netlink (/dev/goodix_fp) before early_hal gatekeeper-t545.
  # /mnt/vendor/t545cache/t545/fp/disable skips loading both modules.
  if [ -f /mnt/vendor/t545cache/t545/fp/disable ]; then
    log "fp: disabled by /mnt/vendor/t545cache/t545/fp/disable"
  else
    insmod /vendor/lib/modules/t545-qseecom.ko || log "fp: insmod t545-qseecom failed"
    insmod /vendor/lib/modules/t545-goodix-fp.ko || log "fp: insmod t545-goodix-fp failed"
    n=0
    while [ $n -lt 20 ] && { [ ! -e /dev/qseecom ] || [ ! -e /dev/qio ] || [ ! -e /dev/goodix_fp ]; }; do
      sleep 0.1; n=$((n+1))
    done
    for f in /sys/class/fingerprint/fingerprint/*; do
      [ -f "$f" ] && chown system:system "$f" 2>/dev/null
    done
    log "fp: $(ls -l /dev/qseecom /dev/qio /dev/goodix_fp 2>&1 | tr '\n' ' ')"
  fi
  ;;
log)
  # (bring-up) kernel log on the cache partition (survives resets that lose pstore).
  # Avoid global 5 s syncs (17k/day eMMC wakeups): check every 60 s and flush only when dmesg.txt grew.
  D=/mnt/vendor/t545cache/t545/native
  mkdir -p $D || exit 1
  for f in dmesg.txt logcat.txt logcat.txt.1 logcat.txt.2 logcat.txt.3; do [ -f $D/$f ] && mv -f $D/$f $D/prev.$f; done
  dmesg -w > $D/dmesg.txt 2>&1 &
  log "logs -> $D"
  last_sz=0
  while :; do
    sleep 60
    cur_sz=$(wc -c < "$D/dmesg.txt" 2>/dev/null || echo 0)
    if [ "$cur_sz" != "$last_sz" ]; then
      sync "$D/dmesg.txt" 2>/dev/null || sync
      last_sz=$cur_sz
    fi
  done
  ;;
esac
exit 0
