# Copyright (c) 2026 Nordic Semiconductor ASA
#
# SPDX-License-Identifier: Apache-2.0
#
from .nodes import And, Name, Node, Not, Or


def evaluate(node: Node, markers: set[str]) -> bool:
    match node:
        case Name(value):
            return value in markers
        case Not(operand):
            return not evaluate(operand, markers)
        case And(left, right):
            return evaluate(left, markers) and evaluate(right, markers)
        case Or(left, right):
            return evaluate(left, markers) or evaluate(right, markers)
    raise TypeError(f"unknown node type: {type(node).__name__}")
