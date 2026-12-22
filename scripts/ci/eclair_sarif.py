#!/usr/bin/env python3
# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0
"""Merge ECLAIR SARIF reports of several builds into one run without duplicates.

ECLAIR reports a finding once for every translation unit that contains it, so
a finding in a header is repeated many times in one report and again in the
report of every other build. Results are the same finding when they agree in

- the rule and the classification,
- the source range,
- the place in the macro definition that the message refers to, if any,
- the message, apart from the translation unit, the types and the value ranges.

The first such result is kept. Its occurrenceCount is the number of results
that it stands for and its "builds" property names the builds that have it.

The build directory of a build is expected to be build/NAME. A file in it is
compared by its path below that directory, so a finding in a generated file is
one finding when several builds generate the same file.

Usage:
    python3 scripts/ci/eclair_sarif.py -o OUTPUT NAME=REPORT [NAME=REPORT ...]
"""

import argparse
import json
import re

import sarif_utils

# Parts of a message that depend on the translation unit or on the data model.
VARIANT = re.compile(
    r" \(unit ‘[^’]*’ with target ‘[^’]*’\)"
    r"| and standard type ‘[^’]*’"
    r"| \(that is ‘[^’]*’\)"
    r"|\b\d+-bit (?=(?:un)?signed )"
    r"|(?<= between )-?\d+ and \d+"
)
# Location of a finding about the whole project, with the name of the board.
PROJECT = re.compile(r"^<project .*>$")
# A second line of this form links to the macro definition with the finding.
MACRO = re.compile(r"\s*\[expanded from macro ‘[^’]*’\]\((\d+)\)")


def position(location, build_dir):
    """Return the file and the source range of a SARIF location."""
    physical = location["physicalLocation"]
    region = physical.get("region", {})
    uri = PROJECT.sub("<project>", physical["artifactLocation"]["uri"])
    if uri.startswith(build_dir):
        uri = "<build>/" + uri[len(build_dir) :]
    return (
        uri,
        region.get("startLine"),
        region.get("startColumn"),
        region.get("endLine"),
        region.get("endColumn"),
    )


def finding_key(result, build_dir):
    """Return a key that is equal for all the results of one finding."""
    lines = result["message"]["text"].split("\n")
    macro = None
    match = MACRO.match(lines[1]) if len(lines) > 1 else None
    if match:
        related = {loc.get("id"): loc for loc in result.get("relatedLocations", [])}
        target = related.get(int(match.group(1)))
        macro = position(target, build_dir) if target else None

    return (
        result["ruleId"],
        tuple(result.get("properties", {}).get("tags", [])),
        tuple(position(loc, build_dir) for loc in result.get("locations", [])),
        macro,
        VARIANT.sub("", lines[0]),
    )


def merge(reports):
    """Merge (name, SARIF document) pairs into one SARIF document."""
    rules = {}
    findings = {}
    driver = {}

    for name, sarif in reports:
        build_dir = f"build/{name}/"
        for run in sarif["runs"]:
            driver = driver or run["tool"]["driver"]
            for rule in run["tool"]["driver"].get("rules", []):
                rules.setdefault(rule["id"], rule)

            for result in run.get("results", []):
                kept = findings.setdefault(finding_key(result, build_dir), result)
                if kept is result:
                    result["occurrenceCount"] = 0
                    result.setdefault("properties", {})["builds"] = []
                kept["occurrenceCount"] += 1
                if name not in kept["properties"]["builds"]:
                    kept["properties"]["builds"].append(name)

    return sarif_utils.build_document(
        driver.get("name"),
        driver.get("informationUri"),
        list(rules.values()),
        list(findings.values()),
        [],
    )


def main():
    parser = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter,
        allow_abbrev=False,
    )
    parser.add_argument("-o", "--output", required=True, help="merged SARIF file")
    parser.add_argument("reports", nargs="+", metavar="NAME=REPORT", help="report of one build")
    args = parser.parse_args()

    reports = []
    for report in args.reports:
        name, sep, path = report.partition("=")
        if not sep:
            parser.error(f"expected NAME=REPORT, got '{report}'")
        with open(path, encoding="utf-8") as f:
            reports.append((name, json.load(f)))

    document = merge(reports)
    total = sum(result["occurrenceCount"] for result in document["runs"][0]["results"])
    sarif_utils.write_report(
        document, args.output, 0, None, f"read {total} results from {len(reports)} reports"
    )


if __name__ == "__main__":
    main()
