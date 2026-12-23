#!/usr/bin/env python3
# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0
"""Upload the results of a SARIF report to an Elasticsearch index.

Every result becomes one document that also describes the scan, so the number
of findings can be followed from scan to scan and broken down by rule, by
classification, by directory or by build, see https://kibana.zephyrproject.io/.

The server and its API key are taken from the environment variables
ELASTICSEARCH_SERVER and ELASTICSEARCH_KEY.

Usage:
    python3 scripts/ci/upload_sarif_es.py -i INDEX --create-index
    python3 scripts/ci/upload_sarif_es.py -i INDEX [--run-id ID ...] REPORT
"""

import argparse
import datetime
import json
import os
import posixpath

from elasticsearch import Elasticsearch
from elasticsearch.helpers import bulk

# A message can list every step of a macro expansion, the index keeps the start.
MAX_MESSAGE = 1000
# Seconds to wait for the server, which can take a while with a bulk request.
REQUEST_TIMEOUT = 60

KEYWORD = {"type": "keyword"}
MAPPINGS = {
    "properties": {
        "run_date": {"type": "date"},
        "run_id": KEYWORD,
        "run_attempt": KEYWORD,
        "run_workflow": KEYWORD,
        "run_branch": KEYWORD,
        "commit": KEYWORD,
        "tool": KEYWORD,
        "rule": KEYWORD,
        "rule_description": KEYWORD,
        "rule_tags": KEYWORD,
        "tags": KEYWORD,
        "level": KEYWORD,
        "kind": KEYWORD,
        "path": KEYWORD,
        "directory": KEYWORD,
        "line": {"type": "integer"},
        "message": {"type": "text"},
        "occurrences": {"type": "integer"},
        "builds": KEYWORD,
    }
}


def documents(sarif, scan):
    """Yield one document for each result of a SARIF document."""
    for run in sarif["runs"]:
        driver = run["tool"]["driver"]
        rules = {rule["id"]: rule for rule in driver.get("rules", [])}

        for result in run.get("results", []):
            rule = rules.get(result.get("ruleId"), {})
            properties = result.get("properties", {})
            document = {
                **scan,
                "tool": driver.get("name"),
                "rule": result.get("ruleId"),
                "rule_description": rule.get("fullDescription", {}).get("text"),
                "rule_tags": rule.get("properties", {}).get("tags", []),
                "tags": properties.get("tags", []),
                "level": result.get("level"),
                "kind": result.get("kind"),
                "message": result["message"]["text"].split("\n")[0][:MAX_MESSAGE],
                "occurrences": result.get("occurrenceCount", 1),
            }
            if "builds" in properties:
                document["builds"] = properties["builds"]

            locations = result.get("locations", [])
            if locations:
                physical = locations[0]["physicalLocation"]
                path = physical["artifactLocation"]["uri"]
                document["path"] = path
                # "<project ...>" and "<built-in>" are not files
                if not path.startswith("<"):
                    document["directory"] = posixpath.dirname(path)
                document["line"] = physical.get("region", {}).get("startLine")

            yield document


def actions(args, scan):
    """Yield the bulk actions that index the results of all the reports."""
    count = 0
    for path in args.reports:
        with open(path, encoding="utf-8") as f:
            sarif = json.load(f)
        for document in documents(sarif, scan):
            action = {"_index": args.index, "_source": document}
            if args.run_id:
                # Running a scan again replaces its documents instead of
                # counting every finding twice.
                action["_id"] = f"{args.run_id}-{count}"
            count += 1
            yield action


def parse_args():
    parser = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter,
        allow_abbrev=False,
    )
    parser.add_argument("-i", "--index", required=True, help="Elasticsearch index")
    parser.add_argument(
        "-c",
        "--create-index",
        action="store_true",
        help="create the index with the types of the document fields and exit",
    )
    parser.add_argument(
        "-y", "--dry-run", action="store_true", help="print the documents instead of uploading"
    )
    parser.add_argument(
        "-r",
        "--run-date",
        default=datetime.datetime.now(datetime.UTC).isoformat(timespec="seconds"),
        help="date of the scan in ISO 8601 format (default: now)",
    )
    parser.add_argument("--run-id", help="identifier of the scan, such as github.run_id")
    parser.add_argument("--run-attempt", help="attempt of the scan, such as github.run_attempt")
    parser.add_argument("--run-workflow", help="workflow of the scan and the event that started it")
    parser.add_argument("--run-branch", help="scanned branch")
    parser.add_argument("--commit", help="scanned commit")
    parser.add_argument("reports", nargs="*", metavar="REPORT", help="SARIF report")
    args = parser.parse_args()

    if not args.create_index and not args.reports:
        parser.error("expected a REPORT or --create-index")
    return args


def main():
    args = parse_args()
    scan = {
        "run_date": args.run_date,
        "run_id": args.run_id,
        "run_attempt": args.run_attempt,
        "run_workflow": args.run_workflow,
        "run_branch": args.run_branch,
        "commit": args.commit,
    }
    scan = {name: value for name, value in scan.items() if value is not None}

    if args.dry_run:
        for action in actions(args, scan):
            print(json.dumps(action, ensure_ascii=False))
        return

    es = Elasticsearch(
        os.environ["ELASTICSEARCH_SERVER"],
        api_key=os.environ["ELASTICSEARCH_KEY"],
        request_timeout=REQUEST_TIMEOUT,
    )

    if args.create_index:
        es.indices.create(index=args.index, mappings=MAPPINGS)
        print(f"created index {args.index}")
        return

    indexed, _ = bulk(es, actions(args, scan))
    print(f"indexed {indexed} results in {args.index}")


if __name__ == "__main__":
    main()
