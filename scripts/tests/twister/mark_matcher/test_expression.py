# Copyright (c) 2026 Nordic Semiconductor ASA
#
# SPDX-License-Identifier: Apache-2.0
#
from collections.abc import Iterator
from dataclasses import dataclass, field

import pytest
from twisterlib.mark_matcher import Expression, ExpressionError, filter_items


@dataclass
class Item:
    name: str
    tags: list[str] = field(default_factory=list)


ITEMS = [
    Item("i1", ["marker1"]),
    Item("i2", ["marker1", "marker3"]),
    Item("i3", ["marker1", "marker3", "marker4"]),
    Item("i4", ["marker2"]),
    Item("i5", []),
]


def names(items: list[Item]) -> list[str]:
    return [item.name for item in items]


@pytest.mark.parametrize(
    ("text", "expected"),
    [
        ("marker1 and (not marker3 or marker4)", ["i1", "i3"]),
        ("not marker1", ["i4", "i5"]),
        ("marker2 or marker4", ["i3", "i4"]),
        ("unknown", []),
        ("", ["i1", "i2", "i3", "i4", "i5"]),
    ],
)
def test_filter_items(text: str, expected: list[str]) -> None:
    assert names(filter_items(ITEMS, text)) == expected


def test_filter_items_accepts_compiled_expression() -> None:
    expr = Expression.compile("marker3")
    assert names(filter_items(ITEMS, expr)) == ["i2", "i3"]


def test_matches_accepts_any_iterable() -> None:
    expr = Expression.compile("a and not b")
    assert expr.matches(["a"]) is True
    assert expr.matches(("a", "b")) is False
    assert expr.matches({"a"}) is True


def test_compile_raises_on_invalid_expression() -> None:
    with pytest.raises(ExpressionError):
        Expression.compile("marker1 and")


def test_filter_items_validates_expression_before_consuming_items() -> None:
    def items() -> Iterator[Item]:
        raise AssertionError("items should not be consumed")
        yield

    with pytest.raises(ExpressionError):
        filter_items(items(), "(")
