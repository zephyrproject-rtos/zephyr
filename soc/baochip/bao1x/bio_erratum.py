#!/usr/bin/env python3
#
# Copyright (c) 2026 Baochip contributors
# SPDX-License-Identifier: Apache-2.0

"""Take the instructions that trip the erratum of the BIO cores out of an image.

A BIO core reads the registers that the fields of an instruction name even where
the instruction has an immediate value in those bits. Its registers x16 to x31
are I/O ports, so such a read can have an effect:

- LUI, AUIPC and JAL with bits 19:15 of 16 to 19 take a word from a FIFO, or wait
  for one, with 20 they wait for a quantum, and with 30 for an event.
- Instructions of 32 bits other than those of the R, S and B formats wait for a
  quantum with bits 24:20 of 20, and so do compressed shifts by 20.

The script replaces each such instruction of the binary with a jump to a sequence
of instructions without these bits that does the same, in the room that
bio_erratum.ld reserves, and fails if an instruction has no such sequence.
"""

import argparse
import struct
import sys

from elftools.elf.elffile import ELFFile

OP_LOAD = 0x03
OP_IMM = 0x13
OP_AUIPC = 0x17
OP_STORE = 0x23
OP_REG = 0x33
OP_LUI = 0x37
OP_BRANCH = 0x63
OP_JALR = 0x67
OP_JAL = 0x6F

C_NOP = 0x0001


class PatchError(Exception):
    """An instruction that cannot be replaced, or no room to replace it"""


def sign_extend(value, bits):
    return (value & ((1 << bits) - 1)) - ((value >> (bits - 1) & 1) << bits)


def trips32(word):
    """Why an instruction of 32 bits trips the erratum, or None"""
    opcode = word & 0x7F
    rs1 = (word >> 15) & 31
    rs2 = (word >> 20) & 31

    if opcode in (OP_LUI, OP_AUIPC, OP_JAL):
        if 16 <= rs1 <= 19:
            return f"takes a word from FIFO {rs1 - 16}"
        if rs1 == 20:
            return "waits for a quantum"
        if rs1 == 30:
            return "waits for an event"

    if opcode not in (OP_REG, OP_STORE, OP_BRANCH) and rs2 == 20:
        return "waits for a quantum"

    return None


def c_shift(half):
    """The 32 bit form of a compressed shift by 20, or None"""
    quadrant = half & 3
    funct3 = (half >> 13) & 7
    shamt = (half >> 2) & 31

    if shamt != 20 or (half >> 12) & 1:
        return None

    if quadrant == 2 and funct3 == 0:
        reg = (half >> 7) & 31
        return i_type(OP_IMM, reg, 1, reg, shamt)

    if quadrant == 1 and funct3 == 4 and (half >> 10) & 3 in (0, 1):
        reg = 8 + ((half >> 7) & 7)
        return i_type(OP_IMM, reg, 5, reg, shamt | (((half >> 10) & 1) << 10))

    return None


def i_type(opcode, rd, funct3, rs1, imm):
    return ((imm & 0xFFF) << 20) | (rs1 << 15) | (funct3 << 12) | (rd << 7) | opcode


def r_type(rd, funct3, rs1, rs2):
    return (rs2 << 20) | (rs1 << 15) | (funct3 << 12) | (rd << 7) | OP_REG


def jal(rd, offset):
    if offset % 2 or not -(1 << 20) <= offset < (1 << 20):
        raise PatchError(f"no JAL over {offset} bytes")
    imm = offset & 0x1FFFFF
    return (
        ((imm >> 20) & 1) << 31
        | ((imm >> 1) & 0x3FF) << 21
        | ((imm >> 11) & 1) << 20
        | ((imm >> 12) & 0xFF) << 12
        | rd << 7
        | OP_JAL
    )


def c_j(offset):
    if offset % 2 or not -2048 <= offset < 2048:
        raise PatchError(f"no C.J over {offset} bytes")
    imm = offset & 0xFFF
    bits = (
        ((imm >> 11) & 1) << 10
        | ((imm >> 4) & 1) << 9
        | ((imm >> 8) & 3) << 7
        | ((imm >> 10) & 1) << 6
        | ((imm >> 6) & 1) << 5
        | ((imm >> 7) & 1) << 4
        | ((imm >> 1) & 7) << 1
        | ((imm >> 5) & 1)
    )
    return (5 << 13) | (bits << 2) | 1


def replacement(word, addr):
    """What does the same as the instruction at addr: instructions, a literal, a jump target.

    Returns (list of 32 bit instructions, literal or None, target of the last jump or None).
    With a literal, the first two instructions load it relative to the PC.
    """
    opcode = word & 0x7F
    rd = (word >> 7) & 31
    funct3 = (word >> 12) & 7
    rs1 = (word >> 15) & 31
    imm = sign_extend(word >> 20, 12)

    if opcode == OP_IMM:
        if rd == 0:
            return [], None, None
        if funct3 == 0:
            return [i_type(OP_IMM, rd, 0, rs1, imm - 1), i_type(OP_IMM, rd, 0, rd, 1)], None, None
        if funct3 in (2, 3) and rd != rs1:
            return (
                [
                    i_type(OP_IMM, rd, 0, 0, imm - 1),
                    i_type(OP_IMM, rd, 0, rd, 1),
                    r_type(rd, funct3, rs1, rd),
                ],
                None,
                None,
            )
        if funct3 == 4:
            return [i_type(OP_IMM, rd, 4, rs1, imm ^ 4), i_type(OP_IMM, rd, 4, rd, 4)], None, None
        if funct3 == 6:
            return [i_type(OP_IMM, rd, 6, rs1, imm & ~4), i_type(OP_IMM, rd, 6, rd, 4)], None, None
        if funct3 == 7:
            return (
                [i_type(OP_IMM, rd, 7, rs1, imm | 1), i_type(OP_IMM, rd, 7, rd, imm | 2)],
                None,
                None,
            )
        if funct3 in (1, 5):
            # A shift by 20 is one by 19 and one by 1. Bit 10 tells SRAI from SRLI.
            kind = imm & 0x400
            return (
                [
                    i_type(OP_IMM, rd, funct3, rs1, kind | 19),
                    i_type(OP_IMM, rd, funct3, rd, kind | 1),
                ],
                None,
                None,
            )

    if opcode == OP_LOAD:
        if rd == 0:
            return [], None, None
        return [i_type(OP_IMM, rd, 0, rs1, 4), i_type(OP_LOAD, rd, funct3, rd, imm - 4)], None, None

    if opcode == OP_JAL:
        offset = sign_extend(
            ((word >> 31) & 1) << 20
            | ((word >> 12) & 0xFF) << 12
            | ((word >> 20) & 1) << 11
            | ((word >> 21) & 0x3FF) << 1,
            21,
        )
        # The jump to the replacement links in place of this one
        return [], None, addr + offset

    if opcode in (OP_LUI, OP_AUIPC):
        if rd == 0:
            return [], None, None
        value = (word & 0xFFFFF000) + (addr if opcode == OP_AUIPC else 0)
        # AUIPC with 0 gives the address of the replacement, three words before the literal
        return [(rd << 7) | OP_AUIPC, i_type(OP_LOAD, rd, 2, rd, 12)], value & 0xFFFFFFFF, None

    raise PatchError(f"no replacement for the instruction {word:08x}")


class Image:
    def __init__(self, elf_path, bin_path):
        with open(elf_path, "rb") as f:
            elf = ELFFile(f)
            symtab = elf.get_section_by_name(".symtab")
            self.code = [
                (s["sh_addr"], s["sh_size"])
                for s in elf.iter_sections()
                if s["sh_flags"] & 0x4 and s["sh_type"] == "SHT_PROGBITS" and s["sh_size"]
            ]
            loaded = [s["p_paddr"] for s in elf.iter_segments() if s["p_type"] == "PT_LOAD"]
            self.base = min(loaded)
            self.room = self.symbol(symtab, "__bao1x_bio_erratum_start")
            self.room_end = self.symbol(symtab, "__bao1x_bio_erratum_end")
        with open(bin_path, "rb") as f:
            self.data = bytearray(f.read())
        self.next = self.room

    @staticmethod
    def symbol(symtab, name):
        found = symtab.get_symbol_by_name(name)
        if not found:
            raise PatchError(f"the image has no symbol {name}")
        return found[0]["st_value"]

    def half(self, addr):
        return struct.unpack_from("<H", self.data, addr - self.base)[0]

    def word(self, addr):
        return struct.unpack_from("<I", self.data, addr - self.base)[0]

    def put(self, addr, value, size):
        struct.pack_into("<I" if size == 4 else "<H", self.data, addr - self.base, value)

    def instructions(self):
        """Addresses and sizes of the instructions outside of the room for replacements"""
        for start, size in self.code:
            addr = start
            while addr < start + size:
                if self.room <= addr < self.room_end:
                    addr = self.room_end
                    continue
                length = 4 if self.half(addr) & 3 == 3 else 2
                yield addr, length
                addr += length

    def emit(self, values):
        """Append instructions or literals of 32 bits, or (value, 2) for 16 bits"""
        for value in values:
            size = 4
            if isinstance(value, tuple):
                value, size = value
            if self.next + size > self.room_end:
                raise PatchError(
                    "no room left for replacements: raise CONFIG_BAO1X_BIO_ERRATUM_PATCH_SIZE"
                )
            self.put(self.next, value, size)
            self.next += size

    def clean_jal(self, rd, at, target):
        """Where a JAL to target that does not trip the erratum can be, from at on"""
        while trips32(jal(rd, target - at)):
            at += 2
        return at

    def patch(self, addr, length):
        word = self.word(addr) if length == 4 else c_shift(self.half(addr))
        body, literal, target = replacement(word, addr)
        back = addr + length
        link = (word >> 7) & 31 if target is not None else 0

        if not body and literal is None and target is None:
            # Nothing but the read that the erratum adds: a NOP of the same size
            self.put(addr, i_type(OP_IMM, 0, 0, 0, 0) if length == 4 else C_NOP, length)
            return

        for instr in body:
            why = trips32(instr)
            if why:
                raise PatchError(f"the replacement {instr:08x} of {word:08x} {why}")

        # Where the replacement starts: a literal is a word, so it stays aligned to one
        step = 4 if literal is not None else 2
        start = (self.next + step - 1) & ~(step - 1)
        while True:
            try:
                site = jal(link, start - addr) if length == 4 else c_j(start - addr)
            except PatchError as e:
                raise PatchError(f"{e}, from {addr:#x} to the room for replacements") from e
            last = start + 4 * len(body)
            dest = target if target is not None else back
            if (length == 2 or not trips32(site)) and not trips32(jal(0, dest - last)):
                break
            start += step

        self.emit([(C_NOP, 2)] * ((start - self.next) // 2))
        self.emit(body + [jal(0, dest - last)])
        if literal is not None:
            self.emit([literal])
        self.put(addr, site, length)


def main():
    parser = argparse.ArgumentParser(
        description=__doc__,
        allow_abbrev=False,
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    parser.add_argument("elf", help="ELF file of the image")
    parser.add_argument("bin", help="binary of the image, which is patched in place")
    args = parser.parse_args()

    try:
        image = Image(args.elf, args.bin)
        count = 0
        for addr, length in list(image.instructions()):
            if length == 4:
                why = trips32(image.word(addr))
            else:
                why = "waits for a quantum" if c_shift(image.half(addr)) else None
            if why:
                image.patch(addr, length)
                count += 1
    except PatchError as e:
        sys.exit(f"{args.bin}: {e}")

    with open(args.bin, "wb") as f:
        f.write(image.data)

    print(
        f"BIO erratum: replaced {count} instructions, "
        f"{image.next - image.room} of {image.room_end - image.room} bytes used"
    )


if __name__ == "__main__":
    main()
