# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

import sys
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))

from a2dp_b2b_fixtures import boards, sink, source

__all__ = ['boards', 'sink', 'source']


@pytest.fixture(scope='session')
def primary_role():
    return 'source'
