"""Exercise FydeOS ESP updates and log uploads without opening a host block device."""

import contextlib
import hashlib
import io
import json
import os
from pathlib import Path
import stat
import struct
import zlib
from types import SimpleNamespace
import unittest
from unittest.mock import patch
from urllib.error import HTTPError, URLError


SCRIPT = Path(__file__).resolve().parents[1] / "scripts/fydeos-lan-flash-sd.sh"
PROGRAM = compile(SCRIPT.read_text().split("<<'PY'\n", 1)[1].rsplit("\nPY", 1)[0], str(SCRIPT), "exec")
SIZE = 256 << 20
CHUNK = 4 << 20
PART = "/dev/mmcblk1p2"


class EspOnlyTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        block = bytearray(CHUNK)
        block[82:90] = b"FAT32   "
        block[510:512] = b"\x55\xaa"
        cls.first, cls.other = bytes(block), bytes(CHUNK)
        cls.image = [cls.first] + [cls.other] * (SIZE // CHUNK - 1)
        digest = hashlib.sha256()
        for data in cls.image:
            digest.update(data)
        cls.sha = digest.hexdigest()

    def setUp(self):
        self.meta = {"type": "SD", "start": "20480", "size": "524288", "dev": "1:2", "mounts": ""}
        self.stream = iter(self.image)
        self.expected = self.sha
        self.content_length = SIZE
        self.corrupt = False
        self.writes = []
        self.status = None

    def exercise(self, mode="esp-only"):
        with contextlib.ExitStack() as stack:
            def mock(name, **kwargs):
                return stack.enter_context(patch(name, **kwargs))

            mock("sys.argv", new=["-", "http://example.invalid", mode, self.expected])
            mock("os.path.exists", return_value=True)
            mock("builtins.open", side_effect=lambda path: io.StringIO(self.meta[Path(path).name]))
            mock("pathlib.Path.read_text", new=lambda path: self.meta[path.name])
            def download(url, timeout):
                if url == "http://example.invalid/dualboot-status" and self.status is not None:
                    return io.BytesIO(json.dumps(self.status).encode())
                self.assertEqual(url, "http://example.invalid/p2-esp.img")
                response = io.BytesIO()
                response.headers = {"Content-Length": str(self.content_length)}
                response.read = lambda n: next(self.stream, b"")
                return response

            mock("urllib.request.urlopen", side_effect=download)
            self.opened = mock("os.open", return_value=99)
            fd = mock("os.fdopen").return_value.__enter__.return_value
            fd.fileno.return_value = 99
            fd.seek.return_value = SIZE
            fd.write.side_effect = lambda b: self.writes.append(b) or len(b)
            fd.read.side_effect = iter([self.other] * len(self.image) if self.corrupt else self.image)
            mock("os.fstat", return_value=SimpleNamespace(st_mode=stat.S_IFBLK, st_rdev=os.makedev(1, 2)))
            mock("os.fsync")
            self.command = mock("subprocess.run")
            stack.enter_context(contextlib.redirect_stdout(io.StringIO()))
            with self.assertRaises(SystemExit) as exit_info:
                exec(PROGRAM, {})
            return exit_info.exception.code

    def test_success(self):
        self.assertEqual(self.exercise(), 0)
        self.opened.assert_called_once_with(PART, os.O_RDWR | os.O_EXCL | os.O_NOFOLLOW)
        self.command.assert_called_once_with(["blockdev", "--flushbufs", PART], check=True)
        self.assertEqual(self.writes, self.image)

    def latest_release(self):
        self.expected = "latest"
        verified = {"entries": ["xnu-gui-log", "macos-live-log"], "ipados_esp_sha256": "a" * 64,
                    "macos_sha256": {"kernel.macho": "b" * 64}, "dualboot_esp_sha256": self.sha}
        self.status = {"mode": "dualboot", "stamp": {"output_size": SIZE, "verified": verified}}
        return verified

    def test_esp_automatic_digest(self):
        self.latest_release()
        self.assertEqual(self.exercise("esp"), 0)
        self.opened.assert_called_once_with(PART, os.O_RDWR | os.O_EXCL | os.O_NOFOLLOW)
        self.command.assert_called_once_with(["blockdev", "--flushbufs", PART], check=True)
        self.assertEqual(self.writes, self.image)

    def test_esp_fail_closed(self):
        for field, value in (("mode", "ipados-only"), ("stamp", None), ("output_size", 8),
                             ("entries", ["xnu-gui-log"]), ("entries", ["macos-live-log"]),
                             ("macos_sha256", {}), ("ipados_esp_sha256", None),
                             ("dualboot_esp_sha256", "0" * 64), ("dualboot_esp_sha256", None),
                             ("type", "MMC"), ("start", "0"), ("size", "1")):
            with self.subTest(field=field, value=value):
                self.setUp()
                verified = self.latest_release()
                for container in (self.meta, self.status, self.status["stamp"], verified):
                    if field in container:
                        container[field] = value
                        break
                self.assertIn("REFUSED", self.exercise("esp"))
                self.opened.assert_not_called()
                self.command.assert_not_called()
                self.assertFalse(self.writes)

    def test_reject_before_open(self):
        for key, value in (("type", "MMC"), ("start", "0"), ("size", "524287"),
                           ("content_length", SIZE + 512), ("stream", iter([self.first])),
                           ("expected", "0" * 64), ("expected", "latest")):
            with self.subTest(key=key, value=value):
                self.setUp()
                if key in self.meta:
                    self.meta[key] = value
                else:
                    setattr(self, key, value)
                self.assertIn("REFUSED", self.exercise())
                self.opened.assert_not_called()
                self.command.assert_not_called()
                self.assertFalse(self.writes)

    def test_wrong_device_number(self):
        self.meta["dev"] = "1:3"
        self.assertIn("REFUSED", self.exercise())
        self.assertFalse(self.writes)

    def test_pin_macos_kernel_across_merges(self):
        self.expected = "macos:" + "b" * 64
        verified = {"macos_sha256": {"kernel.macho": "a" * 64}, "dualboot_esp_sha256": self.sha}
        self.status = {"mode": "dualboot", "stamp": {"verified": verified}}
        self.assertIn("REFUSED", self.exercise())
        self.opened.assert_not_called()
        verified["macos_sha256"]["kernel.macho"] = "b" * 64
        self.assertEqual(self.exercise(), 0)
        self.assertEqual(self.writes, self.image)

    def test_merge_changed_after_status(self):
        self.expected = "macos:" + "b" * 64
        verified = {"macos_sha256": {"kernel.macho": "b" * 64}, "dualboot_esp_sha256": "c" * 64}
        self.status = {"mode": "dualboot", "stamp": {"verified": verified}}
        self.assertIn("REFUSED", self.exercise())
        self.opened.assert_not_called()

    def test_readback_corruption(self):
        self.corrupt = True
        self.assertIn("readback mismatch", self.exercise())


class LogUploadTest(unittest.TestCase):
    def upload(self, previous=127, previous_length=None, selection="last2", *, old=b"old",
               new=b"new", failures=(), bad_header=None, latest=128, card_type="SD",
               bad_super=False, success=True):
        # Boot 128 wraps back to slot zero in a 127-slot ring.
        base = 134762496 * 512
        def header(data):
            data = data.ljust(508, b"\0")
            return data + struct.pack("<I", zlib.crc32(data) & 0xffffffff)

        current = (latest - 1) % 127
        sectors = {base: header(struct.pack("<8sIIIII", b"FYDELOG2", 2, 8192, 127, latest, current))}
        if bad_super:
            sectors[base] = sectors[base][:508]
        if previous_length is None:
            previous_length = len(old)
        for slot, seq, length, data in (((current - 1) % 127, previous, previous_length, old),
                                        (current, latest, len(new), new)):
            pos = base + (8 + slot * 8192) * 512
            sectors[pos] = header(struct.pack("<8sIIQQQ", b"FYDESLT1", seq, 0, length, 0, 0))
            if seq == bad_header:
                sectors[pos] = sectors[pos][:508] + b"bad!"
            sectors[pos + 512] = data

        class Card(io.BytesIO):
            def seek(self, offset, whence=os.SEEK_SET):
                if whence == os.SEEK_END:
                    return super().seek((256 << 30) + offset)
                return super().seek(offset, whence)

            def read(self, size):
                if bad_super and self.tell() != base:
                    raise AssertionError("Read outside invalid superblock")
                return sectors.get(self.tell(), b"")[:size]

        def open_card(path, mode="r"):
            if path == "/sys/block/mmcblk1/device/type":
                return io.StringIO(card_type)
            self.assertEqual(card_type, "SD")
            self.assertEqual((path, mode), ("/dev/mmcblk1", "rb"))
            return Card()

        sent = []
        failures = iter(failures)
        def post(req, timeout):
            self.assertEqual(req.get_method(), "POST")
            sent.append((req.full_url, req.data))
            error = next(failures, None)
            if isinstance(error, bytes):
                return io.BytesIO(error)
            if error:
                raise error
            seq = req.full_url.split("boot=")[-1]
            return io.BytesIO(f"saved boot-{seq}.log ({len(req.data)} bytes)\n".encode())

        with contextlib.ExitStack() as stack:
            stack.enter_context(patch("sys.argv", ["-", "http://host", "log", selection]))
            stack.enter_context(patch("os.path.exists", return_value=True))
            stack.enter_context(patch("builtins.open", side_effect=open_card))
            stack.enter_context(patch("os.open", side_effect=AssertionError))
            stack.enter_context(patch("subprocess.run", side_effect=AssertionError))
            stack.enter_context(patch("urllib.request.urlopen", side_effect=post))
            stack.enter_context(patch("time.sleep"))
            output = io.StringIO()
            stack.enter_context(contextlib.redirect_stdout(output))
            stack.enter_context(contextlib.redirect_stderr(output))
            with self.assertRaises(SystemExit) as result:
                exec(PROGRAM, {})
            if isinstance(result.exception.code, str):
                print(result.exception.code)
            self.output = output.getvalue()
            self.assertEqual(result.exception.code == 0, success, self.output)
        return sent

    def test_last_two_wrap(self):
        self.assertEqual(self.upload(), [("http://host/upload-log?boot=127", b"old"),
                                         ("http://host/upload-log?boot=128", b"new")])
        self.assertIn("2/2", self.output)
        self.assertIn("unknown", self.output)

    def test_invalid_previous_preserves_latest(self):
        for options, reason in (({"previous": 1}, "sequence"), ({"previous_length": 4194304}, "length"),
                                ({"previous_length": 4}, "Short read"), ({"previous_length": 0}, "length"),
                                ({"bad_header": 127}, "CRC")):
            with self.subTest(options=options):
                self.assertEqual(self.upload(**options, success=False), [("http://host/upload-log?boot=128", b"new")])
                self.assertRegex(self.output.splitlines()[-1], "1/2.*#127.*" + reason)

    def test_os_and_panic_per_boot(self):
        mac = b"Darwin Kernel Version 25.5.0: build\npanic(cpu 1 caller 0x1): overflow"
        ipad = b'Darwin Kernel Version 23.6.0: build\ngpt[4] "macos_userdata"\nboot-args = -no_slto_panic'
        self.assertEqual([data for _, data in self.upload(previous=45, latest=46, old=mac, new=ipad)], [mac, ipad])
        self.assertRegex(self.output, "#45.*macOS.*panic=yes")
        self.assertRegex(self.output, "#46.*iPadOS.*panic=no")
        self.assertNotIn("tail of boot", self.output)
        self.assertNotIn("overflow", self.output)

    def test_ipad_diagnostic_flags_are_per_boot(self):
        header = b"Darwin Kernel Version 23.6.0: test\n"
        args = header + b"prefix\x00com.apple.xpc.launchd|date <Notice>: boot-args = -v rk3588-gpu-min=400"
        plain = args + b"\nfydetab: audio: PDM1 capture enabled\n"
        diag = args + b" fydetab-pdm=1 fydetab-bt=2\n"
        self.upload(old=plain, new=diag)
        self.assertRegex(self.output, "#127 iPadOS .*BT=off capture-trace=off")
        self.assertRegex(self.output, "#128 iPadOS .*BT=resident capture-trace=on")
        self.assertNotIn("boot-args =", self.output)
        self.upload(old=args+b" fydetab-bt=1\n", new=args+b" fydetab-bt=2 fydetab-bt=1\n")
        self.assertRegex(self.output, "#127 iPadOS .*BT=probe capture-trace=off")
        self.assertRegex(self.output, "#128 iPadOS .*BT=unknown")

    def test_ipad_kernel_profile_survives_short_launchd_output(self):
        header = b"Darwin Kernel Version 23.6.0: test\n"
        profile = b"fydetab: profile bt=2 trace=1 venc=1\r\n"
        short = b"com.apple.xpc.launchd|date <Notice>: boot-args = -v more\n"
        self.upload(old=header + b"fydetab: profile bt=0 trace=0 venc=0\n",
                    new=header + profile + short)
        self.assertRegex(self.output, "#127 iPadOS .*BT=off capture-trace=off VENC=off")
        self.assertRegex(self.output, "#128 iPadOS .*BT=resident capture-trace=on VENC=on")
        self.upload(old=header + profile * 2, new=header + b"fydetab: profile bt=1 trace=9 venc=0\n")
        self.assertRegex(self.output, "#127 iPadOS .*BT=unknown")
        self.assertRegex(self.output, "#128 iPadOS .*BT=probe capture-trace=unknown VENC=off")

    def test_ipad_diagnostic_flags_require_launchd_record(self):
        header = b"Darwin Kernel Version 23.6.0: test\n"
        msg = b"com.apple.xpc.launchd|date <Notice>: boot-args = -v fydetab-bt=2"
        self.upload(old=header+b"other: boot-args = fydetab-bt=2\n", new=header+msg)
        self.assertNotIn("BT=resident", self.output)
        self.assertNotIn("BT=off", self.output)
        self.upload(old=header+msg+b"0 fydetab-pdm=1x\n",
                    new=b"Darwin Kernel Version 25.5.0: test\n"+msg+b"\n")
        self.assertIn("BT=unknown capture-trace=unknown", self.output)
        self.assertNotIn("BT=resident", self.output)

    def test_previous_retried_once_before_latest(self):
        for errors, success in (([URLError("timeout")], True), ([TimeoutError("offline")] * 2, False)):
            with self.subTest(success=success):
                sent = self.upload(failures=errors, success=success)
                self.assertEqual([data for _, data in sent], [b"old", b"old", b"new"])
                self.assertEqual(sent[0], sent[1])
                self.assertRegex(self.output.splitlines()[-1], "2/2" if success else "1/2.*#127.*offline")

    def test_rejected_upload_not_counted_or_retried(self):
        for failure in (HTTPError("http://host", 400, "Bad Request", {}, None),
                        b"saved boot-128.log (3 bytes)\n", b"saved boot-127.log (2 bytes)\n"):
            with self.subTest(failure=failure):
                sent = self.upload(failures=[failure], success=False)
                self.assertEqual([data for _, data in sent], [b"old", b"new"])
                self.assertRegex(self.output.splitlines()[-1], "1/2.*#127.*(400|receipt)")

    def test_latest_missing_and_both_missing(self):
        self.assertEqual(self.upload(bad_header=128, success=False), [("http://host/upload-log?boot=127", b"old")])
        self.assertRegex(self.output.splitlines()[-1], "1/2.*#128.*CRC")
        self.assertEqual(self.upload(previous_length=0, bad_header=128, success=False), [])
        self.assertRegex(self.output.splitlines()[-1], "0/2.*#127.*#128")

    def test_first_boot_has_no_previous(self):
        self.assertEqual(self.upload(latest=1, success=False), [("http://host/upload-log?boot=1", b"new")])
        self.assertRegex(self.output.splitlines()[-1], "1/2.*no previous")

    def test_truncated_superblock_does_not_read_or_upload_slots(self):
        self.assertEqual(self.upload(bad_super=True, success=False), [])
        self.assertRegex(self.output.splitlines()[-1], "0/2.*superblock")

    def test_single_receipt_and_system(self):
        mac = b"Darwin Kernel Version 25.5.0: build\nfydetab: panic halted on screen"
        sent = self.upload(selection="latest", new=mac, latest=45, previous=44)
        self.assertEqual(sent, [("http://host/upload-log?boot=45", mac)])
        self.assertRegex(self.output, "boot #45 macOS panic=yes")
        self.assertIn("tail of boot #45", self.output)
        self.upload(selection="latest", failures=[b"saved boot-127.log (3 bytes)"], success=False)
        self.assertRegex(self.output, "boot #128.*receipt mismatch")
        self.assertNotIn("tail of boot", self.output)

    def test_transient_latest_failure(self):
        self.upload(failures=[None, TimeoutError("timeout")])
        self.assertIn("Retrying boot #128", self.output)
        self.assertIn("2/2 uploads verified", self.output)
        self.upload(failures=[None, TimeoutError("timeout"), TimeoutError("timeout")], success=False)
        self.assertRegex(self.output.splitlines()[-1], "1/2.*#128.*timeout")

    def test_single_list_and_sd_guard(self):
        for selection, seq, data in (("latest", 128, b"new"), ("127", 127, b"old"), ("previous", 127, b"old")):
            self.assertEqual(self.upload(selection=selection), [(f"http://host/upload-log?boot={seq}", data)])
            self.assertIn(f"tail of boot #{seq}", self.output)
        self.assertEqual(self.upload(selection="list"), [])
        self.assertIn("boot #127", self.output)
        self.assertEqual(self.upload(card_type="MMC", success=False), [])


if __name__ == "__main__":
    unittest.main()
