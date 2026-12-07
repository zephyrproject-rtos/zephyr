#!/usr/bin/env python3
#
# Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
#
# SPDX-License-Identifier: Apache-2.0

"""Check that a position-independent image keeps its zephyr_pre0.elf layout.

gen_isr_tables.py reads link-time addresses from zephyr_pre0.elf to build the
ISR tables of the final image, and the boot-time fix-up of those tables assumes
that the final link does not move the sections they refer to. Only the PIE
relocation metadata (e.g. .rela.dyn), whose size differs between the two
links, is placed last and may move, together with whatever follows it.

This script compares the address of every allocated section present in both
links and fails if any section before the relocation metadata moved.
"""

import argparse
import sys

from elftools.elf.constants import SH_FLAGS
from elftools.elf.elffile import ELFFile

# Sections whose size differs between the zephyr_pre0.elf and final links. The
# linker scripts place them after every other image section.
TRAILING_SECTIONS = {
    ".dynsym",
    ".dynstr",
    ".hash",
    ".gnu.hash",
    ".rela.plt",
    ".plt",
    ".rela.dyn",
}


def alloc_sections(path):
    with open(path, "rb") as f:
        elf = ELFFile(f)
        return {
            s.name: (s["sh_addr"], s["sh_size"])
            for s in elf.iter_sections()
            if s["sh_flags"] & SH_FLAGS.SHF_ALLOC and s.name
        }


def main():
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument("--pre0", required=True, help="zephyr_pre0.elf")
    parser.add_argument("--final", required=True, help="final zephyr.elf")
    args = parser.parse_args()

    pre0 = alloc_sections(args.pre0)
    final = alloc_sections(args.final)

    trailing = [addr for name, (addr, _) in final.items() if name in TRAILING_SECTIONS]
    boundary = min(trailing) if trailing else None

    drifted = []
    for name, (addr, _) in sorted(final.items(), key=lambda item: item[1][0]):
        if name not in pre0:
            continue
        if boundary is not None and addr >= boundary:
            continue
        if pre0[name][0] != addr:
            drifted.append((name, pre0[name][0], addr))

    if drifted:
        print(
            "error: sections moved between zephyr_pre0.elf and the final link of this "
            "position-independent image:",
            file=sys.stderr,
        )
        for name, old, new in drifted:
            print(f"  {name:32} {old:#010x} -> {new:#010x} ({new - old:+#x})", file=sys.stderr)
        print(
            "The ISR tables are generated from zephyr_pre0.elf addresses. Place any section "
            "whose size differs between the two links after all other image sections, "
            "next to the PIE relocation metadata.",
            file=sys.stderr,
        )
        return 1

    return 0


if __name__ == "__main__":
    sys.exit(main())
