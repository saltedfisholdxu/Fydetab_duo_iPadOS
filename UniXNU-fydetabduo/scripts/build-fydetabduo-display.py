#!/usr/bin/env python3
"""Archive builder of board.toml [kernel] archives: display + HID archives when CONFIG_XNU_NATIVE_LEGACY_DISPLAY=y."""
import json
import os
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
FAMILY = 'com.apple.iokit.IOMobileGraphicsFamily'

if os.environ.get('XNU_NATIVE_LEGACY_DISPLAY', '0') != '1':
    print('display archive: skipped (CONFIG_XNU_NATIVE_LEGACY_DISPLAY is not set in this configuration)')
    sys.exit(0)

base = ROOT.parent.parent / 'fydetabduo' / 'kernel'
plan_path = base / 'kernel.json'
if not plan_path.is_file():
    raise SystemExit('%s missing: build Pass A (fydetabduo_defconfig) first' % plan_path)
if FAMILY not in json.loads(plan_path.read_text())['original_executable_sha256']:
    raise SystemExit('Pass A kernel carries no original %s' % FAMILY)

for script in ('build-link-stubs.py', 'build-display-abi.py', 'build-native-legacy-display.py', 'build-fydetabduo-hid.py'):
    print('display archive: %s' % script)
    subprocess.run([sys.executable, str(ROOT / 'scripts' / script)], check=True, cwd=ROOT)
