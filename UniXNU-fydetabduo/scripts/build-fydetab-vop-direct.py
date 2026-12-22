#!/usr/bin/env python3
"""Compile Fydetab Duo VOP2 zero-copy scanout (kits/fydetabduo/FydetabVopDirect) -> build/fydetab-vop-direct/libFydetabVopDirect.a."""
import json
import shutil
import struct
import subprocess
import sys
from pathlib import Path

TREE = Path(__file__).resolve().parents[1]
SOURCES = sorted((TREE / 'kits/fydetabduo/FydetabVopDirect').glob('*.cpp'))
OUT = TREE / 'build/fydetab-vop-direct'
RECORD = TREE / 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json'
MACHO = (0xfeedfacf, 0x100000c, 0, 1)
LC_BUILD_VERSION = 0x32
DEPLOYMENT = (2, 0x110000)


def compiler_command(record, source, destination):
    command, index, arguments = [], 0, record['arguments']
    while index < len(arguments):
        value = arguments[index]
        if value == record['file']:
            command.append(str(source))
        elif value == '-o':
            command.extend(['-o', str(destination)])
            index += 1
        elif value == '-Xclang' and index + 1 < len(arguments) and arguments[index + 1].startswith('-W'):
            index += 1
        elif not value.startswith('-W'):
            command.append(value)
        index += 1
    command.extend([
        '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter',
        '-Wno-c99-designator', '-Wno-reorder-init-list',
        '-Wno-deprecated-enum-enum-conversion', '-Wno-unnecessary-virtual-specifier',
        '-I', str(TREE / '.cache/xnu-work/osfmk'),
        '-I', str(TREE / 'kits/fydetabduo/FydetabVopDirect'),
        '-Wno-error=unknown-warning-option',
    ])
    return command


def check_object(path):
    data = path.read_bytes()
    magic, cpu, subtype, kind, count, _ = struct.unpack_from('<6I', data, 0)
    if (magic, cpu, subtype, kind) != MACHO:
        sys.exit('%s is not an ARM64 Mach-O object' % path)
    offset, deployment = 32, None
    for _ in range(count):
        command, length = struct.unpack_from('<II', data, offset)
        if command == LC_BUILD_VERSION:
            deployment = struct.unpack_from('<II', data, offset + 8)
        offset += length
    if deployment != DEPLOYMENT:
        sys.exit('%s is built for platform/deployment %s; expected iOS 17.0' % (path, deployment))


def ar_tool():
    for name in ('llvm-ar', 'ar'):
        found = shutil.which(name)
        if found:
            return found
    for candidate in ('/opt/unixnu-linux/llvm/bin/llvm-ar', '/usr/bin/llvm-ar'):
        if Path(candidate).is_file():
            return candidate
    sys.exit('no llvm-ar on PATH')


def main():
    if not SOURCES:
        sys.exit('build-fydetab-vop-direct: no sources in kits/fydetabduo/FydetabVopDirect')
    if not RECORD.is_file():
        sys.exit('%s is missing' % RECORD)
    record = json.loads(RECORD.read_text().strip().rstrip(','))
    OUT.mkdir(parents=True, exist_ok=True)
    objects = []
    for source in SOURCES:
        dest = OUT / (source.stem + '.o')
        dest.unlink(missing_ok=True)
        res = subprocess.run(compiler_command(record, source, dest), cwd=record['directory'],
                             stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        if res.returncode:
            sys.stderr.write(res.stdout[-4000:] + '\n')
            sys.exit('build-fydetab-vop-direct: compiler rejected %s' % source)
        check_object(dest)
        objects.append(dest)
    archive = OUT / 'libFydetabVopDirect.a'
    archive.unlink(missing_ok=True)
    subprocess.run([ar_tool(), 'rcs', str(archive)] + [str(o) for o in objects], check=True)
    print('FydetabVopDirect: -Werror build passed -> %s' % archive)


if __name__ == '__main__':
    main()
