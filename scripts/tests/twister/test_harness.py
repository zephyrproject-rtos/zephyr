#!/usr/bin/env python3

# Copyright (c) 2023 Google LLC
# SPDX-License-Identifier: Apache-2.0

"""
This test file contains testsuites for the Harness classes of twister
"""
import logging as logger
import os
import re
import sys
import textwrap
import time
from unittest import mock

import pytest
from twisterlib.harness import (
    Bsim,
    Console,
    Gtest,
    Harness,
    HarnessImporter,
    Pytest,
    Robot,
    Script,
    Test,
)
from twisterlib.statuses import TwisterStatus
from twisterlib.testinstance import TestInstance
from twisterlib.testsuite import TestCase, TestSuite
from twisterlib.testsuitedata import HarnessConfig

GTEST_START_STATE = " RUN      "
GTEST_PASS_STATE = "       OK "
GTEST_SKIP_STATE = "  SKIPPED "
GTEST_DISABLED_STATE = " DISABLED "
GTEST_FAIL_STATE = "  FAILED  "
SAMPLE_GTEST_START = (
    "[00:00:00.000,000] [0m<inf> label:  [==========] Running all tests.[0m"
)
SAMPLE_GTEST_FMT = (
    "[00:00:00.000,000] [0m<inf> label:  [{state}] {suite}.{test} (0ms)[0m"
)
SAMPLE_GTEST_PARAMETRIZED_FMT = (
    "[00:00:00.000,000] [0m<inf> label:  [{state}] {suite}/{test}/{parametrized_idx}.{parametrized_test_name} (0ms)[0m"
        )
SAMPLE_GTEST_FMT_FAIL_WITH_PARAM = (
    "[00:00:00.000,000] [0m<inf> label:  "
    + "[{state}] {suite}.{test}, where GetParam() = 8-byte object <0B-00 00-00 00-9A 80-F7> (0 ms total)[0m"
)
SAMPLE_GTEST_PARAMETRIZED_FMT_FAIL_WITH_PARAM = (
    "[00:00:00.000,000] [0m<inf> label:  "
    + "[{state}] {suite}/{test}/{parametrized_idx}.{parametrized_test_name}, where GetParam() = 8-byte object <0B-00 00-00 00-9A 80-F7> (0 ms total)[0m"
)
SAMPLE_GTEST_END = (
    "[00:00:00.000,000] [0m<inf> label:  [==========] Done running all tests.[0m"
)
SAMPLE_GTEST_END_VARIANT = (
    "[00:00:00.000,000] [0m<inf> label:  [----------] Global test environment tear-down[0m"
)


def process_logs(harness, logs):
    for line in logs:
        harness.handle(line)


TEST_DATA_RECORDING = [
    ([""], ["^START:(?P<foo>.*):END"], [], None, None),
    (["START:bar:STOP"], ["^START:(?P<foo>.*):END"], [], None, None),
    (["START:bar:END"], ["^START:(?P<foo>.*):END"], [{"foo": "bar"}], None, None),
    (
        ["START:bar:baz:END"],
        ["^START:(?P<foo>.*):(?P<boo>.*):END"],
        [{"foo": "bar", "boo": "baz"}],
        None,
        None,
    ),
    (
        ["START:bar:END"],
        ["^(START:(?P<foo>[a-z]+):END)|(START:(?P<boo>[0-9]+):END)"],
        [{"foo": "bar", "boo": ""}],
        None,
        None,
    ),
    (
        ["START:bar:baz:END"],
        ["^START:(?P<foo>.*):baz:END", "^START:bar:(?P<boo>.*):END"],
        [{"foo": "bar"}, {"boo": "baz"}],
        None,
        None,
    ),
    (
        ["START:bar:END", "START:123:END"],
        ["^START:(?P<foo>[a-z]+):END", "^START:(?P<boo>[0-9]+):END"],
        [{"foo": "bar"}, {"boo": "123"}],
        None,
        None,
    ),
    (
        ["START:bar:END", "START:123:END"],
        ["^START:(?P<foo>[a-z]+):END", "^START:(?P<foo>[0-9]+):END"],
        [{"foo": "bar"}, {"foo": "123"}],
        None,
        None,
    ),
    (
        ["START:bar:END", "START:123:END"],
        ["^START:(?P<foo>[a-z]+):END", "^START:(?P<foo>[0-9]+):END"],
        [{"foo": ["bar", "123"]}],
        None,
        True,
    ),
    (
        ["START:bar:baz:END"],
        ["^START:(?P<foo>.*):baz:END", "^START:bar:(?P<boo>.*):END"],
        [{"foo": "bar", "boo": "baz"}],
        None,
        True,
    ),
    (
        ["START:bar:baz:END"],
        ["^START:(?P<foo>.*):baz:END", "^START:bar:(?P<foo>.*):END"],
        [{"foo": ["bar", "baz"]}],
        None,
        True,
    ),
    (
        ["START:bar:baz:END", "START:may:jun:END"],
        ["^START:(?P<foo>.*):(?P<boo>.*):END"],
        [{"foo": "bar", "boo": "baz"}, {"foo": "may", "boo": "jun"}],
        None,
        None,
    ),
    (["START:bar:END"], ["^START:(?P<foo>.*):END"], [{"foo": "bar"}], [], None),
    (["START:bar:END"], ["^START:(?P<foo>.*):END"], [{"foo": "bar"}], ["boo"], None),
    (
        ["START:bad_json:END"],
        ["^START:(?P<foo>.*):END"],
        [
            {
                "foo": {
                    "ERROR": {
                        "msg": "Expecting value: line 1 column 1 (char 0)",
                        "doc": "bad_json",
                    }
                }
            }
        ],
        ["foo"],
        None,
    ),
    (["START::END"], ["^START:(?P<foo>.*):END"], [{"foo": {}}], ["foo"], None),
    (
        ['START: {"one":1, "two":2} :END'],
        ["^START:(?P<foo>.*):END"],
        [{"foo": {"one": 1, "two": 2}}],
        ["foo"],
        None,
    ),
    (
        ['START: {"one":1, "two":2} :STOP:oops:END'],
        ["^START:(?P<foo>.*):STOP:(?P<boo>.*):END"],
        [{"foo": {"one": 1, "two": 2}, "boo": "oops"}],
        ["foo"],
        None,
    ),
    (
        ['START: {"one":1, "two":2} :STOP:{"oops":0}:END'],
        ["^START:(?P<foo>.*):STOP:(?P<boo>.*):END"],
        [{"foo": {"one": 1, "two": 2}, "boo": {"oops": 0}}],
        ["foo", "boo"],
        None,
    ),
    (
        ['START: {"one":1, "two":2} :STOP:{"oops":0}:END'],
        ["^START:(?P<foo>.*):STOP:.*:END",
         "^START:.*:STOP:(?P<boo>.*):END"
        ],
        [{"foo": {"one": 1, "two": 2}}, {"boo": {"oops": 0}}],
        ["foo", "boo"],
        None,
    ),
    (
        ['START: {"one":1, "two":2} :STOP:{"oops":0}:END'],
        ["^START:(?P<foo>.*):STOP:.*:END",
         "^START:.*:STOP:(?P<foo>.*):END"
        ],
        [{"foo": [{"one": 1, "two": 2}, {"oops": 0}]}],
        ["foo"],
        True,
    ),
]


@pytest.mark.parametrize(
    "lines, patterns, expected_records, as_json, merge",
    TEST_DATA_RECORDING,
    ids=[
        "empty",
        "no match",
        "match 1 field",
        "match 2 fields",
        "2 or-ed groups one miss",
        "one line, two patterns, match 2 fields -> 2 records",
        "two lines, two patterns -> 2 records",
        "two lines, two patterns same field -> 2 same records",
        "two lines, two patterns same field merge -> 1 records 2 values",
        "one line, two patterns, match 2 fields, merge -> 1 record",
        "one line, two patterns, match 1 field, merge -> 1 record list",
        "match 2 records",
        "as_json empty",
        "as_json no such field",
        "error parsing json",
        "empty json value",
        "simple json",
        "plain field and json field",
        "two json fields",
        "two json fields in two patterns -> 2 records",
        "two json fields in two patterns merge -> 1 records 2 items",
    ],
)
def test_harness_parse_record(lines, patterns, expected_records, as_json, merge):
    harness = Harness()
    harness.record = {"regex": patterns}
    harness.record_patterns = [re.compile(p) for p in patterns]

    harness.record_merge = merge
    harness.record_as_json = as_json
    if as_json is not None:
        harness.record["as_json"] = as_json

    assert not harness.recording

    for line in lines:
        harness.parse_record(line)

    assert harness.recording == expected_records


TEST_DATA_1 = [
    ("RunID: 12345", False, False, False, TwisterStatus.NONE, True),
    ("PROJECT EXECUTION SUCCESSFUL", False, False, False, TwisterStatus.PASS, False),
    ("PROJECT EXECUTION SUCCESSFUL", True, False, False, TwisterStatus.FAIL, False),
    ("PROJECT EXECUTION FAILED", False, False, False, TwisterStatus.FAIL, False),
    ("ZEPHYR FATAL ERROR", False, True, False, TwisterStatus.NONE, False),
    ("GCOV_COVERAGE_DUMP_START", None, None, True, TwisterStatus.NONE, False),
    ("GCOV_COVERAGE_DUMP_END", None, None, False, TwisterStatus.NONE, False),
]


@pytest.mark.parametrize(
    "line, fault, fail_on_fault, cap_cov, exp_stat, exp_id",
    TEST_DATA_1,
    ids=[
        "match id",
        "passed passed",
        "passed failed",
        "failed failed",
        "fail on fault",
        "GCOV START",
        "GCOV END",
    ],
)
def test_harness_process_test(line, fault, fail_on_fault, cap_cov, exp_stat, exp_id):
    # Arrange
    harness = Harness()
    harness.run_id = 12345
    harness.status = TwisterStatus.NONE
    harness.fault = fault
    harness.fail_on_fault = fail_on_fault
    mock.patch.object(Harness, "parse_record", return_value=None)

    # Act
    harness.process_test(line)

    # Assert
    assert harness.matched_run_id == exp_id
    assert harness.status == exp_stat
    assert harness.capture_coverage == cap_cov
    assert harness.recording == []


def test_harness_process_test_fault_is_logged_with_a_prefix():
    """A fault is emitted through the logging subsystem, so the marker is
    surrounded by a timestamp and a module name rather than being a line of
    its own."""
    harness = Harness()
    harness.status = TwisterStatus.NONE
    harness.fail_on_fault = True

    harness.process_test(
        "[00:00:02.130,000] <err> os: >>> ZEPHYR FATAL ERROR 0: CPU exception on CPU 0"
    )

    assert harness.fault


def test_harness_process_test_fault_after_run_passed():
    """A fault reported once the test has already announced success still
    fails the run."""
    harness = Harness()
    harness.status = TwisterStatus.NONE
    harness.fail_on_fault = True

    harness.process_test("PROJECT EXECUTION SUCCESSFUL")
    assert harness.status == TwisterStatus.PASS

    harness.process_test(
        "[00:00:02.130,000] <err> os: >>> ZEPHYR FATAL ERROR 0: CPU exception on CPU 0"
    )

    assert harness.fault
    assert harness.status == TwisterStatus.FAIL
    assert harness.reason == "Fault detected while running test"


def test_harness_process_test_fault_after_run_passed_ignored():
    """Tests that fault on purpose opt out with ignore_faults, and keep their
    PASS even when the fault comes last."""
    harness = Harness()
    harness.status = TwisterStatus.NONE
    harness.fail_on_fault = False

    harness.process_test("PROJECT EXECUTION SUCCESSFUL")
    harness.process_test(
        "[00:00:02.130,000] <err> os: >>> ZEPHYR FATAL ERROR 0: CPU exception on CPU 0"
    )

    assert not harness.fault
    assert harness.status == TwisterStatus.PASS


@pytest.mark.parametrize(
    'line',
    [
        'Fatal error was unexpected, aborting...',
        'fatal error was unexpected, aborting',
        'Assert failed was unexpected, aborting...',
    ],
    ids=['ztest fatal hook', 'custom lowercase hook', 'ztest assert hook']
)
def test_harness_process_test_unexpected_hook_fault_overrides_ignore_faults(line):
    """The Ztest error/assert hooks (and equivalent custom hooks) announce a
    fault the test did not expect. That is a crash even for ignore_faults
    tests, where the generic fatal-error banner is not acted upon."""
    harness = Harness()
    harness.status = TwisterStatus.NONE
    harness.fail_on_fault = False

    harness.process_test(line)

    assert harness.fault


def test_harness_process_test_expected_hook_fault_not_a_crash():
    """The hooks' expected-fault messages must not trip crash detection."""
    harness = Harness()
    harness.status = TwisterStatus.NONE
    harness.fail_on_fault = False

    harness.process_test('Caught system error -- reason 3 1')
    harness.process_test('Fatal error expected as part of test case.')
    harness.process_test('Assert error expected as part of test case.')

    assert not harness.fault


def test_robot_configure(tmp_path):
    # Arrange
    mock_platform = mock.Mock()
    mock_platform.name = "mock_platform"
    mock_platform.normalized_name = "mock_platform"

    mock_testsuite = mock.Mock(id="id", testcases=[])
    mock_testsuite.name = "mock_testsuite"
    mock_testsuite.harness_config = {}

    outdir = tmp_path / "gtest_out"
    outdir.mkdir()

    instance = TestInstance(
        testsuite=mock_testsuite, platform=mock_platform, toolchain='zephyr',  outdir=outdir
    )
    instance.testsuite.harness_config = {
        "robot_testsuite": "/path/to/robot/test",
        "robot_option": "test_option",
    }
    robot_harness = Robot()

    # Act
    robot_harness.configure(instance)

    # Assert
    assert robot_harness.instance == instance
    assert robot_harness.path == "/path/to/robot/test"
    assert robot_harness.option == "test_option"


def test_robot_handle(tmp_path):
    # Arrange
    mock_platform = mock.Mock()
    mock_platform.name = "mock_platform"
    mock_platform.normalized_name = "mock_platform"

    mock_testsuite = mock.Mock(id="id", testcases=[])
    mock_testsuite.name = "mock_testsuite"
    mock_testsuite.harness_config = {}

    outdir = tmp_path / "gtest_out"
    outdir.mkdir()

    instance = TestInstance(
        testsuite=mock_testsuite, platform=mock_platform, toolchain='zephyr', outdir=outdir
    )

    handler = Robot()
    handler.instance = instance
    handler.id = "test_case_1"

    line = "Test case passed"

    # Act
    handler.handle(line)
    tc = instance.get_case_or_create("test_case_1")

    # Assert
    assert instance.status == TwisterStatus.PASS
    assert tc.status == TwisterStatus.PASS


TEST_DATA_2 = [
    ("", 0, TwisterStatus.PASS),
    ("Robot test failure: sourcedir for mock_platform", 1, TwisterStatus.FAIL),
]


@pytest.mark.parametrize(
    "exp_out, returncode, expected_status", TEST_DATA_2, ids=["passed", "failed"]
)
def test_robot_run_robot_test(tmp_path, caplog, exp_out, returncode, expected_status):
    # Arrange
    command = ["command"]

    handler = mock.Mock()
    handler.sourcedir = "sourcedir"
    handler.log = "handler.log"

    path = "path"
    option = "option"

    mock_platform = mock.Mock()
    mock_platform.name = "mock_platform"
    mock_platform.normalized_name = "mock_platform"

    mock_testsuite = mock.Mock(id="id", testcases=[mock.Mock()])
    mock_testsuite.name = "mock_testsuite"
    mock_testsuite.harness_config = {}

    outdir = tmp_path / "gtest_out"
    outdir.mkdir()

    instance = TestInstance(
        testsuite=mock_testsuite, platform=mock_platform, toolchain='zephyr', outdir=outdir
    )
    instance.build_dir = "build_dir"

    open_mock = mock.mock_open()

    robot = Robot()
    robot.path = path
    robot.option = option
    robot.instance = instance
    proc_mock = mock.Mock(
        returncode=returncode,
        communicate=mock.Mock(return_value=(b"output", None)),
    )
    proc_mock.__enter__ = mock.Mock(return_value=proc_mock)
    proc_mock.__exit__ = mock.Mock()
    popen_mock = mock.Mock(return_value=proc_mock)

    # Act
    with mock.patch("subprocess.Popen", popen_mock) as mock.mock_popen, mock.patch(
        "builtins.open", open_mock
    ):
        robot.run_robot_test(command, handler)

    # Assert
    assert instance.status == expected_status
    open_mock().write.assert_called_once_with("output")
    assert exp_out in caplog.text


TEST_DATA_3 = [
    ("one_line", None),
    ("multi_line", 2),
]


@pytest.mark.parametrize(
    "type, num_patterns", TEST_DATA_3, ids=["one line", "multi line"]
)
def test_console_configure(tmp_path, type, num_patterns):
    # Arrange
    mock_platform = mock.Mock()
    mock_platform.name = "mock_platform"
    mock_platform.normalized_name = "mock_platform"

    mock_testsuite = mock.Mock(id="id", testcases=[])
    mock_testsuite.name = "mock_testsuite"
    mock_testsuite.harness_config = {}

    outdir = tmp_path / "gtest_out"
    outdir.mkdir()

    instance = TestInstance(
        testsuite=mock_testsuite, platform=mock_platform, toolchain='zephyr', outdir=outdir
    )
    instance.testsuite.harness_config = {
        "type": type,
        "regex": ["pattern1", "pattern2"],
    }
    console = Console()

    # Act
    console.configure(instance)

    # Assert
    if num_patterns == 2:
        assert len(console.patterns) == num_patterns
        assert [pattern.pattern for pattern in console.patterns] == [
            "pattern1",
            "pattern2",
        ]
    else:
        assert console.pattern.pattern == "pattern1"


TEST_DATA_4 = [
    ("one_line", True, TwisterStatus.PASS, "line", False, False),
    ("multi_line", True, TwisterStatus.PASS, "line", False, False),
    ("multi_line", False, TwisterStatus.PASS, "line", False, False),
    ("invalid_type", False, TwisterStatus.NONE, "line", False, False),
    ("invalid_type", False, TwisterStatus.NONE, "ERROR", True, False),
    ("invalid_type", False, TwisterStatus.NONE, "COVERAGE_START", False, True),
    ("invalid_type", False, TwisterStatus.NONE, "COVERAGE_END", False, False),
]


@pytest.mark.parametrize(
    "line_type, ordered_val, exp_state, line, exp_fault, exp_capture",
    TEST_DATA_4,
    ids=[
        "one line",
        "multi line ordered",
        "multi line not ordered",
        "logger error",
        "fail on fault",
        "GCOV START",
        "GCOV END",
    ],
)
def test_console_handle(
    tmp_path, line_type, ordered_val, exp_state, line, exp_fault, exp_capture
):
    mock_platform = mock.Mock()
    mock_platform.name = "mock_platform"
    mock_platform.normalized_name = "mock_platform"

    mock_testsuite = mock.Mock(id="id", testcases=[])
    mock_testsuite.name = "mock_testsuite"
    mock_testsuite.harness_config = {}

    outdir = tmp_path / "gtest_out"
    outdir.mkdir()

    instance = TestInstance(
        testsuite=mock_testsuite, platform=mock_platform, toolchain='zephyr', outdir=outdir
    )

    console = Console()
    console.instance = instance
    console.type = line_type
    console.patterns = [re.compile("pattern1"), re.compile("pattern2")]
    console.pattern = re.compile("pattern")
    console.patterns_expected = 0
    console.status = TwisterStatus.NONE
    console.fail_on_fault = True
    console.FAULT = "ERROR"
    console.GCOV_START = "COVERAGE_START"
    console.GCOV_END = "COVERAGE_END"
    console.record = {"regex": "RESULT: (.*)"}
    console.fieldnames = []
    console.recording = []
    console.regex = ["regex1", "regex2"]
    console.id = "test_case_1"

    instance.get_case_or_create("test_case_1")
    instance.testsuite.id = "test_suite_1"

    console.next_pattern = 0
    console.ordered = ordered_val
    line = line
    console.handle(line)

    line1 = "pattern1"
    line2 = "pattern2"
    console.handle(line1)
    console.handle(line2)
    assert console.status == exp_state
    with pytest.raises(Exception):
        console.handle(line)
        assert logger.error.called
    assert console.fault == exp_fault
    assert console.capture_coverage == exp_capture


def test_pytest__generate_parameters_for_hardware(tmp_path):
    # Arrange
    mock_platform = mock.Mock()
    mock_platform.name = "mock_platform"
    mock_platform.normalized_name = "mock_platform"

    mock_testsuite = mock.Mock(id="id", testcases=[])
    mock_testsuite.name = "mock_testsuite"
    mock_testsuite.harness_config = {}

    outdir = tmp_path / "gtest_out"
    outdir.mkdir()

    instance = TestInstance(
        testsuite=mock_testsuite, platform=mock_platform, toolchain='zephyr', outdir=outdir
    )

    handler = mock.Mock()
    handler.instance = instance
    options = handler.options
    options.west_flash = "args"
    options.flash_command = "flash_command"

    pytest_test = Pytest()
    pytest_test.configure(instance)

    # Act
    pytest_test._generate_parameters_for_hardware(handler)

    # Assert
    assert pytest_test.pytest_params.west_flash_extra_args == "args"
    assert pytest_test.pytest_params.flash_command == "flash_command"


def test_pytest_get_run_env():
    pytest_test = Pytest()

    # Act
    with mock.patch("twisterlib.harness.PYTEST_PLUGIN_INSTALLED", False):
        env = pytest_test._get_run_env()

    # Assert
    assert "pytest-twister-harness" in env["PYTHONPATH"]


def test_pytest_run(tmp_path, caplog):
    # Arrange
    timeout = 10
    cmd = ["command"]
    exp_out = "Support for handler handler_type not implemented yet"

    harness = Pytest()
    harness = mock.create_autospec(harness)

    mock.patch.object(Pytest, "generate_command", return_value=cmd)
    mock.patch.object(Pytest, "run_command")

    mock_platform = mock.Mock()
    mock_platform.name = "mock_platform"
    mock_platform.normalized_name = "mock_platform"

    mock_testsuite = mock.Mock(
        id="id", testcases=[], source_dir="source_dir", harness_config=HarnessConfig()
    )
    mock_testsuite.name = "mock_testsuite"

    handler = mock.Mock(options=mock.Mock(verbose=0), type_str="handler_type")

    outdir = tmp_path / "gtest_out"
    outdir.mkdir()

    instance = TestInstance(
        testsuite=mock_testsuite, platform=mock_platform, toolchain='zephyr', outdir=outdir
    )
    instance.handler = handler

    test_obj = Pytest()
    test_obj.configure(instance)

    # Act
    test_obj.run(timeout)
    # Assert
    assert test_obj.status == TwisterStatus.FAIL
    assert exp_out in caplog.text



class FakeTestInstance:

    def __init__(self):
        self.testcases = []
        self.reason = ""

    def add_testcase(self, name):
        tc = TestCase(name)
        self.testcases.append(tc)
        return tc


def get_test_case_by_name(testcases, name):
    for tc in testcases:
        if tc.name == name:
            return tc


@pytest.fixture
def pytest_harness():
    py_harness = Pytest()
    py_harness.id = "tests.test_foobar"
    py_harness.instance = FakeTestInstance()
    return py_harness


EXAMPLE_TESTS = textwrap.dedent("""\
    import pytest

    @pytest.fixture
    def raise_exception():
        raise Exception("Something went wrong")

    def test_pass():
        assert 1

    def test_fail():
        assert 0, "Not True"

    def test_error(raise_exception):
        assert 1

    @pytest.mark.skip("WIP")
    def test_skip():
        assert 1
""")


def test_if_pytest_harness_parses_report_with_all_kinds_of_statuses(tmp_path, testdir, pytest_harness):
    # Create JunitXml report
    report_xml = tmp_path / "results.xml"
    testdir.makepyfile(EXAMPLE_TESTS)
    testdir.runpytest("--junitxml", str(report_xml))

    pytest_harness._parse_report_file(report_xml)

    assert pytest_harness.status == "failed"
    assert pytest_harness.instance.reason == "1/4 pytest scenario(s) failed"
    assert len(pytest_harness.instance.testcases) == 4
    assert {tc.name for tc in pytest_harness.instance.testcases} == {
        "tests.test_foobar.test_pass",
        "tests.test_foobar.test_fail",
        "tests.test_foobar.test_error",
        "tests.test_foobar.test_skip"
    }

    passed_tc = get_test_case_by_name(pytest_harness.instance.testcases, "tests.test_foobar.test_pass")
    assert passed_tc.status == "passed"
    assert passed_tc.reason is None
    assert passed_tc.output == ""
    assert isinstance(passed_tc.duration, float)

    failed_tc = get_test_case_by_name(pytest_harness.instance.testcases, "tests.test_foobar.test_fail")
    assert failed_tc.status == "failed"
    assert failed_tc.reason == "AssertionError: Not True\nassert 0"
    assert failed_tc.output != ""
    assert isinstance(failed_tc.duration, float)

    error_tc = get_test_case_by_name(pytest_harness.instance.testcases, "tests.test_foobar.test_error")
    assert error_tc.status == "error"
    assert error_tc.reason == 'failed on setup with "Exception: Something went wrong"'
    assert error_tc.output != ""
    assert isinstance(error_tc.duration, float)

    skipped_tc = get_test_case_by_name(pytest_harness.instance.testcases, "tests.test_foobar.test_skip")
    assert skipped_tc.status == "skipped"
    assert skipped_tc.reason == 'WIP'
    assert skipped_tc.output != ""
    assert isinstance(skipped_tc.duration, float)


def test_if_pytest_harness_parses_report_with_passed_and_skipped_tests(tmp_path, testdir, pytest_harness):
    # Create JunitXml report
    report_xml = tmp_path / "results.xml"
    testdir.makepyfile(EXAMPLE_TESTS)
    testdir.runpytest("-k", "(test_pass or test_skip)", "--junitxml", str(report_xml))

    pytest_harness._parse_report_file(report_xml)

    assert pytest_harness.status == "passed"
    assert pytest_harness.instance.reason == ""
    assert len(pytest_harness.instance.testcases) == 2
    assert {tc.name for tc in pytest_harness.instance.testcases} == {
        "tests.test_foobar.test_pass",
        "tests.test_foobar.test_skip"
    }


def test_if_pytest_harness_parses_report_with_passed_and_error_tests(tmp_path, testdir, pytest_harness):
    # Create JunitXml report
    report_xml = tmp_path / "results.xml"
    testdir.makepyfile(EXAMPLE_TESTS)
    testdir.runpytest("-k", "(test_pass or test_error)", "--junitxml", str(report_xml))

    pytest_harness._parse_report_file(report_xml)

    assert pytest_harness.status == "error"
    assert pytest_harness.instance.reason == "Error during pytest execution"
    assert len(pytest_harness.instance.testcases) == 2
    assert {tc.name for tc in pytest_harness.instance.testcases} == {
        "tests.test_foobar.test_pass",
        "tests.test_foobar.test_error"
    }

def test_if_pytest_harness_parses_report_with_skipped_tests_only(tmp_path, testdir, pytest_harness):
    # Create JunitXml report
    report_xml = tmp_path / "results.xml"
    testdir.makepyfile(EXAMPLE_TESTS)
    testdir.runpytest("-k", "test_skip", "--junitxml", str(report_xml))

    pytest_harness._parse_report_file(report_xml)

    assert pytest_harness.status == "skipped"
    assert pytest_harness.instance.reason == ""
    assert len(pytest_harness.instance.testcases) == 1
    assert {tc.name for tc in pytest_harness.instance.testcases} == {
        "tests.test_foobar.test_skip"
    }


TEST_DATA_6 = [(None), ("Test")]


@pytest.mark.parametrize("name", TEST_DATA_6, ids=["no name", "provided name"])
def test_get_harness(name):
    # Arrange
    harnessimporter = HarnessImporter()
    harness_name = name

    # Act
    harness_class = harnessimporter.get_harness(harness_name)

    # Assert
    assert isinstance(harness_class, Test)


TEST_DATA_7 = [
    (
        True,
        "",
        "Running TESTSUITE suite_name",
        ["suite_name"],
        { 'suite_name': { 'count': 1, 'repeat': 0 } },
        {},
        TwisterStatus.NONE,
        True,
        TwisterStatus.NONE,
    ),
    (
        True,
        "TC_START: Ztest case 'testcase' is not known in {} running suite(s)",
        "START - test_testcase",
        [],
        {},
        { 'dummy.test_id.testcase': { 'count': 1 } },
        TwisterStatus.STARTED,
        True,
        TwisterStatus.NONE
    ),
    (
        True,
        "TC_END: Ztest case 'example' is not known in {} running suite(s)",
        "PASS - test_example in 0 seconds",
        [],
        {},
        {},
        TwisterStatus.PASS,
        True,
        TwisterStatus.NONE,
    ),
    (
        True,
        "TC_END: Ztest case 'example' is not known in {} running suite(s)",
        "SKIP - test_example in 0 seconds",
        [],
        {},
        {},
        TwisterStatus.SKIP,
        True,
        TwisterStatus.NONE,
    ),
    (
        True,
        "TC_END: Ztest case 'example' is not known in {} running suite(s)",
        "FAIL - test_example in 0 seconds",
        [],
        {},
        {},
        TwisterStatus.FAIL,
        True,
        TwisterStatus.NONE,
    ),
    (
        True,
        "dummy.test_id is not a Ztest, status:passed",
        "START - test_testcase",
        [],
        {},
        { 'dummy.test_id.testcase': { 'count': 1 } },
        TwisterStatus.PASS,
        False,
        TwisterStatus.PASS,
    ),
    (
        False,
        "dummy.test_id is not a Ztest, status:passed",
        "START - test_testcase",
        [],
        {},
        { 'dummy.test_id.testcase': { 'count': 1 } },
        TwisterStatus.PASS,
        False,
        TwisterStatus.PASS,
    ),
    (
        True,
        "dummy.test_id is not a Ztest, status:failed",
        "START - test_testcase",
        [],
        {},
        { 'dummy.test_id.testcase': { 'count': 1 } },
        TwisterStatus.FAIL,
        False,
        TwisterStatus.FAIL,
    ),
]


@pytest.mark.parametrize(
    "detailed_id, exp_out, line, exp_suite_name, exp_started_suites, exp_started_cases, exp_status, ztest, state",
    TEST_DATA_7,
    ids=["testsuite", "testcase", "pass", "skip", "failed", "ztest pass", "ztest pass short id", "ztest fail"],
)
def test_test_handle(
    tmp_path, caplog, detailed_id, exp_out, line,
    exp_suite_name, exp_started_suites, exp_started_cases,
    exp_status, ztest, state
):
    # Arrange
    line = line
    mock_platform = mock.Mock()
    mock_platform.name = "mock_platform"
    mock_platform.normalized_name = "mock_platform"

    mock_testsuite = mock.Mock(id="dummy.test_id", testcases=[])
    mock_testsuite.name = "dummy_suite/dummy.test_id"
    mock_testsuite.harness_config = {}
    mock_testsuite.ztest_suite_names = []
    mock_testsuite.detailed_test_id = detailed_id
    mock_testsuite.source_dir_rel = "dummy_suite"
    mock_testsuite.compose_case_name.return_value = TestSuite.compose_case_name(mock_testsuite, "testcase")

    outdir = tmp_path / "ztest_out"
    with mock.patch('twisterlib.testsuite.TestSuite.get_unique', return_value="dummy_suite"):
        instance = TestInstance(
            testsuite=mock_testsuite, platform=mock_platform, toolchain='zephyr', outdir=outdir
        )
    instance.handler = mock.Mock(options=mock.Mock(verbose=0), type_str="handler_type")

    test_obj = Test()
    test_obj.configure(instance)
    test_obj.id = "dummy.test_id"
    test_obj.ztest = ztest
    test_obj.status = state
    test_obj.started_cases = {}

    # Act
    test_obj.handle(line)

    # Assert
    assert test_obj.detected_suite_names == exp_suite_name
    assert test_obj.started_suites == exp_started_suites
    assert test_obj.started_cases == exp_started_cases

    assert exp_out in caplog.text
    if not "Running" in line and exp_out == "":
        assert test_obj.instance.testcases[0].status == exp_status
    if "ztest" in exp_out:
        assert test_obj.instance.testcases[1].status == exp_status


@pytest.fixture
def stale_state_ztest(tmp_path):
    """A configured Ztest harness carrying stale state from a previous image."""
    mock_platform = mock.Mock()
    mock_platform.name = "mock_platform"
    mock_platform.normalized_name = "mock_platform"

    mock_testsuite = mock.Mock(id="dummy.test_id", testcases=[])
    mock_testsuite.name = "dummy_suite/dummy.test_id"
    mock_testsuite.harness_config = {}
    mock_testsuite.ztest_suite_names = []
    mock_testsuite.detailed_test_id = True
    mock_testsuite.source_dir_rel = "dummy_suite"
    mock_testsuite.compose_case_name.return_value = "dummy.test_id.testcase"

    outdir = tmp_path / "ztest_out"
    with mock.patch('twisterlib.testsuite.TestSuite.get_unique', return_value="dummy_suite"):
        instance = TestInstance(
            testsuite=mock_testsuite, platform=mock_platform, toolchain='zephyr', outdir=outdir
        )
    instance.handler = mock.Mock(options=mock.Mock(verbose=0), type_str="handler_type")

    test_obj = Test()
    test_obj.configure(instance)
    test_obj.id = "dummy.test_id"
    test_obj.expect_reboot = False

    phantom = instance.get_case_or_create("dummy.test_id.testcase")
    phantom.status = TwisterStatus.STARTED
    test_obj.ztest = True
    test_obj.started_suites = {'suite_name': {'count': 1, 'repeat': 0}}
    test_obj.started_cases = {'dummy.test_id.testcase': {'count': 1}}
    test_obj.detected_suite_names = ['suite_name']

    return test_obj, phantom


def test_test_handle_duplicate_suite_marker_resets_stale_state(stale_state_ztest):
    """A suite that starts again while still running means the image restarted,
    so the pending state from before it is stale and must be discarded. Ztest
    always emits this marker, unlike the optional boot banner."""
    test_obj, phantom = stale_state_ztest

    test_obj.handle("Running TESTSUITE suite_name")

    assert test_obj.started_suites == {'suite_name': {'count': 1, 'repeat': 0}}
    assert test_obj.started_cases == {}
    assert phantom.status == TwisterStatus.NONE


def test_test_handle_duplicate_case_marker_resets_stale_state(stale_state_ztest):
    """The same applies to a test case that starts again while still running."""
    test_obj, phantom = stale_state_ztest

    test_obj.handle("START - test_testcase")

    assert test_obj.started_suites == {}
    assert test_obj.started_cases == {'dummy.test_id.testcase': {'count': 1}}
    # handle() re-marks the case as started for the run that is now beginning.
    assert phantom.status == TwisterStatus.STARTED


def test_test_handle_runid_start_marker_resets_stale_state(stale_state_ztest):
    """The RunID start marker (TC_PRINT_RUNID_START), printed at the start of
    every run, covers a restart that never re-emits a pending marker, e.g. when
    the interrupted run had only partially printed one. Unlike the boot banner
    it is test output, not an application artifact."""
    test_obj, phantom = stale_state_ztest

    test_obj.handle("RunID started: deadbeefcafe1234")

    assert test_obj.started_suites == {}
    assert test_obj.started_cases == {}
    assert test_obj.detected_suite_names == []
    assert test_obj.ztest is False
    assert phantom.status == TwisterStatus.NONE


@pytest.mark.parametrize(
    "line",
    ["Running TESTSUITE suite_name", "START - test_testcase",
     "RunID started: deadbeefcafe1234"],
    ids=["suite_marker", "case_marker", "runid_start"],
)
def test_test_handle_expect_reboot_keeps_state(stale_state_ztest, line):
    """A suite that legitimately reboots must keep its pending state."""
    test_obj, phantom = stale_state_ztest
    test_obj.expect_reboot = True

    test_obj.handle(line)

    assert test_obj.started_suites['suite_name']['count'] >= 1
    assert phantom.status == TwisterStatus.STARTED


def test_test_handle_repeated_suite_is_not_stale(stale_state_ztest):
    """A suite that ends before starting again is a legitimate repeat, not a
    restart, and must not have its state discarded."""
    test_obj, _ = stale_state_ztest
    test_obj.started_suites = {}
    test_obj.started_cases = {}
    test_obj.detected_suite_names = []

    test_obj.handle("Running TESTSUITE suite_name")
    test_obj.handle("TESTSUITE suite_name succeeded")
    test_obj.handle("Running TESTSUITE suite_name")

    assert test_obj.started_suites == {'suite_name': {'count': 1, 'repeat': 1}}
    assert test_obj.detected_suite_names == ['suite_name']
    assert test_obj.ztest is True


@pytest.fixture
def gtest(tmp_path):
    mock_platform = mock.Mock()
    mock_platform.name = "mock_platform"
    mock_platform.normalized_name = "mock_platform"
    mock_testsuite = mock.Mock()
    mock_testsuite.name = "mock_testsuite"
    mock_testsuite.detailed_test_id = True
    mock_testsuite.id = "id"
    mock_testsuite.testcases = []
    mock_testsuite.harness_config = {}
    outdir = tmp_path / "gtest_out"
    outdir.mkdir()

    instance = TestInstance(
        testsuite=mock_testsuite, platform=mock_platform, toolchain='zephyr', outdir=outdir
    )

    harness = Gtest()
    harness.configure(instance)
    return harness


def test_gtest_start_test_no_suites_detected(gtest):
    process_logs(gtest, [SAMPLE_GTEST_START])
    assert len(gtest.detected_suite_names) == 0
    assert gtest.status == TwisterStatus.NONE

def test_gtest_start_test(gtest):
    process_logs(
        gtest,
        [
            SAMPLE_GTEST_START,
            SAMPLE_GTEST_FMT.format(
                state=GTEST_START_STATE, suite="suite_name", test="test_name"
            ),
        ],
    )
    assert gtest.status == TwisterStatus.NONE
    assert len(gtest.detected_suite_names) == 1
    assert gtest.detected_suite_names[0] == "suite_name"
    assert gtest.instance.get_case_by_name("id.suite_name.test_name") is not None
    assert (
        gtest.instance.get_case_by_name("id.suite_name.test_name").status
        == TwisterStatus.STARTED
    )

def test_gtest_parametrized_start_test(gtest):
    process_logs(
        gtest,
        [
            SAMPLE_GTEST_START,
            SAMPLE_GTEST_PARAMETRIZED_FMT.format(
                state=GTEST_START_STATE, suite="suite_name", test="test_name",
                parametrized_idx=0,
                parametrized_test_name="parametrized_test_name",
            ),
        ],
    )
    assert gtest.status == TwisterStatus.NONE
    assert len(gtest.detected_suite_names) == 1
    assert gtest.detected_suite_names[0] == "suite_name"
    assert gtest.instance.get_case_by_name("id.suite_name.test_name.0.parametrized_test_name") is not None
    assert (
        gtest.instance.get_case_by_name("id.suite_name.test_name.0.parametrized_test_name").status
        == TwisterStatus.STARTED
    )


def test_gtest_pass(gtest):
    process_logs(
        gtest,
        [
            SAMPLE_GTEST_START,
            SAMPLE_GTEST_FMT.format(
                state=GTEST_START_STATE, suite="suite_name", test="test_name"
            ),
            SAMPLE_GTEST_FMT.format(
                state=GTEST_PASS_STATE, suite="suite_name", test="test_name"
            ),
        ],
    )
    assert gtest.status == TwisterStatus.NONE
    assert len(gtest.detected_suite_names) == 1
    assert gtest.detected_suite_names[0] == "suite_name"
    assert (
        gtest.instance.get_case_by_name("id.suite_name.test_name") != TwisterStatus.NONE
    )
    assert (
        gtest.instance.get_case_by_name("id.suite_name.test_name").status
        == TwisterStatus.PASS
    )


def test_gtest_parametrized_pass(gtest):
    process_logs(
        gtest,
        [
            SAMPLE_GTEST_START,
            SAMPLE_GTEST_PARAMETRIZED_FMT.format(
                state=GTEST_START_STATE, suite="suite_name", test="test_name",
                parametrized_idx=0,
                parametrized_test_name="parametrized_test_name",
            ),
            SAMPLE_GTEST_PARAMETRIZED_FMT.format(
                state=GTEST_PASS_STATE, suite="suite_name", test="test_name",
                parametrized_idx=0,
                parametrized_test_name="parametrized_test_name",
            ),
        ],
    )
    assert gtest.status == TwisterStatus.NONE
    assert len(gtest.detected_suite_names) == 1
    assert gtest.detected_suite_names[0] == "suite_name"
    assert (
        gtest.instance.get_case_by_name("id.suite_name.test_name.0.parametrized_test_name") != TwisterStatus.NONE
    )
    assert (
        gtest.instance.get_case_by_name("id.suite_name.test_name.0.parametrized_test_name").status
        == TwisterStatus.PASS
    )


def test_gtest_failed(gtest):
    process_logs(
        gtest,
        [
            SAMPLE_GTEST_START,
            SAMPLE_GTEST_FMT.format(
                state=GTEST_START_STATE, suite="suite_name", test="test_name"
            ),
            SAMPLE_GTEST_FMT.format(
                state=GTEST_FAIL_STATE, suite="suite_name", test="test_name"
            ),
        ],
    )
    assert gtest.status == TwisterStatus.NONE
    assert len(gtest.detected_suite_names) == 1
    assert gtest.detected_suite_names[0] == "suite_name"
    assert (
        gtest.instance.get_case_by_name("id.suite_name.test_name") != TwisterStatus.NONE
    )
    assert (
        gtest.instance.get_case_by_name("id.suite_name.test_name").status
        == TwisterStatus.FAIL
    )
    assert gtest.reason == "Gtest failure - failed test id.suite_name.test_name"

def test_gtest_parametrized_failed(gtest):
    process_logs(
        gtest,
        [
            SAMPLE_GTEST_START,
            SAMPLE_GTEST_PARAMETRIZED_FMT.format(
                state=GTEST_START_STATE, suite="suite_name", test="test_name",
                parametrized_idx=0,
                parametrized_test_name="parametrized_test_name"
            ),
            SAMPLE_GTEST_PARAMETRIZED_FMT.format(
                state=GTEST_FAIL_STATE, suite="suite_name", test="test_name",
                parametrized_idx=0,
                parametrized_test_name="parametrized_test_name",
            ),
        ],
    )
    assert gtest.status == TwisterStatus.NONE
    assert len(gtest.detected_suite_names) == 1
    assert gtest.detected_suite_names[0] == "suite_name"
    assert (
        gtest.instance.get_case_by_name("id.suite_name.test_name.0.parametrized_test_name") != TwisterStatus.NONE
    )
    assert (
        gtest.instance.get_case_by_name("id.suite_name.test_name.0.parametrized_test_name").status
        == TwisterStatus.FAIL
    )
    assert gtest.reason == "Gtest failure - failed test id.suite_name.test_name.0.parametrized_test_name"


def test_gtest_skipped(gtest):
    process_logs(
        gtest,
        [
            SAMPLE_GTEST_START,
            SAMPLE_GTEST_FMT.format(
                state=GTEST_START_STATE, suite="suite_name", test="test_name"
            ),
            SAMPLE_GTEST_FMT.format(
                state=GTEST_SKIP_STATE, suite="suite_name", test="test_name"
            ),
        ],
    )
    assert gtest.status == TwisterStatus.NONE
    assert len(gtest.detected_suite_names) == 1
    assert gtest.detected_suite_names[0] == "suite_name"
    assert (
        gtest.instance.get_case_by_name("id.suite_name.test_name") != TwisterStatus.NONE
    )
    assert (
        gtest.instance.get_case_by_name("id.suite_name.test_name").status
        == TwisterStatus.SKIP
    )


def test_gtest_parametrized_skipped(gtest):
    process_logs(
        gtest,
        [
            SAMPLE_GTEST_START,
            SAMPLE_GTEST_PARAMETRIZED_FMT.format(
                state=GTEST_START_STATE, suite="suite_name", test="test_name",
                parametrized_idx=0,
                parametrized_test_name="parametrized_test_name",
            ),
            SAMPLE_GTEST_PARAMETRIZED_FMT.format(
                state=GTEST_SKIP_STATE, suite="suite_name", test="test_name",
                parametrized_idx=0,
                parametrized_test_name="parametrized_test_name",
            ),
        ],
    )
    assert gtest.status == TwisterStatus.NONE
    assert len(gtest.detected_suite_names) == 1
    assert gtest.detected_suite_names[0] == "suite_name"
    assert (
        gtest.instance.get_case_by_name("id.suite_name.test_name.0.parametrized_test_name") != TwisterStatus.NONE
    )
    assert (
        gtest.instance.get_case_by_name("id.suite_name.test_name.0.parametrized_test_name").status
        == TwisterStatus.SKIP
    )


def test_gtest_all_pass(gtest):
    process_logs(
        gtest,
        [
            SAMPLE_GTEST_START,
            SAMPLE_GTEST_FMT.format(
                state=GTEST_START_STATE, suite="suite_name", test="test_name"
            ),
            SAMPLE_GTEST_FMT.format(
                state=GTEST_PASS_STATE, suite="suite_name", test="test_name"
            ),
            SAMPLE_GTEST_END,
        ],
    )
    assert gtest.status == TwisterStatus.PASS
    assert len(gtest.detected_suite_names) == 1
    assert gtest.detected_suite_names[0] == "suite_name"
    assert (
        gtest.instance.get_case_by_name("id.suite_name.test_name") != TwisterStatus.NONE
    )
    assert (
        gtest.instance.get_case_by_name("id.suite_name.test_name").status
        == TwisterStatus.PASS
    )


def test_gtest_parametrized_all_pass(gtest):
    process_logs(
        gtest,
        [
            SAMPLE_GTEST_START,
            SAMPLE_GTEST_PARAMETRIZED_FMT.format(
                state=GTEST_START_STATE, suite="suite_name", test="test_name",
                parametrized_idx=0,
                parametrized_test_name="parametrized_test_name",
            ),
            SAMPLE_GTEST_PARAMETRIZED_FMT.format(
                state=GTEST_PASS_STATE, suite="suite_name", test="test_name",
                parametrized_idx=0,
                parametrized_test_name="parametrized_test_name",
            ),
            SAMPLE_GTEST_END,
        ],
    )
    assert gtest.status == TwisterStatus.PASS
    assert len(gtest.detected_suite_names) == 1
    assert gtest.detected_suite_names[0] == "suite_name"
    assert (
        gtest.instance.get_case_by_name("id.suite_name.test_name.0.parametrized_test_name") != TwisterStatus.NONE
    )
    assert (
        gtest.instance.get_case_by_name("id.suite_name.test_name.0.parametrized_test_name").status
        == TwisterStatus.PASS
    )


def test_gtest_all_pass_with_variant(gtest):
    process_logs(
        gtest,
        [
            SAMPLE_GTEST_START,
            SAMPLE_GTEST_FMT.format(
                state=GTEST_START_STATE, suite="suite_name", test="test_name"
            ),
            SAMPLE_GTEST_FMT.format(
                state=GTEST_PASS_STATE, suite="suite_name", test="test_name"
            ),
            SAMPLE_GTEST_END_VARIANT,
        ],
    )
    assert gtest.status == "passed"
    assert len(gtest.detected_suite_names) == 1
    assert gtest.detected_suite_names[0] == "suite_name"
    assert gtest.instance.get_case_by_name("id.suite_name.test_name") is not None
    assert gtest.instance.get_case_by_name("id.suite_name.test_name").status == "passed"


def test_gtest_parametrized_all_pass_with_variant(gtest):
    process_logs(
        gtest,
        [
            SAMPLE_GTEST_START,
            SAMPLE_GTEST_PARAMETRIZED_FMT.format(
                state=GTEST_START_STATE, suite="suite_name", test="test_name",
                parametrized_idx=0,
                parametrized_test_name="parametrized_test_name",
            ),
            SAMPLE_GTEST_PARAMETRIZED_FMT.format(
                state=GTEST_PASS_STATE, suite="suite_name", test="test_name",
                parametrized_idx=0,
                parametrized_test_name="parametrized_test_name",
            ),
            SAMPLE_GTEST_END_VARIANT,
        ],
    )
    assert gtest.status == "passed"
    assert len(gtest.detected_suite_names) == 1
    assert gtest.detected_suite_names[0] == "suite_name"
    assert gtest.instance.get_case_by_name("id.suite_name.test_name.0.parametrized_test_name") is not None
    assert gtest.instance.get_case_by_name("id.suite_name.test_name.0.parametrized_test_name").status == "passed"


def test_gtest_one_skipped(gtest):
    process_logs(
        gtest,
        [
            SAMPLE_GTEST_START,
            SAMPLE_GTEST_FMT.format(
                state=GTEST_START_STATE, suite="suite_name", test="test_name"
            ),
            SAMPLE_GTEST_FMT.format(
                state=GTEST_PASS_STATE, suite="suite_name", test="test_name"
            ),
            SAMPLE_GTEST_FMT.format(
                state=GTEST_START_STATE, suite="suite_name", test="test_name1"
            ),
            SAMPLE_GTEST_FMT.format(
                state=GTEST_SKIP_STATE, suite="suite_name", test="test_name1"
            ),

            SAMPLE_GTEST_END,
        ],
    )
    assert gtest.status == TwisterStatus.PASS
    assert len(gtest.detected_suite_names) == 1
    assert gtest.detected_suite_names[0] == "suite_name"
    assert (
        gtest.instance.get_case_by_name("id.suite_name.test_name") != TwisterStatus.NONE
    )
    assert (
        gtest.instance.get_case_by_name("id.suite_name.test_name").status
        == TwisterStatus.PASS
    )
    assert (
        gtest.instance.get_case_by_name("id.suite_name.test_name1")
        != TwisterStatus.NONE
    )
    assert (
        gtest.instance.get_case_by_name("id.suite_name.test_name1").status
        == TwisterStatus.SKIP
    )


def test_gtest_parametrized_one_skipped(gtest):
    process_logs(
        gtest,
        [
            SAMPLE_GTEST_START,
            SAMPLE_GTEST_PARAMETRIZED_FMT.format(
                state=GTEST_START_STATE, suite="suite_name", test="test_name",
                parametrized_idx=0,
                parametrized_test_name="parametrized_test_name",
                ),
            SAMPLE_GTEST_PARAMETRIZED_FMT.format(
                state=GTEST_PASS_STATE, suite="suite_name", test="test_name",
                parametrized_idx=0,
                parametrized_test_name="parametrized_test_name",
                ),
            SAMPLE_GTEST_PARAMETRIZED_FMT.format(
                state=GTEST_START_STATE, suite="suite_name", test="test_name",
                parametrized_idx=1,
                parametrized_test_name="parametrized_test_name",
                ),
            SAMPLE_GTEST_PARAMETRIZED_FMT.format(
                state=GTEST_SKIP_STATE, suite="suite_name", test="test_name",
                parametrized_idx=1,
                parametrized_test_name="parametrized_test_name",
                ),
            SAMPLE_GTEST_END,
        ],
    )
    assert gtest.status == TwisterStatus.PASS
    assert len(gtest.detected_suite_names) == 1
    assert gtest.detected_suite_names[0] == "suite_name"
    assert (
        gtest.instance.get_case_by_name("id.suite_name.test_name.0.parametrized_test_name")
        != TwisterStatus.NONE
    )
    assert (
        gtest.instance.get_case_by_name("id.suite_name.test_name.0.parametrized_test_name").status
        == TwisterStatus.PASS
    )
    assert (
        gtest.instance.get_case_by_name("id.suite_name.test_name.1.parametrized_test_name")
        != TwisterStatus.NONE
    )
    assert (
        gtest.instance.get_case_by_name("id.suite_name.test_name.1.parametrized_test_name").status
        == TwisterStatus.SKIP
    )


@pytest.mark.parametrize(
    "line, expected_name",
    [
        (
            SAMPLE_GTEST_FMT.format(
                state=GTEST_DISABLED_STATE, suite="suite_name", test="DISABLED_test_name"
            ),
            "id.suite_name.DISABLED_test_name",
        ),
        (
            SAMPLE_GTEST_PARAMETRIZED_FMT.format(
                state=GTEST_DISABLED_STATE, suite="suite_name", test="test_name",
                parametrized_idx=0,
                parametrized_test_name="DISABLED_parametrized_test_name",
            ),
            "id.suite_name.test_name.0.DISABLED_parametrized_test_name",
        ),
    ],
    ids=["plain", "parametrized"],
)
def test_gtest_disabled(gtest, line, expected_name):
    # Google Test does not start a disabled test, so no start line precedes this one.
    process_logs(gtest, [SAMPLE_GTEST_START, line])
    assert gtest.status == TwisterStatus.NONE
    assert gtest.tc is None
    assert gtest.instance.get_case_by_name(expected_name).status == TwisterStatus.SKIP
    assert gtest.instance.get_case_by_name(expected_name).reason == "Gtest disabled"


def test_gtest_skipped_and_disabled_output(gtest):
    # Output of Google Test 1.17.0, including the summary that repeats the skipped test.
    process_logs(
        gtest,
        [
            "[==========] Running 3 tests from 1 test suite.",
            "[----------] Global test environment set-up.",
            "[----------] 3 tests from suite_name",
            "[ RUN      ] suite_name.pass",
            "[       OK ] suite_name.pass (0 ms)",
            "[ DISABLED ] suite_name.DISABLED_off",
            "[ RUN      ] suite_name.runtime_skip",
            "main.cpp:5: Skipped",
            "not today",
            "",
            "[  SKIPPED ] suite_name.runtime_skip (0 ms)",
            "[ RUN      ] suite_name.last",
            "[       OK ] suite_name.last (0 ms)",
            "[----------] 3 tests from suite_name (0 ms total)",
            "",
            "[----------] Global test environment tear-down",
            "[==========] 3 tests from 1 test suite ran. (0 ms total)",
            "[  PASSED  ] 2 tests.",
            "[  SKIPPED ] 1 test, listed below:",
            "[  SKIPPED ] suite_name.runtime_skip",
            "",
            "  YOU HAVE 1 DISABLED TEST",
        ],
    )
    assert gtest.status == TwisterStatus.PASS
    assert gtest.detected_suite_names == ["suite_name"]
    assert {tc.name: tc.status for tc in gtest.instance.testcases} == {
        "id.suite_name.pass": TwisterStatus.PASS,
        "id.suite_name.DISABLED_off": TwisterStatus.SKIP,
        "id.suite_name.runtime_skip": TwisterStatus.SKIP,
        "id.suite_name.last": TwisterStatus.PASS,
        "id": TwisterStatus.PASS,
    }
    assert gtest.instance.get_case_by_name("id.suite_name.runtime_skip").reason == "Gtest skip"


def test_gtest_one_fail(gtest):
    process_logs(
        gtest,
        [
            SAMPLE_GTEST_START,
            SAMPLE_GTEST_FMT.format(
                state=GTEST_START_STATE, suite="suite_name", test="test0"
            ),
            SAMPLE_GTEST_FMT.format(
                state=GTEST_PASS_STATE, suite="suite_name", test="test0"
            ),
            SAMPLE_GTEST_FMT.format(
                state=GTEST_START_STATE, suite="suite_name", test="test1"
            ),
            SAMPLE_GTEST_FMT.format(
                state=GTEST_FAIL_STATE, suite="suite_name", test="test1"
            ),
            SAMPLE_GTEST_END,
        ],
    )
    assert gtest.status == TwisterStatus.FAIL
    assert gtest.reason == "Gtest failure"
    assert len(gtest.detected_suite_names) == 1
    assert gtest.detected_suite_names[0] == "suite_name"
    assert gtest.instance.get_case_by_name("id.suite_name.test0") != TwisterStatus.NONE
    assert (
        gtest.instance.get_case_by_name("id.suite_name.test0").status
        == TwisterStatus.PASS
    )
    assert gtest.instance.get_case_by_name("id.suite_name.test1") != TwisterStatus.NONE
    assert (
        gtest.instance.get_case_by_name("id.suite_name.test1").status
        == TwisterStatus.FAIL
    )

def test_gtest_parametrized_one_fail(gtest):
    process_logs(
        gtest,
        [
            SAMPLE_GTEST_START,
            SAMPLE_GTEST_PARAMETRIZED_FMT.format(
                state=GTEST_START_STATE, suite="suite_name", test="test_name",
                parametrized_idx=0,
                parametrized_test_name="parametrized_test_name",
                ),
            SAMPLE_GTEST_PARAMETRIZED_FMT.format(
                state=GTEST_PASS_STATE, suite="suite_name", test="test_name",
                parametrized_idx=0,
                parametrized_test_name="parametrized_test_name",
                ),
            SAMPLE_GTEST_PARAMETRIZED_FMT.format(
                state=GTEST_START_STATE, suite="suite_name", test="test_name",
                parametrized_idx=1,
                parametrized_test_name="parametrized_test_name",
                ),
            SAMPLE_GTEST_PARAMETRIZED_FMT.format(
                state=GTEST_FAIL_STATE, suite="suite_name", test="test_name",
                parametrized_idx=1,
                parametrized_test_name="parametrized_test_name",
                ),
            SAMPLE_GTEST_END,
        ],
    )
    assert gtest.status == TwisterStatus.FAIL
    assert gtest.reason == "Gtest failure"
    assert len(gtest.detected_suite_names) == 1
    assert gtest.detected_suite_names[0] == "suite_name"
    assert (
        gtest.instance.get_case_by_name("id.suite_name.test_name.0.parametrized_test_name")
        != TwisterStatus.NONE
    )
    assert (
        gtest.instance.get_case_by_name("id.suite_name.test_name.0.parametrized_test_name").status
        == TwisterStatus.PASS
    )
    assert (
        gtest.instance.get_case_by_name("id.suite_name.test_name.1.parametrized_test_name")
        != TwisterStatus.NONE
    )
    assert (
        gtest.instance.get_case_by_name("id.suite_name.test_name.1.parametrized_test_name").status
        == TwisterStatus.FAIL
    )

def test_gtest_multiple_failures(gtest):
    process_logs(
        gtest,
        [
            SAMPLE_GTEST_START,
            SAMPLE_GTEST_FMT.format(
                state=GTEST_START_STATE, suite="suite_name", test="test0"
            ),
            SAMPLE_GTEST_FMT.format(
                state=GTEST_FAIL_STATE, suite="suite_name", test="test0"
            ),
            SAMPLE_GTEST_FMT.format(
                state=GTEST_START_STATE, suite="suite_name", test="test1"
            ),
            SAMPLE_GTEST_FMT.format(
                state=GTEST_FAIL_STATE, suite="suite_name", test="test1"
            ),
            SAMPLE_GTEST_END,
        ],
    )
    assert gtest.status == TwisterStatus.FAIL
    assert gtest.reason == "Gtest failure - 2 tests failed"
    assert (
        gtest.instance.get_case_by_name("id.suite_name.test0").status
        == TwisterStatus.FAIL
    )
    assert (
        gtest.instance.get_case_by_name("id.suite_name.test1").status
        == TwisterStatus.FAIL
    )


def test_gtest_one_fail_with_variant(gtest):
    process_logs(
        gtest,
        [
            SAMPLE_GTEST_START,
            SAMPLE_GTEST_FMT.format(
                state=GTEST_START_STATE, suite="suite_name", test="test0"
            ),
            SAMPLE_GTEST_FMT.format(
                state=GTEST_PASS_STATE, suite="suite_name", test="test0"
            ),
            SAMPLE_GTEST_FMT.format(
                state=GTEST_START_STATE, suite="suite_name", test="test1"
            ),
            SAMPLE_GTEST_FMT.format(
                state=GTEST_FAIL_STATE, suite="suite_name", test="test1"
            ),
            SAMPLE_GTEST_END_VARIANT,
        ],
    )
    assert gtest.status == "failed"
    assert gtest.reason == "Gtest failure"
    assert len(gtest.detected_suite_names) == 1
    assert gtest.detected_suite_names[0] == "suite_name"
    assert gtest.instance.get_case_by_name("id.suite_name.test0") is not None
    assert gtest.instance.get_case_by_name("id.suite_name.test0").status == "passed"
    assert gtest.instance.get_case_by_name("id.suite_name.test1") is not None
    assert gtest.instance.get_case_by_name("id.suite_name.test1").status == "failed"


def test_gtest_parametrized_one_fail_with_variant(gtest):
    process_logs(
        gtest,
        [
            SAMPLE_GTEST_START,
            SAMPLE_GTEST_PARAMETRIZED_FMT.format(
                state=GTEST_START_STATE, suite="suite_name", test="test_name",
                parametrized_idx=0,
                parametrized_test_name="parametrized_test_name",
                ),
            SAMPLE_GTEST_PARAMETRIZED_FMT.format(
                state=GTEST_PASS_STATE, suite="suite_name", test="test_name",
                parametrized_idx=0,
                parametrized_test_name="parametrized_test_name",
                ),
            SAMPLE_GTEST_PARAMETRIZED_FMT.format(
                state=GTEST_START_STATE, suite="suite_name", test="test_name",
                parametrized_idx=1,
                parametrized_test_name="parametrized_test_name",
                ),
            SAMPLE_GTEST_PARAMETRIZED_FMT.format(
                state=GTEST_FAIL_STATE, suite="suite_name", test="test_name",
                parametrized_idx=1,
                parametrized_test_name="parametrized_test_name",
                ),
            SAMPLE_GTEST_END_VARIANT,
        ],
    )
    assert gtest.status == "failed"
    assert gtest.reason == "Gtest failure"
    assert len(gtest.detected_suite_names) == 1
    assert gtest.detected_suite_names[0] == "suite_name"
    assert gtest.instance.get_case_by_name("id.suite_name.test_name.0.parametrized_test_name") is not None
    assert gtest.instance.get_case_by_name("id.suite_name.test_name.0.parametrized_test_name").status == "passed"
    assert gtest.instance.get_case_by_name("id.suite_name.test_name.1.parametrized_test_name") is not None
    assert gtest.instance.get_case_by_name("id.suite_name.test_name.1.parametrized_test_name").status == "failed"


def test_gtest_one_fail_with_variant_and_param(gtest):
    process_logs(
        gtest,
        [
            SAMPLE_GTEST_START,
            SAMPLE_GTEST_FMT.format(
                state=GTEST_START_STATE, suite="suite_name", test="test0"
            ),
            SAMPLE_GTEST_FMT.format(
                state=GTEST_PASS_STATE, suite="suite_name", test="test0"
            ),
            SAMPLE_GTEST_FMT.format(
                state=GTEST_START_STATE, suite="suite_name", test="test1"
            ),
            SAMPLE_GTEST_FMT_FAIL_WITH_PARAM.format(
                state=GTEST_FAIL_STATE, suite="suite_name", test="test1"
            ),
            SAMPLE_GTEST_END_VARIANT,
        ],
    )
    assert gtest.status == "failed"
    assert gtest.reason == "Gtest failure"
    assert len(gtest.detected_suite_names) == 1
    assert gtest.detected_suite_names[0] == "suite_name"
    assert gtest.instance.get_case_by_name("id.suite_name.test0") is not None
    assert gtest.instance.get_case_by_name("id.suite_name.test0").status == "passed"
    assert gtest.instance.get_case_by_name("id.suite_name.test1") is not None
    assert gtest.instance.get_case_by_name("id.suite_name.test1").status == "failed"


def test_gtest_parametrized_one_fail_with_variant_and_param(gtest):
    process_logs(
        gtest,
        [
            SAMPLE_GTEST_START,
            SAMPLE_GTEST_PARAMETRIZED_FMT.format(
                state=GTEST_START_STATE, suite="suite_name", test="test_name",
                parametrized_idx=0,
                parametrized_test_name="parametrized_test_name",
                ),
            SAMPLE_GTEST_PARAMETRIZED_FMT.format(
                state=GTEST_PASS_STATE, suite="suite_name", test="test_name",
                parametrized_idx=0,
                parametrized_test_name="parametrized_test_name",
                ),
            SAMPLE_GTEST_PARAMETRIZED_FMT.format(
                state=GTEST_START_STATE, suite="suite_name", test="test_name",
                parametrized_idx=1,
                parametrized_test_name="parametrized_test_name",
                ),
            SAMPLE_GTEST_PARAMETRIZED_FMT_FAIL_WITH_PARAM.format(
                state=GTEST_FAIL_STATE, suite="suite_name", test="test_name",
                parametrized_idx=1,
                parametrized_test_name="parametrized_test_name",
            ),
            SAMPLE_GTEST_END_VARIANT,
        ],
    )
    assert gtest.status == "failed"
    assert gtest.reason == "Gtest failure"
    assert len(gtest.detected_suite_names) == 1
    assert gtest.detected_suite_names[0] == "suite_name"
    assert gtest.instance.get_case_by_name("id.suite_name.test_name.0.parametrized_test_name") is not None
    assert gtest.instance.get_case_by_name("id.suite_name.test_name.0.parametrized_test_name").status == "passed"
    assert gtest.instance.get_case_by_name("id.suite_name.test_name.1.parametrized_test_name") is not None
    assert gtest.instance.get_case_by_name("id.suite_name.test_name.1.parametrized_test_name").status == "failed"


def test_gtest_missing_result(gtest):
    with pytest.raises(
        AssertionError,
        match=r"gTest error, id.suite_name.test0 didn't finish",
    ):
        process_logs(
            gtest,
            [
                SAMPLE_GTEST_START,
                SAMPLE_GTEST_FMT.format(
                    state=GTEST_START_STATE, suite="suite_name", test="test0"
                ),
                SAMPLE_GTEST_FMT.format(
                    state=GTEST_START_STATE, suite="suite_name", test="test1"
                ),
            ],
        )


def test_gtest_parametrized_missing_result(gtest):
    with pytest.raises(
        AssertionError,
        match=r"gTest error, id.suite_name.test.0.parametrized_test_name didn't finish",
    ):
        process_logs(
            gtest,
            [
                SAMPLE_GTEST_START,
                SAMPLE_GTEST_PARAMETRIZED_FMT.format(
                    state=GTEST_START_STATE, suite="suite_name", test="test",
                    parametrized_idx=0,
                    parametrized_test_name="parametrized_test_name"
                ),
                SAMPLE_GTEST_FMT.format(
                    state=GTEST_START_STATE, suite="suite_name", test="test",
                    parametrized_idx=1,
                    parametrized_test_name="parametrized_test_name"
                ),
            ],
        )


def test_gtest_mismatch_result(gtest):
    with pytest.raises(
        AssertionError,
        match=r"gTest error, mismatched tests. Expected id.suite_name.test0 but got None",
    ):
        process_logs(
            gtest,
            [
                SAMPLE_GTEST_START,
                SAMPLE_GTEST_FMT.format(
                    state=GTEST_START_STATE, suite="suite_name", test="test0"
                ),
                SAMPLE_GTEST_FMT.format(
                    state=GTEST_PASS_STATE, suite="suite_name", test="test1"
                ),
            ],
        )


def test_gtest_parametrized_mismatch_result(gtest):
    with pytest.raises(
        AssertionError,
        match=r"gTest error, mismatched tests. Expected id.suite_name.test.0.parametrized_test_name but got None",
    ):
        process_logs(
            gtest,
            [
                SAMPLE_GTEST_START,
                SAMPLE_GTEST_PARAMETRIZED_FMT.format(
                    state=GTEST_START_STATE, suite="suite_name", test="test",
                    parametrized_idx=0,
                    parametrized_test_name="parametrized_test_name",
                ),
                SAMPLE_GTEST_FMT.format(
                    state=GTEST_PASS_STATE, suite="suite_name", test="test",
                    parametrized_idx=1,
                    parametrized_test_name="parametrized_test_name",
                ),
            ],
        )


def test_gtest_repeated_result(gtest):
    with pytest.raises(
        AssertionError,
        match=r"gTest error, mismatched tests. Expected id.suite_name.test1 but got id.suite_name.test0",
    ):
        process_logs(
            gtest,
            [
                SAMPLE_GTEST_START,
                SAMPLE_GTEST_FMT.format(
                    state=GTEST_START_STATE, suite="suite_name", test="test0"
                ),
                SAMPLE_GTEST_FMT.format(
                    state=GTEST_PASS_STATE, suite="suite_name", test="test0"
                ),
                SAMPLE_GTEST_FMT.format(
                    state=GTEST_START_STATE, suite="suite_name", test="test1"
                ),
                SAMPLE_GTEST_FMT.format(
                    state=GTEST_PASS_STATE, suite="suite_name", test="test0"
                ),
            ],
        )


def test_gtest_parametrized_repeated_result(gtest):
    with pytest.raises(
        AssertionError,
        match=r"gTest error, mismatched tests. Expected id.suite_name.test.1.parametrized_test_name but got id.suite_name.test.0.parametrized_test_name",
    ):
        process_logs(
            gtest,
            [
                SAMPLE_GTEST_START,
                SAMPLE_GTEST_PARAMETRIZED_FMT.format(
                    state=GTEST_START_STATE, suite="suite_name", test="test",
                    parametrized_idx=0,
                    parametrized_test_name="parametrized_test_name",
                ),
                SAMPLE_GTEST_PARAMETRIZED_FMT.format(
                    state=GTEST_PASS_STATE, suite="suite_name", test="test",
                    parametrized_idx=0,
                    parametrized_test_name="parametrized_test_name",
                ),
                SAMPLE_GTEST_PARAMETRIZED_FMT.format(
                    state=GTEST_START_STATE, suite="suite_name", test="test",
                    parametrized_idx=1,
                    parametrized_test_name="parametrized_test_name",
                ),
                SAMPLE_GTEST_PARAMETRIZED_FMT.format(
                    state=GTEST_PASS_STATE, suite="suite_name", test="test",
                    parametrized_idx=0,
                    parametrized_test_name="parametrized_test_name",
                ),
            ],
        )


def test_gtest_repeated_run(gtest):
    with pytest.raises(
        AssertionError,
        match=r"gTest error, id.suite_name.test0 running twice",
    ):
        process_logs(
            gtest,
            [
                SAMPLE_GTEST_START,
                SAMPLE_GTEST_FMT.format(
                    state=GTEST_START_STATE, suite="suite_name", test="test0"
                ),
                SAMPLE_GTEST_FMT.format(
                    state=GTEST_PASS_STATE, suite="suite_name", test="test0"
                ),
                SAMPLE_GTEST_FMT.format(
                    state=GTEST_START_STATE, suite="suite_name", test="test0"
                ),
            ],
        )


def test_gtest_parametrized_repeated_run(gtest):
    with pytest.raises(
        AssertionError,
        match=r"gTest error, id.suite_name.test.0.parametrized_test_name running twice",
    ):
        process_logs(
            gtest,
            [
                SAMPLE_GTEST_START,
                SAMPLE_GTEST_PARAMETRIZED_FMT.format(
                    state=GTEST_START_STATE, suite="suite_name", test="test",
                    parametrized_idx=0,
                    parametrized_test_name="parametrized_test_name"
                ),
                SAMPLE_GTEST_PARAMETRIZED_FMT.format(
                    state=GTEST_PASS_STATE, suite="suite_name", test="test",
                    parametrized_idx=0,
                    parametrized_test_name="parametrized_test_name"
                ),
                SAMPLE_GTEST_PARAMETRIZED_FMT.format(
                    state=GTEST_START_STATE, suite="suite_name", test="test",
                    parametrized_idx=0,
                    parametrized_test_name="parametrized_test_name"
                ),
            ],
        )


def test_gtest_did_not_finish(gtest):
    process_logs(
        gtest,
        [
            SAMPLE_GTEST_START,
            SAMPLE_GTEST_FMT.format(
                state=GTEST_START_STATE, suite="suite_name", test="test_name"
            ),
            # simulates a crash/hang mid-test
            SAMPLE_GTEST_END,
        ],
    )
    assert gtest.status == TwisterStatus.FAIL
    assert gtest.reason == "Gtest failure - test id.suite_name.test_name did not finish"
    assert (
        gtest.instance.get_case_by_name("id.suite_name.test_name").status
        == TwisterStatus.STARTED
    )


# (name as printed by GoogleTest, internal test name without the instance id prefix)
GTEST_NAME_LAYOUTS = [
    pytest.param("Suite.Test", "Suite.Test", id="plain"),
    pytest.param("Suite/0.Test", "Suite.0.Test", id="typed"),
    pytest.param("Suite/MyType.Test", "Suite.MyType.Test", id="typed-custom-type-name"),
    pytest.param("Prefix/Suite/0.Test", "Prefix.Suite.0.Test", id="typed-with-prefix"),
    pytest.param("Prefix/Suite/MyType.Test", "Prefix.Suite.MyType.Test", id="typed-with-prefix-custom-type-name"),
    pytest.param("Prefix/Suite.Test/0", "Prefix.Suite.Test.0", id="value-parameterized"),
    pytest.param("Prefix/Suite.Test/MyParam", "Prefix.Suite.Test.MyParam", id="value-parameterized-custom-name"),
    pytest.param("Suite.Test/0", "Suite.Test.0", id="value-parameterized-no-prefix"),
]


@pytest.mark.parametrize("printed_name, internal_name", GTEST_NAME_LAYOUTS)
def test_gtest_name_layouts(gtest, printed_name, internal_name):
    process_logs(
        gtest,
        [
            SAMPLE_GTEST_START,
            f"[ RUN      ] {printed_name}",
            f"[       OK ] {printed_name} (0 ms)",
            SAMPLE_GTEST_END,
        ],
    )
    assert gtest.status == TwisterStatus.PASS
    assert gtest.detected_suite_names == [printed_name.replace(".", "/").split("/")[0]]
    assert gtest.instance.get_case_by_name(f"id.{internal_name}").status == TwisterStatus.PASS


@pytest.mark.parametrize("printed_name, internal_name", GTEST_NAME_LAYOUTS)
def test_gtest_name_layouts_fail_with_param(gtest, printed_name, internal_name):
    process_logs(
        gtest,
        [
            SAMPLE_GTEST_START,
            f"[ RUN      ] {printed_name}",
            f"[  FAILED  ] {printed_name}, where TypeParam = int and GetParam() = 4 (0 ms)",
            SAMPLE_GTEST_END,
        ],
    )
    assert gtest.status == TwisterStatus.FAIL
    assert gtest.instance.get_case_by_name(f"id.{internal_name}").status == TwisterStatus.FAIL


def test_gtest_value_parameterized_instances_are_distinct(gtest):
    printed_names = [f"Instance/ParamSuite.Test/{index}" for index in range(3)]
    logs = [SAMPLE_GTEST_START]
    for printed_name in printed_names:
        logs += [f"[ RUN      ] {printed_name}", f"[       OK ] {printed_name} (0 ms)"]
    logs.append(SAMPLE_GTEST_END)

    process_logs(gtest, logs)

    assert gtest.status == TwisterStatus.PASS
    for index in range(3):
        assert (
            gtest.instance.get_case_by_name(f"id.Instance.ParamSuite.Test.{index}").status
            == TwisterStatus.PASS
        )


def test_gtest_value_parameterized_failure_is_attributed_to_instance(gtest):
    process_logs(
        gtest,
        [
            SAMPLE_GTEST_START,
            "[ RUN      ] Instance/ParamSuite.Test/0",
            "[       OK ] Instance/ParamSuite.Test/0 (0 ms)",
            "[ RUN      ] Instance/ParamSuite.Test/1",
            "[  FAILED  ] Instance/ParamSuite.Test/1, where GetParam() = 4 (0 ms)",
            "[ RUN      ] Instance/ParamSuite.Test/2",
            "[       OK ] Instance/ParamSuite.Test/2 (0 ms)",
            SAMPLE_GTEST_END,
        ],
    )
    assert gtest.status == TwisterStatus.FAIL
    assert gtest.instance.get_case_by_name("id.Instance.ParamSuite.Test.0").status == TwisterStatus.PASS
    assert gtest.instance.get_case_by_name("id.Instance.ParamSuite.Test.1").status == TwisterStatus.FAIL
    assert gtest.instance.get_case_by_name("id.Instance.ParamSuite.Test.2").status == TwisterStatus.PASS


def test_gtest_typed_tests_with_custom_type_names_are_distinct(gtest):
    process_logs(
        gtest,
        [
            SAMPLE_GTEST_START,
            "[ RUN      ] Prefix/TypedSuite/MyInt.TestA",
            "[       OK ] Prefix/TypedSuite/MyInt.TestA (0 ms)",
            "[ RUN      ] Prefix/TypedSuite/MyInt.TestB",
            "[       OK ] Prefix/TypedSuite/MyInt.TestB (0 ms)",
            SAMPLE_GTEST_END,
        ],
    )
    assert gtest.status == TwisterStatus.PASS
    assert gtest.instance.get_case_by_name("id.Prefix.TypedSuite.MyInt.TestA").status == TwisterStatus.PASS
    assert gtest.instance.get_case_by_name("id.Prefix.TypedSuite.MyInt.TestB").status == TwisterStatus.PASS


class FakeJobServer:
    """Hands out a fixed number of job tokens without blocking, like twister's job server
    when that many workers have finished."""

    def __init__(self, free):
        self.free = free
        self.taken = 0
        self.max_taken = 0

    def try_get_job(self):
        if self.taken >= self.free:
            return None
        self.taken += 1
        self.max_taken = max(self.max_taken, self.taken)
        return mock.Mock(release=self._release)

    def _release(self):
        self.taken -= 1


requires_posix_shell = pytest.mark.skipif(sys.platform == "win32", reason="Runs shell scripts")


def _wait_for_file(path):
    """Return a script body that passes only if the file appears within about five seconds."""
    return f"for i in $(seq 1 100); do [ -e {path} ] && exit 0; sleep 0.05; done\nexit 7\n"


def _make_script_harness(tmp_path, scripts, parallel=True, free_jobs=0):
    """Return a Script harness over the given {name: body} shell scripts in tmp_path."""
    scripts_dir = tmp_path / "tests_scripts"
    os.makedirs(scripts_dir, exist_ok=True)
    for name, body in scripts.items():
        path = scripts_dir / name
        with open(path, "w") as file:
            file.write("#!/bin/sh\n" + body)
        os.chmod(path, 0o700)

    instance = mock.Mock()
    instance.testcases = []
    instance.add_testcase.side_effect = lambda name, freeform=False: (
        instance.testcases.append(TestCase(name)) or instance.testcases[-1]
    )
    instance.reason = ""
    instance.testsuite.source_dir = str(tmp_path)
    instance.testsuite.harness_config = HarnessConfig(
        tests_scripts=["tests_scripts"], tests_scripts_parallel=parallel
    )
    instance.handler.options.extra_test_args = []
    instance.platform.name = "mock_platform"

    harness = Script()
    harness.id = "tests.scripts"
    harness.instance = instance
    harness.jobserver = FakeJobServer(free_jobs)
    harness.running_dir = str(tmp_path)
    harness.source_dir = str(tmp_path)
    harness.log_file_path = str(tmp_path / "twister_harness.log")
    return harness


SCRIPT_HARNESS_SCRIPTS = {
    "a_pass.sh": "echo a-out\nexit 0\n",
    "b_fail.sh": "echo b-out\nexit 3\n",
    "c_pass.sh": "sleep 0.2\necho c-out\nexit 0\n",
    "d_pass.sh": "echo d-out\nexit 0\n",
}


@requires_posix_shell
@pytest.mark.parametrize("parallel, free_jobs", [(False, 0), (True, 0), (True, 3), (True, 16)])
def test_script_run(tmp_path, parallel, free_jobs):
    harness = _make_script_harness(tmp_path, SCRIPT_HARNESS_SCRIPTS, parallel, free_jobs)

    assert harness.run(timeout=30) is True

    assert harness.instance.status == TwisterStatus.FAIL
    names = [tc.name for tc in harness.instance.testcases]
    assert names == [
        "tests.scripts.a_pass.sh",
        "tests.scripts.b_fail.sh",
        "tests.scripts.c_pass.sh",
        "tests.scripts.d_pass.sh",
    ]
    statuses = [tc.status for tc in harness.instance.testcases]
    assert statuses == [
        TwisterStatus.PASS, TwisterStatus.FAIL, TwisterStatus.PASS, TwisterStatus.PASS
    ]
    failed = harness.instance.testcases[1]
    assert failed.reason == "Script b_fail.sh failed with return code 3"
    assert failed.output == "b-out"
    assert all(tc.duration > 0 for tc in harness.instance.testcases)
    assert harness.instance.execution_time >= max(
        tc.duration for tc in harness.instance.testcases
    )
    # every extra job taken from the job server was given back
    assert harness.jobserver.taken == 0
    assert harness.jobserver.max_taken <= free_jobs

    with open(harness.log_file_path) as file:
        log = file.read()
    # one block per script, in listing order, each with its own output and return code
    assert log.index("a_pass.sh") < log.index("b_fail.sh") < log.index("c_pass.sh")
    assert "a-out\n=== Return code: 0" in log
    assert "b-out\n=== Return code: 3" in log
    assert "c-out\n=== Return code: 0" in log


@requires_posix_shell
@pytest.mark.parametrize("parallel", [False, True])
def test_script_run_timeout(tmp_path, parallel):
    # a_slow.sh exits 0 when terminated: the timeout alone must fail its test case
    harness = _make_script_harness(
        tmp_path,
        {"a_slow.sh": "trap 'exit 0' TERM\nsleep 5 &\nwait\n", "b_pass.sh": "exit 0\n"},
        parallel=parallel,
        free_jobs=1,
    )

    start = time.time()
    harness.run(timeout=0.5)
    elapsed = time.time() - start

    assert harness.instance.status == TwisterStatus.FAIL
    assert harness.instance.reason == "Test timeout"
    assert harness.instance.testcases[0].status == TwisterStatus.FAIL
    assert harness.instance.testcases[0].reason == "Script a_slow.sh timed out"
    assert harness.instance.testcases[1].status == TwisterStatus.PASS
    # bounded by the timeout, the process tree kill and the drain grace period
    assert elapsed < 0.5 + 6 + Script.OUTPUT_DRAIN_GRACE + 2


@requires_posix_shell
@pytest.mark.parametrize(
    "parallel, free_jobs, expected",
    [(True, 1, TwisterStatus.PASS), (True, 0, TwisterStatus.FAIL), (False, 5, TwisterStatus.FAIL)],
    ids=["free job", "no free job", "opted out"],
)
def test_script_run_parallel_overlap(tmp_path, parallel, free_jobs, expected):
    # a_wait.sh passes only if b_flag.sh runs while it is waiting
    flag = tmp_path / "b_started"
    harness = _make_script_harness(
        tmp_path,
        {"a_wait.sh": _wait_for_file(flag), "b_flag.sh": f"touch {flag}\n"},
        parallel=parallel,
        free_jobs=free_jobs,
    )

    harness.run(timeout=30)

    assert harness.instance.testcases[0].status == expected
    assert harness.instance.testcases[1].status == TwisterStatus.PASS


@requires_posix_shell
def test_script_run_parallel_own_job_reused(tmp_path):
    # b_wait.sh holds the only free job and passes only if c_flag.sh runs meanwhile, on the
    # job that a_short.sh leaves behind when it ends
    flag = tmp_path / "c_started"
    harness = _make_script_harness(
        tmp_path,
        {"a_short.sh": "exit 0\n", "b_wait.sh": _wait_for_file(flag), "c_flag.sh": f"touch {flag}\n"},
        free_jobs=1,
    )

    harness.run(timeout=30)

    assert harness.instance.status == TwisterStatus.PASS
    assert harness.jobserver.taken == 0


@requires_posix_shell
def test_script_run_parallel_job_budget(tmp_path):
    # Each script logs how many scripts are in flight once it has started
    in_flight = tmp_path / "in_flight"
    os.makedirs(in_flight)
    counts = tmp_path / "counts"
    body = (
        f"mkdir {in_flight}/$$\n"
        f"ls {in_flight} | wc -l >> {counts}\n"
        "sleep 0.1\n"
        f"rmdir {in_flight}/$$\n"
    )
    harness = _make_script_harness(tmp_path, {f"s{i}.sh": body for i in range(8)}, free_jobs=2)

    harness.run(timeout=30)

    assert harness.instance.status == TwisterStatus.PASS
    # the job the worker holds plus the two free ones
    assert max(int(count) for count in counts.read_text().split()) <= 3


@pytest.mark.parametrize("parallel", [False, True])
def test_script_run_no_scripts(tmp_path, parallel):
    harness = _make_script_harness(tmp_path, {}, parallel=parallel)

    assert harness.run(timeout=30) is True

    assert harness.instance.status == TwisterStatus.ERROR
    assert harness.instance.reason == "Test scripts not found"


@requires_posix_shell
def test_script_run_parallel_record(tmp_path):
    harness = _make_script_harness(
        tmp_path,
        {"a.sh": "sleep 0.2\necho 'val=1'\n", "b.sh": "echo 'val=2'\n", "c.sh": "echo 'val=3'\n"},
        free_jobs=2,
    )
    harness.record_patterns = [re.compile(r"val=(?P<val>\d+)")]

    harness.run(timeout=30)

    assert harness.instance.status == TwisterStatus.PASS
    assert harness.recording == [{"val": "1"}, {"val": "2"}, {"val": "3"}]


def test_bsim_build(monkeypatch, tmp_path):
    mocked_instance = mock.Mock()
    build_dir = tmp_path / "build_dir"
    os.makedirs(build_dir)
    mocked_instance.build_dir = str(build_dir)
    mocked_instance.name = "platform_name/test/dummy.test"
    mocked_instance.testsuite.harness_config = {}

    harness = Bsim()
    harness.instance = mocked_instance

    monkeypatch.setenv("BSIM_OUT_PATH", str(tmp_path))
    os.makedirs(os.path.join(tmp_path, "bin"), exist_ok=True)
    zephyr_exe_path = os.path.join(build_dir, "zephyr", "zephyr.exe")
    os.makedirs(os.path.dirname(zephyr_exe_path), exist_ok=True)
    with open(zephyr_exe_path, "w") as file:
        file.write("TEST_EXE")

    harness.build()

    new_exe_path = os.path.join(tmp_path, "bin", "bs_platform_name_test_dummy_test")
    assert os.path.exists(new_exe_path)
    with open(new_exe_path, "r") as file:
        exe_content = file.read()
    assert "TEST_EXE" in exe_content
