#!/usr/bin/env python3
"""Add Fydetab Duo Phase 2 boot variants to ::/EFI/UniXNU/unixnu.toml inside payload.img."""
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile

MTOOLS = os.environ.get("MTOOLS_BIN", "")
TOML = "::/EFI/UniXNU/unixnu.toml"

# The landscape menu is full. Keep one diagnostic slot and preserve every
# boot ID and the macOS ordering. PDM1 + 16x gain is now enabled by default in
# FydetabAudio; xnu-gui-log carries the combined hardware verification args
# (capture-exit tracing via fydetab-pdm=1 + resident H4 via fydetab-bt=2 + RKVENC0),
# while xnu-diag keeps isolated fallback/comparison profiles.
MIC_CHOICES = {
    "Both off": "fydetab-bt=0 fydetab-venc=0",
    "BT only": "fydetab-bt=2 fydetab-venc=0",
    "VENC only": "fydetab-bt=0 fydetab-venc=1",
}
MIC_CONFIRM = {
    "confirm": "Select a microphone routing test",
    "confirm_titles": list(MIC_CHOICES),
    "confirm_args": list(MIC_CHOICES.values()),
}
DIAGNOSTICS = {
    "mic": ("iPadOS (Mic A/B)", {"mali-timeline": "1", "fydetab-pdm": "1",
                               "outside-bs": "0", "outside-splash-tail": "0"}),
    "pdm": ("iPadOS (PDM Raw 1x)", {"fydetab-pdm": "1", "fydetab-mic-gain": "1"}),
    "uart9": ("iPadOS (BT UART Test)", {"fydetab-bt": "1"}),
    "audio": ("iPadOS (Diag Audio)", {"evb10-ps": "15", "evb10-bt": "audiomxd"}),
}
profile = os.environ.get("FYDETAB_DIAG", "pdm")
if profile not in DIAGNOSTICS:
    raise SystemExit("FYDETAB_DIAG must be one of " + ", ".join(DIAGNOSTICS))
diag_title, diag_args = DIAGNOSTICS[profile]

VARIANTS = (
    # Restrict the encoder's DMA proof to conventional memory in the final EFI map.
    ("xnu-gui-log", "iPadOS (GUI + Log)", {"fydetab-vc-keep": "1", "mali-timeline": "1",
        "fydetab-pdm": "1", "fydetab-bt": "2", "fydetab-venc": "1",
        "outside-bs": "0", "outside-splash-tail": "0"}),
    ("xnu-diag", diag_title, {"fydetab-vc-keep": "1", **diag_args}),
    ("xnu-audio-test", "iPadOS (Audio Tone)", {"fydetab-vc-keep": "1", "evb10-audio-selftest": "5"}),
    ("xnu-cpu-fb", "iPadOS (CPU FB)", {"rk3588-vop-direct": "0"}),
    ("xnu-ram", "iPadOS (RAM Data)", {"sdmmc-data-persist": "0", "sdmmc-data-size": "512"}),
    ("xnu-console", "Console + Kbd", {"offline-legacy-register": "0", "fydetab-vc-keep": "1", "fydetab-usb-echo": "1", "evb10-ps": "15"}),
)


def check_diagnostics(config):
    # Check the menu read from FAT, including duplicate arguments and stale
    # variants left in a reused template. Never run a diagnostic fallback by timeout.
    entries = config["entry"]
    if any(sum(e["id"] == name for e in entries) != 1 for name in ("xnu-diag", "xnu-gui-log")):
        raise ValueError("expected exactly one diagnostic and one GUI log entry")
    gui = next(e for e in entries if e["id"] == "xnu-gui-log")
    if config["boot"]["default"] == "xnu-diag" and profile != "audio":
        raise ValueError("diagnostic fallback entries require explicit selection at boot")
    keys = {"fydetab-pdm", "fydetab-mic-gain", "fydetab-bt", "fydetab-venc",
            "outside-bs", "outside-splash-tail"}
    gui_log_expected = ["fydetab-pdm=1", "fydetab-bt=2", "fydetab-venc=1",
                        "outside-bs=0", "outside-splash-tail=0"]
    for entry in entries:
        tokens = entry.get("args", "").split()
        trial = [t for t in tokens if t.split("=", 1)[0] in keys]
        choices = {k: entry[k] for k in MIC_CONFIRM if k in entry}
        if profile == "mic" and entry["id"] == "xnu-diag":
            # Only the two switches may differ from GUI + Log. This also
            # preserves the two DMA restrictions when the encoder is off.
            controls = [t for t in gui["args"].split() if not t.startswith(("fydetab-bt=", "fydetab-venc="))]
            if choices != MIC_CONFIRM or tokens != controls:
                raise ValueError("incorrect microphone controls or confirmation menu")
            for extra in choices["confirm_args"]:
                if len((entry["args"] + " " + extra).encode("ascii")) >= 1000:
                    raise ValueError("confirmed mic command line too long")
        elif choices and entry["id"] in ("xnu-diag", "xnu-gui-log", "xnu"):
            raise ValueError("unexpected confirmation options")
        if entry["id"] == "xnu-diag":
            expected = [f"{k}={v}" for k, v in diag_args.items() if k in keys]
            if trial != expected or entry.get("title") != diag_title:
                raise ValueError(f"{entry['id']} has incorrect diagnostic profile or arguments")
        elif entry["id"] == "xnu-gui-log":
            if trial != gui_log_expected:
                raise ValueError(f"{entry['id']} has incorrect combined verification arguments: {trial!r}")
        else:
            if trial:
                raise ValueError(f"{entry['id']} has unexpected diagnostic arguments: {trial!r}")


def mt(tool, *args, **kw):
    exe = os.path.join(MTOOLS, tool) if MTOOLS else shutil.which(tool) or tool
    return subprocess.run([exe, *args], check=True, **kw)


def set_args(args, changes):
    tokens = args.split()
    for name, value in changes.items():
        for index, token in enumerate(tokens):
            if token.split("=")[0] == name:
                tokens[index] = "%s=%s" % (name, value)
                break
        else:
            tokens.append("%s=%s" % (name, value))
    return " ".join(tokens)


def add_variants(text):
    head, *blocks = re.split(r"(?m)^(?=\[\[entry\]\])", text)
    ids = [re.search(r'(?m)^id\s*=\s*"([^"]+)"', b).group(1) for b in blocks]
    if "xnu" not in ids:
        raise SystemExit("no entry with id xnu in payload unixnu.toml")
    base = blocks[ids.index("xnu")]
    added = []
    for variant_id, title, changes in VARIANTS:
        if variant_id in ids:
            continue
        block = re.sub(r'(?m)^id\s*=.*$', 'id = "%s"' % variant_id, base, count=1)
        block = re.sub(r'(?m)^title\s*=.*$', 'title = "%s"' % title, block, count=1)
        args = re.search(r'(?m)^args\s*=\s*"([^"]*)"', block).group(1)
        block = re.sub(r'(?m)^args\s*=.*$', lambda m: 'args = "%s"' % set_args(args, changes), block, count=1)
        if variant_id == "xnu-diag" and profile == "mic":
            block = block.rstrip() + "\n" + "".join(
                f"{k} = {json.dumps(v)}\n" for k, v in MIC_CONFIRM.items()) + "\n"
        added.append(block)
    at = ids.index("xnu") + 1
    return head + "".join(blocks[:at] + added + blocks[at:]), len(added)


UI_BLOCK = (
    "[ui]\n"
    'theme = "oc-like"\n'
    'layout = "auto"\n'
    "scale = 5\n"
    "logo = true\n"
)


def set_ui(text):
    head, sep, rest = text.partition("[[entry]]")
    m_ui = re.search(r"(?ms)^\[ui\]\s*\n.*?(?=^\[|\Z)", head)
    if m_ui:
        head = head[:m_ui.start()] + UI_BLOCK + ("\n" if head[m_ui.end():].startswith("[") else "") + head[m_ui.end():]
    else:
        m_boot = re.search(r"(?ms)^\[boot\]\s*\n.*?(?=^\[|\Z)", head)
        if m_boot:
            head = head[:m_boot.end()].rstrip("\n") + "\n\n" + UI_BLOCK + "\n" + head[m_boot.end():].lstrip("\n")
        else:
            head = head.rstrip("\n") + "\n\n" + UI_BLOCK + "\n"
    return head + sep + rest


def set_boot(text, default=None, timeout=None):
    head, sep, rest = text.partition("[[entry]]")
    m = re.search(r"(?ms)^\[boot\]\s*$(.*?)(?=^\[|\Z)", head)
    if not m:
        raise SystemExit("no [boot] table in payload unixnu.toml")
    body = m.group(1)
    if default is not None:
        ids = re.findall(r'(?m)^id\s*=\s*"([^"]+)"', rest)
        if default not in ids:
            raise SystemExit("no entry with id %s (entries: %s)" % (default, ", ".join(ids)))
        body, n = re.subn(r'(?m)^default\s*=.*$', 'default = "%s"' % default, body)
        if not n:
            body = body.rstrip("\n") + '\ndefault = "%s"\n' % default
    if timeout is not None:
        body, n = re.subn(r"(?m)^timeout\s*=.*$", "timeout = %d" % timeout, body)
        if not n:
            body = body.rstrip("\n") + "\ntimeout = %d\n" % timeout
    return head[:m.start(1)] + body + head[m.end(1):] + sep + rest


def main():
    if len(sys.argv) < 2:
        raise SystemExit("usage: patch-fydetab-toml.py PAYLOAD.img [--default ID] [--timeout SECS]")
    image = sys.argv[1]
    want_default = "xnu"
    want_timeout = 8
    i = 2
    while i < len(sys.argv):
        if sys.argv[i] == "--default":
            want_default = sys.argv[i + 1]
            i += 2
        elif sys.argv[i] == "--timeout":
            want_timeout = int(sys.argv[i + 1])
            i += 2
        else:
            raise SystemExit("unknown argument: " + sys.argv[i])
    text = mt("mtype", "-i", image, TOML, capture_output=True).stdout.decode()
    new, added = add_variants(text)
    new = set_boot(new, want_default, want_timeout)
    new = set_ui(new)
    if new != text:
        with tempfile.NamedTemporaryFile("w", suffix=".toml", delete=False) as handle:
            handle.write(new)
            tmp = handle.name
        try:
            mt("mcopy", "-o", "-i", image, tmp, TOML)
        finally:
            os.unlink(tmp)
    after = mt("mtype", "-i", image, TOML, capture_output=True).stdout.decode()
    print("ok: added %d variants; entries: %s; default=%s timeout=%ds" % (
        added, ", ".join(re.findall(r'(?m)^id\s*=\s*"([^"]+)"', after)), want_default, want_timeout))


if __name__ == "__main__":
    main()
