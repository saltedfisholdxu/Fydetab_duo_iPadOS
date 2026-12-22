#!/usr/bin/env bash
# Phase 1 v2 刷卡与诊断回传脚本：
#   1) 双重校验 /dev/mmcblk1 为 SD 卡（绝不触碰 eMMC /dev/mmcblk0！）
#   2) 先检查旧 SD 卡 ESP 上是否已有 \EFI\UniXNU\boot-diag.txt，如有先自动回传 Mac
#   3) 下载校验并写入 64MB Phase 1 v2 UEFI SD 镜像（已修 SPL 反向 CD 检测 + NV_VARIABLE_STORE + ReadyToBoot 诊断）
set -euo pipefail

HOST="${1:?Usage: $0 <http://HOST_IP:PORT>}"
EXPECTED_SHA="7387872271087350497a1dd03144df3eed9f4a719191b61f004c25c88921ed7d"

echo "=== [1/3] 安全校验目标微SD卡 /dev/mmcblk1 (严禁触碰 eMMC!) ==="
DEV="/dev/mmcblk1"
[ -b "$DEV" ] || { echo "ERROR: $DEV 不存在，请先把三星 SD 卡插入卡槽！"; exit 1; }
TYPE=$(cat /sys/block/mmcblk1/device/type 2>/dev/null || echo "UNKNOWN")
NAME=$(cat /sys/block/mmcblk1/device/name 2>/dev/null || echo "UNKNOWN")
SIZE=$(lsblk -dn -o SIZE "$DEV")
echo "目标设备: $DEV  type=$TYPE  model=$NAME  size=$SIZE"
if [ "$TYPE" != "SD" ]; then
  echo "ABORT: $DEV 类型是 $TYPE 而不是 SD！拒绝写入！"
  exit 1
fi

echo "=== [2/3] 检查上一次是否生成了 boot-diag.txt ==="
if [ -b /dev/mmcblk1p2 ]; then
  MNT=$(mktemp -d /tmp/esp-check.XXXXXX)
  if mount -o ro /dev/mmcblk1p2 "$MNT" 2>/dev/null; then
    DIAG=$(find "$MNT" -iname 'boot-diag.txt' 2>/dev/null | head -1 || true)
    if [ -n "$DIAG" ]; then
      echo ">>> 发现诊断日志: $DIAG，正在回传 Mac..."
      curl -fsS -X POST --data-binary "@$DIAG" "$HOST/upload-diag" || true
      head -n 30 "$DIAG" || true
    else
      echo "(本次 ESP 中未发现 boot-diag.txt，说明上一次确实停在 SPL 阶段)"
    fi
    umount "$MNT" 2>/dev/null || true
  fi
  rmdir "$MNT" 2>/dev/null || true
else
  echo "(未检测到 /dev/mmcblk1p2，跳过旧诊断检查)"
fi

echo "=== [3/3] 下载校验并写入 64MB UEFI Phase 1 v2 镜像到 $DEV ==="
IMG="/tmp/fydetabduo-sd-phase1.img"
curl -fL "$HOST/fydetabduo-sd-phase1.img" -o "$IMG"
GOT_SHA=$(sha256sum "$IMG" | awk '{print $1}')
if [ "$GOT_SHA" != "$EXPECTED_SHA" ]; then
  echo "ABORT: SHA256 mismatch! expected=$EXPECTED_SHA got=$GOT_SHA"
  exit 1
fi
echo "SHA256 verified OK: $GOT_SHA"

for p in /dev/mmcblk1p*; do
  [ -b "$p" ] && umount "$p" 2>/dev/null || true
done

dd if="$IMG" of="$DEV" bs=4M status=progress conv=fsync
sync

if command -v cgpt >/dev/null 2>&1; then
  cgpt repair "$DEV" || true
  cgpt show "$DEV" || true
elif command -v sgdisk >/dev/null 2>&1; then
  sgdisk -e "$DEV" || true
  sgdisk -p "$DEV" || true
fi
partx -u "$DEV" 2>/dev/null || true
rm -f "$IMG"
echo ""
echo "✅ Phase 1 v2 刷入完成！内置 eMMC (/dev/mmcblk0) 零改动。"
echo "   下一步：保持三星 SD 卡完全插紧在卡槽里，直接关机再开机即可测试 UEFI 亮屏！"
