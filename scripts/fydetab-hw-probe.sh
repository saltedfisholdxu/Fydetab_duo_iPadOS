#!/usr/bin/env bash
# Fydetab Duo Phase 0 只读硬件普查脚本（100% 只读，不改动任何分区或配置）
# 用法：在 Fydetab Duo 原厂 FydeOS (crosh -> shell) / Linux 终端中执行：
#   sudo bash fydetab-hw-probe.sh
# 若传入 --upload URL，则把输出直接 POST 回开发机（仍 100% 只读）

set -u

UPLOAD_URL=""
if [ "${1:-}" = "--upload" ] && [ -n "${2:-}" ]; then
  UPLOAD_URL="$2"
fi

OUT="/tmp/fydetab-hw-dump-$(date +%Y%m%d-%H%M%S).txt"

section() {
  echo ""
  echo "================================================================"
  echo "### $1"
  echo "================================================================"
}

{
  echo "Fydetab Duo Read-Only Hardware Probe"
  echo "Date: $(date -Iseconds 2>/dev/null || date)"
  echo "Kernel: $(uname -a)"
  echo "OS: $(cat /etc/lsb-release /etc/os-release 2>/dev/null | head -n 15)"

  section "1. CPU & Features (/proc/cpuinfo)"
  cat /proc/cpuinfo

  section "2. Memory & IOMEM (/proc/meminfo & /proc/iomem)"
  head -n 20 /proc/meminfo
  echo "--- /proc/iomem (System RAM / vop / dsi / mmc / usb / i2c / gpu / pcie) ---"
  grep -iE "System RAM|vop|dsi|fe2c|fe2e|fc00|fc88|fc8c|fb00|feb5|fe47|fe19|a410" /proc/iomem 2>/dev/null || true

  section "3. Display VOP2 / DSI0 / DSC (/sys/kernel/debug/dri)"
  for p in /sys/kernel/debug/dri/*/summary /sys/kernel/debug/dri/*/state; do
    if [ -r "$p" ]; then
      echo "--- $p ---"
      head -n 120 "$p"
    fi
  done
  echo "--- DRM connectors & modes ---"
  for c in /sys/class/drm/card*-*; do
    [ -d "$c" ] || continue
    echo "$c: status=$(cat "$c/status" 2>/dev/null) modes=$(tr '\n' ' ' < "$c/modes" 2>/dev/null)"
  done
  echo "--- Backlight ---"
  for b in /sys/class/backlight/*; do
    [ -d "$b" ] || continue
    echo "$b: brightness=$(cat "$b/brightness" 2>/dev/null) max=$(cat "$b/max_brightness" 2>/dev/null)"
  done

  section "4. USB Topology & Folio Keyboard 05ac:8502"
  lsusb -t 2>&1 || true
  echo "--- lsusb summary ---"
  lsusb 2>&1 || true
  echo "--- sysfs USB devices (fallback if lsusb minimal) ---"
  for d in /sys/bus/usb/devices/*; do
    [ -r "$d/idVendor" ] || continue
    printf "%s  %s:%s  speed=%s  prod=%s  mfg=%s\n" \
      "$(basename "$d")" \
      "$(cat "$d/idVendor" 2>/dev/null)" \
      "$(cat "$d/idProduct" 2>/dev/null)" \
      "$(cat "$d/speed" 2>/dev/null)" \
      "$(cat "$d/product" 2>/dev/null)" \
      "$(cat "$d/manufacturer" 2>/dev/null)"
  done
  echo "--- Folio Keyboard 05ac:8502 detailed descriptor ---"
  lsusb -d 05ac:8502 -vvv 2>&1 || true
  echo "--- GL852G Hub (05e3:) detailed descriptor ---"
  lsusb -d 05e3: -vvv 2>&1 || true
  echo "--- HID report descriptors (/sys/bus/hid/devices/*05AC*8502*) ---"
  for h in /sys/bus/hid/devices/*05AC*8502* /sys/bus/hid/devices/*05ac*8502*; do
    [ -d "$h" ] || continue
    echo "HID: $h ($(cat "$h/uevent" 2>/dev/null | tr '\n' ' '))"
    if [ -r "$h/report_descriptor" ]; then
      hexdump -C "$h/report_descriptor" 2>/dev/null || od -An -tx1 "$h/report_descriptor" 2>/dev/null || true
    fi
  done

  section "5. PCIe Devices (AP6275P Wi-Fi)"
  lspci -nnvv 2>&1 || true
  echo "--- sysfs PCIe devices ---"
  for p in /sys/bus/pci/devices/*; do
    [ -d "$p" ] || continue
    printf "%s  vendor=%s device=%s class=%s driver=%s\n" \
      "$(basename "$p")" \
      "$(cat "$p/vendor" 2>/dev/null)" \
      "$(cat "$p/device" 2>/dev/null)" \
      "$(cat "$p/class" 2>/dev/null)" \
      "$(basename "$(readlink "$p/driver" 2>/dev/null)" 2>/dev/null)"
    cat "$p/resource" 2>/dev/null | head -n 8 || true
  done

  section "6. I2C Bus Devices (sysfs + i2cdetect)"
  for d in /sys/bus/i2c/devices/*-*; do
    [ -d "$d" ] || continue
    printf "%s  name=%s  modalias=%s\n" \
      "$(basename "$d")" \
      "$(cat "$d/name" 2>/dev/null)" \
      "$(cat "$d/modalias" 2>/dev/null)"
  done
  if command -v i2cdetect >/dev/null 2>&1; then
    for bus in 0 3 4 5 6 7; do
      [ -e "/dev/i2c-$bus" ] || continue
      echo "--- i2c-$bus ---"
      i2cdetect -y "$bus" 2>&1 || true
    done
  fi

  section "7. Storage & Partition Layout (READ-ONLY)"
  lsblk -o NAME,SIZE,TYPE,FSTYPE,PARTLABEL,MOUNTPOINT 2>&1 || true
  for dev in /dev/mmcblk0 /dev/mmcblk1; do
    [ -b "$dev" ] || continue
    echo "--- Partition table of $dev ---"
    cgpt show "$dev" 2>&1 || parted -s "$dev" unit s print 2>&1 || fdisk -l "$dev" 2>&1 || true
  done

  section "8. Input Devices & Touch/Pen (/proc/bus/input/devices)"
  cat /proc/bus/input/devices 2>&1 || true

  section "9. On-board Firmware Inventory (Mali / Broadcom AP6275P / Himax)"
  find /lib/firmware -maxdepth 3 \( -iname "*mali*" -o -iname "*brcm*" -o -iname "*43752*" -o -iname "*6275*" -o -iname "*himax*" -o -iname "*hx83121*" \) -exec ls -lh {} + 2>/dev/null || true
  for f in /lib/firmware/mali_csffw.bin /lib/firmware/arm/mali/arch10.8/mali_csffw.bin; do
    [ -r "$f" ] && sha256sum "$f"
  done

  section "10. Relevant dmesg (himax / es8388 / sbs / vop / dsi / mali / brcm / pogo / mmc)"
  dmesg 2>/dev/null | grep -iE "himax|hx83121|es8388|sbs|husb311|sc8886|vop2|dw-mipi|dsc|mali|panthor|brcm|ap6275|05ac|8502|gl852|sdhci|dwmmc|mmc0|mmc1|pogo" | tail -n 250 || true
} > "$OUT"

echo "Done! Read-only hardware dump saved to: $OUT ($(wc -c < "$OUT") bytes)"

if [ -n "$UPLOAD_URL" ]; then
  echo "Uploading dump to $UPLOAD_URL ..."
  curl -fsS -X POST --data-binary "@$OUT" "$UPLOAD_URL" && echo ""
fi
