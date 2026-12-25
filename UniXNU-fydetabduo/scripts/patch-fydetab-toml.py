#!/usr/bin/env python3
"""Add Fydetab Duo Phase 2 boot variants to ::/EFI/UniXNU/unixnu.toml inside payload.img."""
import os
import re
import shutil
import subprocess
import sys
import tempfile

MTOOLS = os.environ.get("MTOOLS_BIN", "")
TOML = "::/EFI/UniXNU/unixnu.toml"

VARIANTS = (
    ("xnu-gui-log", "iPadOS (GUI + Log)", {"fydetab-vc-keep": "1"}),
    ("xnu-diag", "iPadOS (Diag Audio)", {"fydetab-vc-keep": "1", "evb10-ps": "15", "evb10-bt": "audiomxd"}),
    ("xnu-audio-test", "iPadOS (Audio Tone)", {"fydetab-vc-keep": "1", "evb10-audio-selftest": "5"}),
    ("xnu-cpu-fb", "iPadOS (CPU FB)", {"rk3588-vop-direct": "0"}),
    ("xnu-ram", "iPadOS (RAM Data)", {"sdmmc-data-persist": "0", "sdmmc-data-size": "512"}),
    ("xnu-console", "Console + Kbd", {"offline-legacy-register": "0", "fydetab-vc-keep": "1", "fydetab-usb-echo": "1", "evb10-ps": "15"}),
)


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
        added.append(block)
    at = ids.index("xnu") + 1
    return head + "".join(blocks[:at] + added + blocks[at:]), len(added)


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
