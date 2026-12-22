#!/usr/bin/env python3
"""Write the Phase 2 Fydetab Duo microSD GPT (PMBR + Primary GPT + Backup GPT) cleanly in pure Python.

Layout (512-byte sectors):
  LBA 64..2047          : raw Rockchip idblock.bin (outside partitions)
  Part 1 'uboot'        : LBA 2048..18431      (8 MiB: uefi-fydetabduo FIT + NV store @ LBA 15872)
  Part 2 'ESP'          : LBA 20480..544767    (256 MiB FAT32: UniXNU payload.img)
  Part 3 'userdata'     : LBA 544768..134762495 (64 GiB: userdata-root.img + persistent Data window)
"""
import argparse
import os
import struct
import uuid
import zlib

TYPE_LINUX = uuid.UUID("0FC63DAF-8483-4772-8E79-3D69D8477DE4")
TYPE_ESP = uuid.UUID("C12A7328-F81F-11D2-BA4B-00A0C93EC93B")

PARTITIONS = [
    ("uboot", TYPE_LINUX, 2048, 18431),
    ("ESP", TYPE_ESP, 20480, 544767),
    ("userdata", TYPE_LINUX, 544768, 134762495),
]


def build_gpt(disk_bytes: int):
    if disk_bytes % 512 != 0:
        raise SystemExit("disk size must be a multiple of 512")
    total_lba = disk_bytes // 512
    if total_lba < 134762495 + 64:
        raise SystemExit(f"disk too small: {total_lba} sectors (need >= 134762559)")

    disk_guid = uuid.UUID("f1de7ab0-3588-4f00-a001-f1de7ab00001")
    first_usable = 34
    last_usable = total_lba - 34

    # Protective MBR (LBA 0)
    pmbr = bytearray(512)
    pmbr_sectors = min(total_lba - 1, 0xFFFFFFFF)
    struct.pack_into("<BBBBBBBBII", pmbr, 446, 0x00, 0x00, 0x02, 0x00, 0xEE, 0xFF, 0xFF, 0xFF, 1, pmbr_sectors)
    struct.pack_into("<H", pmbr, 510, 0xAA55)

    # 128 x 128-byte partition entries (16 KiB = 32 sectors)
    entries = bytearray(128 * 128)
    for idx, (name, ptype, first, last) in enumerate(PARTITIONS):
        pguid = uuid.uuid5(disk_guid, f"part-{idx}-{name}")
        name_utf16 = name.encode("utf-16le")[:72].ljust(72, b"\x00")
        struct.pack_into("<16s16sQQQ72s", entries, idx * 128, ptype.bytes_le, pguid.bytes_le, first, last, 0, name_utf16)
    entries_crc = zlib.crc32(entries) & 0xFFFFFFFF

    def make_header(my_lba: int, alt_lba: int, entries_lba: int) -> bytes:
        hdr = bytearray(512)
        struct.pack_into(
            "<8sIIIIQQQQ16sQIII",
            hdr, 0,
            b"EFI PART", 0x00010000, 92, 0, 0,
            my_lba, alt_lba, first_usable, last_usable,
            disk_guid.bytes_le, entries_lba, 128, 128, entries_crc,
        )
        hdr_crc = zlib.crc32(hdr[:92]) & 0xFFFFFFFF
        struct.pack_into("<I", hdr, 16, hdr_crc)
        return bytes(hdr)

    primary_hdr = make_header(1, total_lba - 1, 2)
    backup_hdr = make_header(total_lba - 1, 1, total_lba - 33)
    return bytes(pmbr) + primary_hdr + bytes(entries), bytes(entries) + backup_hdr, total_lba - 33


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("target", help="block device or image file")
    ap.add_argument("--size-bytes", type=int, default=0, help="explicit size in bytes (needed for raw block devices)")
    args = ap.parse_args()

    with open(args.target, "r+b", buffering=0) as f:
        if args.size_bytes:
            size = args.size_bytes
        else:
            f.seek(0, os.SEEK_END)
            size = f.tell()
        front, back, back_lba = build_gpt(size)
        f.seek(0)
        f.write(front)
        f.seek(back_lba * 512)
        f.write(back)
        f.flush()
        os.fsync(f.fileno())
    print(f"GPT written to {args.target} ({size // (1024**3)} GiB, backup @ LBA {back_lba})")


if __name__ == "__main__":
    main()
