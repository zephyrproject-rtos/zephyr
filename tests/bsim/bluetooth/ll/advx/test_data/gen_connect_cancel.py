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

import sys
from pathlib import Path

from gen_anonymous import ext_adv_pdu, tx

# The AdvA of the advertising, the static random address C0:00:00:00:00:05 (adv_addr in
# src/connect_cancel.c)
ADV_ADDR = bytes.fromhex("05 00 00 00 00 C0")

# The AD data, as in src/connect_cancel.c
AD_VALUE = 0x5A

ADV_MODE_CONNECTABLE = 0b01
# Not one of the advertising sets of the anonymous tests: src/anonymous.c checks
# the reports of its sets in every test of this application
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
