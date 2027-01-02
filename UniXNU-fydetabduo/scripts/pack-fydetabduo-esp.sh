#!/bin/bash
# Hard-gated ESP payload packager for Fydetab Duo iPadOS (Stage 3B).
# Prevents incomplete ESP builds (missing trustcache / dataramdisk / gpuaddon / ADT buttons / cmdline overflow).
set -euo pipefail

DEVICE="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
WS="$(cd "$DEVICE/.." && pwd)"
UNIXNU="${UNIXNU:-$WS/refs/UniXNU}"
OUT_ROOT="${UNIXNU_OUT:-/Volumes/UnixnuWork/out}"
IPSW="${UNIXNU_IPSW:-/Volumes/XW-Data/fydetab-unixnu/ipsw/iPad_Pro_HFR_17.7.11_21H461_Restore.ipsw}"
BT_OUT="${FYDETAB_BT_OUT:-/Volumes/UnixnuWork/bluetooth-out}"
TRUST_CACHE="${UNIXNU_TRUST_CACHE:-$BT_OUT/owner.bundle}"
DATA_RAMDISK="${UNIXNU_DATA_RAMDISK:-/Volumes/XW-Data/fydetab-unixnu/artifacts/owner-data-32768.dbr}"
GPU_ADDON="${UNIXNU_GPU_ADDON:-$BT_OUT/board.addon}"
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
python3 - "$PAYLOAD_IMG" "$PAYLOAD_JSON" "$KERNEL_MACHO" "$TRUST_CACHE" "$DATA_RAMDISK" "$GPU_ADDON" "$DEFAULT_ENTRY" "$DEVICE/board.toml" <<'PY'
import hashlib, json, os, re, shutil, struct, subprocess, sys, tempfile, tomllib

payload_img, payload_json, kernel_macho, trust_cache, data_ramdisk, gpu_addon, want_default, board_path = sys.argv[1:]
with open(board_path, "rb") as board_file:
    payload = tomllib.load(board_file)["payload"]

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

# The mode-2 menu requires the board bootstrap, its matching owner entry,
# and an H4-capable kernel. A previous ROM-only kernel must never pass.
from pathlib import Path
import runpy
scripts = Path(board_path).parent / "scripts"
bt = runpy.run_path(str(scripts / "build-bluetooth-bootstrap.py"))
owner = runpy.run_path(str(scripts / "make-owner-trust-bundle.py"))
entries = dict(bt["AUDIO"]["iter_ngpuadd2"](Path(gpu_addon)))
if [n for n in addon_names if n.startswith("bluetooth/")] != [bt["BOOT"]] or len(entries) != acount:
    raise SystemExit("FATAL [Gate 1b]: missing or unexpected Bluetooth overlay entry")
bundle = Path(trust_cache).read_bytes()
if not owner["valid_like_loader"](bundle) or sha256(trust_cache) not in payload["trust_cache_sha256"]:
    raise SystemExit("FATAL [Gate 1b]: invalid owner bundle")
start = struct.unpack_from("<I", bundle, 4)[0]
count = struct.unpack_from("<I", bundle, start + 20)[0]
hashes = {bundle[i:i+20] for i in range(start + 24, start + 24 + count * 24, 24)}
with tempfile.TemporaryDirectory() as tmp:
    for name in (*bt["BINS"], bt["BOOT"]):
        exe = Path(tmp) / Path(name).name
        exe.write_bytes(bt["extract"](entries[name]))
        if owner["extract_cdhash"](exe) not in hashes:
            raise SystemExit(f"FATAL [Gate 1b]: owner entry missing for {name}")
    audio_out = Path(os.environ.get("FYDETAB_AUDIO_OUT", "/Volumes/UnixnuWork/audio-out")) / "Evb10Audio.driver/Evb10Audio"
    if audio_out.is_file():
        bundled_audio = bt["extract"](entries["audio/Evb10Audio.driver/Evb10Audio"])
        if hashlib.sha256(bundled_audio).hexdigest() != sha256(str(audio_out)):
            raise SystemExit(f"FATAL [Gate 1b]: bundled Evb10Audio disagrees with {audio_out}")
kernel = Path(kernel_macho).read_bytes()
if any(marker not in kernel for marker in (b"fydetab-bt: UART9 H4 ready", b"com.apple.uart.sk.bluetooth",
                                          b"fydetab-bt: bootstrap overlay", b"fydetab_bt_boot",
                                          b"fydetab-bt: vmm-present hidden", b"fydetab-bt: inquiry session=",
                                          b"txLost=%u upMs=%llu",
                                          b"live_msr=%d", b"off_ms=%u", b"fydetab-bt: link session=")):
    raise SystemExit("FATAL [Gate 1b]: stale Bluetooth kernel")
print("  [PASS Gate 1b] UART9 + bootstrap + vmm-hide, 4 owner entries verified")
if any(marker not in kernel for marker in (b"fydetab-venc: AVE2 ready", b"AppleAVE2Driver",
                                          b"videocodecd,mediaserverd,replayd",
                                          b"fydetab-venc: frame=", b"fydetab-venc: job failed",
                                          b"fydetab: capture-exit ", b"fydetab: capture-stack ",
                                          b"fydetab: cpu-burn ", b"fydetab: playback-kill ",
                                          b"fydetab: photo proc=", b"op=exec kind=none", b"op=%s kind=%s err=%d",
                                          b"fydetab: profile bt=%u trace=%u venc=%u")):
    raise SystemExit("FATAL [Gate 1b]: missing RKVENC0, AVE2 service/grant or capture diagnostics")
if any(marker in kernel for marker in (b"rk3588-venc: ave2:   fake frame", b"rk3588-venc: core self-test")):
    raise SystemExit("FATAL [Gate 1b]: unexpected encoder test code")
if not runpy.run_path(str(scripts / "build-fydetabduo-venc.py"))["verify_surface"](kernel):
    raise SystemExit("FATAL [Gate 1b]: 21H461 IOSurface creator ABI mismatch")
print("  [PASS Gate 1b] RKVENC0 + AVE2 live encoder, IOSurface creator verified")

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
    for token in (b"fyde,fydetab-duo", b"thin-bezel", b"buttons", b"home-button-type", b"wlan", b"brcm,bcm4329-fmac"):
        if token not in adt_raw:
            raise SystemExit(f"FATAL [Gate 3]: missing required ADT token {token!r} in kernel.macho.adt")
    # Verify Apple DT property home-button-type (32-byte padded name + u32 len=4 + u32 val=2)
    pat = b"home-button-type" + b"\x00" * (32 - len("home-button-type")) + struct.pack("<II", 4, 2)
    if pat not in adt_raw:
        raise SystemExit("FATAL [Gate 3]: ADT property home-button-type != u32(2)")
    if b"brcm,bcm4362a2" not in adt_raw:
        raise SystemExit("FATAL [Gate 3]: missing AP6275P Bluetooth controller")
    for key, value in ((b"transport-encoding", 1), (b"transport-speed", 1500000)):
        if struct.pack("<32sII", key, 4, value) not in adt_raw:
            raise SystemExit(f"FATAL [Gate 3]: wrong Bluetooth {key!r}")
    # DarwinBoot fills these eight descriptor slots only after ExitBootServices.
    # Its kept table marks the low-memory USB/SD and live encoder DMA windows.
    outside = struct.pack("<32sI", b"darwinboot-memory-outside", 128) + bytes(128)
    kept = struct.pack("<32sIQQQQ", b"darwinboot-memory-outside-kept", 32,
                       0x62000000, 0x200000, 0x6a000000, 0x3000000)
    if adt_raw.count(outside) != 1 or adt_raw.count(kept) != 1:
        raise SystemExit("FATAL [Gate 3]: missing or invalid DarwinBoot DMA ranges")
    print("  [PASS Gate 3] DarwinBoot outside table and two kept DMA windows")
    # MobileGestalt hall-effect-sensor -> backboardd BKSmartCoverHIDEventProcessor (lid close locks and blanks the display)
    pat = b"function-button_halleffect" + b"\x00" * (32 - len("function-button_halleffect")) + struct.pack("<II", 4, 1)
    if pat not in adt_raw:
        raise SystemExit("FATAL [Gate 3]: ADT property buttons/function-button_halleffect != u32(1)")
    # Validate the entire table, including order and terminating NULs.
    fixups = payload["text_fixups"]
    table = b"".join(row.encode("ascii") + b"\0" for row in fixups)
    prop = struct.pack("<32sI", b"text-fixups", len(table)) + table
    if not 0 < len(fixups) <= 32 or prop not in adt_raw:
        raise SystemExit("FATAL [Gate 3]: missing, oversized or mismatched ADT text-fixups")
    # The 21H461 branch, the disabled preference, and the four width-check
    # slices are one unit. Never publish a partial or mixed revision.
    guard_offsets = {"348d4cc", "348d4d4", "348d4e4", "348d4f4", "348d504", "3703094"}
    guard = sorted(row for row in fixups if row.startswith("dyld_shared_cache_arm64.03,")
                   and row.split(",")[1] in guard_offsets)
    if hashlib.sha256(b"\0".join(row.encode() for row in guard)).hexdigest() != (
            "3dead25264bb9d19bbb32ea896195bfcdc35062e7ec034a5baeb0b8a6fc5760c"):
        raise SystemExit("FATAL [Gate 3]: inconsistent Wildcat width fixups for 21H461")
    qc_want = [
        "dyld_shared_cache_arm64.03,271f7e4,08456839,28008052",
        "dyld_shared_cache_arm64.03,2930090,08456839,28008052",
        "dyld_shared_cache_arm64.03,2939f40,16008052,1f2003d5",
        "dyld_shared_cache_arm64.03,2939f84,08456839,28008052",
    ]
    qc_got = sorted(row for row in fixups if row.startswith("dyld_shared_cache_arm64.03,")
                    and row.split(",")[1] in {"271f7e4", "2930090", "2939f40", "2939f84"})
    if qc_got != qc_want:
        raise SystemExit(f"FATAL [Gate 3]: inconsistent QuartzCore GPU clone fixups: {qc_got!r}")
    mt_want = [
        "dyld_shared_cache_arm64.07,37edc54,22008052,82008052",
        "dyld_shared_cache_arm64.07,39d4e4c,ff5b00f9,ffbb00b9",
    ]
    mt_got = sorted(row for row in fixups if row.startswith("dyld_shared_cache_arm64.07,")
                    and row.split(",")[1] in {"37edc54", "39d4e4c"})
    if mt_got != mt_want:
        raise SystemExit(f"FATAL [Gate 3]: inconsistent MediaToolbox PartialSampleTable fixups: {mt_got!r}")
    print(f"  [PASS Gate 3] ADT text-fixups match board.toml ({len(fixups)} records)")
    seed_magic = open(data_ramdisk, "rb").read(8)
    if seed_magic == b"DBRDISK1":
        if b"PackedRAMDisk" not in adt_raw:
            raise SystemExit("FATAL [Gate 3]: DBRDISK1 data seed requires packed_data_ramdisk=true (PackedRAMDisk missing from ADT)")
    else:
        if b"PackedRAMDisk" in adt_raw:
            raise SystemExit("FATAL [Gate 3]: raw data seed cannot use packed_data_ramdisk=true (PackedRAMDisk present in ADT)")
print("  [PASS Gate 3] kernel.macho.adt verified: fyde,fydetab-duo + thin-bezel + buttons/home-button-type=2 + function-button_halleffect=1 + wlan + " +
      ("PackedRAMDisk" if seed_magic == b"DBRDISK1" else "RAMDisk"))

# Gate 4: Every unixnu.toml entry must have len(args) < 1000 bytes and default entry must exist
base_len = len(" ".join(payload["kernel_args"]).encode("utf-8"))
if base_len >= 880:
    raise SystemExit(f"FATAL [Gate 4]: board.toml kernel_args length {base_len} >= 880 bytes")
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
parsed_toml = tomllib.loads(toml_text)
checker = runpy.run_path(os.path.join(os.path.dirname(board_path), "scripts", "patch-fydetab-toml.py"))
cmdline_bytes = runpy.run_path(os.path.join(os.path.dirname(board_path), "scripts", "merge-dualboot-esp.py"))["max_cmdline_bytes"]
try:
    checker["check_diagnostics"](parsed_toml)
    max_len = max(cmdline_bytes(e) for e in parsed_toml["entry"])
except ValueError as error:
    raise SystemExit(f"FATAL [Gate 4]: {error}")
ui_cfg = parsed_toml.get("ui") or {}
if ui_cfg.get("theme") != "oc-like" or ui_cfg.get("layout") != "auto" or ui_cfg.get("scale") != 5 or ui_cfg.get("logo") is not True:
    raise SystemExit(f"FATAL [Gate 4]: unixnu.toml missing expected [ui] oc-like scale=5 config: {ui_cfg!r}")
print(f"  [PASS Gate 4] unixnu.toml verified: entries={ids}, default={want_default}, ui=oc-like@5, max_args={max_len}/999 bytes")
print(f"  [PAYLOAD SHA256] {sha256(payload_img)}  {payload_img}")
PY

if [ "$PUBLISH" = "1" ]; then
  # Keep unspecified outputs beside the first explicit target. A staging
  # build must never fall back to the live ESP for just the merged image.
  target="${PUBLISH_ESP_3B:-${PUBLISH_ESP_P2:-${PUBLISH_ESP_DUALBOOT:-}}}"
  pub_dir=/Volumes/XW-Data/fydetab-unixnu/images
  if [ -n "$target" ]; then pub_dir="$(dirname "$target")"; fi
  PUB_3B="${PUBLISH_ESP_3B:-$pub_dir/esp-phase3b.img}"
  PUB_P2="${PUBLISH_ESP_P2:-$pub_dir/esp-phase2.img}"
  PUB_DUAL="${PUBLISH_ESP_DUALBOOT:-$pub_dir/esp-dualboot.img}"
  python3 - "$PUB_3B" "$PUB_P2" "$PUB_DUAL" <<'PY'
from pathlib import Path
import sys
single, alias, dual = (Path(p).resolve() for p in sys.argv[1:])
if dual in (single, alias):
    sys.exit("FATAL: dual-boot output would overwrite an iPadOS ESP")
PY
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
  MACOS_DB_DIR="${MACOS_DUALBOOT_DIR:-/Volumes/XW-Data/fydetab-macos/artifacts/dualboot-macos27}"
  if [ -f "$MACOS_DB_DIR/dualboot-entries.toml" ] && [ -f "$DEVICE/scripts/merge-dualboot-esp.py" ]; then
    echo "== Refreshing unified dual-boot ESP (iPadOS 17.7.11 + macOS 27.3)"
    python3 "$DEVICE/scripts/merge-dualboot-esp.py" --ipados-esp "$PUB_3B" --macos-dir "$MACOS_DB_DIR" --output "$PUB_DUAL"
  fi
fi
