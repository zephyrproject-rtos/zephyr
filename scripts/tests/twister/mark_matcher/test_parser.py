# Copyright (c) 2026 Nordic Semiconductor ASA
#
# SPDX-License-Identifier: Apache-2.0
#
import pytest
from twisterlib.mark_matcher.errors import ExpressionError
from twisterlib.mark_matcher.nodes import And, Name, Node, Not, Or
from twisterlib.mark_matcher.parser import parse

a, b, c, d = Name("a"), Name("b"), Name("c"), Name("d")


@pytest.mark.parametrize("text", ["", "   "])
def test_empty_expression_returns_none(text: str) -> None:
    assert parse(text) is None


@pytest.mark.parametrize(
    ("text", "expected"),
    [
        ("a", a),
        ("not a", Not(a)),
        ("not not a", Not(Not(a))),
        ("a and b", And(a, b)),
        ("a or b", Or(a, b)),
        # Precedence: not > and > or
        ("a or b and c", Or(a, And(b, c))),
        ("a and b or c", Or(And(a, b), c)),
        ("not a and b", And(Not(a), b)),
        ("not a or b", Or(Not(a), b)),
        # Left associativity
        ("a and b and c", And(And(a, b), c)),
        ("a or b or c", Or(Or(a, b), c)),
        # Parentheses
        ("(a)", a),
        ("((a))", a),
        ("(a or b) and c", And(Or(a, b), c)),
        ("not (a or b)", Not(Or(a, b))),
        ("a and (not c or d)", And(a, Or(Not(c), d))),
    ],
)
def test_parse(text: str, expected: Node) -> None:
    assert parse(text) == expected


@pytest.mark.parametrize(
    ("text", "column"),
    [
        ("and", 0),
        ("a and", 5),
        ("a or", 4),
        ("not", 3),
        ("a b", 2),
        ("a AND b", 2),
        ("(a", 2),
        ("a)", 1),
        ("()", 1),
        (")", 0),
        ("a and or b", 6),
        ("(a or b))", 8),
    ],
)
def test_syntax_errors_report_column(text: str, column: int) -> None:
    with pytest.raises(ExpressionError) as exc_info:
        parse(text)
    assert exc_info.value.column == column


def test_error_message_is_descriptive() -> None:
    with pytest.raises(ExpressionError, match=r"expected '\)'.*column 2"):
        parse("(a")
