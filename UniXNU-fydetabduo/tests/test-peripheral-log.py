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
    def test_wifi_rssi_bounded_events(self):
        sample = b"fydetab: wifi-net: rssi event=39 n=%d dbm=-57 tx=200 rx=400 rc=%d\n"
        ok = sample % (1, 0)
        result = report(IPAD + ok + sample % (2, -3) + sample % (3, 1) +
                        ok.replace(b"n=1", b"n=12345678901") + ok.replace(b"39", b"40") +
                        ok.replace(b"-57", b"-1234") + ok[:-1] + b" private\n" + ok[:-1])
        self.assertEqual(result.count("rssi event=39"), 3)
        self.assertIn("n=1 dbm=-57 tx=200 rx=400 rc=0", result)
        self.assertIn("rc=-3", result)
        self.assertIn("rc=1", result)
        self.assertNotIn("private", result)
        self.assertNotIn("bars", result)

    def test_only_runtime_jetsam_with_exact_reason(self):
        line = b"fydetab: capture-exit mediaplaybackd pid=13 signal=9 code=0 reason=1/0x7"
        result = report(IPAD + line + b" desc=private\n" + line + b"1\n" +
                        line.replace(b"signal=9", b"signal=6") + b"\n" +
                        line.replace(b"1/0x7", b"2/0x7") + b"\n" +
                        b"System shutdown initiated by: private\n" + line + b"\n")
        self.assertEqual(result.count("reason=1/0x7 (Jetsam per-process limit)"), 1)
        self.assertEqual(result.count("capture-exit"), 4)
        self.assertNotIn("private", result)

    def test_movie_clock_brackets_and_invalid_samples(self):
        clock = b"mali: user: tl sync %d\n"
        stop = b"fydetab-venc: stopped frames=3\n"
        rename = b"fydetab: photo proc=assets pid=12 op=rename kind=movie err=0\n"
        first = IPAD + clock % 1000000 + stop + clock % 2000000
        last = clock % 4300000 + rename + clock % 5900000
        self.assertIn("event gap=2300..4900 ms", report(first + last))
        activity = b" y_changed=2 y_major=1 idr=1 bytes=8926"
        result = report(first.replace(stop, stop[:-1] + activity + b"\n") + last)
        self.assertIn(activity.decode(), result)
        self.assertIn("event gap=2300..4900 ms", result)
        activity_uv = activity + b" uv_changed=2 uv_nonzero=3"
        result_uv = report(first.replace(stop, stop[:-1] + activity_uv + b"\n") + last)
        self.assertIn(activity_uv.decode(), result_uv)
        self.assertIn("event gap=2300..4900 ms", result_uv)
        for data in (IPAD + stop + last, first + last[:-1], first + stop + last,
                     first + clock % 1900000 + last, first + clock % 19000000 + rename + clock % 20000000,
                     first + b"mali: user: tl sync private\n" + last,
                     first + last.replace(b"err=0", b"err=9"), first + b"shutdown UNINITIALIZED ->\n" + last):
            self.assertNotIn("event gap=", report(data))

    def test_playback_roles_and_shutdown(self):
        sender = b"fydetab: playback-kill pid=55 sender=1 role=launchd\n"
        opened = b"fydetab: photo proc=viewer pid=39 op=read-open kind=movie err=0\n"
        result = report(IPAD + sender + opened + sender.replace(b"launchd", b"private") +
                        opened[:-1] + b" private\nSystem shutdown initiated by: test\n" + sender)
        self.assertEqual(result.count("sender=1 role=launchd"), 1)
        self.assertEqual(result.count("op=read-open kind=movie"), 1)
        self.assertNotIn("private", result)

    def test_safari_gpu_window_samples_only(self):
        start = b"mali: connection opened by MobileSafari\n"
        end = b"mali: MobileSafari closes its connection: private\n"
        sample = b"fydetab: audio: PDM1 HAL totals: before=0 hit=%d after=0 invalid=0 nonzero=0\n"
        data = IPAD + start * 2 + sample % 0 + sample % 0 + end + sample % 20
        result = report(data)
        self.assertIn("Safari GPU L2..L6 HAL reports=2 allZero=2 PDM active reports=0", result)
        self.assertNotIn("private", result)
        self.assertNotIn("Safari GPU", report(IPAD + start + sample % 1))
        self.assertIn("HAL reports=0 allZero=0", report(IPAD + start + end))
        active = b"fydetab: audio: PDM1 running: reads_seen=2 starts=1 stops=0 frames=128 failures=0 active=1\n"
        self.assertIn("HAL reports=1 allZero=0 PDM active reports=1", report(IPAD + start + sample % 5 + active + end))

    def test_wifi_keeps_only_radio_fields_queries_and_last_counters(self):
        radio = b"fydetab-wifi: connected 02:00:00:00:00:01 on 5180 MHz, -56 dBm\n"
        stats = b"fydetab: wifi-net: en0 ip 192.0.2.10, in %d out 4 (rx ok 2 err 1, tx drop 3)\n"
        req = b"fydetab: wifi-net: req 3: type %d get len %d val 98765 -> %d\n"
        text = report(IPAD + radio + radio.replace(b"-56 dBm", b"-35 dBm private") +
                      req % (16, 52, 2) + req % (386, 5536, 0) + req % (7, 333, 0) +
                      stats % 17 + stats % 23 + b"fydetab: wifi-net: scan result 2: 5180 MHz, -20 dBm, private\n")
        for wanted in ("5180 MHz, -56 dBm", "type 16 get len 52 -> 2", "type 386 get len 5536 -> 0",
                       "en0 in 23 out 4 (rx ok 2 err 1, tx drop 3)"):
            self.assertIn(wanted, text)
        for secret in ("02:00", "192.0", "private", "in 17", "type 7", "98765", "-35", "-20", "bars"):
            self.assertNotIn(secret, text)

    def test_route_and_import_events_stay_ordered_and_private(self):
        data = IPAD + PROFILE + (
            b"fydetab: audio: PDM1 HAL totals: before=0 hit=0 after=0 invalid=0 nonzero=0\n"
            b"mali: connection opened by MobileSafari\n"
            b"fydetab: audio: request 2 (start in (pdm armed)), want=0x3\n"
            b"fydetab: audio: PDM1 HAL totals: before=0 hit=32 after=0 invalid=0 nonzero=5\n"
            b"fydetab: photo proc=writer pid=11 op=open kind=movie err=0\n"
            b"fydetab: photo proc=assets pid=12 op=rename kind=movie err=28\n"
            b"fydetab: photo proc=library pid=13 op=exit kind=none err=0 signal=0 code=0\n"
            b"fydetab: photo proc=private pid=1 op=open kind=db err=0\n"
            b"fydetab: capture-exit mediaplaybackd pid=11 signal=6 code=0 desc=private\n"
            b"fydetab: capture-exit tccd pid=9 signal=0 code=0\n"
            b"System shutdown initiated by: SpringBoard\n"
            b"fydetab: photo proc=assets pid=12 op=exit kind=none err=0 signal=9 code=0\n")
        result = report(data)
        for item in ("L3 audio:", "L4 connection opened by MobileSafari", "L5 audio: request 2",
                     "L6 audio:", "L7 photo proc=writer", "op=rename kind=movie err=28",
                     "signal=0 code=0", "capture-exit mediaplaybackd", "capture-exit tccd"):
            self.assertIn(item, result)
        for item in ("private", "signal=9", "saved"):
            self.assertNotIn(item, result)

    def test_inquiry_keeps_first_and_last_results(self):
        sample = (b"fydetab-bt: inquiry session=1 sent=%d accepted=%d rejected=0 cancel=1 cancelOK=1 "
                  b"cancelFail=0 done=0 doneFail=0 reqMs=10240 maxResp=0 leOn=1 leOff=1 leDup=0 txLost=0\n")
        text = report(IPAD + PROFILE + sample % (1, 1) + sample % (1, 1) + sample % (4, 4))
        self.assertEqual(text.count("inquiry session="), 2)
        self.assertIn("L3 inquiry session=1 sent=1", text)
        self.assertIn("L5 inquiry session=1 sent=4", text)
        self.assertIn("cancelOK=1", text)

    def test_discovery_bounds_and_first_inquiry_transition(self):
        disc = (b"fydetab-bt: disc session=1 inqCmd=%s inqRes=0 eir=0 inqDone=0 rnr=0/0/0 "
                b"leScanCmd=12 leAdv=400 connCmd=0 maxRx=52 failOps=0xfce9:0x1*2,0xfce2:0x1*1 private\n")
        sample = (b"fydetab-bt: inquiry session=1 sent=%d accepted=1 rejected=0 cancel=%d cancelOK=%d "
                  b"cancelFail=0 done=0 doneFail=0 reqMs=10240 maxResp=0 leOn=1 leOff=1 leDup=0 txLost=0\n")
        result = report(IPAD + PROFILE + disc % (b"9" * 5000) + disc % b"1" +
                        sample % (1, 0, 0) + sample % (1, 1, 1) + sample % (2, 1, 1))
        self.assertIn("L4 disc session=1 inqCmd=1", result)
        self.assertIn("failOps=0xfce9:0x1*2,0xfce2:0x1*1", result)
        self.assertIn("L6 inquiry session=1 sent=1 accepted=1 rejected=0 cancel=1 cancelOK=1", result)
        for forbidden in ("private", "99999999999"):
            self.assertNotIn(forbidden, result)

    def test_disconnect_totals_are_separate_from_runtime(self):
        disc = (b"fydetab-bt: disc session=1 inqCmd=%d inqRes=24 eir=24 inqDone=6 rnr=0/0/0 "
                b"leScanCmd=172 leAdv=12336 connCmd=1 maxRx=305 failOps=none\n")
        sample = (b"fydetab-bt: inquiry session=1 sent=%d accepted=1 rejected=0 cancel=1 cancelOK=1 "
                  b"cancelFail=0 done=0 doneFail=0 reqMs=10240 maxResp=0 leOn=1 leOff=1 leDup=0 txLost=0 upMs=%d\n")
        result = report(IPAD + PROFILE + disc % 13 + sample % (13, 60000) +
                        b"System shutdown initiated by: SpringBoard\n" + disc % 99 +
                        b"fydetab-bt: sk disconnect unit=1 rx_dropped=0\n" +
                        disc % 14 + sample % (14, 61000))
        self.assertIn("L3 disc session=1 inqCmd=13", result)
        self.assertIn("L4 inquiry session=1 sent=13", result)
        self.assertIn("L8 final disc session=1 inqCmd=14", result)
        self.assertIn("L9 final inquiry session=1 sent=14", result)
        self.assertIn("upMs=61000", result)
        self.assertNotIn("inqCmd=99", result)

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
        data += b"fydetab: cpu-burn mediaparserd pid=91 tid=500 pc=0xabcdef04 lr=0xabcdef08\n"
        data += b"fydetab: cpu-burn pid=91 up=0 0xabcdef0c\n"
        data += b"fydetab: cpu-burn pid=91 depth=3 stop=end\n"
        text = report(data.replace(b"totals:", b"tot\x00als:"))
        for token in ("L3 UART9 H4 ready", "L5 sk session=1 tx=8 rx=12", "encrypted=1",
                      "sk session=2", "hit=120", "nonzero=80", "backboardd pid=77 signal=6",
                      "capture-stack pid=77 depth=4", "cpu-burn pid=91 depth=3 stop=end"):
            self.assertIn(token, text)
        for token in ("session=1 tx=4", "nonzero=40", "private", "abcdef00", "abcdef04", "abcdef0c", "paired"):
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
