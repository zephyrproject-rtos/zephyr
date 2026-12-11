# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

import os
import sys
from pathlib import Path

from junitparser import Failure, Skipped, TestCase, TestSuite

ZEPHYR_BASE = Path(__file__).resolve().parents[3]
os.environ['ZEPHYR_BASE'] = str(ZEPHYR_BASE)
sys.path.insert(0, str(ZEPHYR_BASE / 'scripts' / 'ci'))

import check_compliance  # noqa: E402


def _case(name, *results):
    case = TestCase(name, 'Guidelines')
    for res in results:
        case.append(res)
    return case


def test_write_summary(tmp_path):
    fmtd = check_compliance.FmtdFailure(
        'error', 'C99_COMMENTS', 'drivers/foo.c', line=3, desc='do not use | comments'
    )
    plain = Failure('Gitlint issues', 'failure')
    plain.text = '1: UC3 Commit title ```does``` not follow'
    warning = check_compliance.FmtdFailure('warning', 'License missing', 'drivers/foo.c', line=1)
    skipped = Skipped('skipped', 'skip')
    skipped.text = 'not needed'

    suite = TestSuite('Compliance')
    suite.add_testcase(_case('Checkpatch', fmtd))
    suite.add_testcase(_case('Gitlint', plain))
    suite.add_testcase(_case('LicenseAndCopyrightCheck', warning))
    suite.add_testcase(_case('Ruff'))
    suite.add_testcase(_case('Pylint', skipped))

    out = tmp_path / 'summary.md'
    check_compliance.write_summary(
        out,
        suite,
        {'Checkpatch': [fmtd], 'LicenseAndCopyrightCheck': [warning]},
        {'Checkpatch': 'https://example.com/checkpatch'},
    )
    text = out.read_text()

    assert '**2 check(s) failed.** 1 check(s) reported warnings.' in text
    assert '| :x: | Checkpatch | failed | 1 |' in text
    assert '| :warning: | LicenseAndCopyrightCheck | warning | 1 |' in text
    assert '| :white_check_mark: | Ruff | passed |  |' in text
    assert '| :fast_forward: | Pylint | skipped |  |' in text
    assert '| error | `drivers/foo.c:3` | **C99_COMMENTS**<br>do not use \\| comments |' in text
    assert 'https://example.com/checkpatch\n\n| Severity' in text
    # Formatted failures are not repeated as free-form text.
    assert 'File:drivers/foo.c' not in text
    assert '````text\n1: UC3 Commit title ```does``` not follow\n````' in text
    assert '<details open>\n<summary><b>Checkpatch</b>' in text
    assert '<details>\n<summary><b>LicenseAndCopyrightCheck</b>' in text
    # Failed checks come before warnings.
    assert text.index('<b>Gitlint</b>') < text.index('<b>LicenseAndCopyrightCheck</b>')


def test_write_summary_all_passed(tmp_path):
    suite = TestSuite('Compliance')
    suite.add_testcase(_case('Ruff'))

    out = tmp_path / 'summary.md'
    out.write_text('previous\n')
    check_compliance.write_summary(out, suite, {}, {})
    text = out.read_text()

    assert text.startswith('previous\n## Compliance checks')
    assert '**All checks passed.**' in text
    assert '<details' not in text


def test_write_summary_truncated(tmp_path, monkeypatch):
    monkeypatch.setattr(check_compliance, 'SUMMARY_MAX_CASE_BYTES', 1024)
    fmtd = [
        check_compliance.FmtdFailure('error', 'TRAILING_WHITESPACE', 'foo.c', line=n)
        for n in range(1, 101)
    ]
    plain = Failure('GitDiffCheck issues', 'failure')
    plain.text = 'foo.c: trailing whitespace.\n' * 100

    suite = TestSuite('Compliance')
    suite.add_testcase(_case('Checkpatch', *fmtd))
    suite.add_testcase(_case('GitDiffCheck', plain))

    out = tmp_path / 'summary.md'
    check_compliance.write_summary(out, suite, {'Checkpatch': fmtd}, {})
    text = out.read_text()

    assert 'more issue(s) left out, see the log of the job.' in text
    assert '[...truncated]\n```\n' in text
    # Every table row and code block is complete.
    assert text.count('```') % 2 == 0
    assert all(line.endswith('|') for line in text.splitlines() if line.startswith('| '))
    assert text.rstrip().endswith('</details>')
