#!/usr/bin/env python3
# Copyright (c) 2026 Dhruv Menon <dhruvmenon1104@gmail.com>
# SPDX-License-Identifier: Apache-2.0

"""Turn an undefined ELF symbol into an SHN_ABS symbol of a given value."""

import argparse

from elftools.elf.elffile import ELFFile


def main():
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument("symbol")
    parser.add_argument("value", type=lambda v: int(v, 0))
    parser.add_argument("input")
    parser.add_argument("output")
    args = parser.parse_args()

    with open(args.input, "rb") as f:
        data = bytearray(f.read())
        f.seek(0)
        elf = ELFFile(f)
        symtab = elf.get_section_by_name(".symtab")
        index, sym = next(
            (i, sym)
            for i, sym in enumerate(symtab.iter_symbols())
            if sym.name == args.symbol and sym["st_shndx"] == "SHN_UNDEF"
        )
        sym.entry.st_value = args.value
        sym.entry.st_shndx = "SHN_ABS"
        raw = elf.structs.Elf_Sym.build(sym.entry)
        off = symtab["sh_offset"] + index * symtab["sh_entsize"]
        data[off : off + len(raw)] = raw

    with open(args.output, "wb") as f:
        f.write(data)


if __name__ == "__main__":
    main()
