#!/usr/bin/env python3
# SPDX-FileCopyrightText: Copyright (c) 2026 Silicon Laboratories Inc.
# SPDX-License-Identifier: Apache-2.0

"""Writes the input of the BabbleSim playback device of the sync chain tests.

The sync_chain_term test needs periodic advertising whose AUX_CHAIN_IND follows the
AUX_SYNC_IND at an offset that is too large for the periodic sync event of the scanner to
receive it, so that the scanner schedules an auxiliary scan event for it, and in the next
periodic advertising event at an offset that is small enough. The Controller's advertiser
sends all PDUs of a chain at the same distance, which is too small with the configuration of
the test application (CONFIG_BT_CTLR_ADV_SYNC_PDU_BACK2BACK_AFS), so the playback device
(bs_device_2G4_playback) sends the PDUs written here instead.

The sync_chain_term_sched test needs the large offset in every periodic advertising event.

The test scripts run this script with the folder to write sync_chain.Tx.csv and
sync_chain_far.Tx.csv into.
"""

import struct
import sys
from pathlib import Path

from gen_anonymous import AUX_FREQ, AUX_OFFSET_UNIT_US, AUX_OFFSET_US, event, ext_adv_pdu, tx

# The AdvA of the advertising, the static random address C0:00:00:00:00:07, and its
# advertising set, as in src/sync_chain.c
ADV_ADDR = bytes.fromhex("07 00 00 00 00 C0")
SID = 13

# The AD data of the AUX_SYNC_IND and of the AUX_CHAIN_IND, as in src/sync_chain.c
AD_SYNC = 0x51
AD_CHAIN = 0x52

DURATION_US = 3_000_000

# The periodic advertising interval, 50 ms, in units of 1.25 ms
INTERVAL = 40
INTERVAL_US = INTERVAL * 1250

# Start of the AUX_CHAIN_IND after the start of the AUX_SYNC_IND, in the periodic advertising
# events with an even and with an odd event counter. The scanner receives an auxiliary PDU in
# the event of the PDU that points to it up to an offset of about 2 ms, and schedules an
# auxiliary scan event for it above that (lll_scan_aux_setup() of the Controller).
CHAIN_OFFSETS_US = (3000, 600)

# Start of the extended advertising event after the start of the AUX_SYNC_IND. Only the
# AUX_SYNC_INDs with an odd event counter are followed by one, so that the scanner
# synchronizes to an event with an even event counter.
EXT_ADV_OFFSET_US = 20_000

ACCESS_ADDRESS = 0x5A3C96E1
CRC_INIT = 0x1B2C3D

# All 37 data channels, and a sleep clock accuracy of 251 to 500 ppm
CHANNEL_MAP_SCA = bytes.fromhex("FF FF FF FF 1F")


def data_channel(event_counter: int) -> int:
    """The data channel index of a periodic advertising event, by Channel Selection Algorithm
    #2 with all channels used (Core 7.0 Vol 6 Part B 4.5.8.3).
    """
    channel_id = (ACCESS_ADDRESS >> 16) ^ (ACCESS_ADDRESS & 0xFFFF)
    prn = event_counter ^ channel_id

    for _ in range(3):
        # The permutation, which reverses the bits of each octet, then multiply, add and modulo
        prn = int(f"{prn >> 8:08b}"[::-1] + f"{prn & 0xFF:08b}"[::-1], 2)
        prn = (17 * prn + channel_id) & 0xFFFF

    return (prn ^ channel_id) % 37


def data_freq(channel: int) -> int:
    """The center frequency of a data channel in MHz above 2400 MHz."""
    return 4 + 2 * channel if channel < 11 else 6 + 2 * channel


def sync_info(offset_us: int, event_counter: int) -> bytes:
    """The SyncInfo of an AUX_ADV_IND that starts offset_us before the AUX_SYNC_IND of the
    given periodic advertising event.
    """
    return (
        struct.pack("<HH", offset_us // AUX_OFFSET_UNIT_US, INTERVAL)
        + CHANNEL_MAP_SCA
        + struct.pack("<I", ACCESS_ADDRESS)
        + CRC_INIT.to_bytes(3, "little")
        + struct.pack("<H", event_counter)
    )


def tx_dump(chain_offsets_us: tuple[int, int] = CHAIN_OFFSETS_US) -> str:
    """The Tx dump: in each periodic advertising interval the AUX_SYNC_IND and its
    AUX_CHAIN_IND, at the given offsets in the events with an even and with an odd event
    counter, and in every second one an extended advertising event that points to the next
    AUX_SYNC_IND.
    """
    lines = [
        "start_time,end_time,center_freq,phy_address,modulation,power_level,"
        "abort_time,recheck_time,packet_size,packet"
    ]

    for event_counter in range(DURATION_US // INTERVAL_US):
        start_us = 50_000 + event_counter * INTERVAL_US

        chain_offset_us = chain_offsets_us[event_counter % 2]

        pdu = ext_adv_pdu(aux_offset_us=chain_offset_us, ad_value=AD_SYNC)
        freq = data_freq(data_channel(event_counter))
        lines.append(tx(start_us, freq, pdu, ACCESS_ADDRESS, CRC_INIT))

        pdu = ext_adv_pdu(ad_value=AD_CHAIN)
        lines.append(tx(start_us + chain_offset_us, AUX_FREQ, pdu, ACCESS_ADDRESS, CRC_INIT))

        if event_counter % 2 == 1:
            # The SyncInfo offset starts at the AUX_ADV_IND
            offset_us = INTERVAL_US - EXT_ADV_OFFSET_US - AUX_OFFSET_US
            pdu = ext_adv_pdu(
                SID, adv_a=ADV_ADDR, sync_info=sync_info(offset_us, event_counter + 1)
            )
            lines += event(start_us + EXT_ADV_OFFSET_US, SID, pdu)

    return "\n".join(lines) + "\n"


def main() -> None:
    if len(sys.argv) != 2:
        sys.exit(f"usage: {sys.argv[0]} <output folder>")

    folder = Path(sys.argv[1])
    far_us = CHAIN_OFFSETS_US[0]

    (folder / "sync_chain.Tx.csv").write_text(tx_dump(), encoding="ascii")
    (folder / "sync_chain_far.Tx.csv").write_text(tx_dump((far_us, far_us)), encoding="ascii")


if __name__ == "__main__":
    main()
