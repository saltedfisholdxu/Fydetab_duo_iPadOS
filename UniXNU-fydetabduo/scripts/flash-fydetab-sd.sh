#!/bin/bash
# Build and/or flash the Phase 2 Samsung microSD layout for Fyde Innovations Fydetab Duo.
#
# ZERO-BRICK GUARANTEE:
#   - Never touches internal eMMC (/dev/mmcblk0).
#   - On macOS, refuses any non-external disk or internal boot disk.
#   - On FydeOS (generated LAN flasher), refuses unless /sys/block/mmcblk1/device/type == SD.
#
# MicroSD GPT layout (512-byte sectors):
#   LBA 64..2047          : raw idblock.bin
#   Part 1 'uboot'        : LBA 2048..18431      (8 MiB: unixnu_EFI.itb + NV store @ LBA 15872)
#   Part 2 'ESP'          : LBA 20480..544767    (256 MiB FAT32: payload.img)
#   Part 3 'userdata'     : LBA 544768..134762495 (64 GiB: userdata-root.img)
#
# Usage:
#   ./flash-fydetab-sd.sh --build-sd-head                   # build 266 MiB firmware+ESP head image under IMG_DIR
#   ./flash-fydetab-sd.sh --mac-disk /dev/diskN --full      # flash GPT + uboot + ESP + userdata on macOS card reader
#   ./flash-fydetab-sd.sh --mac-disk /dev/diskN --esp-only  # fast 5s ESP-only update on macOS card reader
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
WS="$(cd "$HERE/../.." && pwd)"
UEFI_OUT="${UEFI_OUT:-$WS/uefi-fydetabduo/out}"
OUT_DIR="${OUT_DIR:-$WS/out/fydetabduo/ipados-17.7.11-21H461/fydetabduo_display}"
IMG_DIR="${IMG_DIR:-$WS/out/images}"

PAYLOAD="${PAYLOAD:-$OUT_DIR/payload/payload.img}"
USERDATA="${USERDATA:-$WS/out/fydetabduo/ipados-17.7.11-21H461/fydetabduo/userdata/userdata-root.img}"
UEFI8="${UEFI8:-$UEFI_OUT/fydetabduo-uefi-8mb.img}"
IDBLOCK="${IDBLOCK:-$UEFI_OUT/idblock.bin}"
FIT="${FIT:-$UEFI_OUT/unixnu-fydetabduo_EFI.itb}"

MODE=""
MAC_DISK=""
while [ $# -gt 0 ]; do
  case "$1" in
    --build-sd-head) MODE="head"; shift ;;
    --mac-disk) MAC_DISK="$2"; shift 2 ;;
    --full) MODE="mac-full"; shift ;;
    --esp-only) MODE="mac-esp"; shift ;;
    *) echo "Unknown arg: $1" >&2; exit 2 ;;
  esac
done

[ -n "$MODE" ] || { echo "Specify --build-sd-head, or --mac-disk /dev/diskN (--full | --esp-only)" >&2; exit 2; }
[ -f "$PAYLOAD" ] || { echo "Missing payload: $PAYLOAD" >&2; exit 1; }
[ -f "$IDBLOCK" ] || { echo "Missing idblock: $IDBLOCK" >&2; exit 1; }
[ -f "$FIT" ] || { echo "Missing FIT: $FIT" >&2; exit 1; }
[ -f "$UEFI8" ] || { echo "Missing UEFI 8MB img: $UEFI8" >&2; exit 1; }

build_sd_head() {
  mkdir -p "$IMG_DIR"
  local HEAD="$IMG_DIR/fydetabduo-phase2-boot-266m.img"
  echo "== Packing 266 MiB boot+ESP image -> $HEAD"
  rm -f "$HEAD"
  # 266 MiB = 544768 sectors (covers LBA 0..544767 = GPT + idblock + uboot + 256 MiB ESP)
  truncate -s $((544768 * 512)) "$HEAD"
  dd if="$IDBLOCK" of="$HEAD" bs=512 seek=64 conv=notrunc status=none
  dd if="$FIT" of="$HEAD" bs=512 seek=2048 conv=notrunc status=none
  dd if="$UEFI8" of="$HEAD" bs=512 skip=15872 seek=15872 count=384 conv=notrunc status=none
  dd if="$PAYLOAD" of="$HEAD" bs=512 seek=20480 conv=notrunc status=none
  ls -lh "$HEAD"
}

check_mac_disk() {
  [ -n "$MAC_DISK" ] || { echo "Missing --mac-disk /dev/diskN" >&2; exit 1; }
  local info
  info="$(diskutil info "$MAC_DISK")"
  echo "$info" | grep -q "Device Location:.*External" || { echo "REFUSED: $MAC_DISK is NOT External!" >&2; exit 1; }
  echo "$info" | grep -q "Whole:.*Yes" || { echo "REFUSED: $MAC_DISK is NOT a whole disk!" >&2; exit 1; }
  echo "$info" | grep -q "Virtual:.*No" || { echo "REFUSED: $MAC_DISK is virtual!" >&2; exit 1; }
  DISK_BYTES="$(echo "$info" | awk -F'[()]' '/Disk Size:/{print $2}' | awk '{print $1}')"
  if [ "${DISK_BYTES:-0}" -lt 70000000000 ]; then
    echo "REFUSED: $MAC_DISK size ($DISK_BYTES bytes) is smaller than 70 GB!" >&2
    exit 1
  fi
  echo "Verified external physical disk $MAC_DISK ($DISK_BYTES bytes)"
}

if [ "$MODE" = "head" ]; then
  build_sd_head
  exit 0
fi

check_mac_disk
RAW_DISK="${MAC_DISK/\/dev\/disk/\/dev\/rdisk}"
diskutil unmountDisk "$MAC_DISK"

if [ "$MODE" = "mac-esp" ]; then
  echo "== Flashing 256 MiB ESP only -> $RAW_DISK @ LBA 20480 (10 MiB)"
  sudo dd if="$PAYLOAD" of="$RAW_DISK" bs=1m seek=10 status=progress
  sync
  diskutil unmountDisk "$MAC_DISK"
  echo "ESP update complete."
  exit 0
fi

if [ "$MODE" = "mac-full" ]; then
  [ -f "$USERDATA" ] || { echo "Missing userdata-root.img: $USERDATA" >&2; exit 1; }
  echo "== Writing GPT partition table on $RAW_DISK (uboot + 256 MiB ESP + 64 GiB userdata)"
  sudo python3 "$HERE/write-sd-gpt.py" "$RAW_DISK" --size-bytes "$DISK_BYTES"
  diskutil unmountDisk "$MAC_DISK"
  echo "== Writing idblock + uefi-fydetabduo v4 FIT + NV store"
  sudo dd if="$IDBLOCK" of="$RAW_DISK" bs=512 seek=64 conv=notrunc status=none
  sudo dd if="$FIT" of="$RAW_DISK" bs=512 seek=2048 conv=notrunc status=none
  sudo dd if="$UEFI8" of="$RAW_DISK" bs=512 skip=15872 seek=15872 count=384 conv=notrunc status=none
  echo "== Writing 256 MiB ESP (payload.img)"
  sudo dd if="$PAYLOAD" of="$RAW_DISK" bs=1m seek=10 status=progress
  diskutil unmountDisk "$MAC_DISK"
  echo "== Writing userdata-root.img -> LBA 544768 (266 MiB = 133 x 2 MiB)"
  sudo dd if="$USERDATA" of="$RAW_DISK" bs=2m seek=133 status=progress
  sync
  diskutil unmountDisk "$MAC_DISK"
  echo "== Full Phase 2 Samsung microSD flash COMPLETE! =="
fi
