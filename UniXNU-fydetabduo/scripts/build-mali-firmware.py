#!/usr/bin/env python3
"""Kernel-step archive entry: turn .cache/firmware/mali_csffw.bin into kits/fydetabduo/Mali/mali_csffw.inc."""
import os
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
candidates = []
if os.environ.get('MALI_CSFFW'):
    candidates.append(Path(os.environ['MALI_CSFFW']))
candidates.append(ROOT / '.cache/firmware/mali_csffw.bin')
for parent in Path(__file__).resolve().parents:
    candidates.append(parent / '.cache/firmware/mali_csffw.bin')

firmware = next((p for p in candidates if p.is_file()), None)
generator = ROOT / 'kits/fydetabduo/Mali/tools/gen-fw-inc.py'
if not firmware:
    sys.exit('mali_csffw.bin is missing: place it in .cache/firmware/mali_csffw.bin or set MALI_CSFFW')
if not generator.is_file():
    sys.exit(f'{generator} is missing: clone https://github.com/Ken-u/Mali.git into UniXNU-fydetabduo/package/Mali')
subprocess.run([sys.executable, str(generator), str(firmware)], check=True, env={**os.environ, 'MALI_CSFFW': str(firmware)})
