#!/usr/bin/env python3

# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

"""
Runs the pull request compliance checks of scripts/ci/pr_checks on a pull
request.

The pull request is read from a JSON file: the payload of a pull request
event, which is what GitHub Actions provides in GITHUB_EVENT_PATH, or the
pull request object of the REST API. To check an existing pull request:

    gh api repos/zephyrproject-rtos/zephyr/pulls/<number> > pr.json
    ./scripts/ci/check_pr.py --event pr.json
"""

import argparse
import inspect
import json
import os
import sys
import textwrap
import traceback
from collections.abc import Sequence

from pr_checks import PullRequest, PullRequestCheck, load_checks


def parse_args(argv: Sequence[str] | None) -> tuple[argparse.ArgumentParser, argparse.Namespace]:
    parser = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter,
        allow_abbrev=False,
    )
    parser.add_argument(
        "-e",
        "--event",
        default=os.environ.get("GITHUB_EVENT_PATH"),
        metavar="FILE",
        help="JSON file with the pull request event or the pull request "
        "(default: $GITHUB_EVENT_PATH)",
    )
    parser.add_argument(
        "-c",
        "--check",
        action="append",
        default=[],
        metavar="NAME",
        help="run only this check; may be given more than once",
    )
    parser.add_argument("-l", "--list", action="store_true", help="list the checks and exit")
    return parser, parser.parse_args(argv)


def load_pull_request(path: str) -> PullRequest:
    with open(path, encoding="utf-8") as f:
        data = json.load(f)

    # An event payload wraps the pull request, the REST API returns it bare.
    if isinstance(data, dict):
        data = data.get("pull_request", data)
    try:
        return PullRequest.from_json(data)
    except (KeyError, TypeError):
        sys.exit(f"error: {path} does not describe a pull request")


def run_check(check_class: type[PullRequestCheck], pr: PullRequest) -> list[str]:
    """Runs a check on 'pr' and returns its failure messages."""
    failures = []
    try:
        for message in check_class().run(pr):
            failures.append(message)
    except Exception:  # noqa: BLE001
        # A broken check fails on its own and leaves the other checks running.
        failures.append(f"The check raised an exception:\n{traceback.format_exc()}")
    return failures


def report(check_class: type[PullRequestCheck], message: str) -> None:
    if check_class.doc:
        message += f"\nSee {check_class.doc}"

    if os.environ.get("GITHUB_ACTIONS") == "true":
        # https://docs.github.com/en/actions/reference/workflow-commands-for-github-actions
        message = message.replace("%", "%25").replace("\r", "%0D").replace("\n", "%0A")
        print(f"::error title={check_class.name}::{message}")
    else:
        print(textwrap.indent(message, "    "))


def main(argv: Sequence[str] | None = None) -> int:
    parser, args = parse_args(argv)

    checks = load_checks()
    if args.list:
        for check in checks:
            print(f"{check.name}: {' '.join(inspect.getdoc(check).split())}")
        return 0

    unknown = set(args.check) - {check.name for check in checks}
    if unknown:
        parser.error(f"unknown check(s): {', '.join(sorted(unknown))}")
    if args.check:
        checks = [check for check in checks if check.name in args.check]

    if not args.event:
        parser.error("no pull request: pass --event or set GITHUB_EVENT_PATH")
    pr = load_pull_request(args.event)

    n_failed = 0
    for check in checks:
        failures = run_check(check, pr)
        print(f"{check.name}: {'FAILED' if failures else 'ok'}")
        for message in failures:
            report(check, message)
        n_failed += bool(failures)

    if n_failed:
        print(f"{n_failed} of {len(checks)} check(s) failed")
    return 1 if n_failed else 0


if __name__ == "__main__":
    sys.exit(main())
