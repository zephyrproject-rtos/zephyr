# Copyright (c) 2026 Nordic Semiconductor ASA
#
# SPDX-License-Identifier: Apache-2.0
#
from collections.abc import Iterable
from typing import Protocol, Self

from .evaluator import evaluate
from .nodes import Node
from .parser import parse


class HasTags(Protocol):
    @property
    def tags(self) -> Iterable[str]: ...


class Expression:
    """A compiled marker expression that can be matched many times."""

    def __init__(self, text: str, root: Node | None) -> None:
        self.text = text
        self.root = root

    @classmethod
    def compile(cls, text: str) -> Self:
        return cls(text, parse(text))

    def matches(self, markers: Iterable[str]) -> bool:
        if self.root is None:
            return True
        return evaluate(self.root, frozenset(markers))  # type: ignore

    def __repr__(self) -> str:
        return f"Expression.compile({self.text!r})"


def filter_items[T: HasTags](items: Iterable[T], expression: str | Expression) -> list[T]:
    if isinstance(expression, str):
        expression = Expression.compile(expression)
    return [item for item in items if expression.matches(item.tags)]
