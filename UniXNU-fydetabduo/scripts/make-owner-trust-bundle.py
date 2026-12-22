#!/usr/bin/env python3
"""Build an owner trust-cache bundle (1 owner module + 2 original Apple modules byte-for-byte).

Usage:
    make-owner-trust-bundle.py --original original-static-system.bundle --output owner-trust.bundle FILE [FILE ...]
"""
import argparse
import hashlib
import struct
import uuid
from pathlib import Path

EXPECTED_ORIGINAL_SHA256 = '7416ca4f8377146626bb284e2133c76bee6cb4e3ee0af5d648b186235a7323a7'
LC_CODE_SIGNATURE = 0x1d
CSMAGIC_EMBEDDED_SIGNATURE = 0xfade0cc0
CSMAGIC_CODEDIRECTORY = 0xfade0c02


def extract_cdhash(path: Path) -> bytes:
    d = path.read_bytes()
    magic, ncmds = struct.unpack_from('<II', d, 0)
    if magic != 0xfeedfacf:
        raise SystemExit(f'{path}: not a 64-bit little-endian Mach-O')
    off = 32
    for _ in range(ncmds):
        cmd, size = struct.unpack_from('<II', d, off)
        if cmd == LC_CODE_SIGNATURE:
            start, length = struct.unpack_from('<II', d, off + 8)
            sb = d[start:start + length]
            sig_magic, _, count = struct.unpack_from('>III', sb, 0)
            if sig_magic != CSMAGIC_EMBEDDED_SIGNATURE:
                raise SystemExit(f'{path}: code signature is not an embedded superblob')
            for i in range(count):
                _, at = struct.unpack_from('>II', sb, 12 + 8 * i)
                m, l = struct.unpack_from('>II', sb, at)
                if m == CSMAGIC_CODEDIRECTORY:
                    cd = sb[at:at + l]
                    (_, _, _, _, _, _, _, _, hash_type, _, page_shift) = struct.unpack_from('>IIIIIIIBBBB', cd, 8)
                    if page_shift != 12:
                        raise SystemExit(f'{path}: CodeDirectory page_shift={page_shift}, expected 12 (4 KiB pages)')
                    digest = hashlib.sha256(cd).digest() if hash_type == 2 else hashlib.sha1(cd).digest()
                    return digest[:20]
        off += size
    raise SystemExit(f'{path}: no LC_CODE_SIGNATURE / CodeDirectory found')


def valid_like_loader(data: bytes) -> bool:
    count = struct.unpack_from('<I', data)[0]
    if not 0 < count <= 128:
        return False
    for index in range(count):
        start = struct.unpack_from('<I', data, 4 + 4 * index)[0]
        end = struct.unpack_from('<I', data, 8 + 4 * index)[0] if index + 1 < count else len(data)
        if start < 4 + 4 * count or (start & 3) or end > len(data) or end - start < 24:
            return False
        if struct.unpack_from('<I', data, start)[0] != 2:
            return False
        entries = struct.unpack_from('<I', data, start + 20)[0]
        if end - start != 24 + entries * 24:
            return False
        for entry in range(entries):
            at = start + 24 + entry * 24
            if not 1 <= data[at + 20] <= 4:
                return False
            if entry and data[at - 24:at - 4] >= data[at:at + 20]:
                return False
    return True


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--original', required=True, type=Path)
    p.add_argument('--output', required=True, type=Path)
    p.add_argument('files', nargs='+', type=Path)
    args = p.parse_args()

    original = args.original.read_bytes()
    if hashlib.sha256(original).hexdigest() != EXPECTED_ORIGINAL_SHA256:
        raise SystemExit(f'{args.original}: sha256 mismatch (expected {EXPECTED_ORIGINAL_SHA256})')
    count = struct.unpack_from('<I', original)[0]
    assert count == 2
    offsets = struct.unpack_from('<2I', original, 4)
    originals = [original[offsets[0]:offsets[1]], original[offsets[1]:]]

    hashes = sorted({extract_cdhash(f) for f in args.files})
    for f in args.files:
        print(f'cdhash {extract_cdhash(f).hex()}  {f}')
    identifier = uuid.uuid5(uuid.NAMESPACE_URL, 'io.github.fydetabduo.mali-metal:' + ''.join(h.hex() for h in hashes))
    own = struct.pack('<I16sI', 2, identifier.bytes, len(hashes)) + b''.join(h + bytes([2, 0, 0, 0]) for h in hashes)
    modules = [own, *originals]
    cursor, starts = 16, []
    for mod in modules:
        starts.append(cursor)
        cursor += len(mod)
    bundle = struct.pack('<4I', 3, *starts) + b''.join(modules)
    if not valid_like_loader(bundle):
        raise SystemExit('Generated trust bundle failed ValidTrustCaches structural check')
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_bytes(bundle)
    sha = hashlib.sha256(bundle).hexdigest()
    print(f'wrote {args.output} ({len(bundle)} bytes, {len(hashes)} owner entries + 2 original modules)')
    print(f'sha256 {sha}')


if __name__ == '__main__':
    main()
