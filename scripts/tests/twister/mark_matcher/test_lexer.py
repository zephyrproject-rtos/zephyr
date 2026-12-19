# Copyright (c) 2026 Nordic Semiconductor ASA
#
# SPDX-License-Identifier: Apache-2.0
#
import pytest
from twisterlib.mark_matcher.errors import ExpressionError
from twisterlib.mark_matcher.lexer import Token, TokenType, tokenize


def types(text: str) -> list[TokenType]:
    return [t.type for t in tokenize(text)]


def test_empty_input_yields_only_eof() -> None:
    assert tokenize("") == [Token(TokenType.EOF, "", 0)]
    assert types("   ") == [TokenType.EOF]


def test_all_token_types_with_positions() -> None:
    assert tokenize("not (a1 and _b) or 42") == [
        Token(TokenType.NOT, "not", 0),
        Token(TokenType.LPAREN, "(", 4),
        Token(TokenType.IDENT, "a1", 5),
        Token(TokenType.AND, "and", 8),
        Token(TokenType.IDENT, "_b", 12),
        Token(TokenType.RPAREN, ")", 14),
        Token(TokenType.OR, "or", 16),
        Token(TokenType.IDENT, "42", 19),
        Token(TokenType.EOF, "", 21),
    ]


def test_parentheses_do_not_need_whitespace() -> None:
    assert types("(a)") == [TokenType.LPAREN, TokenType.IDENT, TokenType.RPAREN, TokenType.EOF]


@pytest.mark.parametrize("word", ["AND", "And", "OR", "Not", "NOT"])
def test_keywords_are_case_sensitive(word: str) -> None:
    assert tokenize(word)[0] == Token(TokenType.IDENT, word, 0)


@pytest.mark.parametrize("word", ["android", "order", "nothing", "and_x", "not1"])
def test_identifiers_containing_keyword_prefix(word: str) -> None:
    assert tokenize(word)[0] == Token(TokenType.IDENT, word, 0)


@pytest.mark.parametrize("word", ["a-b", "nrf-54h20", "my_tag-x-1", "and-or", "not-x"])
def test_identifiers_with_inner_hyphens(word: str) -> None:
    assert tokenize(word) == [Token(TokenType.IDENT, word, 0), Token(TokenType.EOF, "", len(word))]


@pytest.mark.parametrize(
    ("text", "column"),
    [
        ("-a", 0),
        ("a-", 1),
        ("a--b", 1),
        ("a - b", 2),
        ("a.b", 1),
        ("marker:x", 6),
        ("zażółć", 2),
        ("&", 0),
    ],
)
def test_invalid_character_raises_with_column(text: str, column: int) -> None:
    with pytest.raises(ExpressionError) as exc_info:
        tokenize(text)
    assert exc_info.value.column == column
