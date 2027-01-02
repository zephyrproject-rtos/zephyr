# SPDX-FileCopyrightText: Copyright 2026 NXP
# SPDX-License-Identifier: Apache-2.0

"""Fixtures for Bluetooth Classic L2CAP board-to-board testing."""

import logging
import re
import time
from pathlib import Path

import pytest
from twister_harness import DeviceAdapter, Shell
from twister_harness.helpers.utils import find_in_config

logger = logging.getLogger(__name__)

L2CAP_SERVER_PSM_BASIC = 0x1001
L2CAP_SERVER_PSM_RET = 0x1003
L2CAP_SERVER_PSM_FC = 0x1005
L2CAP_SERVER_PSM_ERET = 0x1007
L2CAP_SERVER_PSM_STREAM = 0x1009

MODE_OPTION = "mode_optional"


class BluetoothBoard:
    def __init__(self, shell: Shell, dut: DeviceAdapter):
        self.shell = shell
        self.dut = dut
        self.addr: str | None = None

    def exec_command(self, *args, **kwargs):
        return self.shell.exec_command(*args, **kwargs)

    def readlines_until(self, *args, **kwargs):
        kwargs.setdefault("timeout", 3)
        return self.dut.readlines_until(*args, **kwargs)

    @staticmethod
    def _has_shell_response(lines: list[str], response: str) -> bool:
        return any(response in line or re.search(response, line) is not None for line in lines)

    def _wait_for_shell_response(self, response: str, timeout: int = 10) -> tuple[bool, list[str]]:
        """Wait for a literal or regex match, keeping all lines in the matching batch."""
        lines: list[str] = []
        for _ in range(timeout):
            batch = self.dut.readlines()
            lines.extend(batch)
            found = self._has_shell_response(batch, response)
            time.sleep(1)
            if found:
                return True, lines

        raise AssertionError(f"Did not find shell response {response!r} within {timeout} seconds")

    def iexpect(self, command: str, response: str | None = None, timeout: int = 10) -> list[str]:
        lines = self.exec_command(command)
        if response is not None and not self._has_shell_response(lines, response):
            _, lines = self._wait_for_shell_response(response, timeout=timeout)
        logger.info("%s", lines)
        return lines

    def bt_init(self):
        self.iexpect("bt init", "Bluetooth initialized")

    def get_address(self) -> str:
        lines = self.exec_command("bt id-show")
        for line in lines:
            if match := re.search(r"[PR]:((?:[0-9A-Fa-f]{2}:){5}[0-9A-Fa-f]{2})", line):
                return match[1]
        pytest.fail(f"Bluetooth identity address not found in {lines!r}")


@pytest.fixture(scope="session")
def server(shells: list[Shell], duts: list[DeviceAdapter]) -> BluetoothBoard:
    """Initialize the primary DUT and register its L2CAP servers."""
    board = BluetoothBoard(shells[0], duts[0])
    board.bt_init()
    board.addr = board.get_address()
    board.iexpect("br pscan on", "connectable done")
    board.iexpect("br iscan on", "discoverable done")

    psms = [(L2CAP_SERVER_PSM_BASIC, "basic")]
    config = Path(duts[0].device_config.app_build_dir) / "zephyr" / ".config"
    if find_in_config(config, "CONFIG_BT_L2CAP_RET_FC") == "y":
        psms.extend(
            [
                (L2CAP_SERVER_PSM_RET, "ret"),
                (L2CAP_SERVER_PSM_FC, "fc"),
                (L2CAP_SERVER_PSM_ERET, "eret"),
                (L2CAP_SERVER_PSM_STREAM, "stream"),
            ]
        )
    for psm, mode in psms:
        board.iexpect(f"l2cap_br register {psm:x} {mode}", f"L2CAP psm {psm} registered")
    return board


@pytest.fixture(scope="session")
def client(shells: list[Shell], duts: list[DeviceAdapter]) -> BluetoothBoard:
    """Initialize Twister's additional DUT as the L2CAP client."""
    if len(duts) != 2:
        pytest.fail(f"L2CAP board-to-board tests require two DUTs, got {len(duts)}")
    board = BluetoothBoard(shells[1], duts[1])
    board.bt_init()
    return board
