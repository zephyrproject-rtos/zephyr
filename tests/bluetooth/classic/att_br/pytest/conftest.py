# Copyright (c) 2026 Xiaomi Corporation
#
# SPDX-License-Identifier: Apache-2.0

import logging
import re
from collections.abc import Iterator

import pytest
from twister_harness import DeviceAdapter, Shell

logger = logging.getLogger(__name__)


def pytest_addoption(parser: pytest.Parser) -> None:
    """Add local parser options to pytest."""
    parser.addoption('--hci-transport', default=None, help='HCI transport for the Bumble peer')


@pytest.fixture(name='initialize', scope='session')
def fixture_initialize(
    request: pytest.FixtureRequest, shell: Shell, dut: DeviceAdapter
) -> tuple[str, str]:
    """Bring up the IUT and return (hci_port, bd_addr)."""
    hci = request.config.getoption('--hci-transport')

    if hci is None:
        for fixture in dut.device_config.fixtures:
            if fixture.startswith('usb_hci:'):
                hci = fixture.split(sep=':', maxsplit=1)[1]
                break

    assert hci is not None

    shell.exec_command("bt init")
    lines = dut.readlines_until(regex="Bluetooth initialized")
    regex = r'Identity: *[PR]:(?P<bd_addr>([0-9A-Fa-f]{2}:){5}[0-9A-Fa-f]{2})'
    bd_addr = None
    for line in lines:
        logger.info(f"Shell log {line}")
        m = re.search(regex, line)
        if m:
            bd_addr = m.group('bd_addr')

    assert bd_addr is not None, 'Failed to get the IUT BD address'

    shell.exec_command("br pscan on")
    shell.exec_command("br iscan on")
    logger.info('initialized')
    return hci, bd_addr


@pytest.fixture
def att_br_dut(initialize: tuple[str, str]) -> Iterator[tuple[str, str]]:
    logger.info('Start running testcase')
    yield initialize
    logger.info('Done')
