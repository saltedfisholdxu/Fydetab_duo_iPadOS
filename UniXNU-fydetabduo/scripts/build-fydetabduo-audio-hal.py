#!/usr/bin/env python3
"""Build Fydetab Duo CoreAudio HAL plug-in (Evb10Audio.driver), merge with NativeMaliMetal.addon,
rebuild the 3-binary owner TrustCache bundle, and update board.toml trust_cache_sha256.

Runs on macOS host (copies CoreAudio headers out of Apple CommandLineTools MacOSX.sdk to avoid
VirtioFS APFS decmpfs issues, then compiles/links inside orb -m unixnu-build with clang-20 + lld).
"""
import hashlib
import os
import re
import shutil
import struct
import subprocess
import sys
import tomllib
import zlib
from pathlib import Path

DEVICE = Path(__file__).resolve().parents[1]
MESA_BUILD = Path(os.environ.get("MESA_BUILD", "/Volumes/UnixnuWork/malimetal"))
AUDIO_OUT = Path(os.environ.get("AUDIO_OUT", "/Volumes/UnixnuWork/audio-out"))
MAC_CA_HEADERS = Path(
    os.environ.get(
        "MAC_CA_HEADERS",
        "/Library/Developer/CommandLineTools/SDKs/MacOSX.sdk/System/Library/Frameworks/CoreAudio.framework/Headers",
    )
)
PLUGIN_OUT = MESA_BUILD / "plugin-out"
GPU_ONLY_ADDON = PLUGIN_OUT / "NativeMaliMetal-only.addon"
MERGED_ADDON = PLUGIN_OUT / "NativeMaliMetal.addon"
METAL_BUNDLE = PLUGIN_OUT / "NativeMaliMetal.bundle"
TRUST_ORIG = Path("/Volumes/XW-Data/fydetab-unixnu/artifacts/original-static-system.bundle")
TRUST_OUT = Path("/Volumes/XW-Data/fydetab-unixnu/artifacts/owner-mali-trust.bundle")
BUNDLE_NAME = "Evb10Audio.driver"
EXECUTABLE = "Evb10Audio"


def pad8(data: bytes) -> bytes:
    return data + bytes(-len(data) % 8)


def pack_ngpuadd2(files):
    body = b""
    for name, mode, data in files:
        enc = name.encode() + b"\0"
        if len(enc) > 160 or ".." in name.split("/") or name.startswith("/"):
            raise SystemExit(f"bad addon path: {name}")
        packed = zlib.compress(data, 9)
        body += struct.pack("<IIQQ", len(enc), mode, len(data), len(packed)) + pad8(enc) + pad8(packed)
    return b"NGPUADD2" + struct.pack("<IIQ", len(files), 0, 24 + len(body)) + body


def iter_ngpuadd2(path: Path):
    data = path.read_bytes()
    if len(data) < 24 or data[:8] != b"NGPUADD2":
        raise SystemExit(f"{path}: not an NGPUADD2 addon")
    count, _zero, total = struct.unpack_from("<IIQ", data, 8)
    if total != len(data):
        raise SystemExit(f"{path}: header says {total} B, file has {len(data)} B")
    at = 24
    for _ in range(count):
        nlen, _mode, _size, packed = struct.unpack_from("<IIQQ", data, at)
        start = at
        at += 24
        name = data[at : at + nlen - 1].decode()
        at += (nlen + 7) & ~7
        at += (packed + 7) & ~7
        yield name, data[start:at]
    if at != len(data):
        raise SystemExit(f"{path}: trailing bytes after last entry")


def merge_ngpuadd2(output: Path, inputs):
    seen = {}
    body = b""
    for inp in inputs:
        for name, raw in iter_ngpuadd2(inp):
            if name in seen:
                raise SystemExit(f"duplicate addon entry {name} in {inp} and {seen[name]}")
            seen[name] = inp
            body += raw
    blob = b"NGPUADD2" + struct.pack("<IIQ", len(seen), 0, 24 + len(body)) + body
    output.write_bytes(blob)
    print(f"merged {output}: {len(seen)} files, {len(blob)} bytes ({', '.join(seen.keys())})")


def main():
    hdr_dir = AUDIO_OUT / "coreaudio-headers" / "CoreAudio"
    hdr_dir.mkdir(parents=True, exist_ok=True)
    for hdr in ("AudioServerPlugIn.h", "AudioHardwareBase.h", "AudioHardware.h"):
        src = MAC_CA_HEADERS / hdr
        if not src.is_file():
            raise SystemExit(f"missing macOS CoreAudio header: {src}")
        (hdr_dir / hdr).write_bytes(src.read_bytes())

    bundle_dir = AUDIO_OUT / BUNDLE_NAME
    shutil.rmtree(bundle_dir, ignore_errors=True)
    bundle_dir.mkdir(parents=True)

    # Compile & ad-hoc sign inside unixnu-build VM (4 KiB CodeDirectory page_shift=12 via lld)
    cmd = (
        "set -e; "
        "unset CCC_OVERRIDE_OPTIONS LLVM_CONFIG CLANG_BIN CC CXX; "
        f"{MESA_BUILD}/llvm20-bin/clang-20 "
        f"-target arm64-apple-ios17.0 -isysroot {MESA_BUILD}/sdks/iPhoneOS16.5.sdk "
        f"-I {AUDIO_OUT}/coreaudio-headers -I {DEVICE}/package/FydetabAudio "
        "-DCA_REALTIME_API= -D__API_UNAVAILABLE_PLATFORM_visionos=tvos,unavailable "
        "-O2 -g0 -Wall -Wextra -Werror -bundle -fvisibility=hidden "
        f"-fuse-ld=lld -B{MESA_BUILD}/llvm20-bin -Wl,-adhoc_codesign "
        "-framework CoreFoundation -framework IOKit "
        f"{DEVICE}/hal/Evb10AudioPlugIn.c -o {bundle_dir}/{EXECUTABLE}"
    )
    print("== [1/4] Building Evb10Audio.driver (arm64-apple-ios17.0, -Werror, ad-hoc 4KiB)")
    subprocess.run(["orb", "-m", "unixnu-build", "bash", "-lc", cmd], check=True)
    shutil.copy2(DEVICE / "hal" / "Info.plist", bundle_dir / "Info.plist")

    exe_bytes = (bundle_dir / EXECUTABLE).read_bytes()
    plist_bytes = (bundle_dir / "Info.plist").read_bytes()
    audio_files = [
        (f"audio/{BUNDLE_NAME}/{EXECUTABLE}", 0o755, exe_bytes),
        (f"audio/{BUNDLE_NAME}/Info.plist", 0o644, plist_bytes),
    ]
    audio_addon = AUDIO_OUT / "audio.addon"
    audio_addon.write_bytes(pack_ngpuadd2(audio_files))
    for name, mode, data in audio_files:
        print(f"  {mode:o} {len(data):>8} {name} sha256={hashlib.sha256(data).hexdigest()[:16]}")
    print(f"wrote {audio_addon}: {audio_addon.stat().st_size} bytes")

    print("== [2/4] Merging NativeMaliMetal-only.addon + audio.addon -> NativeMaliMetal.addon")
    if not GPU_ONLY_ADDON.is_file():
        # Preserve pure Metal addon backup if current NativeMaliMetal.addon has no audio entries
        existing_names = [n for n, _ in iter_ngpuadd2(MERGED_ADDON)]
        if any(n.startswith("audio/") for n in existing_names):
            raise SystemExit(f"{MERGED_ADDON} already has audio entries and {GPU_ONLY_ADDON} is missing")
        shutil.copy2(MERGED_ADDON, GPU_ONLY_ADDON)
        print(f"  backed up pure GPU addon -> {GPU_ONLY_ADDON}")
    merge_ngpuadd2(MERGED_ADDON, [GPU_ONLY_ADDON, audio_addon])

    print("== [3/4] Rebuilding 3-binary owner TrustCache bundle (Metal + PanVK + Evb10Audio)")
    metal_exe = METAL_BUNDLE / "NativeMaliMetal"
    panvk_dylib = METAL_BUNDLE / "libvulkan_panfrost.dylib"
    audio_exe = bundle_dir / EXECUTABLE
    for req in (TRUST_ORIG, metal_exe, panvk_dylib, audio_exe):
        if not req.is_file():
            raise SystemExit(f"missing required binary for trustcache: {req}")
    res = subprocess.run(
        [
            sys.executable,
            str(DEVICE / "scripts" / "make-owner-trust-bundle.py"),
            "--original",
            str(TRUST_ORIG),
            "--output",
            str(TRUST_OUT),
            str(metal_exe),
            str(panvk_dylib),
            str(audio_exe),
        ],
        check=True,
        capture_output=True,
        text=True,
    )
    print(res.stdout.rstrip())
    m = re.search(r"^sha256 ([0-9a-f]{64})$", res.stdout, re.M)
    if not m:
        raise SystemExit("failed to parse trustcache sha256")
    new_sha = m.group(1)

    print("== [4/4] Updating board.toml trust_cache_sha256")
    board_toml = DEVICE / "board.toml"
    text = board_toml.read_text()
    orig_sha = "7416ca4f8377146626bb284e2133c76bee6cb4e3ee0af5d648b186235a7323a7"
    new_tc = f'trust_cache_sha256 = [\n  "{orig_sha}",\n  "{new_sha}",\n]'
    text, n = re.subn(r"trust_cache_sha256\s*=\s*\[[^\]]*\]", new_tc, text, count=1)
    if n != 1:
        raise SystemExit("failed to update trust_cache_sha256 in board.toml")
    board_toml.write_text(text)
    parsed = tomllib.loads(text)
    cmdline = " ".join(parsed["payload"]["kernel_args"])
    print(f"updated board.toml: trust_cache_sha256={new_sha}, kernel_args={len(cmdline)} bytes")
    subprocess.run([sys.executable, DEVICE / "scripts/build-bluetooth-bootstrap.py"], check=True)


if __name__ == "__main__":
    main()
