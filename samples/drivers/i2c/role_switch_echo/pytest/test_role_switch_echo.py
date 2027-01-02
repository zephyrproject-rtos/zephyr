# Copyright 2026 NXP
# SPDX-License-Identifier: Apache-2.0

from twister_harness import DeviceAdapter


def test_role_switch_echo(unlaunched_duts: list[DeviceAdapter]) -> None:
    assert len(unlaunched_duts) == 2
    requester, responder = unlaunched_duts

    responder.launch()
    responder.readlines_until(regex=r"responder started:", timeout=30)

    requester.launch()
    requester.readlines_until(regex=r"requester started:", timeout=30)
    requester.readlines_until(regex=r"summary: total_pass=40 total_fail=0", timeout=60)
    responder.readlines_until(regex=r"echoed packet 40\b", timeout=30)
