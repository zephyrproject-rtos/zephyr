---
# Copyright 2026 NXP
# SPDX-License-Identifier: Apache-2.0

name: general-adc-analysis
description: Analyze CSV power-measurement reports produced by the general ADC power harness.
---

# General ADC CSV analysis

Use this skill when the user provides a path to one of the CSV files produced
by `general_powershield`. The path may identify the current, voltage, or power
CSV. Analyze all three sibling files in the same directory when they exist.

## Invocation

From the Zephyr repository, run:

```console
python scripts/pylib/power-twister-harness/general_adc_platform/.agent/skills/general-adc-analysis/analyze_power_csv.py <csv-path>
```

The command writes a Markdown report to standard output. Use `--output`
when a persistent report is requested:

```console
python .../analyze_power_csv.py <csv-path> --output <report.md>
```

The input path can be local or a mounted/copied sandbox artifact. Do not
assume that a remote SSH path is directly readable from Windows; copy the
artifact to a permitted temporary directory first.

## Analysis requirements

1. Resolve the supplied path and identify sibling files named with these
   suffixes:
   - `_current_data_*.csv`
   - `_voltage_data_*.csv`
   - `_power_data_*.csv`
2. Parse CSV headers and numeric values without changing the source files.
3. Report the file names, row counts, sample-index range, and detected rails.
4. For every measurement column, report minimum, maximum, mean, median,
   standard deviation, and the number of non-finite values.
5. Report the largest and smallest samples for each measurement column.
6. When current, voltage, and power files are available, compare power with
   `voltage_mV * current_mA / 1000` for matching rail names. Report the
   maximum absolute and relative error, while tolerating different column
   ordering.
7. Call out missing files, duplicate sample indices, non-contiguous indices,
   malformed rows, negative values, and inconsistent row counts. Negative
   readings are observations, not automatic failures.
8. Keep conclusions evidence-based. Do not claim that a board passed or
   failed solely from electrical values unless thresholds are supplied by the
   user.

The generated report should be concise and suitable for pasting into a test
result or pull-request comment. Preserve the units encoded in the CSV headers:
`mA`, `mV`, and `mW`.
