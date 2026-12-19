# Copyright (c) 2026 Nordic Semiconductor ASA
#
# SPDX-License-Identifier: Apache-2.0
#
"""Recursive descent parser for marker expressions.

Grammar (precedence: not > and > or, binary operators are left-associative)::

    expr     := or_expr?
    or_expr  := and_expr ("or" and_expr)*
    and_expr := not_expr ("and" not_expr)*
    not_expr := "not" not_expr | primary
    primary  := "(" or_expr ")" | IDENT
"""

from .errors import ExpressionError
from .lexer import Token, TokenType, tokenize
from .nodes import And, Name, Node, Not, Or


def parse(text: str) -> Node | None:
    """Parse ``text`` into an AST, or return ``None`` for an empty expression."""
    return _Parser(tokenize(text)).parse()


def _describe(token: Token) -> str:
    if token.type is TokenType.EOF:
        return "end of input"
    return repr(token.value)


class _Parser:
    def __init__(self, tokens: list[Token]) -> None:
        self._tokens = tokens
        self._index = 0

    @property
    def _current(self) -> Token:
        return self._tokens[self._index]

    def _accept(self, token_type: TokenType) -> Token | None:
        token = self._current
        if token.type is not token_type:
            return None
        self._index += 1
        return token

    def _expect(self, token_type: TokenType, expected: str) -> Token:
        token = self._accept(token_type)
        if token is None:
            raise ExpressionError(
                f"expected {expected}, got {_describe(self._current)}", self._current.pos
            )
        return token

    def parse(self) -> Node | None:
        if self._accept(TokenType.EOF):
            return None
        node = self._or_expr()
        self._expect(TokenType.EOF, "end of input")
        return node

    def _or_expr(self) -> Node:
        node = self._and_expr()
        while self._accept(TokenType.OR):
            node = Or(node, self._and_expr())
        return node

    def _and_expr(self) -> Node:
        node = self._not_expr()
        while self._accept(TokenType.AND):
            node = And(node, self._not_expr())
        return node

    def _not_expr(self) -> Node:
        if self._accept(TokenType.NOT):
            return Not(self._not_expr())
        return self._primary()

    def _primary(self) -> Node:
        if self._accept(TokenType.LPAREN):
            node = self._or_expr()
            self._expect(TokenType.RPAREN, "')'")
            return node
        token = self._expect(TokenType.IDENT, "marker name, 'not' or '('")
        return Name(token.value)
