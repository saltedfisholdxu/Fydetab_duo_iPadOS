#!/bin/bash
# Link NativeMaliMetal.bundle, pack NGPUADD2 NativeMaliMetal.addon, build owner TrustCache bundle,
# update board.toml, and package Phase 3B 256 MiB ESP payload. Runs inside unixnu-build VM.
set -euo pipefail

export PATH="/opt/unixnu-linux/bin:/opt/unixnu-linux/llvm/bin:/opt/unixnu-linux/XcodeDefault.xctoolchain/usr/bin:/usr/bin:/bin"
MESA_BUILD=/Volumes/UnixnuWork/malimetal
MALIMETAL_ROOT=/Users/sftian/work/project/fydetab_duo_macOS/refs/Ken-u-MaliMetal
DEVICE=/Users/sftian/work/project/fydetab_duo_macOS/UniXNU-fydetabduo
UNIXNU=/Users/sftian/work/project/fydetab_duo_macOS/refs/UniXNU
MALI_DIR=$DEVICE/package/Mali
SDK=$MESA_BUILD/sdks/iPhoneOS16.5.sdk
LLVM20=$MESA_BUILD/llvm20-bin
ICD=$MESA_BUILD/build/mesa-ios/src/panfrost/vulkan/libvulkan_panfrost.dylib
BRIDGE=$MESA_BUILD/bridge-out/target/aarch64-apple-ios/release/libnative_metal_bridge.a
OUT=$MESA_BUILD/plugin-out
BUNDLE=$OUT/NativeMaliMetal.bundle

[ -f "$ICD" ] || { echo "ERROR: missing $ICD" >&2; exit 1; }
[ -f "$BRIDGE" ] || { echo "ERROR: missing $BRIDGE" >&2; exit 1; }

unset CCC_OVERRIDE_OPTIONS LLVM_CONFIG CLANG_BIN CC CXX
rm -rf "$OUT"
mkdir -p "$BUNDLE"

echo "=== [1/4] Linking NativeMaliMetal.bundle ==="
"$LLVM20/clang-20" -target arm64-apple-ios17.0 -isysroot "$SDK" -O2 -g0 -std=c++17 -fobjc-arc \
  -Wall -Wextra -Wno-deprecated-declarations -Wno-unused-parameter -Wno-unused-variable \
  -Wno-unused-function -Wno-unused-but-set-variable \
  -I"$MESA_BUILD/frontend" -I"$MALIMETAL_ROOT/metal-plugin/frontend" -I"$MALI_DIR" \
  -bundle -fuse-ld=lld -B"$LLVM20" -Wl,-adhoc_codesign -Wl,-dead_strip \
  -x objective-c++ \
    "$MALIMETAL_ROOT/metal-plugin/NativeMaliMetalPlugin.mm" \
    "$MESA_BUILD/frontend/NativeBridgeMetalFrontend.mm" \
  -x none "$BRIDGE" \
  -lobjc -lc++ \
  -framework Foundation -framework Metal -framework IOSurface \
  -framework ImageIO -framework CoreGraphics \
  -o "$BUNDLE/NativeMaliMetal"

cp -f "$ICD" "$BUNDLE/libvulkan_panfrost.dylib"
python3 - "$BUNDLE/Info.plist" <<'PY'
import plistlib, sys
open(sys.argv[1], 'wb').write(plistlib.dumps(dict(
    CFBundleIdentifier='io.github.ken-u.NativeMaliMetal',
    CFBundleExecutable='NativeMaliMetal',
    CFBundlePackageType='BNDL',
    CFBundleVersion='1',
    CFBundleShortVersionString='1',
    NSPrincipalClass='NativeMaliMetalDevice',
    MinimumOSVersion='17.0',
), fmt=plistlib.FMT_XML))
PY
ls -lh "$BUNDLE"

echo "=== [2/4] Packing NGPUADD2 NativeMaliMetal.addon ==="
python3 - "$BUNDLE" "$OUT/NativeMaliMetal.addon" <<'PY'
import struct, sys, zlib
from pathlib import Path
bundle = Path(sys.argv[1])
output = Path(sys.argv[2])
exe = ('NativeMaliMetal', 'libvulkan_panfrost.dylib')
pad = lambda d: d + bytes(-len(d) % 8)
files = []
for p in sorted(x for x in bundle.rglob('*') if x.is_file()):
    mode = 0o755 if p.name in exe else 0o644
    files.append(('addons/NativeMaliMetal.bundle/' + p.relative_to(bundle).as_posix(), mode, p.read_bytes()))
body = b''
for name, mode, data in files:
    enc = name.encode() + b'\0'
    packed = zlib.compress(data, 9)
    body += struct.pack('<IIQQ', len(enc), mode, len(data), len(packed)) + pad(enc) + pad(packed)
blob = b'NGPUADD2' + struct.pack('<IIQ', len(files), 0, 24 + len(body)) + body
output.write_bytes(blob)
for name, mode, data in files:
    print(f'{mode:o} {len(data):>10} {name}')
print(f'wrote {output}: {len(files)} files, {len(blob)} bytes')
PY
cp -f "$OUT/NativeMaliMetal.addon" "$OUT/NativeMaliMetal-only.addon"

AUDIO_EXE=/Volumes/UnixnuWork/audio-out/Evb10Audio.driver/Evb10Audio
AUDIO_ADDON=/Volumes/UnixnuWork/audio-out/audio.addon
TRUST_INPUTS=("$BUNDLE/NativeMaliMetal" "$BUNDLE/libvulkan_panfrost.dylib")
if [ -f "$AUDIO_ADDON" ] && [ -f "$AUDIO_EXE" ]; then
  echo "=== [2b/4] Merging Evb10Audio.driver addon into NativeMaliMetal.addon ==="
  python3 - "$OUT/NativeMaliMetal.addon" "$OUT/NativeMaliMetal-only.addon" "$AUDIO_ADDON" <<'PY'
import struct, sys
from pathlib import Path
seen, body = set(), b''
for p in sys.argv[2:]:
    data = Path(p).read_bytes()
    assert data[:8] == b'NGPUADD2'
    count, _, total = struct.unpack_from('<IIQ', data, 8)
    assert total == len(data)
    at = 24
    for _ in range(count):
        nlen, _, _, packed = struct.unpack_from('<IIQQ', data, at)
        start = at; at += 24
        name = data[at:at + nlen - 1].decode()
        assert name not in seen, f'duplicate {name}'
        seen.add(name)
        at += ((nlen + 7) & ~7) + ((packed + 7) & ~7)
        body += data[start:at]
Path(sys.argv[1]).write_bytes(b'NGPUADD2' + struct.pack('<IIQ', len(seen), 0, 24 + len(body)) + body)
print(f'merged {sys.argv[1]}: {len(seen)} files')
PY
  TRUST_INPUTS+=("$AUDIO_EXE")
fi

echo "=== [3/4] Building owner TrustCache bundle ==="
TRUST_OUT=/Volumes/XW-Data/fydetab-unixnu/artifacts/owner-mali-trust.bundle
TRUST_LOG="$(python3 "$DEVICE/scripts/make-owner-trust-bundle.py" \
  --original /Volumes/XW-Data/fydetab-unixnu/artifacts/original-static-system.bundle \
  --output "$TRUST_OUT" \
  "${TRUST_INPUTS[@]}")"
echo "$TRUST_LOG"
SHA="$(echo "$TRUST_LOG" | sed -n 's/^sha256 \([0-9a-f]\{64\}\)$/\1/p')"
[ -n "$SHA" ] || { echo "ERROR: failed to read trust bundle sha256" >&2; exit 1; }

python3 - "$DEVICE/board.toml" "$SHA" <<'PY'
import re, sys, tomllib
from pathlib import Path
p = Path(sys.argv[1])
sha = sys.argv[2]
text = p.read_text()
orig = '7416ca4f8377146626bb284e2133c76bee6cb4e3ee0af5d648b186235a7323a7'
new_tc = f'trust_cache_sha256 = [\n  "{orig}",\n  "{sha}",\n]'
text, n = re.subn(r'trust_cache_sha256\s*=\s*\[[^\]]*\]', new_tc, text, count=1)
assert n == 1, 'failed to update trust_cache_sha256'
p.write_text(text)
parsed = tomllib.loads(text)
cmdline = ' '.join(parsed['payload']['kernel_args'])
assert len(cmdline) < 920, f'kernel_args too long: {len(cmdline)} bytes'
print(f'Updated board.toml: trust_cache_sha256={sha}, cmdline_len={len(cmdline)}')
PY

echo "=== [4/4] Building & 4-Gate verifying Phase 3B 256 MiB ESP payload ==="
bash "$DEVICE/scripts/pack-fydetabduo-esp.sh" --publish
echo "=== STAGE-3B-COMPLETE ==="
