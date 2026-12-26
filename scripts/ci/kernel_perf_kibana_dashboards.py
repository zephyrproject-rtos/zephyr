#!/usr/bin/env python3
# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0
"""Create the Kibana dashboards of the kernel benchmarks.

The "Kernel Performance Tracking" workflow stores the results of
tests/benchmarks/kernel_latency in Elasticsearch, one document for each
benchmark, each platform and each ready queue algorithm. The "Kernel latency"
dashboard shows the median of the benchmarks over time and lists the
benchmarks that are slower than they were within the time range.

The results of tests/benchmarks/thread_metric are one document for each test
and each platform, with the operations counted in each period of 30 seconds.
The "Thread-Metric" dashboard shows the operations per period over time and
lists the tests that count fewer than they did within the time range.

The dashboards and their data views are generated as Kibana saved objects. They
are written to a file, which the "Saved Objects" page of Kibana imports, or
sent to the Kibana server named by the environment variable KIBANA_SERVER, with
the API key in KIBANA_KEY if the server asks for one. Importing again replaces
the dashboards, changes made to them in Kibana included.

The saved objects have the format of Kibana 8.5. A later version converts them
when it imports them, an earlier one refuses them.

Usage:
    kernel_perf_kibana_dashboards.py [--kernel-latency-indices PATTERN]
                                     [--thread-metric-indices PATTERN]
                                     [--branch BRANCH] (-o FILE | --upload)
"""

import argparse
import json
import os
import sys

import requests

LAYER = "results"
FORMAT = "8.5.0"
REQUEST_TIMEOUT = 60
RUN_DATE = "environment.run_date"
RUN_ID = "environment.run_id"
PERCENT = {"id": "percent", "params": {"decimals": 1}}


def metric(operation, field, label):
    return {
        "label": label,
        "customLabel": True,
        "dataType": "number",
        "operationType": operation,
        "sourceField": field,
        "isBucketed": False,
        "scale": "ratio",
    }


def last_value(field, label, data_type="string"):
    """Return a column with the value of *field* in the latest run."""
    return {
        **metric("last_value", field, label),
        "dataType": data_type,
        "scale": "ratio" if data_type == "number" else "ordinal",
        "filter": {"query": f"{field}: *", "language": "kuery"},
        "params": {"sortField": RUN_DATE, "showArrayValues": False},
    }


def function(name, *args):
    return {"type": "function", "name": name, "args": list(args)}


def formula(column, label, text, parts, operation, number_format):
    """Return the columns of the formula *text*, named after *column*.

    *parts* are the columns the formula is made of and *operation* is the
    function that combines them, as Kibana stores a formula next to its text.
    """
    part = {"label": f"Part of {label}", "customLabel": True, "isBucketed": False}
    names = [f"{column}X{number}" for number in range(len(parts))]
    math = f"{column}X{len(parts)}"
    return {
        **{name: {**value, **part} for name, value in zip(names, parts, strict=True)},
        math: {
            **part,
            "dataType": "number",
            "operationType": "math",
            "scale": "ratio",
            "params": {"tinymathAst": operation(*names)},
            "references": names,
        },
        column: {
            "label": label,
            "customLabel": True,
            "dataType": "number",
            "operationType": "formula",
            "isBucketed": False,
            "scale": "ratio",
            "params": {"formula": text, "isFormulaBroken": False, "format": number_format},
            "references": [math],
        },
    }


def per_run(column, label, field):
    """Return the columns that count the documents with *field* of one run."""
    return formula(
        column,
        label,
        # Documents of a build that recorded nothing have nothing to count.
        f"count(kql='{field}: *') / unique_count({RUN_ID})",
        [
            {
                **metric("count", "___records___", ""),
                "filter": {"query": f"{field}: *", "language": "kuery"},
            },
            metric("unique_count", RUN_ID, ""),
        ],
        lambda results, runs: function("divide", results, runs),
        {"id": "number", "params": {"decimals": 0}},
    )


def terms(field, label, size, order=None):
    """Return a column with the values of *field*, by name or by *order*."""
    params = {
        "size": size,
        "orderDirection": "asc",
        "orderBy": {"type": "alphabetical"},
        "otherBucket": False,
        "missingBucket": False,
        "parentFormat": {"id": "terms"},
    }
    if order:
        params["orderDirection"] = "desc"
        params["orderBy"] = {"type": "custom"}
        params["orderAgg"] = order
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


def days():
    return {
        "label": "Run date",
        "customLabel": True,
        "dataType": "date",
        "operationType": "date_histogram",
        "sourceField": RUN_DATE,
        "isBucketed": True,
        "scale": "interval",
        "params": {"interval": "1d", "includeEmptyRows": False, "dropPartials": False},
    }


def lens(title, kind, columns, visualization, query=""):
    """Return the attributes of a Lens visualization with one layer."""
    return {
        "title": title,
        "type": "lens",
        "visualizationType": kind,
        "state": {
            "visualization": visualization,
            "query": {"query": query, "language": "kuery"},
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


def chart(title, columns, series, accessor, query=""):
    """Return a chart over time of the column *accessor*, split by "split"."""
    return lens(
        title,
        "lnsXY",
        columns,
        {
            "legend": {"isVisible": True, "position": "right", "legendSize": "large"},
            "valueLabels": "hide",
            "fittingFunction": "Linear",
            "preferredSeriesType": series,
            "axisTitlesVisibilitySettings": {"x": False, "yLeft": True, "yRight": True},
            "tickLabelsVisibilitySettings": {"x": True, "yLeft": True, "yRight": True},
            "gridlinesVisibilitySettings": {"x": False, "yLeft": True, "yRight": True},
            "layers": [
                {
                    "layerId": LAYER,
                    "layerType": "data",
                    "seriesType": series,
                    "xAccessor": "day",
                    "splitAccessor": "split",
                    "accessors": [accessor],
                }
            ],
        },
        query,
    )


def trend(title, split, value, query=""):
    """Return a chart of the average of *value* over time, one line for each *split*."""
    return chart(title, {"split": split, "day": days(), "value": value}, "line", "value", query)


def recorded(title, label, field):
    """Return a chart of the results with *field* of each run, by platform."""
    return chart(
        title,
        {
            "split": terms("platform", "Platform", 30),
            "day": days(),
            **per_run("results", label, field),
        },
        "bar_stacked",
        "results",
    )


def table(title, columns, widths, sort=None):
    visualization = {
        "layerId": LAYER,
        "layerType": "data",
        "columns": [
            {"columnId": name, **({"width": widths[name]} if name in widths else {})}
            for name in columns
            if "X" not in name
        ],
        "rowHeight": "single",
        "rowHeightLines": 1,
        "paging": {"size": 20, "enabled": True},
    }
    if sort:
        visualization["sorting"] = {"columnId": sort, "direction": "desc"}
    return lens(title, "lnsDatatable", columns, visualization)


def runs():
    """Return a table with one row for each run, the latest first."""
    return table(
        "Runs",
        {
            "run": terms(RUN_ID, "Workflow run", 100, order=metric("max", RUN_DATE, "Run date")),
            "date": last_value(RUN_DATE, "Run date", "date"),
            "version": last_value("environment.zephyr_version", "Version"),
            "platforms": metric("unique_count", "platform", "Platforms"),
        },
        widths={"run": 120, "date": 180, "platforms": 100},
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


def dashboard(view, title, description, layout, fields):
    """Return a dashboard of the data view *view*, which has the same identifier.

    *layout* places the visualizations on a grid that is 48 columns wide and
    *fields* are the fields that get a control, with the title of the control
    and the value that is selected when the dashboard opens.
    """
    data_view_reference = {"type": "index-pattern", "id": view}
    panels = []
    references = []
    for name, x, y, width, height, attributes in layout:
        attributes["references"] = [
            {**data_view_reference, "name": reference}
            for reference in (
                "indexpattern-datasource-current-indexpattern",
                f"indexpattern-datasource-layer-{LAYER}",
            )
        ]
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

    controls = dict(control(order, *field) for order, field in enumerate(fields))
    references += [
        {**data_view_reference, "name": f"controlGroup_{name}:optionsListDataView"}
        for name in controls
    ]

    return {
        "type": "dashboard",
        "id": view,
        "migrationVersion": {"dashboard": FORMAT},
        "coreMigrationVersion": FORMAT,
        "attributes": {
            "title": title,
            "description": description,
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


def data_view(view, name, pattern, runtime_fields=None):
    attributes = {"name": name, "title": pattern, "timeFieldName": RUN_DATE}
    if runtime_fields:
        attributes["runtimeFieldMap"] = json.dumps(
            {
                field: {"type": "keyword", "script": {"source": script}}
                for field, script in runtime_fields.items()
            }
        )
    return {
        "type": "index-pattern",
        "id": view,
        "migrationVersion": {"index-pattern": "8.0.0"},
        "coreMigrationVersion": FORMAT,
        "attributes": attributes,
        "references": [],
    }


LATENCY = "kernel-latency"
MEDIAN = "recording_p50"
# The name the benchmark has in its documentation, as a field of the data view.
BENCHMARK = "benchmark"
BENCHMARK_SCRIPT = (
    "if (doc['recording_suite'].size() != 0 && doc['recording_metric'].size() != 0) {"
    " emit(doc['recording_suite'].value + '.' + doc['recording_metric'].value); }"
)


def latency_benchmarks():
    """Return a table of the benchmarks, the ones that got slower first.

    The median, p99 and maximum are the ones of the latest run. The lowest and
    the highest median are taken over the runs of the time range.
    """
    return table(
        "Benchmarks",
        {
            "platform": terms("platform", "Platform", 30),
            "benchmark": terms(BENCHMARK, "Benchmark", 100),
            "sched": terms("sched", "Ready queue", 10),
            "median": last_value(MEDIAN, "Median", "number"),
            "lowest": metric("min", MEDIAN, "Lowest"),
            "highest": metric("max", MEDIAN, "Highest"),
            # How far the latest run is above the best run of the time range.
            # Lens cannot compare with an earlier run in the rows of a table:
            # its time shift does not combine with them, and it has no
            # function for the earliest value.
            **formula(
                "above",
                "Above lowest",
                f"last_value({MEDIAN}) / min({MEDIAN}) - 1",
                [last_value(MEDIAN, "", "number"), metric("min", MEDIAN, "")],
                lambda latest, lowest: function("subtract", function("divide", latest, lowest), 1),
                PERCENT,
            ),
            "p99": last_value("recording_p99", "p99", "number"),
            "max": last_value("recording_max", "Maximum", "number"),
        },
        widths={
            "sched": 125,
            "median": 90,
            "lowest": 90,
            "highest": 90,
            "above": 140,
            "p99": 90,
            "max": 105,
        },
        sort="above",
    )


def latency_trend(title, field, label, size, query=""):
    """Return a chart of the median over time, one line for each value of *field*.

    A line is the average over the benchmarks, the platforms and the ready
    queue algorithms that *query* and the dashboard leave in it.
    """
    return trend(
        title,
        terms(field, label, size),
        metric("average", MEDIAN, "Median (cycles)"),
        query,
    )


def latency(pattern, branch):
    """Return the saved objects of the kernel latency dashboard."""
    switch = "recording_metric: yield_* or recording_suite: yield_queue"
    wake = "recording_metric: *_wake_switch"
    objects = "recording_suite: (condvar or events or fifo or lifo or mutex or semaphore or stack)"
    threads = "recording_suite: (heap or thread) and not recording_metric: yield_*"

    def by_benchmark(title, size, query):
        return latency_trend(title, BENCHMARK, "Benchmark", size, query)

    layout = [
        # name, x, y, width, height, visualization
        ("benchmarks", 0, 0, 32, 18, latency_benchmarks()),
        ("runs", 32, 0, 16, 18, runs()),
        ("switch", 0, 18, 24, 14, by_benchmark("Context switch", 20, switch)),
        ("wake", 24, 18, 24, 14, by_benchmark("Wake up and switch", 20, wake)),
        ("objects", 0, 32, 24, 14, by_benchmark("Kernel objects", 30, f"{objects} and not {wake}")),
        ("threads", 24, 32, 24, 14, by_benchmark("Threads and heap", 20, threads)),
        ("platform", 0, 46, 16, 14, latency_trend("Platforms", "platform", "Platform", 30)),
        (
            "sched",
            16,
            46,
            16,
            14,
            latency_trend("Ready queue algorithms", "sched", "Ready queue", 10),
        ),
        (
            "recorded",
            32,
            46,
            16,
            14,
            recorded("Recorded benchmarks", "Benchmarks per run", MEDIAN),
        ),
    ]
    return [
        data_view(LATENCY, "Kernel latency", pattern, {BENCHMARK: BENCHMARK_SCRIPT}),
        dashboard(
            LATENCY,
            "Kernel latency",
            "Median of the kernel latency benchmarks in cycles. The table compares "
            "the latest run with the lowest median of the time range. A line of a "
            "chart is an average: select a platform and a ready queue algorithm "
            "to read the cycles of one build.",
            layout,
            [
                ("environment.run_branch", "Branch", branch),
                ("platform", "Platform"),
                ("sched", "Ready queue"),
                ("recording_suite", "Kernel object"),
                ("recording_metric", "Operation"),
            ],
        ),
    ]


THREAD_METRIC = "thread-metric"
# One value for each period that the console log of a run holds.
OPERATIONS = "recording_total_time_period"
# The last part of the scenario name and the title of the test.
THREAD_METRIC_TESTS = {
    "basic": "Basic processing",
    "cooperative": "Cooperative scheduling",
    "preemptive": "Preemptive scheduling",
    "interrupt": "Interrupt processing",
    "interrupt_preemption": "Interrupt preemption processing",
    "message": "Message processing",
    "synchronization": "Synchronization processing",
    "memory_allocation": "Memory allocation",
}


def thread_metric_tests():
    """Return a table of the tests, the ones that got slower first.

    The operations per period are the ones of the latest run. The lowest and
    the highest count are taken over the runs of the time range.
    """
    return table(
        "Tests",
        {
            "platform": terms("platform", "Platform", 30),
            "test": terms("test", "Test", 30),
            "operations": last_value(OPERATIONS, "Per period", "number"),
            "lowest": metric("min", OPERATIONS, "Lowest"),
            "highest": metric("max", OPERATIONS, "Highest"),
            # How far the latest run is below the best run of the time range.
            **formula(
                "below",
                "Below highest",
                f"1 - last_value({OPERATIONS}) / max({OPERATIONS})",
                [last_value(OPERATIONS, "", "number"), metric("max", OPERATIONS, "")],
                lambda latest, highest: function(
                    "subtract", 1, function("divide", latest, highest)
                ),
                PERCENT,
            ),
        },
        widths={"operations": 120, "lowest": 120, "highest": 120, "below": 150},
        sort="below",
    )


def thread_metric(pattern, branch):
    """Return the saved objects of the Thread-Metric dashboard."""
    layout = [
        # name, x, y, width, height, visualization
        ("tests", 0, 0, 32, 16, thread_metric_tests()),
        ("runs", 32, 0, 16, 16, runs()),
    ]
    # Three charts in a row, one for each test and a last one for the results.
    charts = [
        (
            test,
            trend(
                title,
                terms("platform", "Platform", 30),
                metric("average", OPERATIONS, "Operations per period"),
                f"test: {test}",
            ),
        )
        for test, title in THREAD_METRIC_TESTS.items()
    ]
    charts.append(("recorded", recorded("Recorded tests", "Tests per run", OPERATIONS)))
    for number, (name, visualization) in enumerate(charts):
        layout.append((name, number % 3 * 16, 16 + number // 3 * 13, 16, 13, visualization))

    return [
        data_view(THREAD_METRIC, "Thread-Metric", pattern),
        dashboard(
            THREAD_METRIC,
            "Thread-Metric",
            "Operations that each Thread-Metric test counts in a period of 30 "
            "seconds, more is better. The table compares the latest run with the "
            "highest count of the time range.",
            layout,
            [
                ("environment.run_branch", "Branch", branch),
                ("platform", "Platform"),
                ("test", "Test"),
            ],
        ),
    ]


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
        files={"file": ("dashboards.ndjson", saved_objects, "application/ndjson")},
        timeout=REQUEST_TIMEOUT,
    )
    if not response.ok:
        sys.exit(f"{server} refused the import: {response.status_code} {response.text}")
    result = response.json()
    if not result.get("success"):
        sys.exit(f"{server} did not import everything: {json.dumps(result.get('errors'))}")
    print(f"imported {result['successCount']} objects")
    for saved_object in result.get("successResults", []):
        if saved_object["type"] == "dashboard":
            print(f"{server}/app/dashboards#/view/{saved_object['id']}")


def main():
    parser = argparse.ArgumentParser(
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter,
        allow_abbrev=False,
    )
    parser.add_argument(
        "--kernel-latency-indices",
        metavar="PATTERN",
        default="zephyr-kernel-latency-*",
        help="indices with the results of kernel_latency (default: %(default)s)",
    )
    parser.add_argument(
        "--thread-metric-indices",
        metavar="PATTERN",
        default="zephyr-thread-metric-*",
        help="indices with the results of thread_metric (default: %(default)s)",
    )
    parser.add_argument(
        "--branch",
        default="main",
        help="branch selected when a dashboard opens (default: %(default)s)",
    )
    target = parser.add_mutually_exclusive_group(required=True)
    target.add_argument("-o", "--output", metavar="FILE", help="write the saved objects to FILE")
    target.add_argument(
        "--upload", action="store_true", help="import the saved objects into KIBANA_SERVER"
    )
    args = parser.parse_args()

    saved_objects = "".join(
        json.dumps(saved_object) + "\n"
        for saved_object in (
            latency(args.kernel_latency_indices, args.branch)
            + thread_metric(args.thread_metric_indices, args.branch)
        )
    )
    if args.upload:
        upload(saved_objects)
    else:
        with open(args.output, "w", encoding="utf-8") as f:
            f.write(saved_objects)


if __name__ == "__main__":
    main()
