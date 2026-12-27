#!/usr/bin/env python3
#
# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

"""Pack a text file of key=value lines into a binary block

Each line holding a key=value pair becomes the pair followed by a zero byte.
Blank lines, lines starting with '#' and whitespace around a line are left
out. One more zero byte ends the block, and zero bytes pad it to the
requested alignment. This is the layout of the NVRAM that Broadcom and
Infineon Wi-Fi chips read.

Feed the output to file2hex.py to include it in a source file.
"""

import argparse
import sys
from pathlib import Path


def pack(text, align=1):
    """Return the packed block for the bytes of a key=value text file."""
    out = bytearray()

    for num, line in enumerate(text.split(b"\n"), start=1):
        line = line.strip(b" \t\r")
        if not line or line.startswith(b"#"):
            continue
        if b"=" not in line:
            raise ValueError(f"line {num}: not a key=value pair: {line.decode(errors='replace')}")
        out += line + b"\0"
    out += b"\0"
    out += bytes(-len(out) % align)

    return bytes(out)


def main():
    parser = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter,
        allow_abbrev=False,
    )
    parser.add_argument("-f", "--file", required=True, type=Path, help="Input text file")
    parser.add_argument("-o", "--output", required=True, type=Path, help="Output binary file")
    parser.add_argument(
        "-a",
        "--align",
        type=lambda x: int(x, 0),
        default=1,
        help="Pad the block with zero bytes to a multiple of this many bytes",
    )
    args = parser.parse_args()

    if args.align < 1:
        parser.error("--align must be 1 or more")
    try:
        block = pack(args.file.read_bytes(), args.align)
    except ValueError as e:
        sys.exit(f"{args.file}: {e}")
    args.output.write_bytes(block)


if __name__ == "__main__":
    main()
