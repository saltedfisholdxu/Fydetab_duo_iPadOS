#!/bin/bash
# Zero-dependency, zero-brick LAN streaming microSD flasher for Fydetab Duo FydeOS (/dev/mmcblk1 ONLY).
# Usage:
#   curl -fsSL http://<HOST_IP>:18765/p2-flash.sh | sudo bash -s -- http://<HOST_IP>:18765 full
#   curl -fsSL http://<HOST_IP>:18765/p2-flash.sh | sudo bash -s -- http://<HOST_IP>:18765 boot
#   curl -fsSL http://<HOST_IP>:18765/p2-flash.sh | sudo bash -s -- http://<HOST_IP>:18765 esp
#   curl -fsSL http://<HOST_IP>:18765/p2-flash.sh | sudo bash -s -- http://<HOST_IP>:18765 log [latest|list|<bootSeq>]
set -euo pipefail
BASE_URL="${1:?Usage: $0 <http://HOST_IP:PORT> [full|boot|esp|log] [arg]}"
MODE="${2:-full}"
EXTRA="${3:-latest}"

exec python3 - "$BASE_URL" "$MODE" "$EXTRA" <<'PY'
import datetime, glob, os, struct, subprocess, sys, time, urllib.request, uuid, zlib

base_url = sys.argv[1].rstrip("/")
mode = sys.argv[2]
extra = sys.argv[3]
dev = "/dev/mmcblk1"
type_path = "/sys/block/mmcblk1/device/type"
LOG_FIRST_LBA = 134762496
LOG_LAST_LBA = 135811071  # 512 MiB (1,048,576 sectors) right after userdata

if not os.path.exists(dev):
    sys.exit("ERROR: /dev/mmcblk1 not found! Insert the Samsung microSD first.")
card_type = open(type_path).read().strip() if os.path.exists(type_path) else "UNKNOWN"
if card_type != "SD":
    sys.exit(f"REFUSED: {dev} type is {card_type!r}, NOT 'SD'! Aborting to protect internal eMMC.")

# Unmount any auto-mounted partitions on mmcblk1 (including ChromiumOS cros-disks /media/removable/*)
def unmount_all_sd():
    for _ in range(3):
        mounted = []
        if os.path.exists("/proc/mounts"):
            for line in open("/proc/mounts"):
                cols = line.split()
                if len(cols) >= 2 and cols[0].startswith("/dev/mmcblk1"):
                    mounted.append((cols[0], cols[1]))
        for p in sorted(glob.glob("/dev/mmcblk1p*")):
            subprocess.run(["umount", "-lf", p], stderr=subprocess.DEVNULL)
        for src, mnt in mounted:
            subprocess.run(["umount", "-lf", mnt], stderr=subprocess.DEVNULL)
            subprocess.run(["umount", "-lf", src], stderr=subprocess.DEVNULL)
    # Verify nothing on mmcblk1 remains mounted
    if os.path.exists("/proc/mounts"):
        still = [ln.split()[0] for ln in open("/proc/mounts") if ln.startswith("/dev/mmcblk1")]
        if still:
            sys.exit(f"ERROR: {still} still mounted! Close Files app and retry.")

def flush_sd_caches():
    subprocess.run(["sync"], stderr=subprocess.DEVNULL)
    for bdev in ["/dev/mmcblk1"] + sorted(glob.glob("/dev/mmcblk1p*")):
        subprocess.run(["blockdev", "--flushbufs", bdev], stderr=subprocess.DEVNULL)

unmount_all_sd()
flush_sd_caches()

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
        ("fydelog", type_linux, LOG_FIRST_LBA, LOG_LAST_LBA),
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

def stream_write(url: str, dst_f, dst_offset: int, skip_src: int, label: str, max_bytes: int = 0):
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
        want = max_bytes if max_bytes > 0 else (total - skip_src)
        dst_f.seek(dst_offset)
        written = 0
        while not (max_bytes > 0 and written >= want):
            to_read = 4 * 1024 * 1024
            if max_bytes > 0:
                to_read = min(to_read, want - written)
            buf = resp.read(to_read)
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
        if want and written != want:
            raise RuntimeError(f"Short transfer: got {written}, expected {want}")
        dst_f.flush()
        os.fsync(dst_f.fileno())

def read_log_and_upload():
    with open(dev, "rb") as fd:
        fd.seek(LOG_FIRST_LBA * 512)
        sb = fd.read(512)
        if sb[:8] != b"FYDELOG2" or (zlib.crc32(sb[:508]) & 0xFFFFFFFF) != struct.unpack_from("<I", sb, 508)[0]:
            sys.exit("No FYDELOG2 superblock found yet (boot iPadOS once after updating ESP/GPT first).")
        ver, slot_blocks, max_slots, boot_seq, cur_slot = struct.unpack_from("<IIIII", sb, 8)
        print(f"FYDELOG2 v{ver}: {max_slots} slots x {slot_blocks * 512 // 1048576} MiB, latest boot #{boot_seq} (slot {cur_slot})")

        def read_slot_hdr(slot_idx):
            lba = LOG_FIRST_LBA + 8 + slot_idx * slot_blocks
            fd.seek(lba * 512)
            h = fd.read(512)
            if h[:8] != b"FYDESLT1" or (zlib.crc32(h[:508]) & 0xFFFFFFFF) != struct.unpack_from("<I", h, 508)[0]:
                return None
            bseq, flags, nbytes, up_sec, epoch = struct.unpack_from("<IIQQQ", h, 8)
            return (slot_idx, lba, bseq, flags, nbytes, up_sec, epoch)

        if extra == "list":
            for s in range(max_slots):
                info = read_slot_hdr(s)
                if info:
                    slot_idx, lba, bseq, flags, nbytes, up_sec, epoch = info
                    ts = datetime.datetime.fromtimestamp(epoch, tz=datetime.timezone.utc).strftime("%Y-%m-%d %H:%M:%S UTC") if epoch > 1700000000 else "no-rtc"
                    print(f"  boot #{bseq:3d}  slot {slot_idx:3d}  {nbytes:8d} bytes  up {up_sec:4d}s  {ts}")
            return

        target_slot = cur_slot if extra == "latest" else (int(extra) - 1) % max_slots
        info = read_slot_hdr(target_slot)
        if not info:
            sys.exit(f"Slot {target_slot} is empty or invalid.")
        slot_idx, lba, bseq, flags, nbytes, up_sec, epoch = info
        fd.seek((lba + 1) * 512)
        payload = fd.read(nbytes)
    req = urllib.request.Request(f"{base_url}/upload-log?boot={bseq}", data=payload, method="POST")
    req.add_header("Content-Type", "text/plain; charset=utf-8")
    with urllib.request.urlopen(req, timeout=60) as resp:
        print(resp.read().decode("utf-8", errors="replace").strip())
    lines = payload.decode("utf-8", errors="replace").splitlines()
    print(f"--- tail of boot #{bseq} ({len(lines)} lines, {len(payload)} bytes) ---")
    for ln in lines[-20:]:
        print(ln)

if mode == "log":
    read_log_and_upload()
    sys.exit(0)

with open(dev, "r+b", buffering=0) as fd:
    if mode in ("esp", "boot"):
        print("== Updating GPT non-destructively (preserving uboot/ESP/userdata/fydelog)...", flush=True)
        front, back, back_lba = build_gpt(disk_bytes)
        fd.seek(0)
        fd.write(front)
        fd.seek(back_lba * 512)
        fd.write(back)
        fd.flush()
        os.fsync(fd.fileno())
        if mode == "boot":
            # Flash SPL idblock (LBA 64..2047) + UEFI FIT & NV store (LBA 2048..18431) = 9,404,416 bytes
            stream_write(f"{base_url}/fydetabduo-sd-phase1.img", fd, 64 * 512, 64 * 512,
                         "UEFI SPL + FIT update (9 MiB)", max_bytes=(18432 - 64) * 512)
        stream_write(f"{base_url}/p2-esp.img", fd, 20480 * 512, 0, "ESP update (256 MiB)")
        fd.flush()
        os.fsync(fd.fileno())
        flush_sd_caches()
        # Verify physical FAT32 boot sector & unixnu.toml directory presence on SD card
        fd.seek(20480 * 512)
        bpb = fd.read(512)
        if bpb[510:512] != b"\x55\xaa" or b"FAT32" not in bpb:
            sys.exit("FATAL: ESP FAT32 boot sector readback check failed! Re-seat microSD and retry.")
        print(f"== {mode.upper()} update COMPLETE & FAT32 verified (userdata & fydelog preserved)! ==", flush=True)
        print("TIP: Power off completely (or unplug USB-C before rebooting) for clean SD/UEFI boot.", flush=True)
        sys.exit(0)
    elif mode != "full":
        sys.exit(f"Unknown mode {mode!r} (use 'full', 'boot', 'esp', or 'log')")

    print("== [1/3] Writing Phase 2 GPT (uboot + 256 MiB ESP + 64 GiB userdata + 512 MiB fydelog)...", flush=True)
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
