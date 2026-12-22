#!/usr/bin/env python3
"""Bind NativeSdmmcBlock to the original IOBlockStorageDevice of the pinned iPadOS 17.7.11 kernelcache.

Derived from bind-nvme-storage.py / bind-emmc-storage.py, BSD-2-Clause-Patent.
"""
import argparse
import hashlib
import json
import re
import shutil
import struct
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'kits/XnuPrelink'))
import native_prelink as np  # noqa: E402

AUDIT = ROOT / 'scripts/data/storage-interface-audit.json'
RECORD = 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json'
CLASS = 'NativeSdmmcBlock'
MODULE = 'com.apple.iokit.IOStorageFamily'
SLOTS = 190


def fail(message):
    raise SystemExit('bind-sdmmc-storage: ' + message)


def load_audit():
    audit = json.loads(AUDIT.read_text())
    if audit.get('schema') != 'evb10-storage-interface-audit/1' or audit['method_slots'] != SLOTS \
            or not audit['abstract_complete_destructors_trap']:
        fail('%s is not a usable storage audit' % AUDIT)
    return audit


def read_object(path):
    obj = path.read_bytes()
    image = np.macho(obj)
    offset = next(at for cmd, at, size in image['commands'] if cmd == 2)
    symoff, count, stroff, _ = struct.unpack_from('<4I', obj, offset + 8)
    symbols = []
    for i in range(count):
        ix, kind, _, _, value = struct.unpack_from('<IBBHQ', obj, symoff + i * 16)
        symbols.append((obj[stroff + ix:obj.index(b'\0', stroff + ix)].decode(), value, kind))
    return obj, image, symbols


def vtable_slots(obj, image, symbols, vtable):
    relocations = {}
    for segment in image['segments']:
        for section in segment['sections']:
            if section['va'] <= vtable < section['va'] + section['size']:
                ro, rc = struct.unpack_from('<II', obj, section['command_offset'] + 56)
                for i in range(rc):
                    address, word = struct.unpack_from('<II', obj, ro + i * 8)
                    if word >> 27 & 1 and word >> 28 == 0 and word >> 25 & 3 == 3:
                        relocations[section['va'] + address] = symbols[word & 0xffffff][0]
    slots = [relocations.get(vtable + 16 + i * 8) for i in range(SLOTS)]
    if not all(slots) or vtable + 16 + SLOTS * 8 in relocations or '___cxa_pure_virtual' in slots:
        fail('%s has missing, additional or pure virtual methods' % CLASS)
    return slots


def demangle(names):
    tool = shutil.which('llvm-cxxfilt') or shutil.which('c++filt')
    if not tool:
        fail('no c++filt or llvm-cxxfilt on PATH')
    text = subprocess.check_output([tool], input='\n'.join(n[1:] for n in names) + '\n', text=True)
    return dict(zip(names, text.splitlines()))


def assembler():
    record = json.loads((ROOT / RECORD).read_text().strip().rstrip(','))
    return record['arguments'][0], record['directory']


def archiver():
    for name in ('llvm-ar', 'ar'):
        found = shutil.which(name)
        if found:
            return found
    for candidate in ('/opt/unixnu-linux/llvm/bin/llvm-ar', '/opt/homebrew/opt/llvm/bin/llvm-ar',
                      '/usr/local/opt/llvm/bin/llvm-ar', '/usr/bin/llvm-ar'):
        if Path(candidate).is_file():
            return candidate
    fail('no llvm-ar on PATH; a Mach-O archive needs one')


def bind(directory):
    audit = load_audit()
    mangled = str(len(CLASS)) + CLASS
    object_path = directory / 'NativeSdmmc.o'
    if not object_path.is_file():
        fail('%s is missing; run build-fydetabduo-drivers.py Rk3588Sdmmc first' % object_path)
    obj, image, symbols = read_object(object_path)
    vtable = next((value for name, value, kind in symbols if name == '__ZTV' + mangled), None)
    if vtable is None:
        fail('%s defines no %s vtable' % (object_path, CLASS))
    compiled = vtable_slots(obj, image, symbols, vtable)
    names = list(dict.fromkeys(compiled + [row['reference_name'] for row in audit['methods']]))
    readable = demangle(names)
    own_prefixes = ('__ZN' + mangled, '__ZNK' + mangled)
    overrides = 0
    for row, actual in zip(audit['methods'], compiled):
        expected = row['reference_name']
        own = actual.startswith(own_prefixes)
        if expected == '___cxa_pure_virtual':
            if not own:
                fail('a required block operation is not implemented (slot %d)' % row['slot'])
        elif actual != expected:
            if not own or (row['slot'] not in (0, 1) and
                           readable[actual].split('::', 1)[1] != readable[expected].split('::', 1)[1]):
                fail('%s dispatch mismatch at slot %d: %s' % (CLASS, row['slot'], readable.get(actual, actual)))
        overrides += own

    possible = {row['reference_name']: int(row['candidate_target'], 16) for row in audit['methods'] if not row['kernel_names']}
    possible.update({
        '__ZN20IOBlockStorageDeviceC2EPK11OSMetaClass': int(audit['original_protected_constructor'], 16),
        '__ZN20IOBlockStorageDeviceD2Ev': int(audit['original_base_destructor'], 16),
        '__ZN20IOBlockStorageDevice10gMetaClassE': int(audit['original_metaclass'], 16),
        '__ZTV20IOBlockStorageDevice': int(audit['vtable'], 16),
    })
    undefined = [name for name, value, kind in symbols if kind == 1 and 'IOBlockStorageDevice' in name]
    unknown = [name for name in undefined if name not in possible]
    if unknown:
        fail('unqualified original storage import: ' + ', '.join(unknown))
    if any(re.search(r'IOBlockStorageDeviceD[01]Ev$', name) for name in undefined):
        fail('%s must not invoke the abstract complete/deleting destructors' % CLASS)
    bindings = {name: possible[name] for name in undefined}

    assembly = directory / 'original-bindings.S'
    assembly.write_text(''.join('.globl %s\n.set %s, %#x\n' % (name, name, value) for name, value in sorted(bindings.items())))
    clang, cwd = assembler()
    bound = directory / 'original-bindings.o'
    bound.unlink(missing_ok=True)
    subprocess.run([clang, '--target=arm64-apple-ios17.0', '-Werror', '-Wno-incompatible-sysroot', '-c',
                    str(assembly), '-o', str(bound)], cwd=cwd, check=True)
    archive = directory / 'libRk3588Sdmmc.a'
    archive.unlink(missing_ok=True)
    subprocess.run([archiver(), 'rcs', str(archive), str(object_path), str(bound)], check=True)
    (directory / 'bindings.json').write_text(json.dumps(dict(
        audit=str(AUDIT.relative_to(ROOT)), original_sha256=audit['original_sha256'],
        audited_candidate_sha256=audit['audited_candidate_sha256'],
        compiled_object_sha256=hashlib.sha256(obj).hexdigest(),
        virtual_methods_checked=SLOTS, concrete_overrides=overrides, unresolved_original_imports=0,
        bindings={name: hex(value) for name, value in sorted(bindings.items())},
        original_code_modified=False, actual_io_qualified=False), indent=2) + '\n')
    print('%s: %d slots, %d own methods, %d original imports bound -> %s' % (CLASS, SLOTS, overrides, len(bindings), archive))


def verify_kernel(path):
    audit = load_audit()
    plan = json.loads(Path(path).read_text())
    if plan['original_sha256'] != audit['original_sha256']:
        fail('the kernel is not built from the original kernelcache the storage audit was recorded for')
    extents = {e['segment']: e for e in plan['extents'] if e['module'] == MODULE}
    for segment, record in audit['storage_extents'].items():
        actual = extents.get(segment)
        if not actual or hex(actual['va']) != record['va'] or hex(actual['size']) != record['size']:
            fail('original IOStorageFamily %s moved: recorded %s+%s, kernel has %s' % (
                segment, record['va'], record['size'], actual and (hex(actual['va']), hex(actual['size']))))
    if plan['original_executable_sha256'][MODULE] != audit['storage_text_sha256']:
        fail('original IOStorageFamily executable code differs from the audited one')

    def inside(address, segment):
        record = audit['storage_extents'][segment]
        return int(record['va'], 16) <= address < int(record['va'], 16) + int(record['size'], 16)

    if not inside(int(audit['vtable'], 16), '__DATA_CONST'):
        fail('recorded vtable is outside the original __DATA_CONST')
    if not inside(int(audit['original_metaclass'], 16), '__DATA'):
        fail('recorded metaclass is outside the original __DATA')
    for value in [audit['original_protected_constructor'], audit['original_base_destructor']] + \
            [row['candidate_target'] for row in audit['methods'] if not row['kernel_names']]:
        if not inside(int(value, 16), '__TEXT_EXEC'):
            fail('recorded function %s is outside the original __TEXT_EXEC' % value)
    print('PASS: the kernel carries the audited original IOStorageFamily (%s), %d bound addresses inside it' % (
        plan['original_sha256'][:16], sum(1 for row in audit['methods'] if not row['kernel_names']) + 4))


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--directory', type=Path, default=ROOT / 'build/rk3588-sdmmc')
    parser.add_argument('--verify-kernel', metavar='KERNEL.json')
    args = parser.parse_args()
    if args.verify_kernel:
        verify_kernel(args.verify_kernel)
    else:
        bind(args.directory.resolve())


if __name__ == '__main__':
    main()
