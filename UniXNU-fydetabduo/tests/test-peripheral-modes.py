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
    def test_partial_publish_overrides_stay_in_staging(self):
        # Run only the output path assignments. Never build or copy an image.
        pack = (DEVICE / "scripts/pack-fydetabduo-esp.sh").read_text()
        paths = pack.split('if [ "$PUBLISH" = "1" ]; then\n', 1)[1].split('  SRC_SHA=', 1)[0]
        command = paths + '\n printf "%s\\n" "$PUB_3B" "$PUB_P2" "${PUB_DUAL:-}"'
        names = ("PUBLISH_ESP_3B", "PUBLISH_ESP_P2", "PUBLISH_ESP_DUALBOOT")
        files = ("esp-phase3b.img", "esp-phase2.img", "esp-dualboot.img")
        stage = "temporary output/"
        for mask in range(8):
            env = {key: stage + "custom-" + files[i]
                   for i, key in enumerate(names) if mask & (1 << i)}
            base = stage if mask else "/Volumes/XW-Data/fydetab-unixnu/images/"
            expected = [env.get(k, base + f) for k, f in zip(names, files)]
            with self.subTest(mask=mask):
                self.assertEqual(subprocess.check_output(
                    ["bash", "-eu", "-c", command], env=dict(env, PATH=os.environ["PATH"]),
                    text=True).splitlines(), expected)
        self.assertIn('--output "$PUB_DUAL"', pack)
        bad = subprocess.run(["bash", "-eu", "-c", command], text=True, capture_output=True,
                             env=dict(PATH=os.environ["PATH"], PUBLISH_ESP_3B="./esp-dualboot.img"))
        self.assertNotEqual(bad.returncode, 0)
        self.assertIn("would overwrite", bad.stderr)

    def test_mic_matrix_uses_the_gui_log_controls(self):
        args = " ".join(tomllib.loads((DEVICE / "board.toml").read_text())["payload"]["kernel_args"])
        base = f'[boot]\ndefault = "xnu-gui-log"\n[[entry]]\nid = "xnu"\ntitle = "GUI"\nargs = "{args}"\n'
        with patch.dict(os.environ, FYDETAB_DIAG="mic"):
            api = runpy.run_path(str(PATCHER))
        text, count = api["add_variants"](base)
        self.assertEqual(count, 6)
        self.assertEqual(api["add_variants"](text), (text, 0))
        config = tomllib.loads(text)
        normal, combined, diag = config["entry"][:3]
        self.assertEqual(normal["args"], args)
        self.assertEqual(diag["id"], "xnu-diag")
        self.assertEqual(diag["confirm_titles"], ["Both off", "BT only", "VENC only"])
        self.assertTrue(diag["confirm"])
        api["check_diagnostics"](config)
        for extra, (bt, venc) in zip(diag["confirm_args"], [(0, 0), (2, 0), (0, 1)], strict=True):
            effective = diag["args"] + " " + extra
            self.assertLess(len(effective.encode("ascii")), 1000)
            self.assertCountEqual(effective.split(), combined["args"].replace(
                "fydetab-bt=2", f"fydetab-bt={bt}").replace(
                "fydetab-venc=1", f"fydetab-venc={venc}").split())
        for key, value in (("confirm_args", ["fydetab-venc=1"] * 3),
                           ("confirm_titles", diag["confirm_titles"][::-1]),
                           ("args", diag["args"].replace("mali-timeline=1", "")),
                           ("args", diag["args"] + " " + "z" * 13)):
            with self.subTest(key=key), patch.dict(diag, {key: value}), self.assertRaises(ValueError):
                api["check_diagnostics"](config)
        with patch.dict(config["boot"], default="xnu-diag"), self.assertRaises(ValueError):
            api["check_diagnostics"](config)

    def test_merged_length_checks_include_confirmed_args(self):
        check = runpy.run_path(str(DEVICE / "scripts/merge-dualboot-esp.py"))["max_cmdline_bytes"]
        entry = dict(id="macos-bound-log", args="a" * 980, confirm="Choose",
                     confirm_args=["x", "y" * 18], confirm_titles=["A", "B"])
        self.assertEqual(check(entry), 999)
        for extra in (["x", "y" * 19], ["x"], "wrong", ["x", 1]):
            with patch.dict(entry, confirm_args=extra), self.assertRaises(ValueError):
                check(entry)
        for changes in (dict(args="a" * 999, confirm_titles=["A"], confirm_args=[""]),
                        dict(confirm=True), dict(confirm_args=[], confirm_titles=[])):
            with patch.dict(entry, changes), self.assertRaises(ValueError):
                check(entry)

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
