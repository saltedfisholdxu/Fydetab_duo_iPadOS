#!/usr/bin/env python3
"""Unified LAN HTTP flash & log-upload server for Fydetab Duo (iPadOS 17.7.11 + macOS 27.3 dual-boot).

Automatically detects updates on EITHER side:
  - iPadOS ESP:      /Volumes/XW-Data/fydetab-unixnu/images/esp-phase3b.img
  - macOS dual-boot: /Volumes/XW-Data/fydetab-macos/artifacts/dualboot-macos27/*
Whenever either side changes, re-merges & 5-gate verifies esp-dualboot.img on the fly before
serving /p2-esp.img so one single tablet command always flashes the latest of BOTH OSes.
"""
import argparse
import http.server
import importlib.util
import json
import os
import re
import socketserver
import threading
import urllib.parse
from pathlib import Path

SCRIPT_DIR = Path(__file__).resolve().parent
WS = SCRIPT_DIR.parents[1]
IPADOS_IMAGES = Path(os.environ.get("IPADOS_IMAGES_DIR", "/Volumes/XW-Data/fydetab-unixnu/images"))
MACOS_ARTIFACTS = Path(os.environ.get("MACOS_ARTIFACTS_DIR", "/Volumes/XW-Data/fydetab-macos/artifacts"))
LOGS = WS / ".cache/hw-logs"
LOGS.mkdir(parents=True, exist_ok=True)

_spec = importlib.util.spec_from_file_location("merge_dualboot_esp", SCRIPT_DIR / "merge-dualboot-esp.py")
_merger = importlib.util.module_from_spec(_spec)
assert _spec and _spec.loader
_spec.loader.exec_module(_merger)

MERGE_LOCK = threading.Lock()
IPADOS_ESP = IPADOS_IMAGES / "esp-phase3b.img"
MACOS_DUALBOOT_DIR = MACOS_ARTIFACTS / "dualboot-macos27"
DUALBOOT_ESP = IPADOS_IMAGES / "esp-dualboot.img"


def resolve_unified_esp() -> tuple[Path, dict | None]:
    """Return latest merged dual-boot ESP if macOS artifacts are present, else iPadOS-only ESP."""
    with MERGE_LOCK:
        if _merger.macos_sources_ready(MACOS_DUALBOOT_DIR):
            stamp = _merger.merge_dualboot(IPADOS_ESP, MACOS_DUALBOOT_DIR, DUALBOOT_ESP, if_needed=True, quiet=False)
            return DUALBOOT_ESP, stamp
        return IPADOS_ESP, None


STATIC_ROUTES = {
    "/p2-flash.sh": SCRIPT_DIR / "fydeos-lan-flash-sd.sh",
    "/esp-ipados.img": IPADOS_ESP,
    "/esp-phase3b.img": IPADOS_ESP,
    "/esp-phase2.img": IPADOS_IMAGES / "esp-phase2.img",
    "/fydetabduo-sd-phase1.img": IPADOS_IMAGES / "fydetabduo-sd-phase1.img",
    "/p2-boot.img": IPADOS_IMAGES / "fydetabduo-phase2-boot-266m.img",
    "/p2-userdata.img": Path("/Volumes/XW-Data/fydetab-unixnu/userdata-out/userdata-root.img"),
    "/macos-userdata.img": MACOS_ARTIFACTS / "macos-userdata.img",
    "/macos-esp.img": MACOS_ARTIFACTS / "macos-esp.img",
}

# Fixed arguments only. Never interpolate the request Host or query into Bash.
SHORTCUTS = {"/esp": "esp", "/log": "log latest", "/logs": "log last2"}


class Handler(http.server.BaseHTTPRequestHandler):
    def _send_json(self, obj: dict, status: int = 200) -> None:
        raw = (json.dumps(obj, indent=2) + "\n").encode("utf-8")
        self.send_response(status)
        self.send_header("Content-Type", "application/json; charset=utf-8")
        self.send_header("Content-Length", str(len(raw)))
        self.end_headers()
        self.wfile.write(raw)

    def _send_file(self, head_only: bool) -> None:
        path = urllib.parse.urlsplit(self.path).path
        if path in SHORTCUTS:
            addr, port = self.connection.getsockname()[:2]
            prefix = f"#!/bin/bash\nset -- http://{addr}:{port} {SHORTCUTS[path]}\n"
            raw = prefix.encode("ascii") + STATIC_ROUTES["/p2-flash.sh"].read_bytes()
            self.send_response(200)
            self.send_header("Content-Type", "text/plain; charset=utf-8")
            self.send_header("Cache-Control", "no-store")
            self.send_header("Content-Length", str(len(raw)))
            self.end_headers()
            if not head_only:
                self.wfile.write(raw)
            return
        if path == "/dualboot-status":
            try:
                esp_path, stamp = resolve_unified_esp()
                info = {
                    "mode": "dualboot" if stamp else "ipados-only",
                    "served_esp": str(esp_path),
                    "macos_userdata_ready": (MACOS_ARTIFACTS / "macos-userdata.img").is_file(),
                    "macos_userdata_bytes": (MACOS_ARTIFACTS / "macos-userdata.img").stat().st_size
                    if (MACOS_ARTIFACTS / "macos-userdata.img").is_file() else 0,
                    "stamp": stamp,
                }
                self._send_json(info)
            except BaseException as exc:
                self._send_json({"error": str(exc)}, status=500)
            return

        if path in ("/p2-esp.img", "/esp-dualboot.img"):
            try:
                target, _ = resolve_unified_esp()
            except BaseException as exc:
                self.send_error(500, f"Dual-boot ESP merge failed: {exc}")
                return
        else:
            target = STATIC_ROUTES.get(path)

        if not target or not target.is_file():
            self.send_error(404, f"Not found: {path}")
            return
        size = target.stat().st_size
        self.send_response(200)
        self.send_header("Content-Type", "text/plain; charset=utf-8" if path.endswith(".sh") else "application/octet-stream")
        self.send_header("Content-Length", str(size))
        self.end_headers()
        if head_only:
            return
        with open(target, "rb") as f:
            while True:
                chunk = f.read(1 << 20)
                if not chunk:
                    break
                self.wfile.write(chunk)

    def do_HEAD(self) -> None:
        self._send_file(head_only=True)

    def do_GET(self) -> None:
        self._send_file(head_only=False)

    def do_POST(self) -> None:
        parsed = urllib.parse.urlsplit(self.path)
        if parsed.path != "/upload-log":
            self.send_error(404, f"Not found: {parsed.path}")
            return
        qs = urllib.parse.parse_qs(parsed.query)
        raw_boot = (qs.get("boot") or ["unknown"])[0]
        boot = re.sub(r"[^0-9A-Za-z._-]", "_", raw_boot) or "unknown"
        try:
            length = int(self.headers.get("Content-Length", "0"))
        except ValueError:
            self.send_error(400, "Invalid Content-Length")
            return
        if self.server.esp_only:
            # FYDELOG2 has 4 MiB per boot including a 512-byte header.
            if not re.fullmatch(r"[0-9]{1,10}", raw_boot) or not 0 < length <= 4194304 - 512:
                self.send_error(400, "Expected a boot number and one FYDELOG2 payload")
                return
        body = self.rfile.read(length) if length > 0 else b""
        if len(body) != length:
            self.send_error(400, "Incomplete log")
            return
        dst = LOGS / f"boot-{boot}.log"
        dst.write_bytes(body)
        (LOGS / "latest.log").write_bytes(body)
        msg = f"saved {dst.name} ({len(body)} bytes)\n".encode()
        self.send_response(200)
        self.send_header("Content-Type", "text/plain; charset=utf-8")
        self.send_header("Content-Length", str(len(msg)))
        self.end_headers()
        self.wfile.write(msg)


class ThreadingTCPServer(socketserver.ThreadingMixIn, socketserver.TCPServer):
    allow_reuse_address = True
    esp_only = False


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--bind", default="0.0.0.0")
    parser.add_argument("--port", type=int, default=18765)
    parser.add_argument("--esp-only", action="store_true", help="Serve the unified ESP, status, flasher and boot log upload only")
    args = parser.parse_args()
    if args.esp_only:
        for route in list(STATIC_ROUTES):
            if route != "/p2-flash.sh":
                del STATIC_ROUTES[route]
    esp, stamp = resolve_unified_esp()
    mode = f"dual-boot ({stamp['verified']['dualboot_esp_sha256'][:12]}...)" if stamp else "iPadOS-only"
    print(f"Serving unified LAN flash & log upload on http://{args.bind}:{args.port} [{mode} -> {esp}]", flush=True)
    with ThreadingTCPServer((args.bind, args.port), Handler) as srv:
        srv.esp_only = args.esp_only
        srv.serve_forever()


if __name__ == "__main__":
    main()
