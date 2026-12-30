#!/bin/bash
# Build the Fydetab Duo XNU kernel in the two passes required by NativeLegacyDisplay & NativeHidInput:
#   DISPLAY_BUILD=1 (default): Pass A (fydetabduo_defconfig, skipped if already built with IOMobileGraphicsFamily) -> Pass B (fydetabduo_display_defconfig)
#   DISPLAY_BUILD=0          : Pass A only (console + vc_mirror + Rk3588Sdmmc + FydetabUsb)
set -euo pipefail

DEVICE="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
WS="$(cd "$DEVICE/.." && pwd)"
UNIXNU="${UNIXNU:-$WS/refs/UniXNU}"
OUT_ROOT="${UNIXNU_OUT:-$WS/out}"
IPSW="${UNIXNU_IPSW:?Set UNIXNU_IPSW to iPad_Pro_HFR_17.7.11_21H461_Restore.ipsw}"
JOBS="${JOBS:-8}"
DISPLAY_BUILD="${DISPLAY_BUILD:-1}"

# The SoC builder checks a local copy against core/mpp.lock before use.
MPP_CACHE="$WS/.cache/mpp/9b56348cc61393c84662e6d6dd78feae67773a36"
if [ -z "${MPP:-}" ] && [ -d "$MPP_CACHE" ]; then
    export MPP="$MPP_CACHE"
fi

# Reject ';' inside inline assembly: Darwin Mach-O treats ';' as a comment delimiter.
semicolon='(__asm__|[^_[:alnum:]]asm)[[:space:]]*(volatile)?[[:space:]]*\([[:space:]]*"[^"]*;'
bad="$( { grep -nE "^\\+.*$semicolon" "$DEVICE"/patches/xnu/*.patch 2>/dev/null || true; \
          grep -nE "$semicolon" "$DEVICE"/package/*/*.cpp "$DEVICE"/package/*/*.h "$DEVICE"/package/*.c 2>/dev/null || true; } )"
if [ -n "$bad" ]; then
    echo "$bad" >&2
    echo "error: ';' inside inline assembly" >&2
    exit 1
fi

unixnu() {
    (cd "$UNIXNU" && ./unixnu "$@" -D "$DEVICE" --out "$OUT_ROOT" --ipsw "$IPSW")
}

OUT_A="$OUT_ROOT/fydetabduo/ipados-17.7.11-21H461/fydetabduo"
OUT_B="$OUT_ROOT/fydetabduo/ipados-17.7.11-21H461/fydetabduo_display"

build_pass() {
    local cfg="$1" out="$2"
    echo "== configure $cfg"
    unixnu defconfig "$cfg"
    # Reuse DriverKit / TrustCache / XNU source cache from Pass A when building Pass B
    if [ "$out" != "$OUT_A" ] && [ -d "$OUT_A/tree/.cache/xnu-work/iokit/DriverKit" ]; then
        export UNIXNU_LOCAL_DRIVERKIT="$OUT_A/tree/.cache/xnu-work/iokit/DriverKit"
        export UNIXNU_LOCAL_TRUSTCACHE="$OUT_A/tree/.cache/xnu-work/EXTERNAL_HEADERS/TrustCache"
        mkdir -p "$out/tree/.cache/sources" "$out/tree/.cache/firmware"
        cp -n "$OUT_A/tree/.cache/sources"/xnu-*.json "$out/tree/.cache/sources/" 2>/dev/null || true
    fi
    mkdir -p "$out/tree/.cache/firmware"
    # Never let a previous build silently supply a missing board patch.
    local hcd=BCM4362A2.hcd
    if [ -n "${FYDETAB_FW_DIR:-}" ]; then
        test -s "$FYDETAB_FW_DIR/$hcd" || { echo "Missing $hcd in FYDETAB_FW_DIR" >&2; exit 1; }
    elif [ -f "$DEVICE/.cache/firmware/$hcd" ]; then
        cp -f "$DEVICE/.cache/firmware/$hcd" "$out/tree/.cache/firmware/$hcd"
    else
        cp -f "$WS/.cache/firmware/$hcd" "$out/tree/.cache/firmware/$hcd"
    fi
    for fw in mali_csffw.bin fw_bcm43752a2_pcie_ag.bin nvram_AP6275P.txt nvram_ap6275p.txt clm_bcm43752a2_pcie_ag.blob join.txt; do
        if [ -f "$DEVICE/.cache/firmware/$fw" ]; then
            cp -f "$DEVICE/.cache/firmware/$fw" "$out/tree/.cache/firmware/$fw"
        elif [ -f "$WS/.cache/firmware/$fw" ]; then
            cp -f "$WS/.cache/firmware/$fw" "$out/tree/.cache/firmware/$fw"
        fi
    done
    # Force relink when force-loaded archives change
    rm -f "$out/tree/build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/mach.development.bcm2837.unstripped.noctf"
    echo "== build kernel ($cfg, JOBS=$JOBS)"
    unixnu build kernel -j "$JOBS"
}

if [ "$DISPLAY_BUILD" = "1" ]; then
    if [ ! -f "$OUT_A/kernel/kernel.json" ] || ! grep -q 'com.apple.iokit.IOMobileGraphicsFamily' "$OUT_A/kernel/kernel.json"; then
        build_pass fydetabduo_defconfig "$OUT_A"
    fi
    build_pass fydetabduo_display_defconfig "$OUT_B"
    FINAL="$OUT_B"
else
    build_pass fydetabduo_defconfig "$OUT_A"
    FINAL="$OUT_A"
fi

if [ -f "$FINAL/kernel/kernel.json" ] && [ -f "$FINAL/tree/scripts/bind-sdmmc-storage.py" ]; then
    python3 "$FINAL/tree/scripts/bind-sdmmc-storage.py" --verify-kernel "$FINAL/kernel/kernel.json"
fi
echo "kernel: $FINAL/kernel/kernel.macho"
