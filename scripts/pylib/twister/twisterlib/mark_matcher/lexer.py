# Copyright (c) 2026 Nordic Semiconductor ASA
#
# SPDX-License-Identifier: Apache-2.0
#
import re
from dataclasses import dataclass
from enum import Enum, auto

from .errors import ExpressionError


class TokenType(Enum):
    LPAREN = auto()
    RPAREN = auto()
    AND = auto()
    OR = auto()
    NOT = auto()
    IDENT = auto()
    EOF = auto()


@dataclass(frozen=True, slots=True)
class Token:
    type: TokenType
    value: str
    pos: int


KEYWORDS = {"and": TokenType.AND, "or": TokenType.OR, "not": TokenType.NOT}

# ASCII-only: \w would also accept non-ASCII letters.
_IDENT_RE = re.compile(r"[A-Za-z0-9_]+(?:-[A-Za-z0-9_]+)*")


def tokenize(text: str) -> list[Token]:
    tokens: list[Token] = []
    pos = 0
    while pos < len(text):
        char = text[pos]
        if char.isspace():
            pos += 1
        elif char == "(":
            tokens.append(Token(TokenType.LPAREN, char, pos))
            pos += 1
        elif char == ")":
            tokens.append(Token(TokenType.RPAREN, char, pos))
            pos += 1
        elif match := _IDENT_RE.match(text, pos):
            value = match.group()
            tokens.append(Token(KEYWORDS.get(value, TokenType.IDENT), value, pos))
            pos = match.end()
        else:
            raise ExpressionError(f"unexpected character {char!r}", pos)
    tokens.append(Token(TokenType.EOF, "", pos))
    return tokens
