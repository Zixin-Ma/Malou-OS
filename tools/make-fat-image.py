#!/usr/bin/env python3
"""Build the auxiliary MBR + FAT16 volume used by the basic mount tests."""

import struct
import sys
from pathlib import Path


PART_START = 2048
PART_SECTORS = 16384
TOTAL_SECTORS = PART_START + PART_SECTORS
SECTOR_SIZE = 512


def main(path: str) -> None:
    mbr = bytearray(SECTOR_SIZE)
    # The guest's compatibility device /dev/vda2 resolves to partition 2 here.
    entry = 446 + 16
    mbr[entry + 4] = 0x06  # FAT16, second MBR partition entry.
    struct.pack_into("<II", mbr, entry + 8, PART_START, PART_SECTORS)
    mbr[510:512] = b"\x55\xaa"

    boot = bytearray(SECTOR_SIZE)
    boot[0:3] = b"\xeb\x3c\x90"
    boot[3:11] = b"OSCMP   "
    struct.pack_into("<H", boot, 11, SECTOR_SIZE)
    boot[13] = 1  # sectors per cluster
    struct.pack_into("<H", boot, 14, 1)  # reserved sectors
    boot[16] = 2  # FAT copies
    struct.pack_into("<H", boot, 17, 512)  # root directory entries
    struct.pack_into("<H", boot, 19, PART_SECTORS)
    boot[21] = 0xF8
    struct.pack_into("<H", boot, 22, 64)  # sectors per FAT
    struct.pack_into("<H", boot, 24, 63)
    struct.pack_into("<H", boot, 26, 255)
    struct.pack_into("<I", boot, 28, PART_START)
    boot[36] = 0x80
    boot[38] = 0x29
    struct.pack_into("<I", boot, 39, 0x4F53434D)
    boot[43:54] = b"OSCMP BASIC"
    boot[54:62] = b"FAT16   "
    boot[510:512] = b"\x55\xaa"

    fat_head = bytearray(SECTOR_SIZE)
    fat_head[0:4] = b"\xf8\xff\xff\xff"
    root = bytearray(SECTOR_SIZE)
    root[0:11] = b"OSCMP BASIC"
    root[11] = 0x08  # FAT volume label entry; matches the boot sector label.
    destination = Path(path)
    if destination.exists():
        with destination.open("rb") as existing:
            existing.seek((PART_START + 1 + 2 * 64) * SECTOR_SIZE)
            if existing.read(12) == root[:12] and destination.stat().st_size == TOTAL_SECTORS * SECTOR_SIZE:
                return
        raise SystemExit(f"{path} already exists with different contents; preserve it before rebuilding")
    with open(path, "xb") as image:
        image.truncate(TOTAL_SECTORS * SECTOR_SIZE)
        image.seek(0)
        image.write(mbr)
        image.seek(PART_START * SECTOR_SIZE)
        image.write(boot)
        for fat_sector in (PART_START + 1, PART_START + 1 + 64):
            image.seek(fat_sector * SECTOR_SIZE)
            image.write(fat_head)
        image.seek((PART_START + 1 + 2 * 64) * SECTOR_SIZE)
        image.write(root)


if __name__ == "__main__":
    if len(sys.argv) != 2:
        raise SystemExit("usage: make-fat-image.py OUTPUT")
    main(sys.argv[1])
