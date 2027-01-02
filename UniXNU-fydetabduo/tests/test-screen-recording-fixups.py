"""Host tests for 21H461 screen recording fixes: QuartzCore GPU clone fixups,
NativeLegacyDisplay color_remap_mode slots 206/207, and AVE2 sandbox grant."""
import os
from pathlib import Path
import subprocess
import tempfile
import tomllib
import unittest

DEVICE = Path(__file__).resolve().parents[1]
BOARD = DEVICE / "board.toml"
DISPLAY_CPP = DEVICE / "package/FydetabDisplay/NativeLegacyDisplay.cpp"
DISPLAY_ABI = DEVICE / "scripts/build-native-legacy-display.py"
AVE2_CPP = DEVICE / "package/FydetabVenc/FydetabAve2.cpp"

EXPECTED_FIXUPS = {
    0x2930090: ("08456839", "28008052"),  # IOMFBDisplay::clone_update
    0x2939f40: ("16008052", "1f2003d5"),  # IOMFBDisplay::copy_surface (keep GPU on rotation/transform)
    0x2939f84: ("08456839", "28008052"),  # IOMFBDisplay::copy_surface (skip IOSA)
    0x271f7e4: ("08456839", "28008052"),  # CA::OGL::MetalContext::copy_surface
}

EXPECTED_MEDIATOOLBOX_FIXUPS = {
    0x37edc54: ("22008052", "82008052"),  # maximumStoragePages default 1 -> 4 (4*4096 = 16384 B parity with J120)
    0x39d4e4c: ("ff5b00f9", "ffbb00b9"),  # PartialSampleTable retry: clear direction [sp,#0xb8] to prevent infinite loop
}


class ScreenRecordingFixups(unittest.TestCase):
    def test_board_toml_quartzcore_fixups_and_limits(self):
        cfg = tomllib.loads(BOARD.read_text())
        payload = cfg["payload"]
        fixups = payload["text_fixups"]
        self.assertLessEqual(len(fixups), 32, "CS_TEXT_FIXUP_MAX exceeded")
        base_args = " ".join(payload["kernel_args"]).encode("utf-8")
        self.assertLess(len(base_args), 880, "board.toml base kernel_args >= 880 bytes")

        found = {}
        for row in fixups:
            parts = row.split(",")
            if len(parts) == 4 and parts[0] == "dyld_shared_cache_arm64.03":
                off = int(parts[1], 16)
                if off in EXPECTED_FIXUPS:
                    found[off] = (parts[2].lower(), parts[3].lower())
        self.assertEqual(found, EXPECTED_FIXUPS)

        # Optional live verification against local 21H461 dyld_shared_cache_arm64.03.
        dsc03 = os.environ.get("FYDETAB_DSC03")
        if dsc03 and Path(dsc03).is_file():
            with open(dsc03, "rb") as f:
                for off, (orig_hex, _) in EXPECTED_FIXUPS.items():
                    f.seek(off)
                    got = f.read(4).hex()
                    self.assertEqual(got, orig_hex, f"DSC03 mismatch at {off:#x}")

        mt_found = {}
        for row in fixups:
            parts = row.split(",")
            if len(parts) == 4 and parts[0] == "dyld_shared_cache_arm64.07":
                off = int(parts[1], 16)
                if off in EXPECTED_MEDIATOOLBOX_FIXUPS:
                    mt_found[off] = (parts[2].lower(), parts[3].lower())
        self.assertEqual(mt_found, EXPECTED_MEDIATOOLBOX_FIXUPS)

        dsc07 = os.environ.get("FYDETAB_DSC07")
        if dsc07 and Path(dsc07).is_file():
            with open(dsc07, "rb") as f:
                for off, (orig_hex, _) in EXPECTED_MEDIATOOLBOX_FIXUPS.items():
                    f.seek(off)
                    got = f.read(4).hex()
                    self.assertEqual(got, orig_hex, f"DSC07 mismatch at {off:#x}")

    def test_ave2_sandbox_grant_property(self):
        text = AVE2_CPP.read_text()
        idx_grant = text.index('service->setProperty("NativeSandboxGrantProcess", "videocodecd,mediaserverd,replayd,mediaplaybackd,avconferenced");')
        idx_reg = text.index("service->registerService();")
        self.assertLess(idx_grant, idx_reg, "NativeSandboxGrantProcess must be set before registerService()")

    def test_display_color_remap_abi_and_runtime_asan(self):
        abi = DISPLAY_ABI.read_text()
        for needle in (
            "elif i==206:header+=' virtual IOReturn get_color_remap_mode(uint32_t *);",
            "elif i==207:header+=' virtual IOReturn set_color_remap_mode(uint32_t);",
            "0xfffffff005795d78",
            "0xfffffff005795de4",
            "__ZN19NativeLegacyDisplay20get_color_remap_modeEPj",
            "__ZN19NativeLegacyDisplay20set_color_remap_modeEj",
        ):
            self.assertIn(needle, abi)

        driver = DISPLAY_CPP.read_text()
        self.assertIn("uint32_t colorRemapMode=0;", driver)
        start = driver.index("    IOReturn get_color_remap_mode(")
        end = driver.index("    // Selector 74", start)
        methods = driver[start:end].replace(" override", "")

        src = r"""
#include <cassert>
#include <cstdint>
#include <cstdio>
using IOReturn = int;
static constexpr IOReturn kIOReturnSuccess = 0, kIOReturnBadArgument = -536870206;
struct MockDisplay {
    uint32_t colorRemapMode = 0;
""" + methods + r"""
};
int main() {
    MockDisplay d;
    uint32_t mode = 99;
    assert(d.get_color_remap_mode(nullptr) == kIOReturnBadArgument);
    assert(d.get_color_remap_mode(&mode) == kIOReturnSuccess && mode == 0);
    assert(d.set_color_remap_mode(2) == kIOReturnSuccess);
    assert(d.get_color_remap_mode(&mode) == kIOReturnSuccess && mode == 2);
    assert(d.set_color_remap_mode(0) == kIOReturnSuccess);
    assert(d.get_color_remap_mode(&mode) == kIOReturnSuccess && mode == 0);
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as td:
            exe = Path(td) / "color_remap"
            subprocess.run(
                ["c++", "-std=c++17", "-Wall", "-Wextra", "-Werror",
                 "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                 "-x", "c++", "-", "-o", str(exe)],
                input=src, text=True, check=True,
            )
            subprocess.run([str(exe)], check=True, timeout=10)


if __name__ == "__main__":
    unittest.main()
