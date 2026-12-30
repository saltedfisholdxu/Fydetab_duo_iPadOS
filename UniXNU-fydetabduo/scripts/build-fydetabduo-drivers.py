#!/usr/bin/env python3
"""Compile the board drivers of UniXNU-fydetabduo against the actual source-kernel ABI."""
import argparse
import json
import shutil
import struct
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]

COMPONENTS = {
    'Rk3588Sdmmc': (('kits/fydetabduo/Rk3588Sdmmc/NativeSdmmc.cpp',), 'rk3588-sdmmc', ('build/storage-abi/include',), True),
    'FydetabUsb': (('kits/fydetabduo/FydetabUsb/NativeUsb.cpp',), 'fydetab-usb', ('build/fydetab-usb',), 'object'),
    'FydetabPower': (('kits/fydetabduo/FydetabPower/FydetabPower.cpp',), 'fydetab-power', ('build/fydetab-power',), 'object'),
    'FydetabWifi': (('kits/fydetabduo/FydetabWifi/FydetabWifi.cpp',), 'fydetab-wifi', (), False),
    'FydetabWifiNet': (('kits/fydetabduo/FydetabWifi/WifiNet.cpp',), 'fydetab-wifinet', (), 'object'),
    'FydetabBluetooth': (('kits/fydetabduo/FydetabBluetooth/FydetabBluetooth.cpp',
                          'kits/fydetabduo/FydetabBluetooth/UartSkywalk.c'),
                         'fydetab-bluetooth', ('build/fydetab-bluetooth',), False),
    'FydetabAudio': (('kits/fydetabduo/FydetabAudio/FydetabAudio.cpp',), 'fydetab-audio', (), False),
    'Mali': (('kits/fydetabduo/Mali/Mali.cpp',), 'mali', (), False),
    'NativeLegacyDisplay': (('kits/fydetabduo/FydetabDisplay/NativeLegacyDisplay.cpp',), 'native-legacy-display',
                            ('build/native-legacy-display', 'drivers/GopFramebuffer'), 'object'),
    'NativeGOPPresenter': (('drivers/GopFramebuffer/NativeGOPPresenter.cpp',), 'native-gop-presenter', (), 'object'),
    'NativeKeyStoreEvents': (('drivers/AppleKeyStoreState/NativeKeyStoreEvents.cpp',), 'apple-key-store-state', (), 'object'),
    'NativeHidInput': (('kits/fydetabduo/FydetabHid/NativeHidInput.cpp',), 'fydetab-hid', ('build/fydetab-hid',), 'object'),
}

FORCE_INCLUDE = {
    'NativeLegacyDisplay': 'kits/fydetabduo/Evb10Console.h',
    'NativeGOPPresenter': 'kits/fydetabduo/Evb10Console.h',
}

RECORD = 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOPlatformExpert.cpo.json'
BSD_RECORD = 'build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837/bsd/DEVELOPMENT/if_utun.o.json'
MACHO = (0xfeedfacf, 0x100000c, 0, 1)
LC_BUILD_VERSION = 0x32
DEPLOYMENT = (2, 0x110000)


def compiler_command(record, source, destination, includes=(), force_include=None):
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
        '-I', str(ROOT / '.cache/xnu-work/osfmk'),
        '-Wno-error=unknown-warning-option',
    ])
    # Preserve the XNU record's exception for designated kernel struct
    # initializers (including the IOKit typed allocator declarations).
    if '-Wno-missing-designated-field-initializers' in arguments:
        command.append('-Wno-missing-designated-field-initializers')
    for include in includes:
        command.extend(['-I', str(ROOT / include)])
    if force_include:
        command.extend(['-include', str(ROOT / force_include)])
    return command


def check_object(path):
    data = path.read_bytes()
    magic, cpu, subtype, kind, count, _ = struct.unpack_from('<6I', data, 0)
    if (magic, cpu, subtype, kind) != MACHO:
        raise SystemExit('%s is not an ARM64 Mach-O object (magic %#x, cputype %#x, filetype %d)'
                         % (path, magic, cpu, kind))
    offset, deployment = 32, None
    for _ in range(count):
        command, length = struct.unpack_from('<II', data, offset)
        if command == LC_BUILD_VERSION:
            deployment = struct.unpack_from('<II', data, offset + 8)
        offset += length
    if deployment != DEPLOYMENT:
        raise SystemExit('%s is built for platform/deployment %s; the kernel is iOS 17.0 (%s)'
                         % (path, deployment, DEPLOYMENT))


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
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('component', choices=sorted(COMPONENTS))
    args = parser.parse_args()

    relatives, directory, includes, bound = COMPONENTS[args.component]
    out = ROOT / 'build' / directory
    out.mkdir(parents=True, exist_ok=True)
    objects, commands, logs = [], [], []
    for relative in relatives:
        source = ROOT / relative
        # The Skywalk provider needs the BSD C headers and build defines.
        record_path = ROOT / (BSD_RECORD if source.suffix == '.c' else RECORD)
        if not record_path.is_file():
            raise SystemExit('%s is missing: run "unixnu build kernel" bootstrap first' % record_path)
        record = json.loads(record_path.read_text().strip().rstrip(','))
        if not source.is_file():
            raise SystemExit('%s is missing' % source)
        destination = out / (Path(relative).stem + '.o')
        destination.unlink(missing_ok=True)
        command = compiler_command(record, source, destination, includes, FORCE_INCLUDE.get(args.component))
        commands.append(command)
        result = subprocess.run(command, cwd=record['directory'],
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        logs.append(result.stdout)
        if result.returncode:
            sys.stderr.write(result.stdout[-4000:] + '\n')
            raise SystemExit('%s: the compiler rejected %s' % (args.component, relative))
        if not destination.is_file():
            raise SystemExit('%s: the compiler produced no object for %s' % (args.component, relative))
        check_object(destination)
        objects.append(destination)
    (out / 'compile-command.json').write_text(json.dumps(commands[0] if len(commands) == 1 else commands, indent=2) + '\n')
    (out / 'compile.log').write_text(''.join(logs))

    archive = out / ('lib' + args.component + '.a')
    archive.unlink(missing_ok=True)
    if bound:
        maker = 'scripts/bind-sdmmc-storage.py' if bound is True else 'stage archive script'
        print('%s: -Werror build and ARM64/iOS 17 object audit passed; archive comes from %s' % (args.component, maker))
        return
    subprocess.run([ar_tool(), 'rcs', str(archive)] + [str(path) for path in objects], check=True)
    print('%s: -Werror build and ARM64/iOS 17 object audit passed -> %s' % (args.component, archive))


if __name__ == '__main__':
    main()
