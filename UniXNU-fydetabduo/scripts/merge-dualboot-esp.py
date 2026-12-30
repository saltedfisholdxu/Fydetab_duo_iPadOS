#!/usr/bin/env python3
"""Merge latest iPadOS 17.7.11 ESP + macOS 27.3 dual-boot payloads into one unified 256 MiB FAT32 ESP.

Reads:
  - iPadOS ESP (default: /Volumes/XW-Data/fydetab-unixnu/images/esp-phase3b.img)
  - macOS dual-boot dir (default: /Volumes/XW-Data/fydetab-macos/artifacts/dualboot-macos27)
Writes (atomically, after 5-gate verification):
  - Unified dual-boot ESP (default: /Volumes/XW-Data/fydetab-unixnu/images/esp-dualboot.img)
  - Fingerprint & SHA-256 stamp (<output>.stamp.json)

With --if-needed, exits immediately if source mtimes & sizes match the existing stamp.
"""
import argparse
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import tomllib
from pathlib import Path

DEFAULT_IPADOS_ESP = Path(os.environ.get("PUBLISH_ESP_3B", "/Volumes/XW-Data/fydetab-unixnu/images/esp-phase3b.img"))
DEFAULT_MACOS_DIR = Path(os.environ.get("MACOS_DUALBOOT_DIR", "/Volumes/XW-Data/fydetab-macos/artifacts/dualboot-macos27"))
DEFAULT_OUTPUT = Path(os.environ.get("PUBLISH_ESP_DUALBOOT", "/Volumes/XW-Data/fydetab-unixnu/images/esp-dualboot.img"))

REQUIRED_PAYLOAD_FILES = (
    "kernel.macho",
    "kernel.macho.adt",
    "kernel.macho.trustcache",
    "kernel.macho.gpuaddon",
    "scratch-data.img",
)
BEGIN_MARK = "# --- BEGIN Fydetab Duo macOS 27.3 Dual-Boot ---"
END_MARK = "# --- END Fydetab Duo macOS 27.3 Dual-Boot ---"
TOML_DST = "::/EFI/UniXNU/unixnu.toml"
IPADOS_DIR_ESP = "::/EFI/UniXNU/Payloads"
MACOS_DIR_ESP = "::/EFI/UniXNU/Payloads-macos27"
UI_BLOCK = (
    "[ui]\n"
    'theme = "oc-like"\n'
    'layout = "auto"\n'
    "scale = 5\n"
    "logo = true\n"
)


def compute_oc_like_max_rows(width: int, height: int, scale: int, show_logo: bool, layout: str = "auto") -> int:
    """Exact integer formula from refs/UniXNU/.../UniXNULib/UiOcLike.c:1091-1153."""
    portrait = (height > width) if layout == "auto" else (layout == "portrait")
    ch = 7 * scale
    fs = (scale - 2) if scale >= 4 else (scale - 1 if scale > 1 else 1)
    fch = 7 * fs
    err_scale = max(1, (fs + 1) // 2)
    body_h = 16 * err_scale
    margin = (width // 14) if portrait else (width // 16)
    card_w = (width - 2 * margin) if portrait else max((width * 56) // 100, width - 24 * scale)
    row_h = 10 * scale + scale * 4
    word_block = max(2, card_w // (25 * 5))
    logo_h = (5 * word_block) if show_logo else ch
    header_h = logo_h if portrait else max(logo_h, ch)
    sub_gap = (fch // 2) if portrait else 0
    status0_h = fch if portrait else 0
    card_gap = ch // 2 + scale * 3
    pad_top = ch // 2 + scale * 3
    pad_bot = ch // 2 + scale * 3
    meta_h = fch + scale * 2
    foot_gap = fch
    line2_off = ch + fch
    line2_clear = max(fch, body_h) + fs * 2
    extra_off = line2_off + line2_clear + fch // 2
    footer_block_h = extra_off + body_h + fch
    ver_reserve = fch * 2
    fixed_h = (
        header_h + sub_gap + status0_h + card_gap + pad_top
        + scale * 5 + meta_h + pad_bot + foot_gap + footer_block_h + ver_reserve
    )
    if height > fixed_h + ch:
        return max(1, (height - fixed_h - ch) // row_h)
    return 1


def ensure_ui_section(text: str) -> str:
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


def find_mtool(name: str) -> str:
    found = shutil.which(name)
    if found:
        return found
    for prefix in ("/opt/homebrew/bin", "/usr/local/bin", "/usr/bin"):
        cand = Path(prefix) / name
        if cand.is_file():
            return str(cand)
    raise SystemExit(f"FATAL: mtools '{name}' not found on PATH or /opt/homebrew/bin")


def run_mtool(name: str, *args: str, check: bool = True) -> subprocess.CompletedProcess:
    return subprocess.run([find_mtool(name), *args], check=check, capture_output=True)


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def source_fingerprint(ipados_esp: Path, macos_dir: Path) -> dict:
    entries = {}
    targets = [("ipados_esp", ipados_esp), ("dualboot_entries", macos_dir / "dualboot-entries.toml")]
    for fn in REQUIRED_PAYLOAD_FILES:
        targets.append((f"macos/{fn}", macos_dir / "Payloads-macos27" / fn))
    for key, p in targets:
        st = p.stat()
        entries[key] = {"path": str(p), "size": st.st_size, "mtime_ns": st.st_mtime_ns}
    return entries


def macos_sources_ready(macos_dir: Path) -> bool:
    if not (macos_dir / "dualboot-entries.toml").is_file():
        return False
    pdir = macos_dir / "Payloads-macos27"
    return all((pdir / fn).is_file() and (pdir / fn).stat().st_size > 0 for fn in REQUIRED_PAYLOAD_FILES)


def parse_free_bytes(mdir_output: str) -> int:
    m = re.search(r"([\d,\s]+)\s+bytes\s+free", mdir_output)
    if not m:
        raise SystemExit(f"FATAL: unable to parse free bytes from mdir output:\n{mdir_output}")
    digits = re.sub(r"[^0-9]", "", m.group(1))
    return int(digits)


def merge_unixnu_toml(existing: str, snippet: str) -> str:
    cleaned = ensure_ui_section(existing)
    if BEGIN_MARK in cleaned and END_MARK in cleaned:
        s_idx = cleaned.index(BEGIN_MARK)
        e_idx = cleaned.index(END_MARK) + len(END_MARK)
        cleaned = (cleaned[:s_idx].rstrip() + "\n\n" + cleaned[e_idx:].lstrip()).strip() + "\n"
    snippet_clean = snippet.strip() + "\n"

    # Insert macOS entries right after the default iPadOS GUI entry (xnu-gui-log) so 1 Down-Arrow
    # press at boot selects macOS 27.3 while keeping iPadOS (xnu-gui-log) as the 8s default.
    head, *blocks = re.split(r"(?m)^(?=\[\[entry\]\])", cleaned)
    ids = []
    for b in blocks:
        m = re.search(r'(?m)^id\s*=\s*"([^"]+)"', b)
        ids.append(m.group(1) if m else "")
    if "xnu-gui-log" in ids:
        idx = ids.index("xnu-gui-log") + 1
        blocks[idx - 1] = blocks[idx - 1].rstrip() + "\n\n"
        return head + "".join(blocks[:idx]) + snippet_clean + "\n" + "".join(blocks[idx:])
    m_action = re.search(r'(?m)^\[\[entry\]\]\s*\nid\s*=\s*"(reset|shutdown)"', cleaned)
    if m_action:
        return cleaned[:m_action.start()].rstrip() + "\n\n" + snippet_clean + "\n" + cleaned[m_action.start():]
    return cleaned.rstrip() + "\n\n" + snippet_clean


def max_cmdline_bytes(entry: dict) -> int:
    """UniXNULib appends the selected choice with one separating space."""
    base = entry.get("args", "")
    titles, extras = entry.get("confirm_titles", []), entry.get("confirm_args", [])
    choices = "confirm_args" in entry or "confirm_titles" in entry
    if (not isinstance(base, str) or not isinstance(titles, list) or not isinstance(extras, list)
            or len(titles) != len(extras) or not all(isinstance(s, str) for s in titles + extras)
            or (choices and (not extras or not isinstance(entry.get("confirm"), str)))):
        raise ValueError(f"invalid args or choices in {entry.get('id')!r}")
    longest = len(base.encode("ascii")) + max((1 + len(s.encode("ascii")) for s in extras), default=0)
    if longest >= 1000:
        raise ValueError(f"entry {entry.get('id')!r} effective args length {longest} >= 1000")
    return longest


def verify_dualboot_esp(img: Path, ipados_esp: Path, macos_dir: Path) -> dict:
    # Gate A: FAT32 boot sector
    with open(img, "rb") as f:
        bpb = f.read(512)
    if bpb[510:512] != b"\x55\xaa" or b"FAT32" not in bpb:
        raise SystemExit("FATAL [DualBoot Gate A]: invalid FAT32 boot sector")

    # Gate B: All 5 iPadOS payload files intact
    ipados_mdir = run_mtool("mdir", "-i", str(img), IPADOS_DIR_ESP).stdout.decode("utf-8", "replace")
    for fn in REQUIRED_PAYLOAD_FILES:
        if fn not in ipados_mdir:
            raise SystemExit(f"FATAL [DualBoot Gate B]: missing iPadOS file {fn} in {IPADOS_DIR_ESP}")

    # Gate C: All 5 macOS payload files exist AND match source SHA-256 on readback
    macos_mdir = run_mtool("mdir", "-i", str(img), MACOS_DIR_ESP).stdout.decode("utf-8", "replace")
    free_after = parse_free_bytes(macos_mdir)
    macos_hashes = {}
    with tempfile.TemporaryDirectory(prefix="verify-dualboot-") as td:
        for fn in REQUIRED_PAYLOAD_FILES:
            src_path = macos_dir / "Payloads-macos27" / fn
            src_sha = sha256_file(src_path)
            out_path = Path(td) / fn
            run_mtool("mcopy", "-i", str(img), f"{MACOS_DIR_ESP}/{fn}", str(out_path))
            got_sha = sha256_file(out_path)
            if got_sha != src_sha:
                raise SystemExit(f"FATAL [DualBoot Gate C]: readback SHA-256 mismatch for {fn} ({got_sha} != {src_sha})")
            macos_hashes[fn] = got_sha

    # Gate D: Merged unixnu.toml parses cleanly, preserves default iPadOS, includes macOS, all args < 1000B & ASCII
    toml_raw = run_mtool("mtype", "-i", str(img), TOML_DST).stdout.decode("utf-8")
    if not toml_raw.isascii():
        raise SystemExit("FATAL [DualBoot Gate D]: merged unixnu.toml contains non-ASCII characters")
    parsed = tomllib.loads(toml_raw)
    if parsed.get("version") != 1:
        raise SystemExit(f"FATAL [DualBoot Gate D]: unexpected unixnu.toml version={parsed.get('version')!r}")
    ui = parsed.get("ui") or {}
    if ui.get("theme") != "oc-like" or ui.get("layout") != "auto" or ui.get("scale") != 5 or ui.get("logo") is not True:
        raise SystemExit(f"FATAL [DualBoot Gate D]: unexpected [ui] section: {ui!r}")
    entries = parsed.get("entry") or []
    ids = [e.get("id") for e in entries]
    max_rows_portrait = compute_oc_like_max_rows(1600, 2560, int(ui["scale"]), bool(ui["logo"]), str(ui["layout"]))
    max_rows_landscape = compute_oc_like_max_rows(2560, 1600, int(ui["scale"]), bool(ui["logo"]), str(ui["layout"]))
    if len(entries) > max_rows_portrait:
        raise SystemExit(
            f"FATAL [DualBoot Gate D]: {len(entries)} menu entries exceed portrait 1600x2560 MaxRows={max_rows_portrait} (silent truncation!)"
        )
    if len(entries) > max_rows_landscape:
        raise SystemExit(
            f"FATAL [DualBoot Gate D]: {len(entries)} menu entries exceed landscape 2560x1600 MaxRows={max_rows_landscape} (silent truncation!)"
        )
    default_id = (parsed.get("boot") or {}).get("default")
    if default_id != "xnu-gui-log" or default_id not in ids:
        raise SystemExit(f"FATAL [DualBoot Gate D]: default={default_id!r} not valid in {ids}")
    for req_id in ("xnu", "xnu-gui-log", "macos-gui", "macos-safe-1cpu", "macos-init-data", "reset", "shutdown"):
        if req_id not in ids:
            raise SystemExit(f"FATAL [DualBoot Gate D]: missing required boot entry {req_id!r} (got {ids})")
    max_args = 0
    for e in entries:
        try:
            max_args = max(max_args, max_cmdline_bytes(e))
        except ValueError as error:
            raise SystemExit(f"FATAL [DualBoot Gate D]: {error}")
        if e.get("type") == "xnu":
            for field in ("path", "initrd"):
                rel = e.get(field)
                if not rel:
                    raise SystemExit(f"FATAL [DualBoot Gate D]: entry {e.get('id')!r} missing {field}")
                check_res = run_mtool("mdir", "-i", str(img), f"::/EFI/UniXNU/{rel}", check=False)
                if check_res.returncode != 0:
                    raise SystemExit(f"FATAL [DualBoot Gate D]: entry {e.get('id')!r} {field}={rel!r} missing from ESP")

    return {
        "entries": ids,
        "default": default_id,
        "ui": ui,
        "max_rows_portrait": max_rows_portrait,
        "max_rows_landscape": max_rows_landscape,
        "max_args": max_args,
        "free_bytes": free_after,
        "ipados_esp_sha256": sha256_file(ipados_esp),
        "macos_sha256": macos_hashes,
        "dualboot_esp_sha256": sha256_file(img),
    }


def merge_dualboot(ipados_esp: Path, macos_dir: Path, output: Path, if_needed: bool = False, quiet: bool = False) -> dict:
    if not ipados_esp.is_file():
        raise SystemExit(f"FATAL: iPadOS ESP missing: {ipados_esp}")
    if not macos_sources_ready(macos_dir):
        raise SystemExit(f"FATAL: macOS dual-boot artifacts incomplete under {macos_dir}")

    stamp_path = output.with_name(output.name + ".stamp.json")
    fp = source_fingerprint(ipados_esp, macos_dir)
    if if_needed and output.is_file() and stamp_path.is_file():
        try:
            old = json.loads(stamp_path.read_text(encoding="utf-8"))
            if old.get("fingerprint") == fp and old.get("output_size") == output.stat().st_size:
                if not quiet:
                    print(f"[UP-TO-DATE] {output} (SHA-256={old['verified']['dualboot_esp_sha256']})")
                return old
        except Exception:
            pass

    output.parent.mkdir(parents=True, exist_ok=True)
    tmp_img = output.with_name(f".{output.name}.tmp.{os.getpid()}")
    try:
        shutil.copyfile(ipados_esp, tmp_img)
        # Clear any pre-existing Payloads-macos27 directory before checking space & copying
        run_mtool("mdeltree", "-i", str(tmp_img), MACOS_DIR_ESP, check=False)
        root_mdir = run_mtool("mdir", "-i", str(tmp_img), "::/EFI/UniXNU/").stdout.decode("utf-8", "replace")
        free_before = parse_free_bytes(root_mdir)
        needed = sum((macos_dir / "Payloads-macos27" / fn).stat().st_size for fn in REQUIRED_PAYLOAD_FILES)
        if free_before < needed + 4 * 1024 * 1024:
            raise SystemExit(
                f"FATAL: insufficient FAT32 space in {ipados_esp} "
                f"(free={free_before // 1048576} MiB, need={(needed + 4 * 1048576) // 1048576} MiB)"
            )

        run_mtool("mmd", "-i", str(tmp_img), MACOS_DIR_ESP)
        for fn in REQUIRED_PAYLOAD_FILES:
            run_mtool("mcopy", "-o", "-i", str(tmp_img), str(macos_dir / "Payloads-macos27" / fn), f"{MACOS_DIR_ESP}/{fn}")

        existing_toml = run_mtool("mtype", "-i", str(tmp_img), TOML_DST).stdout.decode("utf-8")
        snippet_toml = (macos_dir / "dualboot-entries.toml").read_text(encoding="utf-8")
        merged_toml = merge_unixnu_toml(existing_toml, snippet_toml)
        with tempfile.NamedTemporaryFile("w", encoding="utf-8", suffix=".toml", delete=False) as tf:
            tf.write(merged_toml)
            tmp_toml = Path(tf.name)
        try:
            run_mtool("mcopy", "-o", "-i", str(tmp_img), str(tmp_toml), TOML_DST)
        finally:
            tmp_toml.unlink(missing_ok=True)

        verified = verify_dualboot_esp(tmp_img, ipados_esp, macos_dir)
        if source_fingerprint(ipados_esp, macos_dir) != fp:
            raise SystemExit("FATAL: ESP sources changed during merge; rebuild with stable inputs")
        os.replace(tmp_img, output)
        stamp = {
            "output": str(output),
            "output_size": output.stat().st_size,
            "fingerprint": fp,
            "verified": verified,
        }
        tmp_stamp = stamp_path.with_name(f".{stamp_path.name}.tmp.{os.getpid()}")
        tmp_stamp.write_text(json.dumps(stamp, indent=2) + "\n", encoding="utf-8")
        os.replace(tmp_stamp, stamp_path)
        if not quiet:
            print(
                f"[DUALBOOT MERGED OK] {output} "
                f"(SHA-256={verified['dualboot_esp_sha256']}, "
                f"free={verified['free_bytes'] / 1048576:.1f} MiB, "
                f"entries={len(verified['entries'])}/{verified['max_rows_portrait']}p/{verified['max_rows_landscape']}l, "
                f"ui=oc-like@5, default={verified['default']}, "
                f"max_args={verified['max_args']}/999B)"
            )
        return stamp
    finally:
        tmp_img.unlink(missing_ok=True)


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--ipados-esp", type=Path, default=DEFAULT_IPADOS_ESP)
    parser.add_argument("--macos-dir", type=Path, default=DEFAULT_MACOS_DIR)
    parser.add_argument("--output", type=Path, default=DEFAULT_OUTPUT)
    parser.add_argument("--if-needed", action="store_true")
    parser.add_argument("--quiet", action="store_true")
    args = parser.parse_args()
    merge_dualboot(args.ipados_esp, args.macos_dir, args.output, if_needed=args.if_needed, quiet=args.quiet)


if __name__ == "__main__":
    main()
