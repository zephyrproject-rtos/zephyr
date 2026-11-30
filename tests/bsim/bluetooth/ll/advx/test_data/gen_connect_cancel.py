#!/usr/bin/env python3
# SPDX-FileCopyrightText: Copyright (c) 2026 Develco A/S
# SPDX-License-Identifier: Apache-2.0

"""Writes the input of the BabbleSim playback device of the connect_cancel test.

The test needs connectable extended advertising whose AUX_ADV_IND follows the ADV_EXT_INDs so
closely that the scanner receives it in the same radio event as the ADV_EXT_IND, instead of
scheduling an auxiliary scan event for it. The initiator then sends its AUX_CONNECT_REQs from
the primary scan event. The Controller's advertiser does not send the AUX_ADV_IND that close to
the ADV_EXT_INDs in every advertising event, so the playback device (bs_device_2G4_playback)
sends the PDUs written here instead. It does not answer the AUX_CONNECT_REQs, which the test does
not need: it cancels the connection creation while the initiator waits for the AUX_CONNECT_RSP.

The test script runs this script with the folder to write connect_cancel.Tx.csv into.
"""

import struct
import sys
from pathlib import Path

# The AdvA of the advertising, the static random address C0:00:00:00:00:05 (adv_addr in
# src/connect_cancel.c)
ADV_ADDR = bytes.fromhex("05 00 00 00 00 C0")

# The AD data, as in src/connect_cancel.c
AD_VALUE = 0x5A

ADV_MODE_CONNECTABLE = 0b01
SID = 14

DURATION_US = 20_000_000
PERIOD_US = 10_000

PRIMARY_FREQS = (2, 26, 80)
AUX_FREQ = 14

# Start of each ADV_EXT_IND after the one before it, and of the AUX_ADV_IND after the first
# ADV_EXT_IND: the AuxPtr offsets are 900, 690 and 480 us (in 30 us units), all above the
# minimum of the ADV_EXT_IND length plus T_MAFS
PRIMARY_SPACING_US = 200
AUX_OFFSET_US = 900
AUX_OFFSET_UNIT_US = 30

ADV_ACCESS_ADDRESS = 0x8E89BED6
PDU_TYPE_ADV_EXT_IND = 0x07  # AUX_ADV_IND has the same type
PDU_HDR_TX_ADD = 0x40
EXT_HDR_ADV_A = 0x01
EXT_HDR_ADI = 0x08
EXT_HDR_AUX_PTR = 0x10
AUX_PTR_CA = 0x40  # advertiser clock accuracy of 0 to 50 ppm

# The channel index of the AUX_ADV_IND, whose center frequency is AUX_FREQ
AUX_CHAN_IDX = 5

MODULATION_BLE_1M = 16
NEVER = 2**64 - 1


def adv_crc(pdu):
    """The CRC of an advertising channel PDU, in the order its octets are sent."""
    # The CRC init of advertising channel PDUs, 0x555555, with its bits reversed for this
    # shift register, which takes the LSB of each octet first
    state = 0xAAAAAA

    for octet in pdu:
        for _ in range(8):
            feedback = (state ^ octet) & 1
            octet >>= 1
            state >>= 1
            if feedback:
                state = (state | 0x800000) ^ 0x5A6000

    return state.to_bytes(3, "little")


def ext_adv_pdu(sid, adv_mode, adv_a=None, aux_offset_us=None, ad_value=None):
    """An extended advertising PDU with the given fields."""
    flags = 0
    fields = b""

    if adv_a is not None:
        flags |= EXT_HDR_ADV_A
        fields += adv_a

    flags |= EXT_HDR_ADI
    # Advertising Data ID 1 of the advertising set
    fields += struct.pack("<H", 1 | (sid << 12))

    if aux_offset_us is not None:
        flags |= EXT_HDR_AUX_PTR
        # The channel, the offset in units of 30 us and the LE 1M PHY
        fields += bytes([AUX_CHAN_IDX | AUX_PTR_CA])
        fields += struct.pack("<H", aux_offset_us // AUX_OFFSET_UNIT_US)

    # The extended header length shares its octet with the AdvMode
    ext_hdr = bytes([flags]) + fields
    payload = bytes([len(ext_hdr) | (adv_mode << 6)]) + ext_hdr

    if ad_value is not None:
        # Manufacturer Specific Data of one octet
        payload += bytes([2, 0xFF, ad_value])

    # The AdvA is a random address
    hdr = PDU_TYPE_ADV_EXT_IND
    if adv_a is not None:
        hdr |= PDU_HDR_TX_ADD

    return bytes([hdr, len(payload)]) + payload


def tx(start_us, freq, pdu):
    """A line of the Tx dump: the PDU sent on the LE 1M PHY at the given time."""
    packet = pdu + adv_crc(pdu)
    # The preamble and the access address take 5 octets before the PDU
    end_us = start_us + (5 + len(packet)) * 8 - 1

    return (
        f"{start_us},{end_us},{freq}.000000,0x{ADV_ACCESS_ADDRESS:08X},{MODULATION_BLE_1M},"
        f"0.000000,{NEVER},{NEVER},{len(packet)},{packet.hex(' ').upper()}"
    )


def tx_dump():
    lines = [
        "start_time,end_time,center_freq,phy_address,modulation,power_level,"
        "abort_time,recheck_time,packet_size,packet"
    ]

    aux_pdu = ext_adv_pdu(SID, ADV_MODE_CONNECTABLE, adv_a=ADV_ADDR, ad_value=AD_VALUE)

    for start_us in range(50_000, DURATION_US, PERIOD_US):
        for i, freq in enumerate(PRIMARY_FREQS):
            offset_us = i * PRIMARY_SPACING_US
            pdu = ext_adv_pdu(SID, ADV_MODE_CONNECTABLE, aux_offset_us=AUX_OFFSET_US - offset_us)
            lines.append(tx(start_us + offset_us, freq, pdu))

        lines.append(tx(start_us + AUX_OFFSET_US, AUX_FREQ, aux_pdu))

    return "\n".join(lines) + "\n"


def main():
    if len(sys.argv) != 2:
        sys.exit(f"usage: {sys.argv[0]} <output folder>")

    (Path(sys.argv[1]) / "connect_cancel.Tx.csv").write_text(tx_dump(), encoding="ascii")


if __name__ == "__main__":
    main()
