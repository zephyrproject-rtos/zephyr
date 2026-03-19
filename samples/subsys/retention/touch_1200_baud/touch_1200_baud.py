#!/usr/bin/env python3
# SPDX-FileCopyrightText: Copyright (c) 2026 Vincent Jardin <vjardin@free.fr>, Free Mobile
# SPDX-License-Identifier: Apache-2.0
#
# Reboot boards running the touch_1200_baud sample into their bootloader, by
# setting their USB serial port to 1200 baud.
#
# Usage:
#   python3 touch_1200_baud.py               # all the boards running the sample
#   python3 touch_1200_baud.py /dev/ttyACM0  # the board connected to this port

import argparse
import os
import sys
import time

import serial
from serial.tools import list_ports

# Zephyr CDC ACM default VID:PID. Other samples use it too, so also check the
# product string, which is CONFIG_CDC_ACM_SERIAL_PRODUCT_STRING in prj.conf.
VID = 0x2FE3
PID = 0x0004
PRODUCT = "1200-baud touch sample"

# Time given to a board to leave the USB bus, in seconds
TIMEOUT = 3


def port_names():
    return [port.device for port in list_ports.comports()]


def sample_ports():
    return [
        port.device
        for port in list_ports.comports()
        if (port.vid, port.pid, port.product) == (VID, PID, PRODUCT)
    ]


def touch(port):
    """Reboot a single board into its bootloader. Return True on success."""
    print(f"  {port}: ", end="", flush=True)

    error = None
    try:
        serial.Serial(port, 1200).close()
    except (OSError, serial.SerialException) as e:
        # The board may reboot before the port is fully configured
        error = e

    deadline = time.monotonic() + TIMEOUT
    while time.monotonic() < deadline:
        if port not in port_names():
            print("bootloader requested")
            return True
        time.sleep(0.1)

    print(f"failed: {error or 'the board did not reboot'}")
    return False


def main():
    parser = argparse.ArgumentParser(
        description="Reboot boards into their bootloader via USB",
        allow_abbrev=False,
    )
    parser.add_argument("port", nargs="?", help="serial port (default: all matching boards)")
    args = parser.parse_args()

    if args.port is None:
        ports = sample_ports()
        if not ports:
            sys.exit(f"No board found with USB product string '{PRODUCT}'")
    else:
        # Accept links such as /dev/serial/by-id/*
        port = os.path.realpath(args.port) if os.path.islink(args.port) else args.port
        if port not in port_names():
            sys.exit(f"No serial port {args.port}")
        ports = [port]

    results = [touch(port) for port in ports]
    sys.exit(0 if all(results) else 1)


if __name__ == "__main__":
    main()
