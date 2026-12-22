#!/usr/bin/env python3
"""Prepare candidate & audit seed for UniXNU's audit-mobile-graphics-legacy.py from Pass A fydetabduo kernel."""
import json
import shutil
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
RUNTIME_SHA = '3044c2beff552911605994c0dc7aa73182066cbb5aed0b396999ceeb5a96da2b'

kernel = ROOT.parent.parent / 'fydetabduo' / 'kernel' / 'kernel.macho'
if not kernel.is_file():
    raise SystemExit(f'{kernel} missing (build Pass A fydetabduo_defconfig first)')
plan = json.loads(kernel.with_suffix('.json').read_text())
if 'com.apple.iokit.IOMobileGraphicsFamily' not in plan['original_executable_sha256']:
    raise SystemExit('Pass A kernel carries no original IOMobileGraphicsFamily')

candidate = ROOT / 'build/xnu-prelink/native-owner-mobile-graphics-candidate.macho'
candidate.parent.mkdir(parents=True, exist_ok=True)
shutil.copyfile(kernel, candidate)
shutil.copyfile(kernel.with_suffix('.json'), candidate.with_suffix('.json'))

analysis = ROOT / 'build/display-analysis'
analysis.mkdir(parents=True, exist_ok=True)
seed = analysis / 'mobile-graphics-legacy-abi.json'
if not seed.exists():
    seed.write_text(json.dumps({'runtime_metadata_checkpoint_sha256': RUNTIME_SHA}, indent=2) + '\n')
print('candidate:', candidate)
print('audit seed:', seed)
