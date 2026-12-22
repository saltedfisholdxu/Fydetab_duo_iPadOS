#!/usr/bin/env python3
"""Build libFydetabPower.a from package/FydetabPower (HYM8563 RTC + SBS Battery + Himax HX83121 Touch)."""
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / 'build' / 'fydetab-power'


def ar_tool():
    for name in ('llvm-ar', 'ar'):
        found = shutil.which(name)
        if found:
            return found
    for candidate in ('/opt/unixnu-linux/llvm/bin/llvm-ar', '/opt/homebrew/opt/llvm/bin/llvm-ar',
                      '/usr/local/opt/llvm/bin/llvm-ar', '/usr/bin/llvm-ar'):
        if Path(candidate).is_file():
            return candidate
    raise SystemExit('no llvm-ar on PATH; a Mach-O archive needs one')


def main():
    OUT.mkdir(parents=True, exist_ok=True)
    driver = ROOT / 'scripts' / 'build-fydetabduo-drivers.py'
    result = subprocess.run([sys.executable, str(driver), 'FydetabPower'], cwd=ROOT)
    if result.returncode:
        raise SystemExit(result.returncode)
    obj = OUT / 'FydetabPower.o'
    if not obj.is_file():
        raise SystemExit('FydetabPower: expected %s after driver build' % obj)
    archive = OUT / 'libFydetabPower.a'
    archive.unlink(missing_ok=True)
    subprocess.run([ar_tool(), 'rcs', str(archive), str(obj)], check=True)
    print('fydetab-power: archive -> %s' % archive)


if __name__ == '__main__':
    main()
