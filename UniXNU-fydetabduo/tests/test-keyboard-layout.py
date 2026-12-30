"""Regression checks for docked Wildcat geometry on iPadOS 17.7.11 (21H461)."""
import ctypes
import hashlib
import os
import platform
import struct
import subprocess
import tempfile
import tomllib
import unittest
from pathlib import Path


BOARD = Path(__file__).resolve().parents[1] / "board.toml"
CACHE = "dyld_shared_cache_arm64.03"
CRESCENDO = 0x348D4CC
CHECK = CRESCENDO + 8
BRANCH = 0x3703094
RESUME = BRANCH + 4
NO_STRETCH = 0x37030EC
PAIRS = {(768, 800), (1024, 1280)}


def branch_target(pc, code):
    opcode, = struct.unpack("<I", code)
    assert opcode >> 26 == 0b000101
    return pc + 4 * ((opcode & 0x1FFFFFF) - (opcode & 0x2000000))


class KeyboardLayoutTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        board = tomllib.loads(BOARD.read_text())
        assert board["board"]["os_profile"] == "ipados-17.7.11-21H461"
        cls.records = {}
        for row in board["payload"]["text_fixups"]:
            name, offset, before, after = row.split(",")
            if name != CACHE:
                continue
            pos = int(offset, 16)
            assert pos not in cls.records and len(before) == len(after)
            cls.records[pos] = bytes.fromhex(before), bytes.fromhex(after)
        cls.parts = [cls.records[CHECK + i] for i in range(0, 64, 16)]
        cls.check = b"".join(new for _, new in cls.parts)
        cls.branch = cls.records[BRANCH][1]

    def test_complete_width_guard(self):
        # A branch into a partial block would be unsafe. Both exits must
        # reach the original method, without a call or a stack adjustment.
        self.assertEqual(self.records[CRESCENDO][1].hex(), "00008052c0035fd6")
        original = self.records[CRESCENDO][0] + b"".join(old for old, _ in self.parts)
        self.assertEqual(hashlib.sha256(original).hexdigest(),
                         "4355ccef2b875830cf8943bef09a3c7c588bac94b1b4e4a9f627c0d73ee23d5c")
        self.assertEqual([len(new) for _, new in self.parts], [16] * 4)
        self.assertEqual(self.records[BRANCH][0].hex(), "c0020054")
        self.assertEqual(branch_target(BRANCH, self.branch), CHECK)
        self.assertEqual(branch_target(CHECK + 56, self.check[56:60]), NO_STRETCH)
        self.assertEqual(branch_target(CHECK + 60, self.check[60:]), RESUME)
        self.assertTrue(self.records.keys().isdisjoint(
            {0x36B2854, 0x36B2864, 0x36B2874, 0x36E11A0}))

    @unittest.skipUnless(os.getenv("FYDETAB_DYLD_DIR"), "set FYDETAB_DYLD_DIR to the 21H461 cache directory")
    def test_source_cache(self):
        with (Path(os.environ["FYDETAB_DYLD_DIR"]) / CACHE).open("rb") as f:
            for pos, (old, _) in self.records.items():
                f.seek(pos)
                self.assertEqual(f.read(len(old)), old, hex(pos))
            # Include the unmodified FCMP, the fallback, and the NO exit.
            f.seek(BRANCH - 4)
            self.assertEqual(hashlib.sha256(f.read(96)).hexdigest(),
                             "061ee097ecb5a621e4966075fcebd592a96d5acf6e2db672b6ca4fb3ed670a2e")

    def test_docked_key_edges(self):
        # The letter row ends at 930/695 pt. Delete occupies the remaining
        # space. Return and the right-hand shift also end at the outer edge.
        for width, panel, delete_x, return_x in ((1024, 1280, 930, 866), (768, 800, 695, 650)):
            inset = (panel - width) / 2
            self.assertGreater(inset + width * (panel / width), panel)  # boot-43
            self.assertEqual(panel - (inset + width), inset)
            for x in (0, delete_x, return_x):
                self.assertTrue(0 <= inset + x < inset + width <= panel)

    @unittest.skipUnless(platform.system() == "Darwin" and platform.machine() == "arm64",
                         "requires Apple Silicon")
    def test_native_width_decision(self):
        # Assemble an independent reference with the original relative
        # addresses. Compare its bytes with the board before exercising it.
        asm = f"""
.text
.p2align 2
.globl _check_bytes
_check_bytes:
Lcheck:
  b.eq Lno
  fmov x8, d8
  mov x9, #0x4090000000000000
  cmp x8, x9
  b.eq Llandscape
  mov x9, #0x4088000000000000
  cmp x8, x9
  b.ne Lnormal
  mov x9, #0x4089000000000000
  b Lmatch
Llandscape:
  mov x9, #0x4094000000000000
Lmatch:
  fmov x8, d0
  cmp x8, x9
  b.ne Lnormal
Lno:
  b Loff
Lnormal:
  b Lresume
  .space {BRANCH - CHECK} - (. - Lcheck) - 12
.globl _probe
_probe:
  str d8, [sp, #-16]!
  fmov d8, d1
  fcmp d8, d0
.globl _jump_bytes
_jump_bytes:
  b Lcheck
Lresume:
  mov w0, #1
  ldr d8, [sp], #16
  ret
  .space {NO_STRETCH - RESUME} - (. - Lresume)
Loff:
  mov w0, #0
  ldr d8, [sp], #16
  ret
"""
        with tempfile.TemporaryDirectory() as td:
            lib = Path(td) / "layout.dylib"
            subprocess.run(["cc", "-dynamiclib", "-x", "assembler", "-", "-o", str(lib)],
                           input=asm, text=True, check=True)
            image = ctypes.CDLL(str(lib))
            self.assertEqual(ctypes.string_at(image.check_bytes, 64), self.check)
            self.assertEqual(ctypes.string_at(image.jump_bytes, 4), self.branch)
            probe = image.probe
            probe.argtypes = [ctypes.c_double, ctypes.c_double]
            probe.restype = ctypes.c_int
            widths = (320, 375, 400, 767.5, 768, 768.5, 800, 834, 1023.5, 1024, 1024.5, 1194, 1280)
            for tree in widths:
                for half_pt in range(1, 2733):
                    panel = half_pt / 2
                    resume = tree != panel and (tree, panel) not in PAIRS
                    self.assertEqual(probe(panel, tree), resume, (tree, panel))


if __name__ == "__main__":
    unittest.main()
