#!/usr/bin/env python3
# Copyright 2026 NXP
# SPDX-License-Identifier: Apache-2.0
"""Create a professional HTML report from general ADC CSV and handler.log files."""

from __future__ import annotations

import argparse
import csv
import html
import math
import re
import statistics
from pathlib import Path


def load_csv(path: Path) -> tuple[list[str], list[dict[str, float]]]:
    with path.open(newline="", encoding="utf-8-sig") as stream:
        reader = csv.DictReader(stream)
        if not reader.fieldnames:
            raise ValueError(f"{path}: missing CSV header")
        rows = []
        for number, raw in enumerate(reader, 2):
            try:
                rows.append({name: float(raw[name]) for name in reader.fieldnames})
            except (KeyError, TypeError, ValueError) as exc:
                raise ValueError(f"{path}: malformed row {number}: {exc}") from exc
        return reader.fieldnames, rows


def fmt(value: float) -> str:
    return f"{value:.6g}"


def metric(values: list[float]) -> dict[str, float | int]:
    finite = [v for v in values if math.isfinite(v)]
    if not finite:
        return {
            "min": math.nan,
            "max": math.nan,
            "mean": math.nan,
            "median": math.nan,
            "sd": math.nan,
            "nonfinite": len(values),
        }
    return {
        "min": min(finite),
        "max": max(finite),
        "mean": statistics.fmean(finite),
        "median": statistics.median(finite),
        "sd": statistics.stdev(finite) if len(finite) > 1 else 0.0,
        "nonfinite": len(values) - len(finite),
    }


def sibling_files(path: Path) -> dict[str, Path]:
    result: dict[str, Path] = {}
    for candidate in path.parent.glob("*.csv"):
        match = re.search(r"_(current|voltage|power)_data_", candidate.name.lower())
        if match:
            result.setdefault(match.group(1), candidate)
    return result


def parse_handler(path: Path) -> dict[str, object]:
    if not path.exists():
        return {"available": False, "tests": [], "residencies": [], "states": [], "summary": None}
    text = path.read_text(encoding="utf-8", errors="replace")
    tests = [
        {"name": name, "result": result, "duration": duration}
        for result, name, duration in re.findall(
            r"\s(PASS|FAIL|SKIP) - ([^\n]+?)(?: in ([0-9.]+) seconds)?\s*$", text, re.MULTILINE
        )
    ]
    residencies = [
        {"event": number, "seconds": float(seconds)}
        for number, seconds in enumerate(
            re.findall(r"PM sleep residency ([0-9.]+) seconds", text), 1
        )
    ]
    states = [
        {"state": int(state), "entry": int(entry), "exit": int(exit_)}
        for state, entry, exit_ in re.findall(
            r"PM state\[(\d+)\] entry counter (\d+)\nI: PM state\[\d+\] exit counter (\d+)", text
        )
    ]
    summary = re.search(r"SUITE (PASS|FAIL) - ([^\n]+)", text)
    return {
        "available": True,
        "tests": tests,
        "residencies": residencies,
        "states": states,
        "summary": summary.group(0) if summary else None,
    }


def svg_chart(series: dict[str, list[float]], width=900, height=260) -> str:
    all_values = [v for values in series.values() for v in values if math.isfinite(v)]
    count = max((len(v) for v in series.values()), default=0)
    if not all_values or count < 2:
        return '<p class="muted">Not enough finite samples for a trend chart.</p>'
    lo, hi = min(all_values), max(all_values)
    if hi == lo:
        hi = lo + 1
    colors = ["#2563eb", "#dc2626", "#059669", "#d97706"]
    lines = [
        f'<svg viewBox="0 0 {width} {height}" role="img" aria-label="measurement trend">',
        f'<line x1="45" y1="15" x2="45" y2="{height - 30}" stroke="#64748b"/>',
        f'<line x1="45" y1="{height - 30}" x2="{width - 10}" y2="{height - 30}" stroke="#64748b"/>',
    ]
    for n, (name, values) in enumerate(series.items()):
        points = []
        for i, value in enumerate(values):
            if math.isfinite(value):
                x = 45 + i * (width - 60) / max(count - 1, 1)
                y = height - 30 - (value - lo) * (height - 45) / (hi - lo)
                points.append(f"{x:.1f},{y:.1f}")
        color = colors[n % len(colors)]
        lines.append(
            f'<polyline points="{" ".join(points)}" fill="none" stroke="{color}" stroke-width="2"/>'
        )
        lines.append(f'<text x="{55 + n * 180}" y="15" fill="{color}">{html.escape(name)}</text>')
    lines.append(
        f'<text x="5" y="25" class="axis">{fmt(hi)}</text>'
        f'<text x="5" y="{height - 30}" class="axis">{fmt(lo)}</text></svg>'
    )
    return "".join(lines)


def analyze(path: Path) -> str:
    files = sibling_files(path)
    if not files:
        raise ValueError(f"No general ADC CSV files found beside {path}")
    handler_path = path.parent / "handler.log"
    data: dict[str, tuple[list[str], list[dict[str, float]]]] = {}
    errors = []
    for kind, csv_path in sorted(files.items()):
        try:
            data[kind] = load_csv(csv_path)
        except ValueError as exc:
            errors.append(str(exc))
    handler = parse_handler(handler_path)
    cards = []
    for kind, (_headers, rows) in data.items():
        cards.append(
            f'<div class="card"><b>{kind.title()}</b>'
            f'<strong>{len(rows)}</strong><span>samples</span></div>'
        )
    summary = handler.get("summary") or "No handler summary found"
    body = [
        "<!doctype html><html><head><meta charset=utf-8>",
        "<title>General ADC Power Report</title><style>",
        "<style>body{font:14px system-ui;margin:0;background:#f1f5f9;"
        "color:#172033}main{max-width:1200px;margin:auto;padding:28px}"
        "h1{margin-bottom:4px}.muted{color:#64748b}.grid{display:grid;"
        "grid-template-columns:repeat(auto-fit,minmax(150px,1fr));gap:12px}.card,"
        "section{background:white;border-radius:10px;padding:16px;"
        "box-shadow:0 1px 4px #cbd5e1}.card strong{display:block;font-size:25px;"
        "margin-top:8px}.pass{color:#15803d}.fail{color:#b91c1c}.chart{overflow:auto}"
        "table{border-collapse:collapse;width:100%;background:white}th,td{padding:8px;"
        "border-bottom:1px solid #e2e8f0;text-align:left}th{background:#e2e8f0}."
        "test-pass{color:#15803d}.test-fail{color:#b91c1c}svg{min-width:700px;"
        "height:260px}.axis{font-size:11px}</style></head><body><main>",
        f"<h1>General ADC Power Report</h1><p class=muted>{html.escape(str(path))}</p>",
        '<section><h2>Execution status: <span class="'
        + ('pass' if str(summary).startswith('SUITE PASS') else 'fail')
        + '">'
        + html.escape(str(summary))
        + '</span></h2>',
        "<p>Electrical measurements are mapped to the handler.log execution "
        "result; the handler result is the software test status.</p></section>",
        '<div class="grid">' + "".join(cards) + "</div>",
    ]
    if errors:
        body.append(
            "<section><h2>Data quality errors</h2><ul>"
            + "".join(f"<li>{html.escape(e)}</li>" for e in errors)
            + "</ul></section>"
        )
    for kind, (headers, rows) in data.items():
        series = {h: [r[h] for r in rows] for h in headers if h != "Sample_Index"}
        body += [
            f"<section><h2>{kind.title()} trend</h2>"
            f"<div class=chart>{svg_chart(series)}</div></section>",
            f"<section><h2>{kind.title()} statistics</h2><table><tr>"
            f"<th>Rail</th><th>Min</th><th>Max</th><th>Mean</th>"
            f"<th>Median</th><th>SD</th><th>Non-finite</th></tr>",
        ]
        for name, values in series.items():
            m = metric(values)
            body.append(
                "<tr>"
                + "".join(
                    f"<td>{html.escape(name) if i == 0 else value}</td>"
                    for i, value in enumerate(
                        [
                            name,
                            fmt(m['min']),
                            fmt(m['max']),
                            fmt(m['mean']),
                            fmt(m['median']),
                            fmt(m['sd']),
                            m['nonfinite'],
                        ]
                    )
                )
                + "</tr>"
            )
        body.append("</table></section>")
    tests = handler.get("tests", [])
    if tests:
        body.append(
            '<section><h2>Handler test mapping</h2><table><tr>'
            '<th>Test</th><th>Result</th><th>Duration (s)</th></tr>'
        )
        for test in tests:
            result = str(test["result"])
            body.append(
                f'<tr><td>{html.escape(str(test["name"]))}</td>'
                f'<td class="test-{result.lower()}">{result}</td>'
                f'<td>{html.escape(str(test["duration"] or ""))}</td></tr>'
            )
        body.append("</table></section>")
    residencies = handler.get("residencies", [])
    if residencies:
        body.append(
            "<section><h2>Power-management residency events</h2><table><tr>"
            "<th>Event</th><th>Seconds</th></tr>"
            + "".join(f"<tr><td>{x['event']}</td><td>{x['seconds']}</td></tr>" for x in residencies)
            + "</table></section>"
        )
    body.append("</main></body></html>")
    return "".join(body)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument("csv_path", type=Path)
    parser.add_argument("--output", type=Path, required=True, help="HTML report path")
    args = parser.parse_args()
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(analyze(args.csv_path), encoding="utf-8")
    print(args.output)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
