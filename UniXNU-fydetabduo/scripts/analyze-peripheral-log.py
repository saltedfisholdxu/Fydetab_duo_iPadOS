#!/usr/bin/env python3
"""Summarize one FYDELOG2 boot per file. Only print selected driver evidence."""
import argparse
from pathlib import Path
import re
import tomllib


IPAD = "Darwin Kernel Version 23.6.0:"
MAC = "Darwin Kernel Version 25.5.0:"
SLOT_BYTES = 4 * 1024 * 1024
PROFILE = re.compile(r"^fydetab: profile bt=(\d) trace=(\d) venc=(\d)$", re.M)
NOTICE = re.compile(r"com\.apple\.xpc\.launchd\|[^\n]{0,120}<Notice>: boot-args = ([^\n]{1,999})\n")
SWITCH = {"0": "off", "1": "on"}
BT = {"0": "off", "1": "probe", "2": "resident"}


def options(log):
    profiles = PROFILE.findall(log)
    if profiles:
        if len(profiles) != 1:
            return "args unknown"
        b, c, v = profiles[0]
        return f"kernel BT={BT.get(b, 'unknown')} trace={SWITCH.get(c, 'unknown')} VENC={SWITCH.get(v, 'unknown')}"
    rows = NOTICE.findall(log)
    if len(rows) != 1:
        return "args unknown"
    # Console truncation can remove tail flags even from a newline-terminated
    # notice. Only infer absent options when the entire base entry matches.
    with (Path(__file__).resolve().parents[1] / "board.toml").open("rb") as f:
        base = " ".join(tomllib.load(f)["payload"]["kernel_args"])
    tokens = rows[0].split()

    def flag(key, modes):
        hits = [t.partition("=")[2] for t in tokens if t.partition("=")[0] == key]
        if not hits and rows[0] == base:
            return "off"
        return modes.get(hits[0], "unknown") if len(hits) == 1 else "unknown"

    trace = "unknown" if any(t.startswith("evb10-ps=") for t in tokens) else flag("fydetab-pdm", SWITCH)
    return f"launchd BT={flag('fydetab-bt', BT)} trace={trace} VENC={flag('fydetab-venc', SWITCH)}"


# Never echo boot arguments, device addresses, exit descriptions or backtraces.
# The last snapshot of a cumulative counter supersedes earlier samples.
BT_COUNTERS = re.compile(
    r"fydetab-bt: ((?:sk|link) session=\d+)(?: (?:tx|rx|events|discovery|links|auth|ssp|encrypted|"
    r"failures|op|status|event|lostSync)=(?:0x[0-9a-f]+|\d+))+")
INQUIRY = re.compile(
    r"fydetab-bt: (inquiry session=\d+) sent=\d+ accepted=(\d+) rejected=(\d+) cancel=\d+ cancelOK=(\d+) "
    r"cancelFail=(\d+) done=(\d+) doneFail=(\d+) reqMs=\d+ maxResp=\d+ leOn=\d+ leOff=\d+ leDup=\d+ "
    r"txLost=[01](?: upMs=\d{1,20})?")
FAILED_OP = r"0x[0-9a-f]{1,4}:0x[0-9a-f]{1,2}\*\d{1,10}"
DISCOVERY = re.compile(
    r"fydetab-bt: (disc session=\d+) inqCmd=(\d{1,10}) inqRes=(\d{1,10}) eir=\d+ inqDone=\d+ rnr=\d+/\d+/\d+ "
    r"leScanCmd=\d+ leAdv=\d+ connCmd=\d+ maxRx=\d+"
    rf"(?: failOps=(?:none|{FAILED_OP}(?:,{FAILED_OP}){{0,5}}))?")
MIC_COUNTERS = re.compile(
    r"fydetab: audio: PDM1 (?:HAL totals: before=\d+ hit=\d+ after=\d+ invalid=\d+ nonzero=\d+|"
    r"(?:running|hardware off): reads_seen=\d+ starts=\d+ stops=\d+ frames=\d+ failures=\d+ active=[01])")
MIX = re.compile(r"fydetab: audio: plug-in: \d+ writes \(\d+ frames/io, \d+ total\); "
                 r"ahead -?\d+\.\.-?\d+ behind -?\d+\.\.-?\d+; (mix peak \d+);")
WIFI_LINK = re.compile(r"fydetab-wifi: connected (?:[0-9a-f]{2}:){5}[0-9a-f]{2} on (\d{3,5} MHz, -?\d{1,3} dBm)")
WIFI_RSSI = re.compile(
    r"fydetab: wifi-net: (rssi event=39 n=\d{1,10} dbm=-?\d{1,3} tx=\d{1,10} rx=\d{1,10} rc=-?\d{1,10})")
WIFI_QUERY = re.compile(r"fydetab: wifi-net: req \d{1,10}: (type (?:16|386) get len \d{1,10}) val -?\d{1,10} (-> -?\d{1,10})")
WIFI_NET = re.compile(
    r"fydetab: wifi-net: en0 ip (?:none|(?:\d{1,3}\.){3}\d{1,3}), "
    r"(in \d{1,20} out \d{1,20} \(rx ok \d{1,10} err \d{1,10}, tx drop \d{1,10}\))")
TL_SYNC = re.compile(r"mali: user: tl sync (\d{1,18})")
ACTIVITY = r"(?: y_changed=\d{1,10} y_major=\d{1,10} idr=\d{1,10} bytes=\d{1,20}(?: uv_changed=\d{1,10} uv_nonzero=\d{1,10})?)?"
STOP = re.compile(r"fydetab-venc: stopped frames=[1-9]\d{0,9}" + ACTIVITY)
RENAME = re.compile(r"fydetab: photo proc=assets pid=\d{1,10} op=rename kind=movie err=0")
BT_STATUS = "|".join("""
    ok unavailable map-failed bt-in-use bt-reset-high bt-enable gpio-level gpio-restore gpio-setup
    gpio3-unavailable mux-in-use clock-restore uart-clock uart-divisor-in-use uart-dlab uart-held-reset
    uart-id uart-in-use uart-mux uart-pins-in-use uart-pull uart-restore uart-rts uart-setup
    tx-timeout rx-failed command-failed command-rejected no-command-credit hardware-error unexpected-h4-type
    missing-parameters missing-status bad-bdaddr-length bad-complete-length bad-reset-length
    bad-status-length bad-vendor-length bad-version-length hcd-boot-baud hcd-fast-baud hcd-format
    hcd-missing hcd-timeout hcd-wrong-rom hcd-wrong-version bdaddr-wrong-rom bdaddr-no-source
    bdaddr-readback bdaddr-derived-invalid sk-register sk-registry h4-line h4-tx-size h4-tx h4-rx-size
""".split())
EVENT = re.compile(
    r"fydetab-bt: (?:HYM8563 CLKOUT (?:32768-(?:inherited|enabled)|other-rate-preserved|read-failed|"
    r"readback-(?:failed|mismatch)|write-failed)"
    r"|init stage=(?:rom|patch|baud|wifi|address) ms=\d+ status=(?:" + BT_STATUS + r")$"
    r"|(?:" + BT_STATUS + r") opcode=(?:0x[0-9a-f]+|0)(?: (?:status|lsr|msr|live_msr|reset|tx|rx|off_ms)=(?:0x[0-9a-f]+|-?\d+))*"
    r"|(?:ROM|probe) manufacturer=(?:0x[0-9a-f]+|0) sub=(?:0x[0-9a-f]+|0)"
    r"(?: rev=(?:0x[0-9a-f]+|0)(?: reset=\d+ tx=\d+ rx=\d+(?: off_ms=\d+)?| addressRead=[01]))?"
    r"|patch records=\d+(?: ROM=(?:0x[0-9a-f]+|0) current=(?:0x[0-9a-f]+|0) status=(?:" + BT_STATUS + r")\b)?"
    r"|worker-start-failed"
    r"|UART9 H4 ready speed=\d+ address=verified|prelaunch status=\d+ wait_ms=\d+ age_ms=\d+"
    r"|bootstrap overlay verified=\d+ stage=\d+ status=-?\d+ controller=\d+|bootstrap status=-?\d+ wait=\d+"
    r"|sk connect unit=\d+|sk connect rejected pid=\d+ err=\d+(?: boot=-?\d+ conn=[01])?"
    r"|sk channel spec buf=\d+ slots=\d+/\d+ pid=\d+ error=\d+|channel generation=\d+"
    r"|vmm-present hidden for bluetoothd pid=\d+ hits=\d+|reinit attempt=\d+ failed=(?:" + BT_STATUS + r")"
    r"|sk TIOCSETA cflag=(?:0x[0-9a-f]+|0) speed=\d+/\d+ (?:accepted|unsupported)"
    r"|sk disconnect unit=\d+ rx_dropped=\d+|ctl_register error=\d+"
    r"|exit (?:bluetoothd|BlueTool) pid=\d+ signal=\d+ code=\d+)"
    r"|fydetab-venc: (?:EFI DMA verified|DMA window unverified, disabled|AVE2 ready|open session=\d+ codec=(?:HEVC|AVC)"
    r"|frame=\d+ size=\d+x\d+ bytes=\d+(?: idr=[01] us=\d+)?|stopped frames=\d{1,10}" + ACTIVITY + r"$"
    r"|selector=\d+ status=(?:0x[0-9a-f]+|0)"
    r"|bus unavailable|unsupported (?:id|format)|mmu\d not idle|encoder busy or reset failed|cannot map DMA window"
    r"|worker failed|startup failed|cannot register AVE2|no surface root|preflight failed"
    r"|job failed status=(?:0x[0-9a-f]+|0)(?: reset=[01] disabled)?)"
    r"|fydetab: photo proc=(?:replay|writer|assets|library|viewer) pid=\d+ "
    r"op=(?:exec|exit|open|read-open|rename|link|clone|unlink) kind=(?:none|movie|db) err=\d+(?: signal=\d+ code=\d+)?$"
    r"|fydetab: playback-kill pid=\d{1,10} sender=\d{1,10} role=(?:launchd|kernel_task|runningboardd|watchdogd|"
    r"SpringBoard|MobileSlideShow|mediaserverd|mediaplaybackd|replayd|assetsd|other)$"
    r"|fydetab: audio: request [23] \((?:start in(?: \(pdm armed\))?|stop in)\)"
    r"|fydetab: capture-exit (?:backboardd|SpringBoard|replayd|audiomxd|mediaserverd|VTEncoderXPCService|mediaplaybackd|tccd)"
    r" pid=\d{1,10} signal=\d{1,3} code=\d{1,3}(?= |$)"
    r"(?: reason=\d{1,10}/0x[0-9a-f]{1,16}(?= desc=|$))?"
    r"|fydetab: capture-stack pid=\d+ (?:depth=\d+(?: stop=(?:limit|misaligned-fp|fp-range|unreadable|"
    r"invalid-lr|nonascending|end|no-fp))?|unavailable=(?:not-current|no-registers)|cache=unavailable)"
    r"|fydetab: cpu-burn (?:(?:mediaparserd|mediaplaybackd|replayd|assetsd) pid=\d+ unavailable=no-registers"
    r"|pid=\d+ (?:depth=\d+ stop=(?:limit|misaligned-fp|fp-range|unreadable|invalid-lr|nonascending|end|no-fp)|cache=unavailable))$"
    r"|mali: (?:backboardd|SpringBoard|MobileSafari) closes its connection")


def movie_gap(lines):
    # Only two unambiguous log events. No paths or file identities are known.
    # Device timeline markers normally arrive about every two seconds.
    clocks, stops, renames = [], [], []
    for i, line in enumerate(lines, 1):
        if line.startswith("mali: user: tl sync"):
            sync = TL_SYNC.fullmatch(line)
            if not sync:
                return
            clocks.append(int(sync[1]))
        elif STOP.fullmatch(line):
            stops.append((i, len(clocks)))
        elif RENAME.fullmatch(line):
            renames.append((i, len(clocks)))
    if len(stops) != 1 or len(renames) != 1:
        return
    (start, a), (end, b) = stops[0], renames[0]
    if start >= end or not 0 < a <= b < len(clocks):
        return
    if any(not 0 < clocks[j] - clocks[j-1] <= 5_000_000 for j in range(a, b+1)):
        return
    low = max(0, clocks[b-1] - clocks[a]) // 1000
    high = (clocks[b] - clocks[a-1] + 999) // 1000
    return end, f"VENC stop L{start} to assets movie rename event gap={low}..{high} ms (file identity unknown)"


def report(raw):
    text = raw.replace(b"\0", b"").decode("ascii", errors="replace").replace("\r\n", "\n")
    panic = "panic(cpu " in text or "fydetab: panic halted on screen" in text
    state = "panic=yes" if panic else "panic=no"
    if len(re.findall(r"^Darwin Kernel Version ", text, re.M)) != 1:
        return "unknown or mixed boot"
    if not text.startswith(IPAD):
        return ("macOS " if text.startswith(MAC) else "unknown ") + state
    log = text[:text.rfind("\n") + 1]
    rows, counters = [], {}
    shutdown = False
    disconnected = False
    safari = None
    lines = log.splitlines()
    runtime = len(lines)
    for i, line in enumerate(lines, 1):
        # A final PDM1 hardware-off report and the next 5 s HAL sample may
        # arrive during shutdown. Keep them without counting daemon teardown.
        if mic := MIC_COUNTERS.fullmatch(line):
            if not shutdown or "PDM1 running:" not in line:
                key = "HAL" if "HAL totals" in line else "PDM"
                counters[key] = (i, mic.group().partition(": ")[2])
                if safari and not shutdown:
                    if key == "HAL":
                        reports += 1
                        zeros += not re.search(r"=[0-9]*[1-9]", line)
                        if reports == 1:
                            rows.append(counters[key])
                        last_hal = counters[key]
                    elif line.endswith(" active=1"):
                        active += 1
            continue
        if shutdown:
            # A final H4 report follows the transport disconnect on boot-73.
            # Keep discovery totals distinct from pre-shutdown activity.
            if re.fullmatch(r"fydetab-bt: sk disconnect unit=\d+ rx_dropped=\d+", line):
                disconnected = True
            elif disconnected and (final := DISCOVERY.match(line) or INQUIRY.fullmatch(line)):
                counters["final " + final[1]] = (i, "final " + final.group().partition(": ")[2])
            continue
        if "System shutdown initiated by:" in line or "shutdown UNINITIALIZED ->" in line:
            rows.append((i, "shutdown"))
            runtime = i - 1
            shutdown = True
        elif link := WIFI_LINK.fullmatch(line):
            rows.append((i, "wifi: connected " + link[1]))
        elif rssi := WIFI_RSSI.fullmatch(line):
            rows.append((i, "wifi: " + rssi[1]))
        elif query := WIFI_QUERY.fullmatch(line):
            rows.append((i, f"wifi: {query[1]} {query[2]}"))
        elif net := WIFI_NET.fullmatch(line):
            counters["net"] = (i, "wifi: en0 " + net[1])
        elif snapshot := BT_COUNTERS.fullmatch(line):
            counters[snapshot[1]] = (i, snapshot.group().partition(": ")[2])
        elif inquiry := INQUIRY.fullmatch(line):
            row = (i, inquiry.group().partition(": ")[2])
            counters.setdefault("first " + inquiry[1], row)
            # The response to the first asynchronous command can arrive
            # between the initial and final snapshots. Keep each first outcome.
            for field, value in enumerate(inquiry.groups()[1:]):
                if value.strip("0"):
                    counters.setdefault((inquiry[1], field), row)
            counters[inquiry[1]] = row
        elif disc := DISCOVERY.match(line):
            row = (i, disc.group().partition(": ")[2])
            if int(disc[2]):
                counters.setdefault("start " + disc[1], row)
            if int(disc[3]):
                counters.setdefault("result " + disc[1], row)
            counters[disc[1]] = row
        elif line == "mali: connection opened by MobileSafari":
            # A GPU connection is only a time marker, not a microphone request.
            if not safari:
                safari = i
                reports = zeros = active = 0
            if "HAL" in counters:
                rows.append(counters["HAL"])
            rows.append((i, "connection opened by MobileSafari"))
        elif mix := MIX.match(line):
            counters["mix"] = (i, "audio: " + mix[1])
        elif match := EVENT.match(line):
            event = match.group().partition(": ")[2]
            if event.startswith("capture-exit ") and re.search(r" signal=9 code=\d+ reason=1/0x7$", event):
                event += " (Jetsam per-process limit)"
            if safari and event == "MobileSafari closes its connection":
                if reports:
                    rows.append(last_hal)
                rows.append((i, f"Safari GPU L{safari}..L{i} HAL reports={reports} allZero={zeros} "
                                f"PDM active reports={active} (device-wide)"))
                safari = None
            rows.append((i, event))
    if gap := movie_gap(lines[:runtime]):
        rows.append(gap)
    rows.extend(counters.values())
    return "\n".join([f"iPadOS {state} {options(log)}", *(f"L{i} {s}" for i, s in sorted(set(rows)))])


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("logs", type=Path, nargs="+")
    for path in parser.parse_args().logs:
        with path.open("rb") as f:
            raw = f.read(SLOT_BYTES + 1)
        if len(raw) > SLOT_BYTES:
            parser.error("input exceeds one 4 MiB FYDELOG2 slot")
        label = path.name if re.fullmatch(r"boot-\d+\.log|latest\.log", path.name) else "log"
        print(label, report(raw))
