# Copyright 2026 NXP
#
# SPDX-License-Identifier: Apache-2.0
# pylint: disable=duplicate-code

"""Device roles for the Bluetooth Classic PBAP PCE tests."""

import sys
from pathlib import Path

import pytest
from twister_harness import DeviceAdapter, Shell

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))

from pbap_b2b_fixtures import (  # noqa: E402
    PbapBoards,
    pbap_acl,
    pbap_pce,
    pbap_pse,
    prepare_boards,
)

__all__ = ['pbap_acl', 'pbap_pce', 'pbap_pse']


@pytest.fixture(scope='session')
def pbap_boards(duts: list[DeviceAdapter], shells: list[Shell]) -> PbapBoards:
    return prepare_boards(duts, shells, pce_index=0, transports=('l2cap', 'rfcomm'))
