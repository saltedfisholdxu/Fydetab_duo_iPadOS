#!/usr/bin/env python3
"""Stage the local AP6275P HCD as a private generated include for the XNU build.

The board's imagebuild/pkgbuilds/ap6275p-firmware/PKGBUILD selects
https://github.com/Joshua-Riek/firmware/blob/3413a3e6912fe7b34887d474f4b6fb7bbf1e37b2/ap6275p/BCM4362A2.hcd
Place the file in .cache/firmware or point FYDETAB_FW_DIR at its directory.
No downloads during builds. Never commit or redistribute the generated include.
"""
import argparse
import hashlib
import os
from pathlib import Path
import struct


ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / 'build/fydetab-bluetooth/bluetooth_fw.inc'
NAME = 'BCM4362A2.hcd'
SHA256 = '18901a5bef1d418b6895e92d0afae36234f4160b237465dfca3d75e9844e93ef'


def find_hcd():
    if os.environ.get('FYDETAB_FW_DIR'):
        return Path(os.environ['FYDETAB_FW_DIR']) / NAME
    for base in (ROOT, ROOT.parent):
        path = base / '.cache/firmware' / NAME
        if path.is_file():
            return path
    return None


def validate(data):
    if len(data) != 80602 or hashlib.sha256(data).hexdigest() != SHA256:
        raise ValueError(f'{NAME} size or SHA-256 mismatch')
    offset = 0
    for record in range(508):
        if len(data) - offset < 7:
            raise ValueError(f'truncated HCD record {record}')
        opcode, length, address = struct.unpack_from('<HBI', data, offset)
        if record < 507:
            if opcode != 0xfc4c or length < 5:
                raise ValueError(f'invalid Write RAM at record {record}')
        elif (opcode, length, address) != (0xfc4e, 4, 0xffffffff):
            raise ValueError('invalid Launch RAM')
        offset += 3 + length
    if offset != len(data):
        raise ValueError('unexpected HCD length')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--require', action='store_true', help='fail if the local HCD is absent')
    args = parser.parse_args()
    source = find_hcd()
    if source is None:
        if args.require:
            raise SystemExit(f'missing {NAME} in .cache/firmware')
        data = b''
    else:
        if not source.is_file() or source.stat().st_size != 80602:
            raise SystemExit(f'missing or wrong size: {source}')
        data = source.read_bytes()
        try:
            validate(data)
        except ValueError as error:
            raise SystemExit(str(error)) from error
    values = data or bytes(1)
    rows = [', '.join(map(str, values[i:i + 32])) for i in range(0, len(values), 32)]
    OUT.parent.mkdir(parents=True, exist_ok=True)
    OUT.write_text(
        '// Generated from local firmware. Do not commit.\n'
        'static const unsigned char kBcmPatch[] = {\n' + ',\n'.join(rows)
        + f'\n}};\nstatic const unsigned kBcmPatchSize = {len(data)};\n')
    print(f'{OUT}: {len(data)} bytes, ' + ('508 verified HCD records' if data else 'ROM only'))


if __name__ == '__main__':
    main()
