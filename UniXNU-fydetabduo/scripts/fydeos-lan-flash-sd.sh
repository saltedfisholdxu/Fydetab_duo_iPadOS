#!/bin/bash
# Zero-dependency, zero-brick LAN streaming microSD flasher for Fydetab Duo FydeOS (/dev/mmcblk1 ONLY).
# Unified dual-boot layout (preserves iPadOS Part 3 + fydelog Part 4 + macOS 27.3 Part 5):
#   Existing card on a trusted LAN: curl -fsS <HOST_IP>:18765/esp | sudo bash
#   After testing each OS once:     curl -fsS <HOST_IP>:18765/logs | sudo bash
#   esp automatically checks the current dual-boot release. Use esp-only for a pinned digest.
#   Existing layout, no GPT writes: sudo bash p2-flash.sh http://<HOST_IP>:18765 esp-only <ESP_SHA256>
#   For an independently updated iPadOS source on a trusted LAN, use macos:<KERNEL_SHA256> instead.
#   curl -fsSL http://<HOST_IP>:18765/p2-flash.sh | sudo bash -s -- http://<HOST_IP>:18765 esp
#   curl -fsSL http://<HOST_IP>:18765/p2-flash.sh | sudo bash -s -- http://<HOST_IP>:18765 dual [force-userdata]
#   curl -fsSL http://<HOST_IP>:18765/p2-flash.sh | sudo bash -s -- http://<HOST_IP>:18765 macos-userdata
#   curl -fsSL http://<HOST_IP>:18765/p2-flash.sh | sudo bash -s -- http://<HOST_IP>:18765 boot
#   curl -fsSL http://<HOST_IP>:18765/p2-flash.sh | sudo bash -s -- http://<HOST_IP>:18765 full
#   curl -fsSL http://<HOST_IP>:18765/p2-flash.sh | sudo bash -s -- http://<HOST_IP>:18765 log [latest|last2|list|<bootSeq>]
set -euo pipefail
BASE_URL="${1:?Usage: $0 <http://HOST_IP:PORT> [esp-only|esp|dual|macos-userdata|boot|full|log] [arg]}"
MODE="${2:-esp}"
EXTRA="${3:-latest}"

# Parse the entire function before starting Python, even when piped from curl.
run_flasher() {
exec python3 - "$BASE_URL" "$MODE" "$EXTRA" <<'PY'
import datetime, glob, os, struct, subprocess, sys, time, urllib.request, uuid, zlib

base_url = sys.argv[1].rstrip("/")
mode = sys.argv[2]
extra = sys.argv[3]
dev = "/dev/mmcblk1"
type_path = "/sys/block/mmcblk1/device/type"
LOG_FIRST_LBA = 134762496
LOG_LAST_LBA = 135811071  # 512 MiB (1,048,576 sectors) right after iPadOS userdata
MACOS_FIRST_LBA = 136314880
MACOS_LAST_LBA = 346030079  # 100 GiB (1 MiB aligned) for macOS 27.3 SHNGROOT + Data

if not os.path.exists(dev):
    sys.exit("ERROR: /dev/mmcblk1 not found! Insert the Samsung microSD first.")
card_type = open(type_path).read().strip() if os.path.exists(type_path) else "UNKNOWN"
if card_type != "SD":
    sys.exit(f"REFUSED: {dev} type is {card_type!r}, NOT 'SD'! Aborting to protect internal eMMC.")

# A repeat boot test needs only the existing ESP. Never fall through to GPT
# setup, even if the layout is missing, the image is truncated or p2 is busy.
def update_existing_esp(expected):
    import hashlib, json, re, stat
    from pathlib import Path

    part = "/dev/mmcblk1p2"
    sysfs = Path("/sys/block/mmcblk1/mmcblk1p2")
    size = 256 * 1024 * 1024
    chunk = 4 * 1024 * 1024

    def check_target():
        if Path(type_path).read_text().strip() != "SD":
            sys.exit("REFUSED: card changed or no longer SD")
        if int((sysfs / "start").read_text()) != 20480 or int((sysfs / "size").read_text()) != size // 512:
            sys.exit("REFUSED: expected a 256 MiB ESP at LBA 20480")
        return (sysfs / "dev").read_text().strip()

    def is_sha256(value):
        return isinstance(value, str) and re.fullmatch(r"[0-9a-f]{64}", value)

    if mode == "esp" or expected.startswith("macos:"):
        # Snapshot this merge. If the server publishes a different image
        # during the download, the digest below rejects it before any write.
        if mode == "esp" and expected != "latest":
            sys.exit("REFUSED: use esp-only for a pinned digest")
        if mode == "esp-only" and not is_sha256(expected[6:]):
            sys.exit("REFUSED: expected a macOS kernel SHA-256")
        try:
            with urllib.request.urlopen(base_url + "/dualboot-status", timeout=120) as response:
                status = json.loads(response.read(65536))
            if status["mode"] != "dualboot":
                sys.exit("REFUSED: dual-boot ESP unavailable")
            stamp = status["stamp"]
            verified = stamp["verified"]
            kernel = verified["macos_sha256"]["kernel.macho"]
            if not is_sha256(kernel):
                sys.exit("REFUSED: invalid kernel digest")
            if mode == "esp":
                entries = verified["entries"]
                if (stamp["output_size"] != size or not is_sha256(verified["ipados_esp_sha256"])
                        or not isinstance(entries, list) or "xnu-gui-log" not in entries
                        or "macos-live-log" not in entries):
                    sys.exit("REFUSED: incomplete dual-boot ESP")
            digest_hex = verified["dualboot_esp_sha256"]
        except (OSError, KeyError, ValueError, TypeError) as error:
            sys.exit(f"REFUSED: cannot verify dual-boot status ({error})")
        if mode == "esp-only" and expected[6:] != kernel:
            sys.exit("REFUSED: published macOS kernel does not match the requested build")
        expected = digest_hex
    if not is_sha256(expected):
        sys.exit("REFUSED: expected the published ESP SHA-256")
    check_target()
    print("Downloading 256 MiB ESP and verifying before opening p2...", flush=True)
    blocks = []
    digest = hashlib.sha256()
    with urllib.request.urlopen(base_url + "/p2-esp.img", timeout=120) as response:
        if int(response.headers.get("Content-Length", 0)) != size:
            sys.exit("REFUSED: incorrect ESP Content-Length")
        for _ in range(size // chunk):
            data = response.read(chunk)
            if len(data) != chunk:
                sys.exit("REFUSED: truncated ESP download")
            digest.update(data)
            blocks.append(data)
    if digest.hexdigest() != expected or blocks[0][510:512] != b"\x55\xaa" or blocks[0][82:90] != b"FAT32   ":
        sys.exit("REFUSED: wrong ESP SHA-256 or FAT32 boot sector")

    # Linux O_EXCL refuses a mounted or otherwise claimed partition.
    if any(line.startswith(part + " ") for line in Path("/proc/mounts").read_text().splitlines()):
        subprocess.run(["umount", part], check=True)
    target = check_target()
    with os.fdopen(os.open(part, os.O_RDWR | os.O_EXCL | os.O_NOFOLLOW), "r+b", buffering=0) as fd:
        st = os.fstat(fd.fileno())
        if not stat.S_ISBLK(st.st_mode) or f"{os.major(st.st_rdev)}:{os.minor(st.st_rdev)}" != target:
            sys.exit("REFUSED: p2 does not match the SD partition in sysfs")
        if fd.seek(0, os.SEEK_END) != size or check_target() != target:
            sys.exit("REFUSED: ESP changed")
        fd.seek(0)
        print("Writing verified ESP to SD partition 2 only...", flush=True)
        for block in blocks:
            if fd.write(block) != len(block):
                sys.exit("ERROR: short ESP write, do not boot this card")
        os.fsync(fd.fileno())
        subprocess.run(["blockdev", "--flushbufs", part], check=True)
        fd.seek(0)
        readback = hashlib.sha256()
        for _ in blocks:
            readback.update(fd.read(chunk))
        if readback.hexdigest() != expected:
            sys.exit("ERROR: ESP readback mismatch, do not boot this card")
    print(f"ESP-only verified: {expected} (GPT and data partitions unchanged)")

if mode in ("esp", "esp-only"):
    update_existing_esp(extra)
    sys.exit(0)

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

if mode != "log":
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
    if total_lba > MACOS_LAST_LBA + 64:
        # Matches fydeos-lan-flash-macos.sh Part 5 byte-for-byte (same GUID seed & LBA range)
        parts.append(("macos_userdata", type_linux, MACOS_FIRST_LBA, MACOS_LAST_LBA))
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

def ipad_diagnostics(payload):
    # Report the arguments actually received by iPadOS. The menu default,
    # a PDM "enabled" line and an addon count do not establish the BT mode.
    # Only use complete launchd records, never echo the argument string.
    import re
    payload = payload.replace(b"\0", b"")
    profiles = re.findall(rb"(?m)^fydetab: profile bt=(\d) trace=(\d) venc=(\d)\r?\n", payload)
    if len(profiles) == 1:
        b, c, v = profiles[0]
        modes = {b"0": "off", b"1": "on"}
        bt = {b"0": "off", b"1": "probe", b"2": "resident"}.get(b, "unknown")
        return f"BT={bt} capture-trace={modes.get(c, 'unknown')} VENC={modes.get(v, 'unknown')}"
    if profiles:
        return "BT=unknown capture-trace=unknown VENC=unknown"
    # Older payloads have only the launchd notice.
    rows = re.findall(rb"com\.apple\.xpc\.launchd\|[^\r\n]{0,120}<Notice>: boot-args = ([^\r\n]{1,999})\r?\n",
                      payload)
    if len(rows) != 1:
        return "BT=unknown capture-trace=unknown"
    tokens = rows[0].split()

    def flag(key, values):
        hits = [arg for arg in tokens if arg.partition(b"=")[0] == key]
        if not hits:
            return "off"
        return values.get(hits[0], "unknown") if len(hits) == 1 else "unknown"

    bt = flag(b"fydetab-bt", {b"fydetab-bt=1": "probe", b"fydetab-bt=2": "resident"})
    trace = flag(b"fydetab-pdm", {b"fydetab-pdm=1": "on"})
    if any(t.startswith(b"evb10-ps=") for t in tokens):
        trace = "unknown"  # the process sampler can override the narrow filter
    return f"BT={bt} capture-trace={trace}"

def log_description(payload):
    # Match this board's kernel banners. Both systems list both GPT partitions.
    system = "unknown"
    if payload.startswith(b"Darwin Kernel Version 25.5.0:"):
        system = "macOS"
    elif payload.startswith(b"Darwin Kernel Version 23.6.0:"):
        system = "iPadOS"
    panic = b"panic(cpu " in payload or b"fydetab: panic halted on screen" in payload
    info = f"{system} panic={'yes' if panic else 'no'} ({len(payload)} bytes)"
    if system == "iPadOS":
        info += " args: " + ipad_diagnostics(payload)
    return info

def post_log(seq, payload):
    import http.client
    import urllib.error

    print(f"boot #{seq} {log_description(payload)}", flush=True)
    # The receiver writes boot-{seq}.log, so retry only this same payload.
    for attempt in range(2):
        req = urllib.request.Request(f"{base_url}/upload-log?boot={seq}", data=payload, method="POST")
        req.add_header("Content-Type", "text/plain; charset=utf-8")
        try:
            with urllib.request.urlopen(req, timeout=60) as resp:
                receipt = resp.read(256).decode("utf-8", errors="replace").strip()
            if receipt != f"saved boot-{seq}.log ({len(payload)} bytes)":
                raise ValueError(f"boot #{seq} server receipt mismatch")
            print(receipt, flush=True)
            return
        except (OSError, http.client.HTTPException) as err:
            if attempt or (isinstance(err, urllib.error.HTTPError)
                           and err.code not in (408, 429, 500, 502, 503, 504)):
                raise ValueError(f"boot #{seq} upload failed ({err})") from err
            print(f"Retrying boot #{seq} once ({err})", flush=True)
            time.sleep(1)

def read_log_and_upload(selection):
    with open(dev, "rb") as fd:
        fd.seek(LOG_FIRST_LBA * 512)
        sb = fd.read(512)
        if (len(sb) != 512 or sb[:8] != b"FYDELOG2"
                or (zlib.crc32(sb[:508]) & 0xFFFFFFFF) != struct.unpack_from("<I", sb, 508)[0]):
            raise ValueError("Missing or invalid FYDELOG2 superblock (magic/CRC).")
        ver, slot_blocks, max_slots, boot_seq, cur_slot = struct.unpack_from("<IIIII", sb, 8)
        if (ver != 2 or slot_blocks != 8192 or not boot_seq or not max_slots
                or 8 + max_slots * slot_blocks > LOG_LAST_LBA - LOG_FIRST_LBA + 1
                or cur_slot != (boot_seq - 1) % max_slots):
            raise ValueError("REFUSED: invalid FYDELOG2 geometry")
        print(f"FYDELOG2 v{ver}: {max_slots} slots x {slot_blocks * 512 // 1048576} MiB, latest boot #{boot_seq} (slot {cur_slot})", flush=True)

        def read_slot_hdr(slot_idx):
            lba = LOG_FIRST_LBA + 8 + slot_idx * slot_blocks
            fd.seek(lba * 512)
            h = fd.read(512)
            if (len(h) != 512 or h[:8] != b"FYDESLT1"
                    or (zlib.crc32(h[:508]) & 0xFFFFFFFF) != struct.unpack_from("<I", h, 508)[0]):
                return None
            bseq, flags, nbytes, up_sec, epoch = struct.unpack_from("<IIQQQ", h, 8)
            return (slot_idx, lba, bseq, flags, nbytes, up_sec, epoch)

        if selection == "list":
            for s in range(max_slots):
                info = read_slot_hdr(s)
                if info:
                    slot_idx, lba, bseq, flags, nbytes, up_sec, epoch = info
                    ts = datetime.datetime.fromtimestamp(epoch, tz=datetime.timezone.utc).strftime("%Y-%m-%d %H:%M:%S UTC") if epoch > 1700000000 else "no-rtc"
                    print(f"  boot #{bseq:3d}  slot {slot_idx:3d}  {nbytes:8d} bytes  up {up_sec:4d}s  {ts}")
            return

        def read_payload(seq):
            if seq < 1 or not boot_seq - max_slots < seq <= boot_seq:
                raise ValueError("Requested boot is outside the log ring.")
            target_slot = (seq - 1) % max_slots
            info = read_slot_hdr(target_slot)
            if not info:
                raise ValueError(f"slot {target_slot} missing or invalid header (magic/CRC)")
            slot_idx, lba, bseq, flags, nbytes, up_sec, epoch = info
            if bseq != seq:
                raise ValueError(f"slot {slot_idx} sequence mismatch (has #{bseq})")
            if not 0 < nbytes <= (slot_blocks - 1) * 512:
                raise ValueError(f"invalid payload length {nbytes}")
            fd.seek((lba + 1) * 512)
            payload = fd.read(nbytes)
            if len(payload) != nbytes:
                raise ValueError(f"Short read ({len(payload)}/{nbytes} bytes)")
            return payload

        if selection == "last2":
            # Select both from one validated superblock. Never substitute an older slot.
            missing = []
            for seq in (boot_seq - 1, boot_seq):
                if seq == 0:
                    missing.append("no previous boot")
                    continue
                try:
                    payload = read_payload(seq)
                except (ValueError, OSError) as err:
                    missing.append(f"boot #{seq} ({err})")
                    continue
                try:
                    post_log(seq, payload)
                except ValueError as err:
                    missing.append(str(err))
            if missing:
                print(f"INCOMPLETE: {2 - len(missing)}/2 uploads verified. Missing: " + ", ".join(missing),
                      file=sys.stderr, flush=True)
                sys.exit(1)
            print("OK: 2/2 uploads verified")
            return

        bseq = boot_seq if selection == "latest" else boot_seq - 1 if selection == "previous" else int(selection)
        payload = read_payload(bseq)
    post_log(bseq, payload)
    lines = payload.decode("utf-8", errors="replace").splitlines()
    print(f"--- tail of boot #{bseq} ({len(lines)} lines, {len(payload)} bytes) ---")
    for ln in lines[-20:]:
        print(ln)

if mode == "log":
    try:
        read_log_and_upload(extra)
    except (ValueError, OSError) as err:
        prefix = "INCOMPLETE: 0/2 uploads verified. Missing: previous and latest. " if extra == "last2" else ""
        sys.exit(prefix + str(err))
    sys.exit(0)

with open(dev, "r+b", buffering=0) as fd:
    total_lba = disk_bytes // 512
    has_macos_slot = total_lba > MACOS_LAST_LBA + 64

    def write_gpt():
        label = "uboot/ESP/userdata/fydelog/macos_userdata" if has_macos_slot else "uboot/ESP/userdata/fydelog"
        print(f"== Updating GPT non-destructively (preserving {label})...", flush=True)
        front, back, back_lba = build_gpt(disk_bytes)
        fd.seek(0)
        fd.write(front)
        fd.seek(back_lba * 512)
        fd.write(back)
        fd.flush()
        os.fsync(fd.fileno())

    def macos_userdata_present() -> bool:
        if not has_macos_slot:
            return False
        fd.seek(MACOS_FIRST_LBA * 512)
        return fd.read(8) == b"SHNGROOT"

    def flash_esp_and_verify():
        stream_write(f"{base_url}/p2-esp.img", fd, 20480 * 512, 0, "Unified Dual-Boot ESP update (256 MiB)")
        fd.flush()
        os.fsync(fd.fileno())
        flush_sd_caches()
        fd.seek(20480 * 512)
        bpb = fd.read(512)
        if bpb[510:512] != b"\x55\xaa" or b"FAT32" not in bpb:
            sys.exit("FATAL: ESP FAT32 boot sector readback check failed! Re-seat microSD and retry.")

    if mode == "macos-userdata":
        if not has_macos_slot:
            sys.exit(f"REFUSED: SD card too small for Part 5 macos_userdata (need >= 180 GiB, got {disk_bytes / (1024**3):.1f} GiB)")
        write_gpt()
        stream_write(f"{base_url}/macos-userdata.img", fd, MACOS_FIRST_LBA * 512, 0,
                     "macOS 27.3 SHNGROOT userdata -> Part 5 macos_userdata (iPadOS Part 3 untouched!)")
        flush_sd_caches()
        print("== macOS Part 5 userdata COMPLETE (iPadOS Part 3 untouched)! ==", flush=True)
        sys.exit(0)

    if mode in ("boot", "dual", "sync"):
        write_gpt()
        if mode == "boot":
            # Flash SPL idblock (LBA 64..2047) + UEFI FIT & NV store (LBA 2048..18431) = 9,404,416 bytes
            stream_write(f"{base_url}/fydetabduo-sd-phase1.img", fd, 64 * 512, 64 * 512,
                         "UEFI SPL + FIT update (9 MiB)", max_bytes=(18432 - 64) * 512)
        if mode == "dual":
            if not has_macos_slot:
                sys.exit(f"REFUSED: SD card too small for dual-boot Part 5 (got {disk_bytes / (1024**3):.1f} GiB)")
            force_ud = (extra == "force-userdata")
            if force_ud or not macos_userdata_present():
                why = "forced" if force_ud else "Part 5 SHNGROOT not initialized yet"
                print(f"== Flashing macOS 27.3 Part 5 userdata ({why}); iPadOS Part 3 untouched...", flush=True)
                stream_write(f"{base_url}/macos-userdata.img", fd, MACOS_FIRST_LBA * 512, 0,
                             "macOS 27.3 SHNGROOT userdata -> Part 5 macos_userdata")
            else:
                print("== Part 5 macos_userdata already initialized (SHNGROOT detected) — skipping 16.3 GiB write!", flush=True)
        flash_esp_and_verify()
        if has_macos_slot:
            if macos_userdata_present():
                print("== Dual-Boot status: iPadOS Part 3 + macOS Part 5 (SHNGROOT) both ready & preserved! ==", flush=True)
            else:
                print("NOTE: Part 5 macos_userdata has no macOS root image yet; run '... dual' once to auto-flash macOS userdata.", flush=True)
        print(f"== {mode.upper()} update COMPLETE & FAT32 verified! ==", flush=True)
        print("TIP: Power off completely (or unplug USB-C before rebooting) for clean SD/UEFI boot.", flush=True)
        sys.exit(0)
    elif mode != "full":
        sys.exit(f"Unknown mode {mode!r} (use 'esp', 'dual', 'macos-userdata', 'boot', 'full', or 'log')")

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
}
run_flasher
