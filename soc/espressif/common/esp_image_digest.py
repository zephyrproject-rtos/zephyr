#!/usr/bin/env python3
# Copyright (c) 2026 Espressif Systems (Shanghai) Co., Ltd.
# SPDX-License-Identifier: Apache-2.0

"""Add the SHA-256 digest to an Espressif image built with a RAM-only header.

The digest covers the image header, the RAM segments and the checksum, and is
stored right after the checksum. The 32 bytes are taken from the padding
segment that follows, so the flash-mapped segments keep their offsets.

When that padding is too short, the RAM reserve marked by the
_image_digest_reserve symbol is removed from the end of its segment, which
moves the checksum 32 bytes down and leaves room for the digest.
"""

import argparse
import hashlib
import struct
import sys

from elftools.elf.elffile import ELFFile
from elftools.elf.sections import SymbolTableSection

HEADER_LEN = 24
HASH_APPENDED_OFFSET = 23
SEG_HEADER_LEN = 8
CHECKSUM_ALIGN = 16
CHECKSUM_SEED = 0xEF
DIGEST_LEN = 32
RESERVE_SYMBOL = "_image_digest_reserve"
RESERVE_LEN = 32


def ram_segments(img):
    segments = []
    offset = HEADER_LEN
    for _ in range(img[1]):
        addr, length = struct.unpack_from("<II", img, offset)
        segments.append((offset, addr, length))
        offset += SEG_HEADER_LEN + length
    return segments, (offset | (CHECKSUM_ALIGN - 1)) + 1


def checksum(img, segments):
    value = CHECKSUM_SEED
    for offset, _, length in segments:
        start = offset + SEG_HEADER_LEN
        for byte in img[start : start + length]:
            value ^= byte
    return value


def reserve_addr(elf_path):
    with open(elf_path, "rb") as f:
        for section in ELFFile(f).iter_sections():
            if isinstance(section, SymbolTableSection):
                symbols = section.get_symbol_by_name(RESERVE_SYMBOL)
                if symbols:
                    return symbols[0]["st_value"]
    return None


def cut_reserve(img, segments, addr):
    for offset, seg_addr, length in segments:
        if length >= RESERVE_LEN and seg_addr + length == addr + RESERVE_LEN:
            cut = offset + SEG_HEADER_LEN + length - RESERVE_LEN
            del img[cut : cut + RESERVE_LEN]
            struct.pack_into("<I", img, offset + 4, length - RESERVE_LEN)
            return True
    return False


def main():
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument("image", help="Image file, updated in place")
    parser.add_argument("--elf", help=f"ELF file defining {RESERVE_SYMBOL}")
    args = parser.parse_args()

    with open(args.image, "rb") as f:
        img = bytearray(f.read())

    segments, end = ram_segments(img)
    if end + SEG_HEADER_LEN > len(img):
        return 0

    flash_hdr = end
    load_addr, pad_len = struct.unpack_from("<II", img, end)
    if load_addr == 0:
        flash_hdr += SEG_HEADER_LEN + pad_len

    if flash_hdr - end < DIGEST_LEN + SEG_HEADER_LEN and args.elf:
        addr = reserve_addr(args.elf)
        if (
            addr is not None
            and img[end - 1] == checksum(img, segments)
            and cut_reserve(img, segments, addr)
        ):
            img[flash_hdr - RESERVE_LEN : flash_hdr - RESERVE_LEN] = bytes(RESERVE_LEN)
            segments, end = ram_segments(img)
            img[end - 1] = checksum(img, segments)

    if flash_hdr - end < DIGEST_LEN + SEG_HEADER_LEN:
        print(
            f"warning: {args.image}: no room for the SHA-256 digest, "
            "the ROM will report a digest mismatch",
            file=sys.stderr,
        )
        return 0

    img[end:flash_hdr] = bytes(flash_hdr - end)
    struct.pack_into("<II", img, end + DIGEST_LEN, 0, flash_hdr - end - DIGEST_LEN - SEG_HEADER_LEN)
    img[HASH_APPENDED_OFFSET] = 1
    img[end : end + DIGEST_LEN] = hashlib.sha256(img[:end]).digest()

    with open(args.image, "wb") as f:
        f.write(img)

    return 0


if __name__ == "__main__":
    sys.exit(main())
