#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build the live RK3588 encoder with the 21H461 Fydetab user client.

The common package combines register access and its trace replay tool in one
translation unit. Take just the audited functions from the pinned revision.
No recordings, generated pictures, stack painting or user memory dumps.
"""
from hashlib import sha256
from importlib.util import module_from_spec, spec_from_file_location
from pathlib import Path

# UniXNU-rk3588-common 10df4ce8b58a. Re-audit all offsets on update.
HASHES = {
    "build-rk3588-venc.py": "f7bfcfba3e14d529a641caa44791ff2c14f34a2eb6dfb91d2da857235b5b40cf",
    "Rk3588Venc.cpp": "97c635c102622a3276f94ea201f6d125aedce8da0fa4c10bf3af11f2665a4687",
    "Rk3588VencCore.cpp": "d691ff1062e3d6fb880bec7898c2f9d1b58d9ee94f8c7a19b1be46469331d15b",
    "Rk3588VencAve2.cpp": "8d13899997491aab0ec0f641ab856642cf283412436c71f45428ec1a6302f76a",
}


def verify_surface(kernel):
    """Check the slid IOSurfaceRoot::createSurface entry in the actual prelink."""
    import struct
    if len(kernel) < 32 or struct.unpack_from("<II", kernel) != (0xfeedfacf, 0x0100000c):
        return False
    count, size = struct.unpack_from("<II", kernel, 16)
    cursor, end = 32, 32 + size
    if end > len(kernel) or count > size // 8:
        return False
    address = 0xfffffff004baaa24
    match = 0
    for _ in range(count):
        if cursor + 8 > end:
            return False
        cmd, n = struct.unpack_from("<II", kernel, cursor)
        if n < 8 or n & 7 or cursor + n > end:
            return False
        if cmd == 0x19:  # LC_SEGMENT_64
            if n < 72:
                return False
            base, span, offset, size = struct.unpack_from("<QQQQ", kernel, cursor + 24)
            if base <= address < base + span:
                pos = offset + address - base
                if (address + 8 > base + min(span, size) or offset + size > len(kernel)
                        or kernel[pos:pos + 8] != bytes.fromhex("030080d2eaffff17")):
                    return False
                match += 1
        cursor += n
    return cursor == end and match == 1


def checked(path):
    raw = path.read_bytes()
    if sha256(raw).hexdigest() != HASHES[path.name]:
        raise SystemExit(f"Review encoder ABI changes before updating {path}")
    return raw.decode()


def omit(text, begin, end):
    i = text.index(begin)
    return text[:i] + text[text.index(end, i):]


def generate(data, out):
    out.mkdir(parents=True, exist_ok=True)
    soc = checked(data / "Rk3588Venc.cpp")
    soc = omit(soc, '#include "VencTrace.inc"', 'extern "C" vm_offset_t')
    soc = omit(soc, "uint32_t gMode;", "uint64_t nowUs()")
    soc = omit(soc, "void lookBlock()", "bool softReset()")
    soc = soc[:soc.index("// ---- the self-test")] + "}  // namespace\n"
    (out / "VencSoc.inc").write_text(soc)

    core = checked(data / "Rk3588VencCore.cpp")
    core = omit(core, "constexpr uintptr_t kPaintBytes", "uint64_t gBlockUs;")
    core = omit(core, "void dumpBytes(", "void registerOnce()")
    core = omit(core, 'extern "C" void rk3588_venc_core_selftest(', "// The core runs on a thread")
    core = omit(core, "  uintptr_t top;", "} gThread;")
    core = core.replace("  gThread.top = paintStack();\n", "")
    core = omit(core, '  printf("rk3588-venc: core stream %ux%u closed:', "  IOFree(s,")
    # MPP raises level_idc for frame size alone. Check both MaxFS and MaxMBPS
    # on padded macroblocks (H.264 Annex A, Table A-1). Keep the 4.0 floor.
    core = core.replace("  params.motionInfo = 1;", """  params.motionInfo = 1;
  if (!s->settings.hevc) {
    const uint64_t blocks = (s->yStride / 16) * (s->vStride / 16);
    const uint64_t rate = blocks * params.fpsNum, den = params.fpsDen;
    if (blocks <= 8192 && rate <= 245760 * den) params.level = 40;
    else if (blocks <= 8704 && rate <= 522240 * den) params.level = 42;
    else if (blocks <= 22080 && rate <= 589824 * den) params.level = 50;
    else params.level = 51;  // covers all remaining board sizes at up to 60 fps
  }""")
    (out / "Rk3588VencCore.cpp").write_text(core)

    ave = checked(data / "Rk3588VencAve2.cpp")
    start = ave.index("// The plug-in keeps its request records")
    end = ave.index("  return surface;\n}", ave.index("OSObject *createDataSurface")) + len("  return surface;\n}")
    surfaces = "// SPDX-License-Identifier: BSD-2-Clause-Patent\n" + ave[start:end] + "\n"
    surfaces = surfaces.replace("if (lock) IOLockLock(lock);", "if (!lock) return false;\n    IOLockLock(lock);")
    surfaces = surfaces.replace("length = memory->getLength();",
                                """length = memory->getLength();
    if (!length || length > map->getLength()) { release(); return false; }""")
    surfaces = omit(surfaces, '    printf("rk3588-venc: ave2: no IOSurface creator', "    return nullptr;")
    surfaces = surfaces.replace('  properties->setObject("IOSurfaceIsGlobal", kOSBooleanTrue);\n', '')
    (out / "Ave2Surface.inc").write_text(surfaces)


def main():
    builder = Path(__file__).with_name("build-rk3588-venc.py")
    checked(builder)
    spec = spec_from_file_location("rk3588_venc", builder)
    common = module_from_spec(spec)
    spec.loader.exec_module(common)
    generate(common.DATA, common.OUT)
    board = common.TREE / "kits/fydetabduo/FydetabVenc"
    common.SOURCES = [board / "VencPlatform.cpp", common.OUT / "Rk3588VencCore.cpp",
                      board / "FydetabAve2.cpp"]
    # None of the three selected units include the replay trace data.
    common.write_trace_include = lambda traces, dest: None
    # Preserve the XNU C++ record's KALLOC_TYPE_DEFINE compatibility flag.
    # Newer clang diagnoses the intentionally omitted XNU statistics fields.
    original_command = common.compiler_command

    def kernel_command(record, source, destination, c_flags=None):
        command = original_command(record, source, destination, c_flags)
        compat = "-Wno-missing-designated-field-initializers"
        if c_flags is None and compat in record["arguments"]:
            command.append(compat)
        return command

    common.compiler_command = kernel_command
    common.main()


if __name__ == "__main__":
    main()
