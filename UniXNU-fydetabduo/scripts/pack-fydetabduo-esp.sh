#!/bin/bash
# Hard-gated ESP payload packager for Fydetab Duo iPadOS (Stage 3B).
# Prevents incomplete ESP builds (missing trustcache / dataramdisk / gpuaddon / ADT buttons / cmdline overflow).
set -euo pipefail

DEVICE="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
WS="$(cd "$DEVICE/.." && pwd)"
UNIXNU="${UNIXNU:-$WS/refs/UniXNU}"
OUT_ROOT="${UNIXNU_OUT:-/Volumes/UnixnuWork/out}"
IPSW="${UNIXNU_IPSW:-/Volumes/XW-Data/fydetab-unixnu/ipsw/iPad_Pro_HFR_17.7.11_21H461_Restore.ipsw}"
TRUST_CACHE="${UNIXNU_TRUST_CACHE:-/Volumes/XW-Data/fydetab-unixnu/artifacts/owner-mali-trust.bundle}"
DATA_RAMDISK="${UNIXNU_DATA_RAMDISK:-/Volumes/XW-Data/fydetab-unixnu/artifacts/owner-data-2048.trim.img}"
GPU_ADDON="${UNIXNU_GPU_ADDON:-/Volumes/UnixnuWork/malimetal/plugin-out/NativeMaliMetal.addon}"
UNIQUE_CHIP_ID="${UNIXNU_UNIQUE_CHIP_ID:-0xF1DE7AB035880001}"
DEFAULT_ENTRY="${DEFAULT_ENTRY:-xnu-gui-log}"
BOOT_TIMEOUT="${BOOT_TIMEOUT:-8}"
PUBLISH=0

for arg in "$@"; do
  case "$arg" in
    --publish) PUBLISH=1 ;;
    -h|--help)
      echo "usage: $0 [--publish]"
      exit 0
      ;;
    *)
      echo "error: unknown argument: $arg" >&2
      exit 2
      ;;
  esac
done

OUT_B="$OUT_ROOT/fydetabduo/ipados-17.7.11-21H461/fydetabduo_display"
KERNEL_MACHO="$OUT_B/kernel/kernel.macho"
PAYLOAD_IMG="$OUT_B/payload/payload.img"
PAYLOAD_JSON="$OUT_B/payload/payload.json"
DTS_FILE="$DEVICE/dts/fydetabduo.dts"

# ---- Pre-flight input verification ----
for req in "$IPSW" "$KERNEL_MACHO" "$TRUST_CACHE" "$DATA_RAMDISK" "$GPU_ADDON" "$DTS_FILE"; do
  if [ ! -s "$req" ]; then
    echo "FATAL: required input missing or empty: $req" >&2
    exit 1
  fi
done

# Zero-Brick eMMC redline check before packaging
if ! grep -Eq '&emmc[[:space:]]*\{[[:space:]]*status[[:space:]]*=[[:space:]]*"disabled";' "$DTS_FILE"; then
  echo "FATAL: Zero-Brick eMMC redline violated in $DTS_FILE!" >&2
  exit 1
fi

echo "== [1/3] Building payload.img (with trustcache + dataramdisk + gpuaddon + unique-chip-id)"
(
  cd "$UNIXNU"
  ./unixnu build payload \
    -D "$DEVICE" \
    --out "$OUT_ROOT" \
    --ipsw "$IPSW" \
    --owner-trust-cache "$TRUST_CACHE" \
    --data-ramdisk "$DATA_RAMDISK" \
    --gpu-addon "$GPU_ADDON" \
    --unique-chip-id "$UNIQUE_CHIP_ID"
)

echo "== [2/3] Patching unixnu.toml boot variants (default=$DEFAULT_ENTRY timeout=${BOOT_TIMEOUT}s)"
python3 "$DEVICE/scripts/patch-fydetab-toml.py" "$PAYLOAD_IMG" --default "$DEFAULT_ENTRY" --timeout "$BOOT_TIMEOUT"

echo "== [3/3] Running 4-Gate Hard Verification on $PAYLOAD_IMG"
python3 - "$PAYLOAD_IMG" "$PAYLOAD_JSON" "$KERNEL_MACHO" "$TRUST_CACHE" "$DATA_RAMDISK" "$GPU_ADDON" "$DEFAULT_ENTRY" <<'PY'
import hashlib, json, os, re, shutil, struct, subprocess, sys, tempfile

payload_img, payload_json, kernel_macho, trust_cache, data_ramdisk, gpu_addon, want_default = sys.argv[1:8]

def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()

def run_mtool(tool, *args):
    exe = shutil.which(tool)
    if not exe:
        raise SystemExit(f"FATAL: mtools '{tool}' not found on PATH")
    return subprocess.run([exe, *args], check=True, capture_output=True)

# Gate 1: All 5 payload files must exist and be non-empty inside FAT32 ESP
mdir_out = run_mtool("mdir", "-i", payload_img, "::/EFI/UniXNU/Payloads/").stdout.decode("utf-8", "replace")
required_files = [
    "kernel.macho",
    "kernel.macho.adt",
    "kernel.macho.gpuaddon",
    "kernel.macho.trustcache",
    "scratch-data.img",
]
present = {}
for line in mdir_out.splitlines():
    # Match long filename column from mdir output
    for req in required_files:
        if line.rstrip().endswith(req):
            m = re.search(r"\s(\d[\d\s]*)\s+\d{4}-\d{2}-\d{2}\s", line)
            size = int(m.group(1).replace(" ", "")) if m else -1
            present[req] = size

missing = [f for f in required_files if f not in present or present[f] <= 0]
if missing:
    print(mdir_out, file=sys.stderr)
    raise SystemExit(f"FATAL [Gate 1]: missing/empty files in ESP ::/EFI/UniXNU/Payloads/: {missing}")
print("  [PASS Gate 1] FAT32 Payloads:", ", ".join(f"{k}={present[k]}B" for k in required_files))

# Gate 1b: Validate NGPUADD2 structure and ensure Evb10Audio.driver is bundled when evb10-audio-hal=1 is configured
addon_raw = open(gpu_addon, "rb").read()
if len(addon_raw) < 24 or addon_raw[:8] != b"NGPUADD2":
    raise SystemExit("FATAL [Gate 1b]: gpu_addon is not a valid NGPUADD2 archive")
acount, _, atotal = struct.unpack_from("<IIQ", addon_raw, 8)
if atotal != len(addon_raw):
    raise SystemExit(f"FATAL [Gate 1b]: NGPUADD2 length mismatch {atotal} != {len(addon_raw)}")
addon_names = []
at = 24
for _ in range(acount):
    nlen, _, _, packed = struct.unpack_from("<IIQQ", addon_raw, at)
    at += 24
    addon_names.append(addon_raw[at : at + nlen - 1].decode("utf-8", "replace"))
    at += ((nlen + 7) & ~7) + ((packed + 7) & ~7)
if "addons/NativeMaliMetal.bundle/NativeMaliMetal" not in addon_names:
    raise SystemExit(f"FATAL [Gate 1b]: NativeMaliMetal missing from NGPUADD2 ({addon_names})")
print(f"  [PASS Gate 1b] NGPUADD2 entries ({len(addon_names)}): {', '.join(addon_names)}")

# Gate 2: payload.json must have non-null cryptographic SHA-256 matches for all artifacts
with open(payload_json, "r") as f:
    meta = json.load(f)

expected = {
    "kernel_sha256": sha256(kernel_macho),
    "payload_kernel_sha256": sha256(kernel_macho),
    "trust_cache_sha256": sha256(trust_cache),
    "data_ramdisk_sha256": sha256(data_ramdisk),
    "gpu_addon_sha256": sha256(gpu_addon),
}
for k, exp in expected.items():
    got = meta.get(k)
    if not got or got != exp:
        raise SystemExit(f"FATAL [Gate 2]: payload.json '{k}' mismatch: got={got!r} expected={exp!r}")
print("  [PASS Gate 2] payload.json SHA-256 verified for kernel, trustcache, dataramdisk, gpuaddon")

# Gate 3: ADT sanity (must carry fydetab-duo model, thin-bezel, and buttons/home-button-type=2)
with tempfile.TemporaryDirectory() as td:
    adt_path = os.path.join(td, "kernel.macho.adt")
    run_mtool("mcopy", "-i", payload_img, "::/EFI/UniXNU/Payloads/kernel.macho.adt", adt_path)
    adt_raw = open(adt_path, "rb").read()
    for token in (b"fyde,fydetab-duo", b"thin-bezel", b"buttons", b"home-button-type"):
        if token not in adt_raw:
            raise SystemExit(f"FATAL [Gate 3]: missing required ADT token {token!r} in kernel.macho.adt")
    # Verify Apple DT property home-button-type (32-byte padded name + u32 len=4 + u32 val=2)
    pat = b"home-button-type" + b"\x00" * (32 - len("home-button-type")) + struct.pack("<II", 4, 2)
    if pat not in adt_raw:
        raise SystemExit("FATAL [Gate 3]: ADT property home-button-type != u32(2)")
print("  [PASS Gate 3] kernel.macho.adt verified: fyde,fydetab-duo + thin-bezel + buttons/home-button-type=2")

# Gate 4: Every unixnu.toml entry must have len(args) < 1000 bytes and default entry must exist
toml_text = run_mtool("mtype", "-i", payload_img, "::/EFI/UniXNU/unixnu.toml").stdout.decode("utf-8")
m_def = re.search(r'(?m)^default\s*=\s*"([^"]+)"', toml_text)
if not m_def or m_def.group(1) != want_default:
    raise SystemExit(f"FATAL [Gate 4]: unixnu.toml default mismatch: got={m_def.group(1) if m_def else None!r} expected={want_default!r}")
blocks = re.split(r"(?m)^(?=\[\[entry\]\])", toml_text)[1:]
ids = []
max_len = 0
for b in blocks:
    eid = re.search(r'(?m)^id\s*=\s*"([^"]+)"', b).group(1)
    ids.append(eid)
    m_args = re.search(r'(?m)^args\s*=\s*"([^"]*)"', b)
    if m_args:
        args = m_args.group(1)
        n = len(args.encode("utf-8"))
        if n > max_len:
            max_len = n
        if n >= 1000:
            raise SystemExit(f"FATAL [Gate 4]: entry '{eid}' args length {n} >= 1000 bytes!")
    elif eid.startswith("xnu"):
        raise SystemExit(f"FATAL [Gate 4]: XNU entry '{eid}' missing args!")
    if eid.startswith("xnu"):
        for must_ref in ('path = "Payloads/kernel.macho"', 'initrd = "Payloads/scratch-data.img"'):
            if must_ref not in b:
                raise SystemExit(f"FATAL [Gate 4]: XNU entry '{eid}' missing {must_ref}!")
if want_default not in ids:
    raise SystemExit(f"FATAL [Gate 4]: default entry '{want_default}' not in {ids}")
if "evb10-audio-hal=1" in toml_text:
    for req_audio in ("audio/Evb10Audio.driver/Evb10Audio", "audio/Evb10Audio.driver/Info.plist"):
        if req_audio not in addon_names:
            raise SystemExit(f"FATAL [Gate 4]: unixnu.toml enables evb10-audio-hal=1 but {req_audio} is missing from NGPUADD2!")
print(f"  [PASS Gate 4] unixnu.toml verified: entries={ids}, default={want_default}, max_args={max_len}/999 bytes")
print(f"  [PAYLOAD SHA256] {sha256(payload_img)}  {payload_img}")
PY

if [ "$PUBLISH" = "1" ]; then
  PUB_3B="${PUBLISH_ESP_3B:-/Volumes/XW-Data/fydetab-unixnu/images/esp-phase3b.img}"
  PUB_P2="${PUBLISH_ESP_P2:-/Volumes/XW-Data/fydetab-unixnu/images/esp-phase2.img}"
  SRC_SHA="$(shasum -a 256 "$PAYLOAD_IMG" | awk '{print $1}')"
  echo "== Publishing verified ESP to $PUB_3B and $PUB_P2"
  cp -f "$PAYLOAD_IMG" "$PUB_3B"
  cp -f "$PAYLOAD_IMG" "$PUB_P2"
  for dst in "$PUB_3B" "$PUB_P2"; do
    DST_SHA="$(shasum -a 256 "$dst" | awk '{print $1}')"
    if [ "$DST_SHA" != "$SRC_SHA" ]; then
      echo "FATAL: post-copy SHA-256 mismatch on $dst ($DST_SHA != $SRC_SHA)" >&2
      exit 1
    fi
  done
  echo "  [PUBLISHED OK] SHA-256=$SRC_SHA"
fi
