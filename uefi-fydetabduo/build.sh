#!/bin/bash
# Build UniXNU-enabled EDK2 UEFI firmware for Fydetab Duo (RK3588S) and pack a
# ready-to-flash microSD Phase 1 image (idblock + FIT + FAT32 ESP with unixnu.toml).
#
# Run inside the unixnu-build Ubuntu ARM64 VM:
#   ./build.sh                 # DEBUG (default)
#   ./build.sh -b RELEASE      # RELEASE
#   ./build.sh -w              # enable hardware watchdog (BootWdt)
#   ./build.sh -n              # repack images only (skip EDK2 compile)
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$HERE"
. "$ROOT/env.sh"

UPSTREAM="${UPSTREAM:?set UPSTREAM in .env}"
UNIXNU="${UNIXNU:?set UNIXNU in .env}"
# Keep EDK2 objects and packed images off the Mac disk. XW-Data is the
# external volume; override BUILD_ROOT or OUT only when that volume is absent.
BUILD_ROOT="${BUILD_ROOT:-/Volumes/XW-Data/fydetab-unixnu/uefi/build}"
OUT="${OUT:-/Volumes/XW-Data/fydetab-unixnu/uefi/out}"
ln -sfn "$UPSTREAM" "$ROOT/upstream"

TARGET=DEBUG
PACK_ONLY=0
ENABLE_WDT=FALSE
JOBS="${JOBS:-$(nproc)}"

while getopts "b:nwh" opt; do
  case $opt in
    b) TARGET=$OPTARG ;;
    n) PACK_ONLY=1 ;;
    w) ENABLE_WDT=TRUE ;;
    h) sed -n '2,10p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
    *) exit 1 ;;
  esac
done

PLAT_DIR=UniXNUFydetabDuo
IMG_TAG="-fydetabduo"
mkdir -p "$BUILD_ROOT/Build/Conf" "$OUT"

# Preconditions
[ -f "$UPSTREAM/edk2/MdePkg/MdePkg.dec" ] || { echo "error: upstream edk2 missing: $UPSTREAM" >&2; exit 1; }
[ -f "$UNIXNU/package/UniXNUPkg/UniXNUPkg.dec" ] || { echo "error: UniXNU missing: $UNIXNU" >&2; exit 1; }
[ -f "$UNIXNU/drivers/DarwinBoot/DarwinBootPkg/Driver/DarwinBoot.inf" ] || { echo "error: DarwinBoot missing" >&2; exit 1; }
[ -f "$UPSTREAM/edk2/MdePkg/Library/BaseFdtLib/libfdt/libfdt/fdt.c" ] || { echo "error: libfdt missing" >&2; exit 1; }

if [ -z "${CLANG_BIN:-}" ]; then
  CLANG=$(command -v clang) || { echo "error: clang not found" >&2; exit 1; }
  CLANG_BIN="$(dirname "$CLANG")/"
fi
export CLANG_BIN
export CLANGDWARF_BIN="$CLANG_BIN"

if [ ! -x "$UPSTREAM/edk2/BaseTools/Source/C/bin/GenFw" ]; then
  echo "== Building edk2 BaseTools"
  make -C "$UPSTREAM/edk2/BaseTools" -j"$JOBS" >/dev/null
fi

OVERLAY="$BUILD_ROOT/overlay"
rm -rf "$OVERLAY"
mkdir -p "$OVERLAY/Silicon/Rockchip/Library/DisplayLib" "$OVERLAY/Silicon/Rockchip/Drivers/Vop2Dxe"
ln -s "$UPSTREAM/edk2-rockchip/Silicon/Rockchip/Library/DisplayLib/"* "$OVERLAY/Silicon/Rockchip/Library/DisplayLib/"
ln -sf "$HERE/$PLAT_DIR/Override/DwMipiDsi2Lib/DwMipiDsi2Lib.c" "$OVERLAY/Silicon/Rockchip/Library/DisplayLib/DwMipiDsi2Lib.c"
ln -sf "$HERE/$PLAT_DIR/Override/DwMipiDsi2Lib/DwMipiDsi2Lib.inf" "$OVERLAY/Silicon/Rockchip/Library/DisplayLib/DwMipiDsi2Lib.inf"
ln -s "$UPSTREAM/edk2-rockchip/Silicon/Rockchip/Drivers/Vop2Dxe/"* "$OVERLAY/Silicon/Rockchip/Drivers/Vop2Dxe/"
ln -sf "$HERE/$PLAT_DIR/Override/Vop2Dxe/Vop2Dxe.c" "$OVERLAY/Silicon/Rockchip/Drivers/Vop2Dxe/Vop2Dxe.c"

export WORKSPACE="$BUILD_ROOT"
export PACKAGES_PATH="$OVERLAY:$HERE:$UPSTREAM:$UPSTREAM/edk2:$UPSTREAM/edk2-non-osi:$UPSTREAM/edk2-platforms:$UPSTREAM/edk2-rockchip:$UPSTREAM/edk2-rockchip-non-osi:$UPSTREAM/devicetree:$UNIXNU/package:$UNIXNU/drivers/DarwinBoot"
export EDK_TOOLS_PATH="$UPSTREAM/edk2/BaseTools"
export CONF_PATH="$BUILD_ROOT/Build/Conf"
export PYTHON_COMMAND="${PYTHON_COMMAND:-python3}"

for f in target tools_def build_rule; do
  if [ ! -f "$CONF_PATH/$f.txt" ] || [ "$EDK_TOOLS_PATH/Conf/$f.template" -nt "$CONF_PATH/$f.txt" ]; then
    cp "$EDK_TOOLS_PATH/Conf/$f.template" "$CONF_PATH/$f.txt"
  fi
done

BUILD="$EDK_TOOLS_PATH/BinWrappers/PosixLike/build"
[ -x "$BUILD" ] || BUILD="$EDK_TOOLS_PATH/Source/Python/build/build.py"
export PYTHONPATH="$EDK_TOOLS_PATH/Source/Python${PYTHONPATH:+:$PYTHONPATH}"
export PATH="$EDK_TOOLS_PATH/BinWrappers/PosixLike:$EDK_TOOLS_PATH/Source/C/bin:$PATH"

DSC="$HERE/$PLAT_DIR/$PLAT_DIR.dsc"

if [ "$PACK_ONLY" -eq 0 ]; then
  echo "== Building $(basename "$DSC" .dsc) [$TARGET, WDT=$ENABLE_WDT, GPU=${GPU_RAIL_UV:-750000}uV]"
  "$BUILD" \
    -a AARCH64 \
    -t CLANGDWARF \
    -b "$TARGET" \
    -p "$DSC" \
    -n "$JOBS" \
    -D NETWORK_ALLOW_HTTP_CONNECTIONS=TRUE \
    -D GPU_RAIL_UV="${GPU_RAIL_UV:-750000}" \
    -D ENABLE_BOOT_WDT="$ENABLE_WDT" \
    --pcd gRockchipTokenSpaceGuid.PcdFitImageFlashAddress=0x100000
fi

FV_DIR="$BUILD_ROOT/Build/$PLAT_DIR/${TARGET}_CLANGDWARF/FV"
[ -f "$FV_DIR/BL33_AP_UEFI.Fv" ] || { echo "error: missing $FV_DIR/BL33_AP_UEFI.Fv" >&2; exit 1; }
[ -f "$FV_DIR/NOR_FLASH_IMAGE.fd" ] || { echo "error: missing $FV_DIR/NOR_FLASH_IMAGE.fd" >&2; exit 1; }

# ---------------------------------------------------------------- Pack idblock + FIT + 8MB UEFI + 64MB SD image
echo "== Packing UEFI FIT & SD boot image ($PLAT_DIR, $TARGET)"
MACHINE_TYPE=$(uname -m)
[ "$MACHINE_TYPE" = "arm64" ] && MACHINE_TYPE=aarch64
[ "$MACHINE_TYPE" = "amd64" ] && MACHINE_TYPE=x86_64
MKIMAGE="$UPSTREAM/misc/tools/$MACHINE_TYPE/mkimage"

WORK="$BUILD_ROOT/pack"
rm -rf "$WORK"
mkdir -p "$WORK"

# 1) idblock.bin (DDR init + SPL v1.12 patched for Fydetab Duo inverted SDMMC_DET)
#    Fydetab Duo's microSD card tray has an inverted SDMMC_DET switch (GPIO0_A4):
#    when fully closed, upstream rk3588_spl_v1.12.bin reads cd-gpios and prints
#    "MMC: no card present", skipping the SD FIT image. Removing `cd-gpios` from
#    /mmc@fe2c0000 in SPL's appended FDT makes rockchip_dwmmc_get_cd() return
#    -ENOENT (non-zero), which both SPL callers (0x4bc & 0x14e08) treat as present,
#    allowing a fully-inserted, flush SD tray to boot UEFI cleanly!
python3 - "$UPSTREAM/misc/rk3588_spl_v1.12.bin" "$WORK/rk3588_spl_v1.12_fydetab.bin" <<'PYEOF'
import sys, struct, subprocess, tempfile, os
src, dst = sys.argv[1], sys.argv[2]
data = open(src, "rb").read()
off = data.find(b"\xd0\x0d\xfe\xed")
assert off > 0, "FDT magic not found in SPL"
_, totalsize = struct.unpack(">II", data[off:off+8])
assert off + totalsize == len(data), f"Unexpected trailing bytes after SPL FDT: {off}+{totalsize} != {len(data)}"
with tempfile.TemporaryDirectory() as td:
    in_dtb = os.path.join(td, "in.dtb")
    dts = os.path.join(td, "spl.dts")
    out_dtb = os.path.join(td, "out.dtb")
    open(in_dtb, "wb").write(data[off:])
    subprocess.run(["dtc", "-q", "-I", "dtb", "-O", "dts", "-o", dts, in_dtb], check=True)
    txt = open(dts, "r").read()
    lines = txt.splitlines(True)
    out_lines = []
    removed = 0
    in_sdmmc = False
    for ln in lines:
        if "mmc@fe2c0000" in ln and "{" in ln:
            in_sdmmc = True
        elif in_sdmmc and ln.strip() == "};":
            in_sdmmc = False
        if in_sdmmc and "cd-gpios" in ln:
            removed += 1
            continue
        out_lines.append(ln)
    assert removed == 1, f"Expected to remove 1 cd-gpios in mmc@fe2c0000, removed {removed}"
    open(dts, "w").write("".join(out_lines))
    subprocess.run(["dtc", "-q", "-I", "dts", "-O", "dtb", "-o", out_dtb, dts], check=True)
    new_fdt = open(out_dtb, "rb").read()
    assert len(new_fdt) <= totalsize, f"Patched FDT grew ({len(new_fdt)} > {totalsize})"
    # Pad to original size so SPL binary size is unchanged
    new_fdt_padded = new_fdt + b"\x00" * (totalsize - len(new_fdt))
    open(dst, "wb").write(data[:off] + new_fdt_padded)
    print(f"Patched SPL FDT @ {hex(off)}: removed cd-gpios ({totalsize} -> {len(new_fdt)} bytes, padded to {totalsize})")
PYEOF

DDRBIN_RKBIN=$(grep '^FlashData' "$UPSTREAM/misc/rkbin/RKBOOT/RK3588MINIALL.ini" | cut -d = -f 2-)
"$MKIMAGE" -n rk3588 -T rksd \
  -d "$UPSTREAM/misc/rkbin/${DDRBIN_RKBIN}:$WORK/rk3588_spl_v1.12_fydetab.bin" \
  "$WORK/idblock.bin"

# 2) FIT image (BL31 segments + OP-TEE + BL33_AP_UEFI.Fv)
cp "$FV_DIR/BL33_AP_UEFI.Fv" "$WORK/"
BL31=$(grep '^PATH=.*_bl31_' "$UPSTREAM/misc/rkbin/RKTRUST/RK3588TRUST.ini" | cut -d = -f 2-)
BL32=$(grep '^PATH=.*_bl32_' "$UPSTREAM/misc/rkbin/RKTRUST/RK3588TRUST.ini" | cut -d = -f 2-)
cp "$UPSTREAM/misc/rkbin/$BL32" "$WORK/bl32.bin"
cp "$UPSTREAM/misc/rk3588_spl.dtb" "$WORK/unixnu.dtb"

(cd "$WORK" && python3 "$UPSTREAM/misc/extractbl31.py" "$UPSTREAM/misc/rkbin/$BL31")

ATF_NODES="$WORK/atf_nodes.its"
ATF_LOADABLES=""
ATF_INDEX=0
for seg in $(cd "$WORK" && ls bl31_0x*.bin 2>/dev/null | sort); do
  addr="${seg#bl31_}"; addr="${addr%.bin}"
  ATF_INDEX=$((ATF_INDEX + 1))
  cat >> "$ATF_NODES" <<EOF
		atf-${ATF_INDEX} {
			description = "ARM Trusted Firmware";
			data = /incbin/("./${seg}");
			type = "firmware";
			arch = "arm64";
			os = "arm-trusted-firmware";
			compression = "none";
			load = <${addr}>;
			hash { algo = "sha256"; };
		};
EOF
  [ "$ATF_INDEX" -gt 1 ] && ATF_LOADABLES="${ATF_LOADABLES}\"atf-${ATF_INDEX}\", "
done
[ "$ATF_INDEX" -gt 0 ] || { echo "error: no BL31 segments extracted from $BL31" >&2; exit 1; }

sed -e "s,@DEVICE@,unixnu,g" \
    -e "s|@ATF_LOADABLES@|${ATF_LOADABLES}|" \
    -e "/@ATF_IMAGES@/r ${ATF_NODES}" \
    -e "/@ATF_IMAGES@/d" \
    "$UPSTREAM/misc/uefi_rk3588.its" > "$WORK/rk3588_unixnu_EFI.its"
rm -f "$ATF_NODES"

(cd "$WORK" && "$MKIMAGE" -f rk3588_unixnu_EFI.its -E unixnu_EFI.itb)

# 3) Standard 8MB UEFI firmware blob (exact edk2-rk3588 layout)
IMG8="$WORK/fydetabduo-uefi-8mb.img"
cp "$FV_DIR/NOR_FLASH_IMAGE.fd" "$IMG8"
dd if="$UPSTREAM/misc/rk3588_spi_nor_gpt.img" of="$IMG8" conv=notrunc status=none
dd if="$WORK/idblock.bin" of="$IMG8" bs=1K seek=32 conv=notrunc status=none
dd if="$WORK/unixnu_EFI.itb" of="$IMG8" bs=1K seek=1024 conv=notrunc status=none

cp "$IMG8" "$OUT/fydetabduo-uefi-8mb.img"
cp "$FV_DIR/BL33_AP_UEFI.Fv" "$OUT/BL33_AP_UEFI${IMG_TAG}.Fv"
cp "$WORK/unixnu_EFI.itb" "$OUT/unixnu${IMG_TAG}_EFI.itb"
cp "$WORK/idblock.bin" "$OUT/idblock.bin"

for m in UniXNU UniXNUDxe DarwinBoot UniXNUMemMapDxe; do
  found=$(find "$BUILD_ROOT/Build/$PLAT_DIR/${TARGET}_CLANGDWARF" -name "$m.efi" | head -1)
  [ -n "$found" ] && cp "$found" "$OUT/$m.efi"
done

# 4) Ready-to-flash 64 MiB Phase 1 microSD image:
#    - LBA 64..2047      : raw idblock.bin (outside partitions, BootROM loads @ 0x8000)
#    - Part 1 'uboot'    : LBA 2048..18431   (8 MiB @ 0x100000, FIT image)
#    - Part 2 'ESP'      : LBA 20480..126975 (52 MiB FAT32 EFI System Partition with \EFI\UniXNU\unixnu.toml)
#    Writing this 64 MiB image to the start of the 256 GB microSD card + running `sgdisk -e`
#    leaves the remaining ~238 GiB free for Phase 2 iPadOS userdata!
SDIMG="$OUT/fydetabduo-sd-phase1.img"
rm -f "$SDIMG"
truncate -s 64M "$SDIMG"

sgdisk --clear \
  --new=1:2048:18431 --change-name=1:uboot --typecode=1:8300 \
  --new=2:20480:126975 --change-name=2:ESP --typecode=2:ef00 \
  "$SDIMG" >/dev/null

# Write idblock @ LBA 64 (32 KiB), FIT @ LBA 2048 (1 MiB), and NV_VARIABLE_STORE @ LBA 15872 (0x7C0000, 192 KiB)
# uefi_rk3588.its loads nvdata from FIT+0x6C0000 = 0x7C0000!
dd if="$WORK/idblock.bin" of="$SDIMG" bs=512 seek=64 conv=notrunc status=none
dd if="$WORK/unixnu_EFI.itb" of="$SDIMG" bs=512 seek=2048 conv=notrunc status=none
dd if="$FV_DIR/NOR_FLASH_IMAGE.fd" of="$SDIMG" bs=512 skip=15872 seek=15872 count=384 conv=notrunc status=none

# Build 52 MiB FAT32 ESP image and populate \EFI\UniXNU\unixnu.toml
ESPIMG="$WORK/esp.fat32"
rm -f "$ESPIMG"
truncate -s $(( (126975 - 20480 + 1) * 512 )) "$ESPIMG"
mkfs.vfat -F 32 -n "UNIXNU_ESP" "$ESPIMG" >/dev/null
mmd -i "$ESPIMG" ::/EFI ::/EFI/UniXNU
mcopy -i "$ESPIMG" "$HERE/esp/unixnu.toml" ::/EFI/UniXNU/unixnu.toml
dd if="$ESPIMG" of="$SDIMG" bs=512 seek=20480 conv=notrunc status=none

echo ""
echo "== Build & Pack COMPLETE =="
ls -lh "$OUT"
echo "--- SD image GPT ---"
sgdisk -p "$SDIMG"
echo "--- ESP contents ---"
mdir -i "$ESPIMG" ::/EFI/UniXNU
