# Copyright (c) 2026 Nordic Semiconductor ASA
#
# SPDX-License-Identifier: Apache-2.0
#
import itertools
from collections.abc import Callable

import pytest
from twisterlib.mark_matcher.evaluator import evaluate
from twisterlib.mark_matcher.nodes import And, Name, Node, Not, Or

a, b = Name("a"), Name("b")


def markers_for(a_val: bool, b_val: bool) -> frozenset[str]:
    return frozenset(name for name, val in (("a", a_val), ("b", b_val)) if val)


@pytest.mark.parametrize(("a_val", "b_val"), list(itertools.product([False, True], repeat=2)))
@pytest.mark.parametrize(
    ("node", "op"),
    [
        (a, lambda x, y: x),
        (Not(a), lambda x, y: not x),
        (And(a, b), lambda x, y: x and y),
        (Or(a, b), lambda x, y: x or y),
        (Not(And(a, Not(b))), lambda x, y: not (x and not y)),
    ],
)
def test_truth_tables(
    node: Node, op: Callable[[bool, bool], bool], a_val: bool, b_val: bool
) -> None:
    assert evaluate(node, markers_for(a_val, b_val)) is op(a_val, b_val)


def test_name_match_is_case_sensitive() -> None:
    assert evaluate(Name("Marker1"), frozenset({"marker1"})) is False
