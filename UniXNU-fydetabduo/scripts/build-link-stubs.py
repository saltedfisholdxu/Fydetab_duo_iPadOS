#!/usr/bin/env python3
"""Archive the no-op hooks of kits/fydetabduo/LinkStubs.c using the recorded kernel clang."""
import json
import shutil
import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
source = ROOT / 'kits/fydetabduo/LinkStubs.c'
out = ROOT / 'build/link-stubs'
out.mkdir(parents=True, exist_ok=True)
obj, archive = out / 'LinkStubs.o', out / 'libLinkStubs.a'
record = json.loads((ROOT / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json').read_text().strip().rstrip(','))
clang = Path(record['arguments'][0]).resolve()
inc_dirs = sorted((clang.parent.parent / 'lib/clang').glob('*/include'))
cmd = [str(clang), '--target=arm64-apple-ios17.0', '-mkernel', '-Os', '-Wall', '-Werror', '-ffreestanding', '-nostdinc']
for d in inc_dirs:
    cmd += ['-isystem', str(d)]
cmd += ['-c', str(source), '-o', str(obj)]
subprocess.run(cmd, check=True)
archive.unlink(missing_ok=True)
ar = shutil.which('llvm-ar') or '/opt/unixnu-linux/llvm/bin/llvm-ar'
if not Path(ar).is_file():
    ar = '/usr/bin/llvm-ar'
subprocess.run([ar, 'rcs', str(archive), str(obj)], check=True)
print(archive)
