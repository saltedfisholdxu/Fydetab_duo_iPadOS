#!/bin/bash
# Zero-dependency, zero-brick LAN streaming microSD flasher for Fydetab Duo FydeOS (/dev/mmcblk1 ONLY).
# Usage:
#   curl -fsSL http://<HOST_IP>:18765/p2-flash.sh | sudo bash -s -- http://<HOST_IP>:18765 full
#   curl -fsSL http://<HOST_IP>:18765/p2-flash.sh | sudo bash -s -- http://<HOST_IP>:18765 esp
set -euo pipefail
BASE_URL="${1:?Usage: $0 <http://HOST_IP:PORT> [full|esp]}"
MODE="${2:-full}"

exec python3 - "$BASE_URL" "$MODE" <<'PY'
import glob, os, struct, subprocess, sys, time, urllib.request, uuid, zlib

base_url = sys.argv[1].rstrip("/")
mode = sys.argv[2]
dev = "/dev/mmcblk1"
type_path = "/sys/block/mmcblk1/device/type"

if not os.path.exists(dev):
    sys.exit("ERROR: /dev/mmcblk1 not found! Insert the Samsung microSD first.")
card_type = open(type_path).read().strip() if os.path.exists(type_path) else "UNKNOWN"
if card_type != "SD":
    sys.exit(f"REFUSED: {dev} type is {card_type!r}, NOT 'SD'! Aborting to protect internal eMMC.")

# Unmount any auto-mounted partitions on mmcblk1
for p in sorted(glob.glob("/dev/mmcblk1p*")):
    subprocess.run(["umount", p], stderr=subprocess.DEVNULL)

# Query exact disk size
with open(dev, "rb") as f:
    f.seek(0, os.SEEK_END)
    disk_bytes = f.tell()

print(f"Verified removable SD card: {dev} ({disk_bytes / (1024**3):.1f} GiB, type={card_type})", flush=True)
if disk_bytes < 70 * 1024**3:
    sys.exit(f"REFUSED: {dev} is smaller than 70 GiB ({disk_bytes} bytes)")

def build_gpt(size_bytes: int):
    total_lba = size_bytes // 512
    disk_guid = uuid.UUID("f1de7ab0-3588-4f00-a001-f1de7ab00001")
    type_linux = uuid.UUID("0FC63DAF-8483-4772-8E79-3D69D8477DE4")
    type_esp = uuid.UUID("C12A7328-F81F-11D2-BA4B-00A0C93EC93B")
    parts = [
        ("uboot", type_linux, 2048, 18431),
        ("ESP", type_esp, 20480, 544767),
        ("userdata", type_linux, 544768, 134762495),
    ]
    pmbr = bytearray(512)
    struct.pack_into("<BBBBBBBBII", pmbr, 446, 0, 0, 2, 0, 0xEE, 0xFF, 0xFF, 0xFF, 1, min(total_lba - 1, 0xFFFFFFFF))
    struct.pack_into("<H", pmbr, 510, 0xAA55)

    entries = bytearray(128 * 128)
    for idx, (name, ptype, first, last) in enumerate(parts):
        pguid = uuid.uuid5(disk_guid, f"part-{idx}-{name}")
        name16 = name.encode("utf-16le")[:72].ljust(72, b"\x00")
        struct.pack_into("<16s16sQQQ72s", entries, idx * 128, ptype.bytes_le, pguid.bytes_le, first, last, 0, name16)
    ecrc = zlib.crc32(entries) & 0xFFFFFFFF

    def hdr(my_lba, alt_lba, ent_lba):
        h = bytearray(512)
        struct.pack_into("<8sIIIIQQQQ16sQIII", h, 0, b"EFI PART", 0x00010000, 92, 0, 0,
                         my_lba, alt_lba, 34, total_lba - 34, disk_guid.bytes_le, ent_lba, 128, 128, ecrc)
        struct.pack_into("<I", h, 16, zlib.crc32(h[:92]) & 0xFFFFFFFF)
        return bytes(h)

    return bytes(pmbr) + hdr(1, total_lba - 1, 2) + bytes(entries), bytes(entries) + hdr(total_lba - 1, 1, total_lba - 33), total_lba - 33

def stream_write(url: str, dst_f, dst_offset: int, skip_src: int, label: str):
    print(f"== {label}: {url} -> offset {dst_offset // 1048576} MiB", flush=True)
    req = urllib.request.Request(url)
    t0 = time.monotonic()
    last_print = t0
    with urllib.request.urlopen(req, timeout=60) as resp:
        total = int(resp.headers.get("Content-Length", "0"))
        if skip_src:
            rem = skip_src
            while rem > 0:
                chunk = resp.read(min(rem, 65536))
                if not chunk:
                    raise RuntimeError("EOF while skipping header")
                rem -= len(chunk)
        want = total - skip_src
        dst_f.seek(dst_offset)
        written = 0
        while True:
            buf = resp.read(4 * 1024 * 1024)
            if not buf:
                break
            dst_f.write(buf)
            written += len(buf)
            now = time.monotonic()
            if now - last_print >= 2.0 or written == want:
                elapsed = max(now - t0, 0.001)
                mb_s = written / (1024 * 1024) / elapsed
                pct = (written * 100.0 / want) if want else 0.0
                eta = int((want - written) / (written / elapsed)) if written and want >= written else 0
                print(f"   {pct:5.1f}%  {written/(1024*1024):7.1f}/{want/(1024*1024):.1f} MiB  {mb_s:5.1f} MiB/s  ETA {eta}s", flush=True)
                last_print = now
        if total and written != want:
            raise RuntimeError(f"Short transfer: got {written}, expected {want}")
        dst_f.flush()
        os.fsync(dst_f.fileno())

with open(dev, "r+b", buffering=0) as fd:
    if mode == "esp":
        stream_write(f"{base_url}/p2-esp.img", fd, 20480 * 512, 0, "ESP-only update (256 MiB)")
        print("== ESP update COMPLETE! Reboot to boot updated kernel. ==", flush=True)
        sys.exit(0)
    elif mode != "full":
        sys.exit(f"Unknown mode {mode!r} (use 'full' or 'esp')")

    print("== [1/3] Writing Phase 2 GPT (uboot + 256 MiB ESP + 64 GiB userdata)...", flush=True)
    front, back, back_lba = build_gpt(disk_bytes)
    fd.seek(0)
    fd.write(front)
    fd.seek(back_lba * 512)
    fd.write(back)
    fd.flush()
    os.fsync(fd.fileno())

    stream_write(f"{base_url}/p2-boot.img", fd, 64 * 512, 64 * 512, "[2/3] Firmware + Phase 2 ESP (266 MiB)")
    stream_write(f"{base_url}/p2-userdata.img", fd, 544768 * 512, 0, "[3/3] iPadOS 17.7.11 userdata-root.img (8.74 GiB)")

subprocess.run(["sync"])
print("\n=== Phase 2 Samsung microSD flash COMPLETE! Reboot tablet (keep SD inserted) to boot UniXNU! ===", flush=True)
PY
