# Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0
"""
Tests for the devicetree functions of the twister filter expression parser.
"""

from types import SimpleNamespace

import pytest
from expr_parser import parse


def _node(compat, status="okay"):
    return SimpleNamespace(matching_compat=compat, compats=[compat], status=status)


TESTDATA_DT_COMPAT = [
    ('dt_compat_enabled("test-loopback")', ["test-loopback"], True),
    ('dt_compat_enabled("test-loopback")', ["other"], False),
    ('dt_compat_enabled_num("test-loopback", 1)', ["test-loopback"], True),
    ('dt_compat_enabled_num("test-loopback", 1)', ["test-loopback", "test-loopback"], False),
    ('dt_compat_enabled_num("test-loopback", 2)', ["test-loopback", "test-loopback"], True),
    ('dt_compat_enabled_num("test-loopback", 0)', ["other"], True),
    ('dt_compat_enabled_num("test-loopback", 1)', [], False),
]


@pytest.mark.parametrize("expr, compats, expected", TESTDATA_DT_COMPAT)
def test_dt_compat_functions(expr, compats, expected):
    edt = SimpleNamespace(nodes=[_node(c) for c in compats])
    assert parse(expr, {}, edt) == expected


def test_dt_compat_enabled_num_ignores_disabled_nodes():
    edt = SimpleNamespace(nodes=[_node("test-loopback"), _node("test-loopback", "disabled")])
    assert parse('dt_compat_enabled_num("test-loopback", 1)', {}, edt)
