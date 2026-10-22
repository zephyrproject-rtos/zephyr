#!/usr/bin/env python3

import argparse
import os
import shutil
import subprocess
import sys


def argument_value(command, option, default):
    try:
        return int(command[command.index(option) + 1], 0)
    except (ValueError, IndexError):
        return default


def write_fallback(infile, outfile, slot_size, command):
    if outfile.endswith(".bin"):
        with open(infile, "rb") as source, open(outfile, "wb") as destination:
            destination.write(source.read(slot_size))
        return

    if outfile.endswith(".hex"):
        from intelhex import IntelHex

        source = IntelHex(infile)
        output = IntelHex()
        slot_start = argument_value(
            command,
            "--rom-fixed",
            argument_value(command, "--hex-addr", source.minaddr()),
        )
        if source.minaddr() is not None:
            for offset, value in enumerate(source.tobinarray(size=slot_size)):
                output[slot_start + offset] = value
        output.write_hex_file(outfile)
        return

    shutil.copyfile(infile, outfile)
    with open(outfile, "r+b") as image:
        image.truncate(slot_size)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--slot-size", required=True, type=lambda value: int(value, 0))
    parser.add_argument("command", nargs=argparse.REMAINDER)
    args = parser.parse_args()
    command = args.command
    if command and command[0] == "--":
        command = command[1:]
    if len(command) < 3:
        parser.error("missing imgtool command")

    result = subprocess.run(
        command,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
    )
    if result.returncode == 0:
        sys.stdout.write(result.stdout)
        return
    header_size = argument_value(command, "--header-size", 0)
    if (
        "exceeds requested size" not in result.stdout
        and args.slot_size > header_size
    ):
        sys.stdout.write(result.stdout)
        sys.exit(result.returncode)

    infile = command[-2]
    outfile = command[-1]
    write_fallback(infile, outfile, args.slot_size, command)
    print(
        f"warning: imgtool output exceeds its {args.slot_size}-byte slot; "
        f"wrote corrupt fallback {os.path.basename(outfile)}",
        file=sys.stderr,
    )


if __name__ == "__main__":
    try:
        main()
    except (OSError, subprocess.SubprocessError) as error:
        print(f"error: imgtool overflow handling failed: {error}", file=sys.stderr)
        sys.exit(1)
