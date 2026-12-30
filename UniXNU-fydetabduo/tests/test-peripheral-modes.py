"""Board diagnostic menu isolation and CoreAudio capture lifecycle."""
import os
from pathlib import Path
import platform
import runpy
import subprocess
import tempfile
import tomllib
import unittest
from unittest.mock import patch

DEVICE = Path(__file__).resolve().parents[1]
PATCHER = DEVICE / "scripts/patch-fydetab-toml.py"


class DiagnosticMenu(unittest.TestCase):
    def test_trials_are_mutually_exclusive(self):
        payload = tomllib.loads((DEVICE / "board.toml").read_text())["payload"]
        args = " ".join(payload["kernel_args"])
        self.assertLess(len(args.encode()), 880)
        original = f'[boot]\ndefault = "xnu"\n[[entry]]\nid = "xnu"\ntitle = "GUI"\nargs = "{args}"\n'
        mic_raw = ["fydetab-pdm=1", "fydetab-mic-gain=1"]
        limits = ["outside-bs=0", "outside-splash-tail=0"]
        gui_log = ["fydetab-pdm=1", "fydetab-bt=2", "fydetab-venc=1", *limits]
        adt = payload["adt"]
        self.assertFalse(adt.get("loader_inputs"))
        self.assertEqual(adt["owned_memory_outside_ranges"], 8)
        self.assertEqual(adt["owned_memory_outside_reserved"],
                         ["0x62000000:0x200000", "0x6a000000:0x3000000"])
        for profile, expected in [(None, mic_raw), ("pdm", mic_raw),
                                  ("uart9", ["fydetab-bt=1"]), ("audio", [])]:
            with self.subTest(profile=profile), patch.dict(os.environ):
                if profile is None:
                    os.environ.pop("FYDETAB_DIAG", None)
                else:
                    os.environ["FYDETAB_DIAG"] = profile
                api = runpy.run_path(str(PATCHER))
                text, count = api["add_variants"](original)
                self.assertEqual(count, 6)
                self.assertEqual(api["add_variants"](text), (text, 0))
                config = tomllib.loads(text)
                api["check_diagnostics"](config)
                entries = config["entry"]
                self.assertEqual([e["id"] for e in entries], [
                    "xnu", "xnu-gui-log", "xnu-diag", "xnu-audio-test", "xnu-cpu-fb", "xnu-ram", "xnu-console"])
                for entry in entries:
                    tokens = entry["args"].split()
                    self.assertLess(len(entry["args"].encode()), 1000)
                    trials = [t for t in tokens if t.split("=")[0] in (
                        "fydetab-pdm", "fydetab-mic-gain", "fydetab-bt", "fydetab-venc",
                        "outside-bs", "outside-splash-tail")]
                    if entry["id"] == "xnu-diag":
                        self.assertEqual(trials, expected)
                    elif entry["id"] == "xnu-gui-log":
                        self.assertEqual(trials, gui_log)
                    else:
                        self.assertEqual(trials, [])
                    self.assertEqual("mali-timeline=1" in tokens, entry["id"] == "xnu-gui-log")
                    if entry["id"] == "xnu-diag" and profile == "audio":
                        self.assertIn("evb10-bt=audiomxd", tokens)
                if profile != "audio":
                    config["boot"]["default"] = "xnu-diag"
                    with self.assertRaises(ValueError):
                        api["check_diagnostics"](config)
                    config["boot"]["default"] = "xnu-gui-log"
                for limit in limits:
                    saved = entries[1]["args"]
                    for replacement in ("", limit[:-1] + "1", limit + " " + limit):
                        entries[1]["args"] = saved.replace(limit, replacement)
                        with self.assertRaises(ValueError):
                            api["check_diagnostics"](config)
                    entries[1]["args"] = saved
                for extra in (" fydetab-bt=1", " fydetab-mic-gain=1", " fydetab-venc=1",
                              " outside-bs=0", " outside-splash-tail=0"):
                    entries[0]["args"] += extra
                    with self.assertRaises(ValueError):
                        api["check_diagnostics"](config)
                    entries[0]["args"] = entries[0]["args"][:-len(extra)]
                entries[1]["args"] += " fydetab-mic-gain=1"
                with self.assertRaises(ValueError):
                    api["check_diagnostics"](config)
                entries[1]["args"] = entries[1]["args"][:-len(" fydetab-mic-gain=1")]

    def test_reject_unknown_profile(self):
        with patch.dict(os.environ, FYDETAB_DIAG="all"), self.assertRaises(SystemExit):
            runpy.run_path(str(PATCHER))


class AudioInput(unittest.TestCase):
    def compile_run(self, name, *extra):
        with tempfile.TemporaryDirectory() as d:
            binary = Path(d) / name
            subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                            "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                            "-I", DEVICE / "package/FydetabAudio",
                            DEVICE / "hal/tests" / (name + ".c"), *extra, "-o", binary], check=True)
            subprocess.run([binary], check=True)

    def test_input_demand(self):
        self.compile_run("test-input")

    @unittest.skipUnless(platform.system() == "Darwin", "requires the macOS CoreAudio SDK")
    def test_hal_callbacks(self):
        self.compile_run("test-plugin", "-framework", "CoreFoundation", "-framework", "IOKit",
                         "-framework", "CoreAudio")


if __name__ == "__main__":
    unittest.main()
