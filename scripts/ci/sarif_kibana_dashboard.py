#!/usr/bin/env python3
# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0
"""Create the Kibana dashboard of the findings that upload_sarif_es.py indexes.

The dashboard and its data view are generated as Kibana saved objects. They are
written to a file, which the "Saved Objects" page of Kibana imports, or sent to
the Kibana server named by the environment variable KIBANA_SERVER, with the
API key in KIBANA_KEY if the server asks for one. Importing again replaces the
dashboard, changes made to it in Kibana included.

The saved objects have the format of Kibana 8.5. A later version converts them
when it imports them, an earlier one refuses them.

Usage:
    sarif_kibana_dashboard.py [--index-pattern PATTERN] [--branch BRANCH]
                              (-o FILE | --upload)
"""

import argparse
import json
import os
import sys

import requests

DATA_VIEW = "coding-guidelines"
DASHBOARD = "coding-guidelines-findings"
LAYER = "findings"
FORMAT = "8.5.0"
REQUEST_TIMEOUT = 60
# Several scans can fall into one bucket of a chart or one row of a table,
# so every panel shows the findings of one scan on average.
PER_SCAN = "count() / unique_count(run_id)"


def count(label="Findings"):
    return {
        "label": label,
        "customLabel": True,
        "dataType": "number",
        "operationType": "count",
        "sourceField": "___records___",
        "isBucketed": False,
        "scale": "ratio",
    }


def per_scan(column, label="Findings per scan"):
    """Return the columns of the formula PER_SCAN, named after *column*."""
    part = {
        "label": f"Part of {label}",
        "customLabel": True,
        "dataType": "number",
        "isBucketed": False,
        "scale": "ratio",
    }
    return {
        f"{column}X0": {**part, "operationType": "count", "sourceField": "___records___"},
        f"{column}X1": {**part, "operationType": "unique_count", "sourceField": "run_id"},
        f"{column}X2": {
            **part,
            "operationType": "math",
            "params": {
                "tinymathAst": {
                    "type": "function",
                    "name": "divide",
                    "args": [f"{column}X0", f"{column}X1"],
                    "location": {"min": 0, "max": len(PER_SCAN)},
                    "text": PER_SCAN,
                }
            },
            "references": [f"{column}X0", f"{column}X1"],
        },
        column: {
            "label": label,
            "customLabel": True,
            "dataType": "number",
            "operationType": "formula",
            "isBucketed": False,
            "scale": "ratio",
            "params": {
                "formula": PER_SCAN,
                "isFormulaBroken": False,
                "format": {"id": "number", "params": {"decimals": 0}},
            },
            "references": [f"{column}X2"],
        },
    }


def terms(field, label, size, other=False, order="count"):
    """Return a column with the top values of *field*, largest count first."""
    params = {
        "size": size,
        "orderDirection": "desc",
        "otherBucket": other,
        "missingBucket": False,
        "parentFormat": {"id": "terms"},
    }
    if order == "count":
        params["orderBy"] = {"type": "custom"}
        params["orderAgg"] = count()
    else:
        params["orderBy"] = {"type": "alphabetical"}
    return {
        "label": label,
        "customLabel": True,
        "dataType": "string",
        "operationType": "terms",
        "sourceField": field,
        "isBucketed": True,
        "scale": "ordinal",
        "params": params,
    }


def last_value(field, label, data_type="string"):
    return {
        "label": label,
        "customLabel": True,
        "dataType": data_type,
        "operationType": "last_value",
        "sourceField": field,
        "isBucketed": False,
        "scale": "ordinal",
        "filter": {"query": f"{field}: *", "language": "kuery"},
        "params": {"sortField": "run_date", "showArrayValues": False},
    }


def days():
    return {
        "label": "Scan date",
        "customLabel": True,
        "dataType": "date",
        "operationType": "date_histogram",
        "sourceField": "run_date",
        "isBucketed": True,
        "scale": "interval",
        "params": {"interval": "1d", "includeEmptyRows": True, "dropPartials": False},
    }


def lens(title, kind, columns, visualization):
    """Return the attributes of a Lens visualization with one layer."""
    return {
        "title": title,
        "type": "lens",
        "visualizationType": kind,
        "references": [
            {"type": "index-pattern", "id": DATA_VIEW, "name": name}
            for name in (
                "indexpattern-datasource-current-indexpattern",
                f"indexpattern-datasource-layer-{LAYER}",
            )
        ],
        "state": {
            "visualization": visualization,
            "query": {"query": "", "language": "kuery"},
            "filters": [],
            "datasourceStates": {
                "indexpattern": {
                    "layers": {
                        LAYER: {
                            "columns": columns,
                            "columnOrder": list(columns),
                            "incompleteColumns": {},
                        }
                    }
                }
            },
        },
    }


def trend(title, field, label, size):
    """Return a chart of the findings per scan over time, split by *field*."""
    columns = {
        "split": terms(field, label, size, other=size > 5),
        "day": days(),
        **per_scan("findings"),
    }
    return lens(
        title,
        "lnsXY",
        columns,
        {
            "legend": {"isVisible": True, "position": "right"},
            "valueLabels": "hide",
            "fittingFunction": "None",
            "preferredSeriesType": "bar_stacked",
            "axisTitlesVisibilitySettings": {"x": False, "yLeft": True, "yRight": True},
            "tickLabelsVisibilitySettings": {"x": True, "yLeft": True, "yRight": True},
            "gridlinesVisibilitySettings": {"x": False, "yLeft": True, "yRight": True},
            "layers": [
                {
                    "layerId": LAYER,
                    "layerType": "data",
                    "seriesType": "bar_stacked",
                    "xAccessor": "day",
                    "splitAccessor": "split",
                    "accessors": ["findings"],
                }
            ],
        },
    )


def table(title, columns, widths=None, sort=None):
    visible = [name for name in columns if "X" not in name]
    visualization = {
        "layerId": LAYER,
        "layerType": "data",
        "columns": [
            {"columnId": name, **({"width": widths[name]} if widths and name in widths else {})}
            for name in visible
        ],
        "rowHeight": "single",
        "rowHeightLines": 1,
        "paging": {"size": 20, "enabled": True},
    }
    if sort:
        visualization["sorting"] = {"columnId": sort, "direction": "desc"}
    return lens(title, "lnsDatatable", columns, visualization)


def scans():
    """Return a table with one row for each scan, the latest first."""
    return table(
        "Scans",
        {
            "run": terms("run_id", "Workflow run", 100, order="alphabetical"),
            "date": last_value("run_date", "Scan date", "date"),
            "branch": last_value("run_branch", "Branch"),
            "commit": last_value("commit", "Commit"),
            "findings": count(),
        },
        widths={"run": 105, "date": 200, "branch": 90, "findings": 80},
    )


def top(title, field, label, size):
    """Return a table of the values of *field* with the most findings per scan."""
    return table(
        title,
        {"value": terms(field, label, size), **per_scan("findings")},
        widths={"findings": 140},
        sort="findings",
    )


def control(order, field, title, selected=None):
    name = f"control-{field}"
    explicit = {"id": name, "fieldName": field, "title": title, "enhancements": {}}
    if selected:
        explicit["selectedOptions"] = [selected]
    return name, {
        "order": order,
        "width": "medium",
        "grow": True,
        "type": "optionsListControl",
        "explicitInput": explicit,
    }


def dashboard(branch):
    """Return the dashboard, which opens with the scans of *branch*."""
    layout = [
        # name, x, y, width, height, visualization
        (
            "class",
            0,
            0,
            30,
            14,
            trend("Findings by classification", "rule_tags", "Classification", 5),
        ),
        ("scans", 30, 0, 18, 14, scans()),
        ("rule", 0, 14, 24, 16, trend("Findings by rule", "rule", "Rule", 10)),
        ("dir", 24, 14, 24, 16, trend("Findings by directory", "directory", "Directory", 10)),
        ("rules", 0, 30, 24, 20, top("Rules", "rule_description", "Rule", 200)),
        ("files", 24, 30, 24, 20, top("Files", "path", "File", 200)),
    ]
    panels = []
    references = []
    for name, x, y, width, height, attributes in layout:
        panels.append(
            {
                "version": FORMAT,
                "type": "lens",
                "gridData": {"x": x, "y": y, "w": width, "h": height, "i": name},
                "panelIndex": name,
                "embeddableConfig": {"attributes": attributes, "enhancements": {}},
                "title": attributes["title"],
            }
        )
        references += [
            {**reference, "name": f"{name}:{reference['name']}"}
            for reference in attributes["references"]
        ]

    controls = dict(
        [
            control(0, "run_branch", "Branch", branch),
            control(1, "rule_tags", "Classification"),
            control(2, "tags", "Kind"),
            control(3, "builds", "Build"),
        ]
    )
    references += [
        {
            "type": "index-pattern",
            "id": DATA_VIEW,
            "name": f"controlGroup_{name}:optionsListDataView",
        }
        for name in controls
    ]

    return {
        "type": "dashboard",
        "id": DASHBOARD,
        "migrationVersion": {"dashboard": FORMAT},
        "coreMigrationVersion": FORMAT,
        "attributes": {
            "title": "Coding guidelines findings",
            "description": (
                "Findings of the coding guidelines scans, one scan on average where "
                "a day or a row holds several."
            ),
            "version": 1,
            "timeRestore": True,
            "timeFrom": "now-30d",
            "timeTo": "now",
            "refreshInterval": {"pause": True, "value": 60000},
            "kibanaSavedObjectMeta": {
                "searchSourceJSON": json.dumps(
                    {"query": {"language": "kuery", "query": ""}, "filter": []}
                )
            },
            "optionsJSON": json.dumps(
                {
                    "useMargins": True,
                    "syncColors": False,
                    "syncTooltips": False,
                    "hidePanelTitles": False,
                }
            ),
            "panelsJSON": json.dumps(panels),
            "controlGroupInput": {
                "chainingSystem": "HIERARCHICAL",
                "controlStyle": "oneLine",
                "ignoreParentSettingsJSON": json.dumps(
                    {
                        "ignoreFilters": False,
                        "ignoreQuery": False,
                        "ignoreTimerange": False,
                        "ignoreValidations": False,
                    }
                ),
                "panelsJSON": json.dumps(controls),
            },
        },
        "references": references,
    }


def data_view(pattern):
    return {
        "type": "index-pattern",
        "id": DATA_VIEW,
        "migrationVersion": {"index-pattern": "8.0.0"},
        "coreMigrationVersion": FORMAT,
        "attributes": {
            "name": "Coding guidelines findings",
            "title": pattern,
            "timeFieldName": "run_date",
        },
        "references": [],
    }


def upload(saved_objects):
    """Import *saved_objects* into the Kibana server, replacing what is there."""
    server = os.environ["KIBANA_SERVER"].rstrip("/")
    session = requests.Session()
    session.headers["kbn-xsrf"] = "true"
    if os.environ.get("KIBANA_KEY"):
        session.headers["Authorization"] = f"ApiKey {os.environ['KIBANA_KEY']}"

    response = session.post(
        f"{server}/api/saved_objects/_import",
        params={"overwrite": "true"},
        files={"file": ("dashboard.ndjson", saved_objects, "application/ndjson")},
        timeout=REQUEST_TIMEOUT,
    )
    if not response.ok:
        sys.exit(f"{server} refused the import: {response.status_code} {response.text}")
    result = response.json()
    if not result.get("success"):
        sys.exit(f"{server} did not import everything: {json.dumps(result.get('errors'))}")
    print(f"imported {result['successCount']} objects")
    print(f"{server}/app/dashboards#/view/{DASHBOARD}")


def main():
    parser = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter,
        allow_abbrev=False,
    )
    parser.add_argument(
        "--index-pattern",
        default="zephyr-coding-guidelines-*",
        help="indices of the data view (default: %(default)s)",
    )
    parser.add_argument(
        "--branch",
        default="main",
        help="branch selected when the dashboard opens (default: %(default)s)",
    )
    target = parser.add_mutually_exclusive_group(required=True)
    target.add_argument("-o", "--output", metavar="FILE", help="write the saved objects to FILE")
    target.add_argument(
        "--upload", action="store_true", help="import the saved objects into KIBANA_SERVER"
    )
    args = parser.parse_args()

    saved_objects = "".join(
        json.dumps(saved_object) + "\n"
        for saved_object in (data_view(args.index_pattern), dashboard(args.branch))
    )
    if args.upload:
        upload(saved_objects)
    else:
        with open(args.output, "w", encoding="utf-8") as f:
            f.write(saved_objects)


if __name__ == "__main__":
    main()
