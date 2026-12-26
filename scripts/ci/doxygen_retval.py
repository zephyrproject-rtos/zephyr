#!/usr/bin/env python3
# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

"""
Doxygen Return Value Check

Checks how the API documentation describes the values functions return:

- A @retval names a single value: a number, a constant, true, false or NULL. Anything else, such
  as -errno or <0, is reported when it is new compared to a reference build of the documentation,
  so existing entries do not fail the check.
- In a group marked as having complete return values (MARKER below), and in the groups nested in
  it, every function that returns a value documents it, lists its error codes with @retval and
  uses single values only.
- The marker is not removed from a group that had it in the reference build.

The documentation is read from Doxygen's XML, not from the sources: Doxygen resolves which group a
function belongs to, including through @addtogroup blocks in other files and nested groups.
"""

import argparse
import os
import re
import sys
import xml.etree.ElementTree as ET
from pathlib import Path

from doxygen_toplevel_groups import ZEPHYR_BASE, Problem, annotate, quantify, repo_relative

# The Doxygen command that marks a group whose documented return values are complete. Its alias in
# doc/zephyr.doxyfile.in leaves an XML element of the same name in the description of the group.
MARKER = "@retval_complete"

# What a @retval may name: a number, a constant (macro or enumerator), true, false or NULL.
VALUE_RE = re.compile(r"-?(?:0[xX][0-9a-fA-F]+|\d+)[uUlL]*|-?[A-Z_][A-Z0-9_]*|true|false|NULL")
VOID_TYPE_RE = re.compile(r"(?:\w+\s+)*void")
ERROR_TEXT_RE = re.compile(r"errno|-E[A-Z]|error code|on (?:failure|error)|if (?:it )?fail", re.I)
FORWARD_RE = re.compile(r"\bvalue from \w+\(\)")

VALUE_REMEDY = (
    "`@retval` takes a single value: a number, a constant, `true`, `false` or `NULL`. Describe "
    "anything else with `@return`. List each error code with its own `@retval`; where a "
    "function forwards codes it cannot enumerate, name their source in a `@return` line instead."
)
MARKED_REMEDY = (
    f"The group carries `{MARKER}`, so the return values of its functions are complete. "
    "Document the return value, with one `@retval` for each error code the function returns."
)
REMOVED_REMEDY = (
    f"A group that carries `{MARKER}` keeps it: applications rely on its return values "
    "being complete."
)


def text_of(element: ET.Element | None) -> str:
    """Flatten the text of an element, with whitespace collapsed."""
    if element is None:
        return ""
    return " ".join("".join(element.itertext()).split())


def read_groups(xml_dir: Path) -> dict[str, ET.Element]:
    """Return {refid: compounddef} for every group in a Doxygen XML dir."""
    index = ET.parse(xml_dir / "index.xml").getroot()
    return {
        compound.get("refid"): ET.parse(xml_dir / f"{compound.get('refid')}.xml")
        .getroot()
        .find("compounddef")
        for compound in index
        if compound.get("kind") == "group"
    }


def is_marked(group: ET.Element) -> bool:
    """Whether the description of a group contains the element MARKER expands to."""
    return group.find(f"./detaileddescription//{MARKER.removeprefix('@')}") is not None


def marked_groups(groups: dict[str, ET.Element]) -> set[str]:
    """Refids of the groups that carry MARKER, with the groups nested in them."""
    found: set[str] = set()
    work = [refid for refid, group in groups.items() if is_marked(group)]
    while work:
        refid = work.pop()
        if refid in found or refid not in groups:
            continue
        found.add(refid)
        work.extend(inner.get("refid") for inner in groups[refid].findall("innergroup"))
    return found


def retvals(member: ET.Element) -> list[str]:
    """The values a member documents with @retval."""
    return [
        text_of(name)
        for name in member.findall(
            "./detaileddescription//parameterlist[@kind='retval']//parametername"
        )
    ]


def location_of(member: ET.Element) -> tuple[str | None, int | None]:
    """Where a member is declared, as a (path relative to ZEPHYR_BASE, line) pair."""
    location = member.find("location")
    if location is None or not location.get("file"):
        return None, None
    # Doxygen strips the include directory from the paths below it (STRIP_FROM_PATH).
    file = repo_relative(location.get("file"))
    if file is None and (ZEPHYR_BASE / "include" / location.get("file")).exists():
        file = str(Path("include") / location.get("file"))
    line = location.get("line")
    return file, int(line) if file and line and line.isdigit() else None


def invalid_values(groups: dict[str, ET.Element]) -> dict[tuple, ET.Element]:
    """Return {(file name, member, value): memberdef} for every @retval without a single value."""
    found = {}
    for group in groups.values():
        for member in group.findall("./sectiondef/memberdef"):
            for value in retvals(member):
                if not VALUE_RE.fullmatch(value.rstrip(".,:")):
                    # Doxygen records an absolute path for a file outside the include
                    # directory, which differs between the two builds: keep the file name only.
                    location = member.find("location")
                    file = Path(location.get("file", "")).name if location is not None else None
                    found[(file, text_of(member.find("name")), value)] = member
    return found


def problem(summary: str, plural: str, message: str, remedy: str, member: ET.Element) -> Problem:
    file, line = location_of(member)
    return Problem(summary, plural, message, remedy, file, line)


def check_marked(group: ET.Element) -> list[Problem]:
    """Check the functions of a group whose return values are complete."""
    problems = []
    for member in group.findall("./sectiondef/memberdef[@kind='function']"):
        if VOID_TYPE_RE.fullmatch(text_of(member.find("type"))):
            continue

        name = text_of(member.find("name"))
        values = retvals(member)
        returns = [
            text_of(sect)
            for sect in member.findall("./detaileddescription//simplesect[@kind='return']")
        ]

        if any(FORWARD_RE.search(text) for text in returns):
            continue

        if not values and not returns:
            message = f"`{name}()` does not document its return value"
        elif not values and any(ERROR_TEXT_RE.search(text) for text in returns):
            message = f"`{name}()` returns an error code without `@retval` entries"
        elif bad := [v for v in values if not VALUE_RE.fullmatch(v.rstrip(".,:"))]:
            message = f"`{name}()` uses `@retval {bad[0]}`"
        else:
            continue

        problems.append(
            problem(
                f"Incomplete return values in a {MARKER} group",
                f"Incomplete return values in {MARKER} groups",
                message,
                MARKED_REMEDY,
                member,
            )
        )
    return problems


def find_problems(xml_dir: Path, reference_xml_dir: Path | None) -> list[Problem]:
    """Check the return value documentation, against a reference build when there is one."""
    groups = read_groups(xml_dir)
    marked = marked_groups(groups)

    problems = []
    for refid in sorted(marked):
        problems += check_marked(groups[refid])

    if reference_xml_dir is None:
        return problems

    reference = read_groups(reference_xml_dir)
    known = invalid_values(reference)
    marked_members = {
        id(member) for refid in marked for member in groups[refid].findall("./sectiondef/memberdef")
    }
    for key, member in sorted(invalid_values(groups).items(), key=lambda item: str(item[0])):
        # Members of a marked group are reported above already.
        if key in known or id(member) in marked_members:
            continue
        problems.append(
            problem(
                "New @retval without a single value",
                "New @retval entries without a single value",
                f"`{key[1]}` uses `@retval {key[2]}`",
                VALUE_REMEDY,
                member,
            )
        )

    for refid in sorted(marked_groups(reference) - marked):
        if refid in groups and is_marked(reference[refid]):
            name = text_of(groups[refid].find("compoundname"))
            problems.append(
                Problem(
                    f"{MARKER} removed from a group",
                    f"{MARKER} removed from groups",
                    f"`{name}`",
                    REMOVED_REMEDY,
                )
            )

    return problems


def write_summary(problems: list[Problem], summary_file: str) -> None:
    """Append a markdown summary of the problems to `summary_file`."""
    try:
        with open(summary_file, "a", encoding="utf-8") as f:
            f.write("\n## Doxygen Return Value Check Results\n\n")

            if not problems:
                f.write("**No problems with the documentation of return values.**\n")
                return

            count = quantify(len(problems), "problem", "problems")
            f.write(f"> [!CAUTION]\n> **{count} with the documentation of return values.**\n\n")

            kinds: dict[str, list[Problem]] = {}
            for found in problems:
                kinds.setdefault(found.summary, []).append(found)

            for found in kinds.values():
                heading = found[0].summary if len(found) == 1 else found[0].summary_plural
                f.write(f"### {heading}\n\n{found[0].remedy}\n\n")
                for item in found:
                    location = f" — `{item.file}:{item.line}`" if item.file else ""
                    f.write(f"- {item.message}{location}\n")
                f.write("\n")

            f.write(
                "See the project's [Doxygen style guidelines]"
                "(https://docs.zephyrproject.org/latest/contribute/style/doxygen.html).\n"
            )
    except OSError as e:
        print(f"::warning::Failed to write summary file '{summary_file}': {e}")


def main() -> int:
    parser = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter,
        allow_abbrev=False,
    )
    parser.add_argument("--xml-dir", required=True, help="Path to the Doxygen XML output directory")
    parser.add_argument(
        "--reference-xml-dir",
        help="Path to the Doxygen XML output directory of the base branch. Without it, only the "
        f"groups that carry {MARKER} are checked.",
    )
    args = parser.parse_args()

    xml_dir = Path(args.xml_dir)
    reference_xml_dir = Path(args.reference_xml_dir) if args.reference_xml_dir else None
    for path in filter(None, (xml_dir, reference_xml_dir)):
        if not (path / "index.xml").exists():
            print(f"::error::Doxygen XML index not found under '{path}'. Was Doxygen run?")
            return 1

    try:
        problems = find_problems(xml_dir, reference_xml_dir)
    except (ET.ParseError, OSError) as e:
        print(f"::error::Failed to read the Doxygen XML: {e}")
        return 1

    annotate(problems)
    if summary_file := os.environ.get("GITHUB_STEP_SUMMARY"):
        write_summary(problems, summary_file)

    if problems:
        count = quantify(len(problems), "problem", "problems")
        print(f"Found {count} with the documentation of return values.")
        return 1

    print("No problems with the documentation of return values.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
