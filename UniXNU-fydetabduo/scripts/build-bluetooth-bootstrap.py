#!/usr/bin/env python3
"""Stage the iPadOS 17 board bootstrap separately from the base GPU/audio addon.

Take all three existing binaries from the actual compressed entries, never
from another build tree. Verify their original bundle before appending the
fourth signed owner binary. Do not install anything on the host.
"""
import argparse
import hashlib
import os
from pathlib import Path
import re
import runpy
import shlex
import struct
import subprocess
import sys
import tempfile
import zlib

DEVICE = Path(__file__).resolve().parents[1]
HAL = DEVICE / "hal/FydetabBluetoothBootstrap.c"
MESA = Path(os.environ.get("MESA_BUILD", "/Volumes/UnixnuWork/malimetal"))
ART = Path("/Volumes/XW-Data/fydetab-unixnu/artifacts")
BASE = MESA / "plugin-out/NativeMaliMetal.addon"
DEST = Path(os.environ.get("FYDETAB_BT_OUT", "/Volumes/UnixnuWork/bluetooth-out"))
BINS = ("addons/NativeMaliMetal.bundle/NativeMaliMetal",
        "addons/NativeMaliMetal.bundle/libvulkan_panfrost.dylib",
        "audio/Evb10Audio.driver/Evb10Audio")
BOOT = "bluetooth/BlueTool"
AUDIO = runpy.run_path(str(DEVICE / "scripts/build-fydetabduo-audio-hal.py"))


def extract(entry):
    n, mode, size, packed = struct.unpack_from("<IIQQ", entry)
    start = 24 + ((n + 7) & ~7)
    data = zlib.decompress(entry[start:start + packed])
    if len(data) != size or mode != 0o755:
        raise ValueError("wrong executable metadata")
    return data


def build_trust(out, binaries):
    subprocess.run([sys.executable, DEVICE / "scripts/make-owner-trust-bundle.py",
                    "--original", ART / "original-static-system.bundle", "--output", out,
                    *binaries], check=True, stdout=subprocess.DEVNULL)


def compiler_command(args):
    # The plugin builder already runs inside the Linux VM with a toolchain-only PATH.
    if sys.platform == "linux":
        return args
    return ["orb", "-m", "unixnu-build", "bash", "-lc", shlex.join(map(str, args))]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--base-addon", type=Path, default=BASE)
    parser.add_argument("--base-trust", type=Path, default=ART / "owner-mali-trust.bundle")
    args = parser.parse_args()
    DEST.mkdir(exist_ok=True, parents=True)
    with tempfile.TemporaryDirectory(dir=DEST) as stage:
        d = Path(stage)
        binaries = []
        entries = dict(AUDIO["iter_ngpuadd2"](args.base_addon))
        for name in BINS:
            path = d / Path(name).name
            path.write_bytes(extract(entries[name]))
            binaries.append(path)
        trust = d / "owner.bundle"
        build_trust(trust, binaries)
        if trust.read_bytes() != args.base_trust.read_bytes():
            raise SystemExit("Base owner bundle does not match the 3 original binaries")
        exe = d / "BlueTool"
        tools = MESA / "llvm20-bin"
        cmd = [tools / "clang-20", "-target", "arm64-apple-ios17.0", "-isysroot",
               MESA / "sdks/iPhoneOS16.5.sdk", "-fblocks", "-O2", "-g0", "-Wall", "-Wextra",
               "-Werror", "-fstack-protector-strong", "-fuse-ld=lld", f"-B{tools}",
               "-Wl,-adhoc_codesign", HAL, "-o", exe]
        subprocess.run(compiler_command(cmd), check=True)
        build_trust(trust, [*binaries, exe])
        extra = d / "bootstrap.addon"
        extra.write_bytes(AUDIO["pack_ngpuadd2"]([(BOOT, 0o755, exe.read_bytes())]))
        result = d / "board.addon"
        AUDIO["merge_ngpuadd2"](result, [args.base_addon, extra])
        merged = dict(AUDIO["iter_ngpuadd2"](result))
        if any(merged.get(n) != e for n, e in entries.items()) or extract(merged[BOOT]) != exe.read_bytes():
            raise SystemExit("Merged addon readback mismatch")
        digest = hashlib.sha256(trust.read_bytes()).hexdigest()
        board = DEVICE / "board.toml"
        text, count = re.subn(r'(?m)^trust_cache_sha256\s*=\s*\[[^\]]*\]',
                              'trust_cache_sha256 = [\n  "' +
                              hashlib.sha256((ART / "original-static-system.bundle").read_bytes()).hexdigest()
                              + '",\n  "' + digest + '",\n]', board.read_text())
        if count != 1:
            raise SystemExit("Cannot locate the board trust-cache list")
        for file in (result, trust, exe):
            file.replace(DEST / file.name)
        if board.read_text() != text:
            board.write_text(text)
        print("Verified base entries and 4 owner binaries. Trust bundle SHA-256", digest)


if __name__ == "__main__":
    main()
