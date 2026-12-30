"""Replay synthetic FYDELOG2 records without a device or any private captures."""
from pathlib import Path
import runpy
import tomllib
import unittest

BOARD = Path(__file__).resolve().parents[1]
report = runpy.run_path(str(BOARD / "scripts/analyze-peripheral-log.py"))["report"]
IPAD = b"Darwin Kernel Version 23.6.0: test\n"
PROFILE = b"fydetab: profile bt=2 trace=1 venc=1\r\n"
NOTICE = b"com.apple.xpc.launchd|date <Notice>: boot-args = "


class PeripheralLog(unittest.TestCase):
    def test_profile_is_not_hardware_evidence(self):
        data = IPAD + PROFILE + NOTICE + b"-v\n"
        result = report(data)
        self.assertIn("BT=resident trace=on VENC=on", result)
        self.assertNotIn("H4 ready", result)
        self.assertNotIn("AVE2 ready", result)
        self.assertIn("args unknown", report(data + PROFILE))
        self.assertIn("args unknown", report(IPAD + NOTICE + b"-v fydetab-bt=2"))
        self.assertIn("BT=unknown", report(IPAD + NOTICE + b"-v fydetab-bt=1 fydetab-bt=2\n"))
        self.assertNotIn("BT=", report(b"Darwin Kernel Version 25.5.0: test\n" + PROFILE))
        self.assertNotIn("BT=", report(IPAD + PROFILE + IPAD + PROFILE))

    def test_basic_and_probe_entries(self):
        base = " ".join(tomllib.loads((BOARD / "board.toml").read_text())["payload"]["kernel_args"])
        result = report(IPAD + NOTICE + base.encode() + b"\n")
        self.assertIn("BT=off trace=off VENC=off", result)
        result = report(IPAD + NOTICE + b"-v fydetab-bt=1 fydetab-pdm=1\n"
                        b"fydetab-bt: rx-failed opcode=0xc03 status=0 lsr=0x60 msr=0x10 (init dr=0)\n")
        self.assertIn("BT=probe trace=on VENC=unknown", result)
        self.assertIn("L3 rx-failed opcode=0xc03", result)
        self.assertNotIn("rx=0", result)

    def test_cumulative_hardware_counters_and_redaction(self):
        data = IPAD + PROFILE + b"fydetab-bt: UART9 H4 ready speed=1500000 address=verified private\n"
        data += b"fydetab-bt: sk session=1 tx=4 rx=7 events=1 discovery=0 links=0 auth=0 ssp=0 failures=0\n"
        data += b"fydetab-bt: sk session=1 tx=8 rx=12 events=2 discovery=1 links=1 auth=0 ssp=0 failures=0\n"
        data += b"fydetab-bt: link session=1 encrypted=1 failures=0 event=0 status=0\n"
        data += b"fydetab-bt: sk session=2 tx=4 rx=0 events=0 discovery=0 links=0 auth=0 ssp=0 failures=0\n"
        data += b"fydetab: audio: PDM1 HAL totals: before=13 hit=70 after=1 invalid=5 nonzero=40\n"
        data += b"fydetab: audio: PDM1 HAL totals: before=14 hit=120 after=1 invalid=5 nonzero=80\n"
        data += b"fydetab: capture-exit backboardd pid=77 signal=6 code=0 reason=2/0x6 desc=private\n"
        data += b"fydetab: capture-stack pid=77 depth=4 stop=end\n"
        data += b"fydetab: capture-stack pid=77 up=0 0xabcdef00\n"
        text = report(data.replace(b"totals:", b"tot\x00als:"))
        for token in ("L3 UART9 H4 ready", "L5 sk session=1 tx=8 rx=12", "encrypted=1",
                      "sk session=2", "hit=120", "nonzero=80", "backboardd pid=77 signal=6", "depth=4"):
            self.assertIn(token, text)
        for token in ("session=1 tx=4", "nonzero=40", "private", "abcdef00", "paired"):
            self.assertNotIn(token, text)

    def test_shutdown_exits_and_encoder(self):
        text = report(IPAD + PROFILE +
                      b"fydetab-venc: AVE2 ready\nfydetab-venc: frame=1 size=1600x2560 bytes=321 idr=1 us=6\n"
                      b"fydetab-venc: stopped frames=8\nmali: backboardd closes its connection (stats)\n"
                      b"System shutdown initiated by: SpringBoard\n"
                      b"fydetab: capture-exit SpringBoard pid=43 signal=9 code=0 reason=15/0x0\n"
                      b"mali: backboardd closes its connection\npanic(cpu 0 caller 0): private\n")
        self.assertIn("panic=yes", text)
        self.assertIn("AVE2 ready", text)
        self.assertIn("stopped frames=8", text)
        self.assertNotIn("signal=9", text)
        self.assertNotIn("private", text)
        self.assertEqual(text.count("backboardd closes"), 1)
        self.assertNotIn("saved", text)

    def test_final_microphone_statistics_can_follow_shutdown(self):
        # boot-56 shut down with an active input reader. Audio's periodic
        # reporter flushed the final counters after launchd announced shutdown.
        text = report(IPAD + PROFILE +
                      b"fydetab: audio: PDM1 running: reads_seen=2 starts=1 stops=0 frames=128 failures=0 active=1\n"
                      b"fydetab: audio: PDM1 HAL totals: before=1 hit=127 after=0 invalid=0 nonzero=10\n"
                      b"fydetab-bt: sk session=1 tx=1 rx=3 events=1 discovery=0 links=0 auth=0 ssp=0 failures=0\n"
                      b"System shutdown initiated by: SpringBoard\nshutdown UNINITIALIZED -> COMMITTED\n"
                      b"fydetab-bt: sk session=1 tx=5 rx=7 events=2 discovery=1 links=0 auth=0 ssp=0 failures=0\n"
                      b"fydetab: audio: PDM1 hardware off: reads_seen=3 starts=1 stops=1 frames=256 failures=0 active=0\n"
                      b"fydetab: audio: PDM1 HAL totals: before=1 hit=255 after=0 invalid=0 nonzero=15\n"
                      b"fydetab: capture-exit backboardd pid=20 signal=9 code=0\n")
        self.assertIn("stops=1 frames=256 failures=0 active=0", text)
        self.assertIn("hit=255", text)
        self.assertIn("tx=1 rx=3", text)
        self.assertEqual(text.count("shutdown"), 1)
        for token in ("active=1", "hit=127", "tx=5", "signal=9"):
            self.assertNotIn(token, text)

    def test_controller_and_mixer_evidence(self):
        text = report(IPAD + PROFILE +
                      b"fydetab-bt: ROM manufacturer=0xf sub=0x1234 rev=0 reset=1 tx=8 rx=21 off_ms=2000\n"
                      b"fydetab-bt: patch records=508 ROM=0x1234 current=0x1235 status=ok\n"
                      b"fydetab-bt: sk TIOCSETA cflag=0x30300 speed=1500000/1500000 accepted private\n"
                      b"fydetab-bt: worker-start-failed\n"
                      b"fydetab-bt: probe manufacturer=0xf sub=0x1234 rev=0 addressRead=1 private\n"
                      b"fydetab: audio: plug-in: 4 writes (128 frames/io, 512 total); ahead -21..600 behind 0..0; mix peak 0; in_miss 0; intv 1 2 0 0 0 0\n"
                      b"fydetab: audio: plug-in: 9 writes (128 frames/io, 1152 total); ahead -21..600 behind 0..0; mix peak 874; in_miss 0; intv private\n")
        for token in ("off_ms=2000", "patch records=508 ROM=0x1234 current=0x1235 status=ok",
                      "speed=1500000/1500000 accepted", "worker-start-failed", "addressRead=1", "mix peak 874"):
            self.assertIn(token, text)
        for token in ("private", "mix peak 0", "playback", "paired"):
            self.assertNotIn(token, text)

    def test_failure_context_no_register_dump(self):
        text = report(IPAD + PROFILE +
                      b"fydetab-bt: rx-failed opcode=0xc03 status=0 lsr=0x60 msr=0x10 live_msr=16 reset=2 tx=8 rx=0 off_ms=2000 init=0xdead/0xbeef/0xcafe\n"
                      b"fydetab-venc: frame=1 size=1080x1728 bytes=7603 idr=1 us=22000\n"
                      b"fydetab-venc: job failed status=0x10 reset=1 disabled\n"
                      b"fydetab: capture-stack pid=77 depth=6 stop=unreadable\n")
        self.assertIn("live_msr=16 reset=2 tx=8 rx=0 off_ms=2000", text)
        self.assertNotIn("init=", text)
        self.assertIn("idr=1 us=22000", text)
        self.assertIn("status=0x10 reset=1 disabled", text)
        self.assertIn("depth=6 stop=unreadable", text)

    def test_panic_repeats_kernel_version(self):
        # boot-49 prints a second, prefixed kernel version in the panic report.
        result = report(IPAD + PROFILE + b"panic(cpu 1 caller 0x123): private\nKernel version: " + IPAD)
        self.assertIn("iPadOS panic=yes kernel BT=resident", result)
        self.assertNotIn("private", result)

    def test_incomplete_logs(self):
        self.assertIn("args unknown", report(IPAD + PROFILE[:-2]))
        errors = report(IPAD + b"fydetab-venc: DMA window unverified, disabled\n"
                        b"fydetab-venc: selector=7 status=0xe00002c7\n"
                        b"fydetab-bt: init stage=rom ms=4199 status=rx-failed\n"
                        b"fydetab-bt: secret-detail opcode=0x12\n"
                        b"fydetab: capture-exit replayd pid=23 signal=6")
        self.assertIn("DMA window unverified", errors)
        self.assertIn("selector=7 status=0xe00002c7", errors)
        self.assertIn("stage=rom ms=4199", errors)
        self.assertNotIn("secret-detail", errors)
        self.assertNotIn("signal=6", errors)

    def test_vmm_hide_and_sk_reject_events(self):
        text = report(IPAD + PROFILE +
                      b"fydetab-bt: vmm-present hidden for bluetoothd pid=81 hits=1\n"
                      b"fydetab-bt: sk connect rejected pid=99 err=16 boot=-1 conn=0\n"
                      b"fydetab-bt: reinit attempt=1 failed=rx-failed\n")
        self.assertIn("vmm-present hidden for bluetoothd pid=81 hits=1", text)
        self.assertIn("sk connect rejected pid=99 err=16 boot=-1 conn=0", text)
        self.assertIn("reinit attempt=1 failed=rx-failed", text)
