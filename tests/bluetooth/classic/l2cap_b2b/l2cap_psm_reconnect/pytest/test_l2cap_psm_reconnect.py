# Copyright 2026 NXP
#
# SPDX-License-Identifier: Apache-2.0

import time

from l2cap_b2b_fixtures import L2CAP_SERVER_PSM_BASIC


def test_l2cap_psm_reconnect(client, server):
    """Reject a connection while the server is full, then reuse the same PSM."""
    client.exec_command("br clear all")
    server.exec_command("br clear all")
    time.sleep(1)

    client.iexpect(f"br connect {server.addr}", "Connected")
    connect = f"l2cap_br connect {L2CAP_SERVER_PSM_BASIC:x} basic"

    client.iexpect(connect, "Channel 0 connected")
    server.readlines_until(regex="Channel 0 connected", timeout=10)

    client.iexpect(connect, "Channel 1 disconnected")
    server.readlines_until(regex="No free BR/EDR L2CAP channel slots", timeout=10)

    client.iexpect("l2cap_br disconnect 0", "Channel 0 disconnected")
    server.readlines_until(regex="Channel 0 disconnected", timeout=10)

    client.iexpect(connect, "Channel 0 connected")
    server.readlines_until(regex="Channel 0 connected", timeout=10)
