#!/usr/bin/env python3

import argparse
import os
import subprocess
import sys


ROM_CAPACITY_SYMBOL = "__memory_overflow_rom_capacity"
RAM_CAPACITY_SYMBOL = "__memory_overflow_ram_capacity"
RAM_USED_SYMBOL = "__memory_overflow_ram_used"


def read_symbols(nm, elf):
    result = subprocess.run(
        [nm, "-P", elf],
        check=True,
        stdout=subprocess.PIPE,
        text=True,
    )
    symbols = {}

    for line in result.stdout.splitlines():
        fields = line.split()
        if len(fields) >= 3:
            try:
                symbols[fields[0]] = int(fields[2], 16)
            except ValueError:
                continue

    return symbols


def require_symbol(symbols, name):
    try:
        return symbols[name]
    except KeyError:
        raise RuntimeError(f"required linker symbol {name} is missing") from None


def warn_overflow(region, used, capacity):
    if used > capacity:
        print(
            f"warning: {region} overflow: used {used} bytes, capacity "
            f"{capacity} bytes (overflowed by {used - capacity} bytes)",
            file=sys.stderr,
        )


def format_size(size):
    for divisor, unit in ((1024**3, "GB"), (1024**2, "MB"), (1024, "KB")):
        if size >= divisor:
            return f"{size / divisor:.2f} {unit}"
    return f"{size} B"


def print_memory_usage(rom_used, rom_capacity, ram_used, ram_capacity):
    print("Memory region         Used Size  Region Size  %age Used")
    for region, used, capacity in (
        ("FLASH", rom_used, rom_capacity),
        ("RAM", ram_used, ram_capacity),
    ):
        percentage = used * 100 / capacity if capacity else 0
        print(
            f"{region:>16}: {format_size(used):>14} "
            f"{format_size(capacity):>12} {percentage:9.2f}%"
        )


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--elf", required=True)
    parser.add_argument("--bin", required=True)
    parser.add_argument("--nm", required=True)
    parser.add_argument("--print-memory-usage", action="store_true")
    args = parser.parse_args()

    symbols = read_symbols(args.nm, args.elf)
    rom_capacity = require_symbol(symbols, ROM_CAPACITY_SYMBOL)
    ram_capacity = require_symbol(symbols, RAM_CAPACITY_SYMBOL)
    ram_used = require_symbol(symbols, RAM_USED_SYMBOL)
    rom_used = os.path.getsize(args.bin)

    if args.print_memory_usage:
        print_memory_usage(rom_used, rom_capacity, ram_used, ram_capacity)

    warn_overflow("FLASH", rom_used, rom_capacity)
    warn_overflow("RAM", ram_used, ram_capacity)

    if rom_used > rom_capacity:
        with open(args.bin, "r+b") as binary:
            binary.truncate(rom_capacity)
        print(
            f"warning: truncated {args.bin} to {rom_capacity} bytes; "
            "the image is corrupt",
            file=sys.stderr,
        )


if __name__ == "__main__":
    try:
        main()
    except (OSError, RuntimeError, subprocess.SubprocessError) as error:
        print(f"error: memory overflow post-processing failed: {error}", file=sys.stderr)
        sys.exit(1)
