"""21H461 prelink checks and RKVENC0 platform tests with simulated MMIO."""
import os
from pathlib import Path
import runpy
import struct
import subprocess
import sys
import tempfile
import unittest

BOARD = Path(__file__).resolve().parents[1]
BUILDER = runpy.run_path(str(BOARD / "scripts/build-fydetabduo-venc.py"))
VERIFY = BUILDER["verify_surface"]
COMMON = BOARD.parent / "refs/UniXNU-rk3588-common/scripts/data/Rk3588Venc"
PACKAGE = BOARD / "package/FydetabVenc"


def write_settings(out):
    BUILDER["generate"](COMMON, out)
    core = (out / "Rk3588VencCore.cpp").read_text()
    block = core[core.index("  VencParams params = {};"):core.index("  s->rc = venc_core_create(")]
    (out / "Settings.inc").write_text(block)


def write_platform(out):
    source = (PACKAGE / "VencPlatform.cpp").read_text()
    source = source[source.index('extern "C" vm_offset_t ml_io_map_unmappable'):]
    # The simulated device has no posted writes. Use a portable barrier on the host.
    source = source.replace('__asm__ volatile("dsb sy" ::: "memory");',
                            '__atomic_thread_fence(__ATOMIC_SEQ_CST);')
    (out / "PlatformUnderTest.inc").write_text(source)


def fixture():
    data = bytearray(256)
    struct.pack_into("<6I", data, 0, 0xfeedfacf, 0x0100000c, 0, 2, 1, 72)
    struct.pack_into("<II16sQQQQ", data, 32, 0x19, 72, b"__PRELINK_TEXT",
                     0xfffffff004baaa00, 96, 128, 96)
    data[164:172] = bytes.fromhex("030080d2eaffff17")
    return data


class VencBuild(unittest.TestCase):
    def test_avc_levels(self):
        # Compile the actual generated settings block with the common ABI.
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp)
            write_settings(out)
            (out / "levels.cpp").write_text("""
#include <cassert>
#include "Rk3588Venc.h"
#include "core/VencCore.h"
static int level(uint32_t w, uint32_t h, uint32_t fps, uint32_t den = 1, uint32_t hevc = 0) {
  struct { Rk3588VencCoreSettings settings; uint32_t yStride, vStride; }
      stream{{w, h, 8000000, fps, den, 0, hevc}, (w + 15) & ~15u, (h + 15) & ~15u};
  auto *s = &stream;
#include "Settings.inc"
  return params.level;
}
int main() {
    assert(level(1080, 1920, 60) == 42);
    assert(level(1920, 1080, 60000, 1001) == 42);
    assert(level(1080, 1728, 60) == 42);
    assert(level(1920, 1080, 30) == 40);
    assert(level(2048, 1024, 30) == 40);
    assert(level(2048, 1026, 20) == 42);
    assert(level(2048, 1088, 60) == 42);
    assert(level(2048, 1090, 20) == 50);
    assert(level(2048, 1536, 48) == 50);
    assert(level(2048, 1536, 49) == 51);
    assert(level(1600, 2560, 0, 0) == 50);
    assert(level(2560, 1600, 60000, 1001) == 51);
    assert(level(1600, 2560, 60, 1, 1) == 0);
}
""")
            subprocess.run(["c++", "-std=c++17", "-Wall", "-Wextra", "-Werror",
                            "-I", COMMON, out / "levels.cpp", "-o", out / "levels"], check=True)
            subprocess.run([out / "levels"], check=True)

    def test_local_mpp(self):
        # Only use a local source tree. The common builder checks it against
        # the lock before compiling and must never download during this test.
        fetch = runpy.run_path(str(COMMON / "core/fetch_mpp.py"))
        cache = BOARD.parent / ".cache/mpp" / fetch["read_lock"]()["commit"]
        if not os.environ.get("MPP") and not (cache / "mpp").is_dir():
            self.skipTest("No local MPP source. Set MPP or build the display kernel first.")
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp)
            write_platform(out)
            write_settings(out)
            # MPP's list_entry uses a null-based offset macro. Run ASan on
            # the pinned C sources and both ASan and UBSan on board code.
            env = dict(os.environ, MPP=os.environ.get("MPP") or str(cache),
                       CC="cc -fsanitize=address", SAN="", OURS_ONLY="")
            archive = str(out / "libvenccore.a")
            link = ["-Wl,--whole-archive", archive, "-Wl,--no-whole-archive"]
            if sys.platform == "darwin":
                # Reuse just the Linux UAPI type shims. The other shim
                # directories would shadow macOS libc and pthread headers.
                for name in ("linux", "asm"):
                    (out / name).symlink_to(COMMON / "core/kernel/include" / name, target_is_directory=True)
                (out / "endian.h").write_text("""#include <machine/endian.h>
#define __BYTE_ORDER BYTE_ORDER
#define __LITTLE_ENDIAN LITTLE_ENDIAN
#define __BIG_ENDIAN BIG_ENDIAN
#define htobe16 __builtin_bswap16
#define htobe32 __builtin_bswap32
#define htobe64 __builtin_bswap64
#define be32toh __builtin_bswap32
""")
                env["C_INCLUDE_PATH"] = tmp
                link = ["-Wl,-force_load," + archive]
            subprocess.run(["sh", COMMON / "core/build-host.sh", out], env=env, check=True, timeout=180)
            binary = out / "mpp-test"
            subprocess.run(["c++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-O1",
                            "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                            "-DFYDETAB_MPP_HOST", "-I", out, "-I", PACKAGE, "-I", COMMON,
                            PACKAGE / "tests/VencPlatformHost.cpp", PACKAGE / "tests/VencMppHost.cpp",
                            *link, "-lpthread", "-lm", "-o", binary], check=True)
            subprocess.run([binary], check=True, timeout=90, cwd=out)

    def test_platform_lifecycle(self):
        with tempfile.TemporaryDirectory() as tmp:
            binary = Path(tmp) / "platform"
            write_platform(Path(tmp))
            subprocess.run(["c++", "-std=c++17", "-Wall", "-Wextra", "-Werror",
                            "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                            "-I", tmp, "-I", PACKAGE, "-I", COMMON,
                            PACKAGE / "tests/VencPlatformHost.cpp", "-o", binary], check=True)
            # Each process starts with the same zero-initialized globals as a cold boot.
            for case in ("off hole nochosen loader notable nokept outside-bs outside-splash-tail pil "
                         "mapfail idle power memory gate id mmu0 mmu1 busy stale nomap "
                         "ok overflow link bus timeout preflight").split():
                with self.subTest(case=case):
                    subprocess.run([binary, case], check=True, timeout=10, stdout=subprocess.DEVNULL)

    def test_abi_is_bound_to_slid_address(self):
        data = fixture()
        self.assertTrue(VERIFY(data))
        data[172:180] = data[164:172]
        data[164] ^= 1
        self.assertFalse(VERIFY(data))
        data = fixture()
        struct.pack_into("<Q", data, 56, 0xfffffff005baaa00)
        self.assertFalse(VERIFY(data))

    def test_truncated_or_invalid_load_commands(self):
        data = fixture()
        for n in range(224):
            self.assertFalse(VERIFY(data[:n]))
        for off, val in [(0, 0), (4, 0), (16, 2), (20, 80), (36, 0), (36, 16), (36, 73),
                         (64, 36), (72, 0xfffffff0), (80, 43)]:
            bad = fixture()
            struct.pack_into("<I", bad, off, val)
            self.assertFalse(VERIFY(bad), (off, val))
