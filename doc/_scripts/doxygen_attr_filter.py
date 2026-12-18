#!/usr/bin/env python3
# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

"""
Doxygen input filter that documents the non-null attribute of functions.

Doxygen runs the filter as ``<filter> <input-file>`` and parses what it writes
to standard output. The filter looks for ``__attribute_nonnull(n, ...)`` on
function declarations and definitions, resolves the argument indices to
parameter names and marks these parameters in the documentation comment of the
function as not accepting ``NULL``. Without indices the attribute applies to
every pointer parameter.

The ``@param`` entry of the parameter gets the ``@nonnull`` command in front of
its description, which the Doxyfile has to define as an alias. An entry that
has the command already is kept as it is. When the comment has no entry for the
parameter alone, a ``@pre`` section is added. Functions without a documentation
comment are left alone.

Only comments are edited, and only within a line, so line numbers are the same
as in the input. A file that does not use the attribute is copied through
unchanged.

The source is not preprocessed and not parsed as C. A declaration is the text
between two of ``;``, ``{`` and ``}``, its parameter list is the last group of
parentheses that is not the argument list of a ``__``-prefixed macro, and the
name of a parameter is its last identifier. A parameter whose name cannot be
told this way is skipped.
"""

import re
import sys
from typing import NamedTuple

ATTRIBUTE = "__attribute_nonnull"

_ATTRIBUTE_RE = re.compile(rf"\b{ATTRIBUTE}\s*\(([^()]*)\)")
_COMMENT_RE = re.compile(r"/\*.*?\*/|//[^\n]*", re.S)
_DIRECTIVE_RE = re.compile(r"^[ \t]*#[ \t]*(\w*)(?:[^\n\\]|\\.|\\\n)*", re.M)
_CONDITIONALS = frozenset(("if", "ifdef", "ifndef", "elif", "else", "endif"))

# "/**" and "/*!" start a documentation comment, unless it documents what
# precedes it ("/**<", "/*!<") or is a banner ("/***").
_DOC_COMMENT_RE = re.compile(r"/\*(?:\*(?![<*])|!(?!<))")
# Comments holding these commands structure the documentation; they do not
# document the declaration that follows them.
_STRUCTURAL_RE = re.compile(r"[@\\](cond|endcond|[{}]|name|defgroup|addtogroup|file)")

_FUNCTION_POINTER_RE = re.compile(r"\(\s*\*+\s*(\w+)\s*\)")
_LAST_IDENTIFIER_RE = re.compile(r"(\w+)\s*(?:\[[^\]]*\]\s*)*$")
_NOT_A_NAME = frozenset(
    ("const", "volatile", "restrict", "void", "char", "short", "int", "long")
    + ("signed", "unsigned", "float", "double")
)

Span = tuple[int, int]


class Parameter(NamedTuple):
    """A parameter of a declaration; the name is None when it cannot be told."""

    name: str | None
    is_pointer: bool


class Views(NamedTuple):
    """The source with parts overwritten by spaces; offsets are those of the source."""

    # Without comments, directives and attributes: where declarations are looked up.
    code: str
    # Without conditional directives and attributes: where the comment in front
    # of a declaration is looked up, also across an #if.
    docs: str
    # The attributes that are code, not part of a comment or a directive.
    attributes: list[re.Match]


def _blank(text: str, spans: list[Span]) -> str:
    """Overwrite the spans with spaces, keeping newlines so that offsets stay valid."""
    chars = list(text)
    for start, end in spans:
        chars[start:end] = re.sub(r"[^\n]", " ", text[start:end])
    return "".join(chars)


def _views(src: str) -> Views:
    """Return the views of the source that the declarations are located in."""
    code = _blank(src, [match.span() for match in _COMMENT_RE.finditer(src)])
    directives = list(_DIRECTIVE_RE.finditer(code))
    code = _blank(code, [match.span() for match in directives])

    attributes = [
        match
        for match in _ATTRIBUTE_RE.finditer(src)
        if not code[match.start() : match.end()].isspace()
    ]
    spans = [match.span() for match in attributes]
    conditionals = [match.span() for match in directives if match[1] in _CONDITIONALS]

    return Views(_blank(code, spans), _blank(src, conditionals + spans), attributes)


def _indices(arguments: str) -> list[int] | None:
    """Return the parameter indices an attribute lists, or None if they are not numbers."""
    try:
        return [int(argument) for argument in arguments.split(",") if argument.strip()]
    except ValueError:
        return None


def _declaration(code: str, attribute: re.Match) -> Span | None:
    """Return the span of the declaration that an attribute belongs to."""
    start = max(code.rfind(char, 0, attribute.start()) for char in ";{}") + 1
    ends = [end for end in (code.find(char, attribute.end()) for char in ";{") if end >= 0]
    return (start, min(ends)) if ends else None


def _top_level_parentheses(text: str) -> list[Span]:
    """Return (open, close) of each group of parentheses that is not nested."""
    groups = []
    depth = 0
    for i, char in enumerate(text):
        if char == "(":
            if depth == 0:
                start = i
            depth += 1
        elif char == ")" and depth > 0:
            depth -= 1
            if depth == 0:
                groups.append((start, i))
    return groups


def _parameter_list(declaration: str) -> str | None:
    """Return the text between the parentheses of a declaration's parameter list."""
    groups = _top_level_parentheses(declaration)
    # Trailing groups are the arguments of attribute macros: step back over them.
    while len(groups) > 1:
        macro = re.search(r"(\w*)\s*$", declaration[: groups[-1][0]])[1]
        if not macro.startswith("__"):
            break
        groups.pop()
    if not groups:
        return None
    start, end = groups[-1]
    return declaration[start + 1 : end]


def _split_at_commas(parameter_list: str) -> list[str]:
    """Split a parameter list at the commas that are not nested."""
    parts = []
    depth = 0
    start = 0
    for i, char in enumerate(parameter_list):
        if char in "([":
            depth += 1
        elif char in ")]":
            depth -= 1
        elif char == "," and depth == 0:
            parts.append(parameter_list[start:i])
            start = i + 1
    parts.append(parameter_list[start:])
    return parts


def _parameter(text: str) -> Parameter:
    """Return the name a parameter declares, if any, and whether it is a pointer."""
    is_pointer = "*" in text or "[" in text
    match = _FUNCTION_POINTER_RE.search(text)
    if match is None:
        match = _LAST_IDENTIFIER_RE.search(text)
        # A lone identifier is the type of an unnamed parameter.
        if match is None or not text[: match.start(1)].strip():
            return Parameter(None, is_pointer)
    name = match[1]
    return Parameter(None if name in _NOT_A_NAME else name, is_pointer)


def _nonnull_names(indices: list[int], parameters: list[Parameter]) -> list[str]:
    """Return the names of the parameters the attribute applies to."""
    if not indices:
        selected = [parameter for parameter in parameters if parameter.is_pointer]
    else:
        selected = [parameters[i - 1] for i in indices if 0 < i <= len(parameters)]
    return [parameter.name for parameter in selected if parameter.name]


def _doc_comment(views: Views, declaration: Span) -> Span | None:
    """Return the span of the comment that documents a declaration."""
    start, end = declaration
    text = views.code[start:end]
    first_token = start + len(text) - len(text.lstrip())

    before = views.docs[:first_token].rstrip()
    if not before.endswith("*/"):
        return None
    comment = before[before.rfind("/*") :]
    if not _DOC_COMMENT_RE.match(comment) or _STRUCTURAL_RE.search(comment):
        return None
    return (len(before) - len(comment), len(before))


def _insertions(comment: str, names: list[str]) -> list[tuple[int, str]]:
    """Return (offset, text) insertions that mark the parameters in a comment."""
    insertions = []
    without_entry = []

    for name in dict.fromkeys(names):
        entry = re.search(rf"[@\\]param(?:\[[^\]]*\])?[ \t]+{re.escape(name)}\b", comment)
        rest = comment[entry.end() :] if entry else ""
        if entry is None or re.match(r"[ \t]*,", rest):
            # No entry, or one shared with parameters that may be NULL.
            without_entry.append(name)
        elif not re.match(r"\s*[@\\]nonnull\b", rest):
            insertions.append((entry.end(), " @nonnull"))

    if without_entry:
        pre = "".join(f"@pre @p {name} must not be NULL. " for name in without_entry)
        insertions.append((comment.rfind("*/"), pre))
    return insertions


def filter_source(src: str) -> str:
    """Return the source with the non-null parameters marked."""
    views = _views(src)

    # A declaration can carry several attributes: collect the names per comment.
    names_of: dict[Span, list[str]] = {}
    for attribute in views.attributes:
        indices = _indices(attribute[1])
        declaration = _declaration(views.code, attribute)
        if indices is None or declaration is None:
            continue
        parameter_list = _parameter_list(views.code[declaration[0] : declaration[1]])
        comment = _doc_comment(views, declaration)
        if parameter_list is None or comment is None:
            continue
        parameters = [_parameter(part) for part in _split_at_commas(parameter_list)]
        names_of.setdefault(comment, []).extend(_nonnull_names(indices, parameters))

    insertions = [
        (start + offset, text)
        for (start, end), names in names_of.items()
        for offset, text in _insertions(views.docs[start:end], names)
    ]

    out = src
    for offset, text in sorted(insertions, reverse=True):
        out = out[:offset] + text + out[offset:]
    return out


def main() -> int:
    if len(sys.argv) != 2:
        print(f"usage: {sys.argv[0]} <input-file>", file=sys.stderr)
        return 2

    # Bytes that are not UTF-8 are carried through as they are.
    with open(sys.argv[1], encoding="utf-8", errors="surrogateescape", newline="") as f:
        src = f.read()
    out = src
    if ATTRIBUTE in src:
        try:
            out = filter_source(src)
        except Exception as e:  # noqa: BLE001 - never lose a file over the filter
            print(f"{sys.argv[1]}: non-null attribute filter failed: {e}", file=sys.stderr)
    sys.stdout.buffer.write(out.encode("utf-8", errors="surrogateescape"))
    return 0


if __name__ == "__main__":
    sys.exit(main())
