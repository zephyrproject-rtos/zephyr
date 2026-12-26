# Copyright (c) 2025 Nordic Semiconductor ASA
# SPDX-License-Identifier: Apache-2.0
from __future__ import annotations

import json
import logging
import os
import re
import shlex
import shutil
import subprocess
import sys
import threading
import time
import xml.etree.ElementTree as ET
from collections import OrderedDict
from concurrent.futures import FIRST_COMPLETED, Future, ThreadPoolExecutor, wait
from dataclasses import asdict
from enum import Enum
from glob import glob
from string import Template

import junitparser.junitparser as junit
import yaml
from pytest import ExitCode
from twisterlib.constants import FAULT_REASON, SUPPORTED_SIMS_IN_PYTEST
from twisterlib.environment import PYTEST_PLUGIN_INSTALLED, ZEPHYR_BASE
from twisterlib.error import ConfigurationError, StatusAttributeError
from twisterlib.handlers import DeviceHandler, Handler, terminate_process
from twisterlib.harnessconfig import TWISTER_PYTEST_CONFIG_FILE, HarnessPytestConfig
from twisterlib.modulevars import expand_zephyr_vars
from twisterlib.reports import ReportStatus
from twisterlib.statuses import TwisterStatus
from twisterlib.testinstance import TestInstance
from twisterlib.testsuitedata import HarnessConfig

logger = logging.getLogger('twister')

# pytest ExitCodes that mean the test tool itself errored rather than a test
# failing. Shared by every report-based harness (see ReportHarness.run).
REPORT_ERROR_EXIT_CODES = (
    ExitCode.INTERRUPTED,
    ExitCode.USAGE_ERROR,
    ExitCode.INTERNAL_ERROR,
)


class HarnessException(Exception):
    """General exception for harness-related errors."""


class Harness:
    GCOV_START = "GCOV_COVERAGE_DUMP_START"
    GCOV_END = "GCOV_COVERAGE_DUMP_END"
    FAULT = "ZEPHYR FATAL ERROR"
    # Printed by Ztest's fatal-error/assert hooks
    UNEXPECTED_FAULT_MARKERS = (
        "fatal error was unexpected",
        "assert failed was unexpected",
    )
    RUN_PASSED = "PROJECT EXECUTION SUCCESSFUL"
    RUN_FAILED = "PROJECT EXECUTION FAILED"
    run_id_pattern = r"RunID: (?P<run_id>[0-9A-Fa-f]+)"

    def __init__(self):
        self._status = TwisterStatus.NONE
        self.reason = None
        self.type = None
        self.regex: list[re.Pattern] = []
        self.matches: OrderedDict[re.Pattern, str] = OrderedDict()
        self.ordered = True
        self.id = None
        self.fail_on_fault = True
        self.fault = False
        self.capture_coverage = False
        self.next_pattern = 0
        self.record = None
        self.record_patterns = []
        self.record_merge = False
        self.record_as_json = None
        self.recording = []
        self.ztest = False
        self.detected_suite_names = []
        self.run_id = None
        self.started_suites = {}
        self.started_cases = {}
        self.matched_run_id = False
        self.run_id_exists = False
        self.instance: TestInstance | None = None
        self.testcase_output = ""
        self._match = False


    @property
    def trace(self) -> bool:
        return self.instance.handler.options.verbose > 2

    @property
    def status(self) -> TwisterStatus:
        return self._status

    @status.setter
    def status(self, value : TwisterStatus) -> None:
        # Check for illegal assignments by value
        try:
            key = value.name if isinstance(value, Enum) else value
            self._status = TwisterStatus[key]
        except KeyError as err:
            raise StatusAttributeError(self.__class__, value) from err

    def configure(self, instance: TestInstance):
        self.instance = instance
        config = instance.testsuite.harness_config
        self.id = instance.testsuite.id
        self.run_id = instance.run_id
        self.expect_reboot = getattr(instance.testsuite, 'expect_reboot', False)
        if instance.testsuite.ignore_faults:
            self.fail_on_fault = False

        if config:
            self.type = config.get('type', None)
            self.regex = config.get('regex', [])
            self.ordered = config.get('ordered', True)
            self.record = config.get('record', {})
            if self.record:
                self.record_patterns = [re.compile(p) for p in self.record.get("regex", [])]
                self.record_merge = self.record.get("merge", False)
                self.record_as_json = self.record.get("as_json")

    def build(self):
        pass

    def run(self, _timeout: float) -> bool:
        """Run the test.

        Returns True if the harness handled execution itself (e.g. Pytest, Ctest, Bsim).
        Returns False if the handler should be used to execute the test (e.g. Console, Ztest).
        """
        return False

    def get_testcase_name(self):
        """
        Get current TestCase name.
        """
        return self.id

    def translate_record(self, record: dict) -> dict:
        if self.record_as_json:
            for k in self.record_as_json:
                if k not in record:
                    continue
                try:
                    record[k] = json.loads(record[k]) if record[k] else {}
                except json.JSONDecodeError as parse_error:
                    logger.warning(f"HARNESS:{self.__class__.__name__}: recording JSON failed:"
                                   f" {parse_error} for '{k}':'{record[k]}'")
                    # Don't set the Harness state to failed for recordings.
                    record[k] = { 'ERROR': { 'msg': str(parse_error), 'doc': record[k] } }
        return record

    def parse_record(self, line: str) -> int:
        match_cnt = 0
        for record_pattern in self.record_patterns:
            match = record_pattern.search(line)
            if match:
                match_cnt += 1
                rec = self.translate_record(
                    { k:v.strip() for k,v in match.groupdict(default="").items() }
                )
                if self.record_merge and len(self.recording) > 0:
                    for k,v in rec.items():
                        if k in self.recording[0]:
                            if isinstance(self.recording[0][k], list):
                                self.recording[0][k].append(v)
                            else:
                                self.recording[0][k] = [self.recording[0][k], v]
                        else:
                            self.recording[0][k] = v
                else:
                    self.recording.append(rec)
        return match_cnt

    def process_test(self, line: str):

        self.parse_record(line)

        runid_match = re.search(self.run_id_pattern, line)
        if runid_match:
            run_id = runid_match.group("run_id")
            self.run_id_exists = True
            if run_id == str(self.run_id):
                self.matched_run_id = True

        # Faults are logged with a timestamp and module prefix, so the markers
        # have to be matched as substrings rather than against the whole line.
        line_lower = line.lower()
        unexpected_hook_fault = any(
            marker in line_lower for marker in self.UNEXPECTED_FAULT_MARKERS
        )
        if (self.fail_on_fault and self.FAULT in line) or unexpected_hook_fault:
            self.fault = True
            # A fault can be reported after the test has already announced
            # success, for instance a stray interrupt taken once the test
            # threads are done. Such a run is not healthy, so withdraw a PASS
            # that was recorded earlier in the output.
            if self.status == TwisterStatus.PASS:
                self.status = TwisterStatus.FAIL
                self.reason = FAULT_REASON

        if self.RUN_PASSED in line:
            if self.fault:
                self.status = TwisterStatus.FAIL
                self.reason = FAULT_REASON
            else:
                self.status = TwisterStatus.PASS

        if self.RUN_FAILED in line:
            self.status = TwisterStatus.FAIL
            self.reason = "Testsuite failed"

        if self.GCOV_START in line:
            self.capture_coverage = True
        elif self.GCOV_END in line:
            self.capture_coverage = False


class Robot(Harness):

    is_robot_test = True

    def configure(self, instance: TestInstance):
        super().configure(instance)
        self.instance = instance

        config = instance.testsuite.harness_config
        if config:
            self.path = config.get('robot_testsuite', None)
            self.option = config.get('robot_option', None)

    def handle(self, line):
        ''' Test cases that make use of this harness care about results given
            by Robot Framework which is called in run_robot_test(), so works of this
            handle is trying to give a PASS or FAIL to avoid timeout, nothing
            is written into handler.log
        '''
        self.instance.status = TwisterStatus.PASS
        tc = self.instance.get_case_or_create(self.id)
        tc.status = TwisterStatus.PASS

    def run_robot_test(self, command, handler):
        start_time = time.time()
        env = os.environ.copy()

        if self.option:
            if isinstance(self.option, list):
                for option in self.option:
                    for v in str(option).split():
                        command.append(f'{v}')
            else:
                for v in str(self.option).split():
                    command.append(f'{v}')

        if self.path is None:
            raise HarnessException('The parameter robot_testsuite is mandatory')

        if isinstance(self.path, list):
            for suite in self.path:
                command.append(os.path.join(handler.sourcedir, suite))
        else:
            command.append(os.path.join(handler.sourcedir, self.path))

        try:
            renode_test_proc = subprocess.Popen(command, stdout=subprocess.PIPE,
                    stderr=subprocess.STDOUT, cwd=self.instance.build_dir, env=env)
        except (FileNotFoundError, PermissionError) as err:
            reason = f"Robot test executable '{command[0]}' not found: {err.strerror}"
            logger.warning(reason)
            self.instance.status = TwisterStatus.SKIP
            self.instance.reason = reason
            self.instance.add_missing_case_status(TwisterStatus.SKIP)
            return

        with renode_test_proc:
            out, _ = renode_test_proc.communicate()

            self.instance.execution_time = time.time() - start_time

            if renode_test_proc.returncode == 0:
                self.instance.status = TwisterStatus.PASS
                # all tests in one Robot file are treated as a single test case,
                # so its status should be set accordingly to the instance status
                # please note that there should be only one testcase in testcases list
                self.instance.testcases[0].status = TwisterStatus.PASS
            else:
                logger.error(
                    f"Robot test failure: {handler.sourcedir} for {self.instance.platform.name}"
                )
                self.instance.status = TwisterStatus.FAIL
                self.instance.reason = f"Exited with {renode_test_proc.returncode}"
                self.instance.testcases[0].status = TwisterStatus.FAIL

            if out:
                with open(os.path.join(self.instance.build_dir, handler.log), 'w') as log:
                    log_msg = out.decode(sys.getdefaultencoding())
                    log.write(log_msg)


class Console(Harness):

    def get_testcase_name(self):
        '''
        Get current TestCase name.

        Console Harness id has only TestSuite id without TestCase name suffix.
        Only the first TestCase name might be taken if available when a Ztest with
        a single test case is configured to use this harness type for simplified
        output parsing instead of the Ztest harness as Ztest suite should do.
        '''
        if self.instance and len(self.instance.testcases) == 1:
            return self.instance.testcases[0].name
        return super().get_testcase_name()

    def configure(self, instance: TestInstance):
        super().configure(instance)
        if self.regex is None or len(self.regex) == 0:
            self.status = TwisterStatus.FAIL
            tc = self.instance.set_case_status_by_name(
                self.get_testcase_name(),
                TwisterStatus.FAIL,
                f"HARNESS:{self.__class__.__name__}:no regex patterns configured."
            )
            raise ConfigurationError(self.instance.name, tc.reason)
        if self.type == "one_line":
            self.pattern = re.compile(self.regex[0])
            self.patterns_expected = 1
        elif self.type == "multi_line":
            self.patterns = []
            for r in self.regex:
                self.patterns.append(re.compile(r))
            self.patterns_expected = len(self.patterns)
        else:
            self.status = TwisterStatus.FAIL
            tc = self.instance.set_case_status_by_name(
                self.get_testcase_name(),
                TwisterStatus.FAIL,
                f"HARNESS:{self.__class__.__name__}:incorrect type={self.type}"
            )
            raise ConfigurationError(self.instance.name, tc.reason)
        #

    def handle(self, line: str) -> None:
        if self.type == "one_line":
            if self.pattern.search(line):
                logger.debug(f"HARNESS:{self.__class__.__name__}:EXPECTED:"
                             f"'{self.pattern.pattern}'")
                self.next_pattern += 1
                self.status = TwisterStatus.PASS
        elif self.type == "multi_line" and self.ordered:
            if (
                self.next_pattern < len(self.patterns) and
                self.patterns[self.next_pattern].search(line)
            ):
                logger.debug(f"HARNESS:{self.__class__.__name__}:EXPECTED("
                             f"{self.next_pattern + 1}/{self.patterns_expected}):"
                             f"'{self.patterns[self.next_pattern].pattern}'")
                self.next_pattern += 1
                if self.next_pattern >= len(self.patterns):
                    self.status = TwisterStatus.PASS
        elif self.type == "multi_line" and not self.ordered:
            for i, pattern in enumerate(self.patterns):
                r = self.regex[i]
                if pattern.search(line) and r not in self.matches:
                    self.matches[r] = line
                    logger.debug(f"HARNESS:{self.__class__.__name__}:EXPECTED("
                                 f"{len(self.matches)}/{self.patterns_expected}):"
                                 f"'{pattern.pattern}'")
            if len(self.matches) == len(self.regex):
                self.status = TwisterStatus.PASS
        else:
            logger.error("Unknown harness_config type")

        self.process_test(line)
        # Reset the resulting test state to FAIL when not all of the patterns were
        # found in the output, but just ztest's 'PROJECT EXECUTION SUCCESSFUL'.
        # It might happen because of the pattern sequence diverged from the
        # test code, the test platform has console issues, or even some other
        # test image was executed.
        # TODO: Introduce explicit match policy type to reject
        # unexpected console output, allow missing patterns, deny duplicates.
        if (
            self.status == TwisterStatus.PASS and
            self.ordered and
            self.next_pattern < self.patterns_expected
        ):
            logger.error(f"HARNESS:{self.__class__.__name__}: failed with"
                         f" {self.next_pattern} of {self.patterns_expected}"
                         f" expected ordered patterns.")
            self.status = TwisterStatus.FAIL
            self.reason = "patterns did not match (ordered)"
        if (
            self.status == TwisterStatus.PASS and
            not self.ordered and
            len(self.matches) < self.patterns_expected
        ):
            logger.error(f"HARNESS:{self.__class__.__name__}: failed with"
                         f" {len(self.matches)} of {self.patterns_expected}"
                         f" expected unordered patterns.")
            self.status = TwisterStatus.FAIL
            self.reason = "patterns did not match (unordered)"

        tc = self.instance.get_case_or_create(self.get_testcase_name())
        if self.status == TwisterStatus.PASS:
            tc.status = TwisterStatus.PASS
        elif self.status in [TwisterStatus.FAIL, TwisterStatus.ERROR]:
            tc.status = self.status
            tc.reason = self.reason or "Unknown Console harness failure"
        else:
            # status is still NONE: not all patterns have matched *yet*.
            # handle() runs once per console line, so while the test is still
            # producing output this branch is hit on every line that does not
            # complete the match - it is not a failure on its own. The final
            # verdict for an incomplete match (test ended/timed out before all
            # patterns were seen) is decided by the handler in
            # _update_instance_info(), so do not log or set a reason here to
            # avoid spurious errors and bogus reasons on tests that pass later.
            tc.status = TwisterStatus.FAIL


class Script(Harness):
    # Seconds the output reader may take past the timeout to drain the pipe
    OUTPUT_DRAIN_GRACE = 1.0
    # Seconds to wait for a running script before looking for free job slots again
    SCRIPT_POLL_INTERVAL = 1.0

    def __init__(self):
        super().__init__()
        self.jobserver = None
        self.log_file_path = None
        self.source_dir = None
        self.running_dir = None
        self.log_prefix = None
        self._output = []
        self._script_names = {}

    def configure(self, instance: TestInstance):
        super().configure(instance)
        self.running_dir = instance.build_dir
        self.source_dir = instance.testsuite.source_dir
        self.log_file_path = os.path.join(self.running_dir, 'twister_harness.log')
        if os.path.exists(self.log_file_path):
            os.remove(self.log_file_path)

    def run(self, timeout: float) -> bool:
        self.instance.testcases = []

        all_scripts = self._get_test_scripts()
        if not all_scripts:
            self._log_error("No scripts found!")

        start_time = time.time()
        if self.instance.testsuite.harness_config.get('tests_scripts_parallel', True):
            self._run_scripts_parallel(all_scripts, timeout)
        else:
            for script in all_scripts:
                self._record_script_result(self._run_script(script, timeout), timeout)
        self.instance.record(self.recording)
        self._update_test_status()
        # With scripts running in parallel the sum of their durations overstates the
        # elapsed time, so report the wall time of the whole run.
        self.instance.execution_time = time.time() - start_time
        return True

    def _run_scripts_parallel(self, scripts: list[str], timeout: float) -> None:
        """Run the scripts with as many in flight as twister has free job slots.

        One script in flight runs on the job this worker already holds, so the scenario never
        waits for a job; each further one needs a job taken from the job server without
        waiting, so the load stays within -j and grows only as other workers finish. Results
        are recorded in listing order as the scripts end.
        """
        if not scripts:
            return
        futures: list[Future] = []
        on_own_job: Future | None = None
        next_record = 0
        with ThreadPoolExecutor(max_workers=len(scripts)) as executor:
            while next_record < len(scripts):
                running = [f for f in futures[next_record:] if not f.done()]
                while len(futures) < len(scripts):
                    job = None
                    if on_own_job is not None and not on_own_job.done():
                        job = self._try_get_job()
                        if job is None:
                            break
                    future = executor.submit(self._run_script, scripts[len(futures)], timeout)
                    if job is None:
                        on_own_job = future
                    else:
                        future.add_done_callback(lambda _f, job=job: job.release())
                    futures.append(future)
                    running.append(future)
                if futures[next_record].done():
                    self._record_script_result(futures[next_record].result(), timeout)
                    next_record += 1
                else:
                    wait(running, timeout=self.SCRIPT_POLL_INTERVAL, return_when=FIRST_COMPLETED)

    def _try_get_job(self):
        """Take a free job from twister's job server without waiting, or return None."""
        if self.jobserver is None:
            return None
        return self.jobserver.try_get_job()

    def _record_script_result(
        self, result: tuple[str, list[str] | None, int, float, list[str], bool], timeout: float
    ) -> None:
        script, cmd, rc, duration, output, timed_out = result
        if cmd is None:
            self._handle_missing_script(script)
            return
        for line in output:
            self.parse_record(line)
        if timed_out:
            self._handle_timeout(timeout)
        self._add_testcase_from_script(script, rc, duration, output=output, timed_out=timed_out)
        self._flush_output_to_log(cmd, rc, output)

    def _run_script(
        self, script: str, timeout: float
    ) -> tuple[str, list[str] | None, int, float, list[str], bool]:
        """Run one script and return (script, cmd, rc, duration, output, timed_out).

        Does not touch any state shared between scripts, so it can run in a worker thread.
        A missing script is reported with cmd set to None.
        """
        if not os.path.exists(script):
            return script, None, -1, 0.0, [], False
        cmd = self._build_script_command(script)
        rc = -1
        duration = 0.0
        output: list[str] = []
        timed_out = False
        try:
            start_time = time.time()
            rc, timed_out = self._run_command_capture(cmd, timeout, output, env=self._get_env())
            duration = time.time() - start_time
        except Exception as err:
            logger.error(str(err))
        return script, cmd, rc, duration, output, timed_out

    def _log_error(self, reason: str) -> None:
        logger.error(reason)
        with open(self.log_file_path, 'a') as log_file:
            log_file.write(reason + '\n\n')

    def _handle_missing_script(self, script: str) -> None:
        reason = f"{script} not found!"
        self._add_testcase_from_script(script, rc=-1, reason=reason)
        self._log_error(reason)

    def _get_env(self) -> dict[str, str]:
        """Return environment variables with BOARD set to the platform name."""
        env = os.environ.copy()
        env['BOARD'] = self.instance.platform.name
        return env

    @staticmethod
    def _path_is_glob(path: str) -> bool:
        """Return True if there are glob wildcard characters."""
        return bool(re.search(r'[*?\[]', path))

    def _get_test_scripts(self) -> list[str]:
        """Return list of test scripts resolved from harness config."""
        input_sources = self.instance.testsuite.harness_config.tests_scripts or ['tests_scripts']
        tests_scripts = []
        # In _script_names we save the relative path of the script inside the directory, in cases
        # where we may have scripts with the same names in different sub-directories, so they don't
        # end with the same testname.
        self._script_names = {}
        for src in input_sources:
            source = os.path.normpath(
                os.path.join(self.source_dir, os.path.expanduser(os.path.expandvars(src)))
            )
            if os.path.isdir(source):
                # Get all .sh files in the directory and sub-directories,
                # excluding those starting with '_'
                scripts = sorted(glob(os.path.join(source, "**", "*.sh"), recursive=True))
                for s in scripts:
                    if os.path.basename(s).startswith('_'):
                        continue
                    tests_scripts.append(s)
                    self._script_names[s] = os.path.relpath(s, source).replace(os.sep, '.')
            elif self._path_is_glob(source):
                # When the user provides a glob pattern, we use it as is
                scripts = sorted(glob(source, recursive=True))
                # Drop plain directories (which the glob may have matched)
                scripts = [s for s in scripts if os.path.isfile(s)]
                if not scripts:
                    logger.warning(f"No scripts found matching pattern: {src}")
                for s in scripts:
                    tests_scripts.append(s)
                    rel = os.path.relpath(s, self.source_dir)
                    if rel.startswith('..'):
                        # For relative paths above source_dir, let's just take the basename
                        self._script_names[s] = os.path.basename(s)
                    else:
                        self._script_names[s] = rel.replace(os.sep, '.')
            else:
                # A directly specified file or non-existent path are included as-is
                tests_scripts.append(source)
        return tests_scripts

    def _build_script_command(self, script: str) -> list[str]:
        """Build command list from a script path and optional extra test args."""
        handler: Handler = self.instance.handler
        command = [script]
        if handler.options.extra_test_args:
            command.extend(handler.options.extra_test_args)
        return command

    def run_command(self, cmd: list[str], timeout: float, env: dict[str, str] | None = None) -> int:
        """Run a command, stream its output, and return the exit code."""
        self._output = []
        rc, timed_out = self._run_command_capture(cmd, timeout, self._output, env=env)
        for line in self._output:
            self.parse_record(line)
        if timed_out:
            self._handle_timeout(timeout)
        return rc

    def _run_command_capture(
        self, cmd: list[str], timeout: float, output: list[str],
        env: dict[str, str] | None = None
    ) -> tuple[int, bool]:
        """Run a command, append its output lines to ``output``.

        Returns the exit code and whether the command had to be stopped at the timeout.
        Only ``output`` is written to, so several calls may run concurrently. The whole
        call, including the draining of the output pipe, is bounded by the timeout plus
        OUTPUT_DRAIN_GRACE.
        """
        logger.debug(f"Running command: {shlex.join(cmd)}")
        deadline = time.monotonic() + timeout
        timed_out = False
        proc = subprocess.Popen(
            cmd,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            env=env,
        )
        reader_t = threading.Thread(target=self._output_reader, args=(proc, output), daemon=True)
        reader_t.start()
        try:
            proc.wait(timeout)
        except subprocess.TimeoutExpired:
            timed_out = True
            terminate_process(proc)
            proc.wait()
        # Let the reader drain what the script and its children wrote, within the same
        # deadline. A process the script left behind may still hold the pipe; do not block
        # on it or close the pipe underneath the reader, the daemon thread ends with it.
        reader_t.join(max(0.0, deadline - time.monotonic()) + self.OUTPUT_DRAIN_GRACE)
        if not reader_t.is_alive():
            proc.stdout.close()

        return proc.returncode, timed_out

    def _handle_timeout(self, timeout: float) -> None:
        logger.warning('Timeout has occurred. Can be extended in testspec file. '
                       f'Currently set to {timeout} seconds.')
        self.instance.reason = 'Test timeout'
        self.status = TwisterStatus.FAIL

    def _flush_output_to_log(
        self, cmd: list[str], returncode: int, output: list[str] | None = None
    ) -> None:
        if output is None:
            output = self._output
            self._output = []
        with open(self.log_file_path, 'a') as log_file:
            log_file.write(shlex.join(cmd) + '\n\n')
            log_file.write('\n'.join(output))
            log_file.write(f'\n=== Return code: {returncode}\n\n')

    def _output_reader(self, proc: subprocess.Popen, output: list[str]) -> None:
        log_prefix = self.log_prefix or self.__class__.__name__.upper()
        # Read until EOF rather than until the process has exited: a script that exits
        # before this thread gets to run would otherwise have its output discarded.
        for raw_line in iter(proc.stdout.readline, b''):
            # errors="replace": a non-UTF-8 serial byte must not crash this reader
            # thread (which would stop capturing the DUT's output mid-run).
            line = raw_line.decode(errors="replace").rstrip()
            if not line:
                continue
            output.append(line)
            logger.debug(f'{log_prefix}: {line}')

    def _add_testcase_from_script(
        self, script: str, rc: int, duration: float = 0.0, reason: str = '',
        output: list[str] | None = None, timed_out: bool = False
    ) -> None:
        script_name = self._script_names.get(script, os.path.basename(script))
        tc_name = f"{self.id}.{script_name}"
        tc = self.instance.add_testcase(tc_name)
        tc.duration = duration
        if timed_out:
            # A script stopped at the timeout failed whatever its exit code says
            tc.status = TwisterStatus.FAIL
            tc.reason = reason or f"Script {script_name} timed out"
            tc.output = '\n'.join(self._output if output is None else output)
        elif rc == 0:
            tc.status = TwisterStatus.PASS
        else:
            tc.status = TwisterStatus.FAIL
            tc.reason = reason or f"Script {script_name} failed with return code {rc}"
            tc.output = '\n'.join(self._output if output is None else output)

    def _update_test_status(self):
        if not self.instance.testcases:
            self.instance.init_cases()
            self.instance.status = TwisterStatus.ERROR
            self.instance.reason = "Test scripts not found"
        else:
            if self.status != TwisterStatus.NONE:
                self.instance.status = self.status
            elif any(tc.status != TwisterStatus.PASS for tc in self.instance.testcases):
                self.instance.status = TwisterStatus.FAIL
            else:
                self.instance.status = TwisterStatus.PASS
            self.instance.execution_time = sum(tc.duration for tc in self.instance.testcases)

        if self.instance.status in [TwisterStatus.ERROR, TwisterStatus.FAIL]:
            self.instance.reason = self.instance.reason or 'Script test failed'
            self.instance.add_missing_case_status(TwisterStatus.BLOCK, self.instance.reason)


class ReportHarness(Script):
    """Base for harnesses that run an external tool and parse a JUnit report.

    Subclasses set ``report_tool`` (the label used in status/reason messages)
    and implement generate_command() and _parse_report_file(). run() and
    _update_test_status() are shared here; Script's own script-oriented
    implementations are deliberately overridden.
    """
    report_tool = 'Report'

    def _get_run_env(self) -> dict[str, str] | None:
        """Environment for the tool command; None inherits the current env."""
        return None

    def run(self, timeout):
        try:
            cmd = self.generate_command()
            rc = self.run_command(cmd, timeout, self._get_run_env())
            if rc in REPORT_ERROR_EXIT_CODES:
                self.status = TwisterStatus.ERROR
                self.instance.reason = f'{self.report_tool} error - return code {rc}'
            self._flush_output_to_log(cmd, rc)
        except HarnessException as err:
            logger.error(str(err))
            self.status = TwisterStatus.FAIL
            self.instance.reason = str(err)
        finally:
            self.instance.record(self.recording)
            self._update_test_status()
        return True

    def _update_test_status(self):
        if self.status == TwisterStatus.NONE:
            self.instance.testcases = []
            try:
                self._parse_report_file(self.report_file)
            except Exception as e:
                logger.error(f'Error when parsing file {self.report_file}: {e}')
                self.status = TwisterStatus.FAIL
            finally:
                if not self.instance.testcases:
                    self.instance.init_cases()

        self.instance.status = self.status if self.status != TwisterStatus.NONE else \
                               TwisterStatus.FAIL
        if self.instance.status in [TwisterStatus.ERROR, TwisterStatus.FAIL]:
            self.instance.reason = self.instance.reason or f'{self.report_tool} failed'
            self.instance.add_missing_case_status(TwisterStatus.BLOCK, self.instance.reason)


class Pytest(ReportHarness):

    report_tool = 'Pytest'

    def configure(self, instance: TestInstance):
        super().configure(instance)
        self.log_prefix = 'PYTEST'
        self.report_file = os.path.join(self.running_dir, 'report.xml')
        self.pytest_config_file = os.path.join(self.running_dir, TWISTER_PYTEST_CONFIG_FILE)
        self.pytest_params = HarnessPytestConfig(platform=instance.platform.name)

    def generate_command(self):
        config: HarnessConfig = self.instance.testsuite.harness_config
        handler: Handler = self.instance.handler
        command = [
            sys.executable, '-m', 'pytest', '-s', '-v',
            '--log-cli-level=DEBUG',
            '--log-cli-format=%(asctime)s %(levelname)s: %(message)s',
            '--log-date-format=%Y-%m-%d %H:%M:%S',
            f'--junit-xml={self.report_file}',
            f'--twister-config={self.pytest_config_file}'
        ]

        if config.pytest_dut_scope:
            command.append(f'--dut-scope={config.pytest_dut_scope}')

        command.extend(
            [
                os.path.normpath(
                    os.path.join(
                        self.source_dir,
                        expand_zephyr_vars(os.path.expanduser(os.path.expandvars(src))),
                    )
                )
                for src in config.pytest_root
            ]
        )

        self.pytest_params.device_type = self._get_pytest_device_type(handler.type_str)

        # Use the test timeout as the base timeout for pytest
        base_timeout = handler.get_test_timeout()
        self.pytest_params.base_timeout = base_timeout

        if handler.type_str == 'device':
            self._generate_parameters_for_hardware(handler)
        else:
            for fixture in handler.options.fixture:
                self.pytest_params.twister_fixtures.append(fixture)

        self.pytest_params.duts = self.instance.reserved_duts
        self.pytest_params.required_builds = self.instance.required_build_dirs

        if handler.type_str == 'native':
            # The instance's own include the command line's, and a sidecar's on top of them.
            extra_test_args = handler.extra_test_args or handler.options.extra_test_args
            if extra_test_args:
                self.pytest_params.extra_test_args = shlex.join(extra_test_args)

        # Add any additional pytest args from YAML, the instance or CLI
        command.extend(config.pytest_args)
        command.extend(handler.extra_pytest_args)
        if handler.options.pytest_args:
            command.extend(handler.options.pytest_args)

        # Save test parameters to YAML file for pytest-harness
        self.pytest_params.save_to_yaml(self.pytest_config_file)

        if not PYTEST_PLUGIN_INSTALLED:
            command.extend(['-p', 'twister_harness.plugin'])

        return command

    def _get_pytest_device_type(self, handler_name: str) -> str:
        """Map handler name to pytest device type."""
        if handler_name == 'device':
            return 'hardware'
        elif handler_name in SUPPORTED_SIMS_IN_PYTEST:
            return handler_name
        elif handler_name == 'build':
            return 'custom'
        else:
            raise HarnessException(
                f'Support for handler {handler_name} not implemented yet'
            )

    def _generate_parameters_for_hardware(self, handler: DeviceHandler):
        options = handler.options
        if options.west_runner:
            self.pytest_params.runner = options.west_runner

        if options.west_flash and options.west_flash != []:
            self.pytest_params.west_flash_extra_args = str(options.west_flash)

        if options.west_flash_cmd:
            self.pytest_params.west_flash_cmd = options.west_flash_cmd

        if options.flash_command:
            self.pytest_params.flash_command = str(options.flash_command)

        # Platform flash_before is intended for boards with USB reset issues during flashing
        self.pytest_params.flash_before = self.instance.platform.flash_before

    def _get_run_env(self) -> dict[str, str] | None:
        """Add the plugin source dir to PYTHONPATH."""
        if PYTEST_PLUGIN_INSTALLED:
            return None
        env = os.environ.copy()
        pytest_plugin_path = os.path.join(
            ZEPHYR_BASE, 'scripts', 'pylib', 'pytest-twister-harness', 'src'
        )
        env['PYTHONPATH'] = pytest_plugin_path + os.pathsep + env.get('PYTHONPATH', '')
        if os.name == 'nt':
            logger.debug(f'set "PYTHONPATH={env["PYTHONPATH"]}"')
        else:
            logger.debug(f"export PYTHONPATH={shlex.quote(env['PYTHONPATH'])}")
        return env

    def _parse_report_file(self, report):
        tree = ET.parse(report)
        root = tree.getroot()

        if (elem_ts := root.find('testsuite')) is not None:
            if elem_ts.get('failures') != '0':
                self.status = TwisterStatus.FAIL
                self.instance.reason = (
                    f"{elem_ts.get('failures')}/{elem_ts.get('tests')} pytest scenario(s) failed"
                )
            elif elem_ts.get('errors') != '0':
                self.status = TwisterStatus.ERROR
                self.instance.reason = 'Error during pytest execution'
            elif elem_ts.get('skipped') == elem_ts.get('tests'):
                self.status = TwisterStatus.SKIP
            else:
                self.status = TwisterStatus.PASS
            self.instance.execution_time = float(elem_ts.get('time'))

            for elem_tc in elem_ts.findall('testcase'):
                tc = self.instance.add_testcase(f"{self.id}.{elem_tc.get('name')}")
                tc.duration = float(elem_tc.get('time'))
                elem = elem_tc.find('*')
                if elem is None:
                    tc.status = TwisterStatus.PASS
                else:
                    if elem.tag == ReportStatus.SKIP:
                        tc.status = TwisterStatus.SKIP
                    elif elem.tag == ReportStatus.FAIL:
                        tc.status = TwisterStatus.FAIL
                    else:
                        tc.status = TwisterStatus.ERROR
                    tc.reason = elem.get('message')
                    tc.output = elem.text
        else:
            self.status = TwisterStatus.SKIP
            self.instance.reason = 'No tests collected'


class Display_capture(Pytest):
    def generate_command(self):
        config = self.instance.testsuite.harness_config
        pytest_root = [os.path.join(ZEPHYR_BASE, 'scripts', 'pylib', 'display-twister-harness')]
        config['pytest_root'] = pytest_root

        command = super().generate_command()
        if test_config_file := self._get_display_config_file(config):
            command.append(f'--config={test_config_file}')
        else:
            logger.warning('No config file provided')
        return command

    def _get_display_config_file(self, harness_config):
        if test_config_file := harness_config.get('display_capture_config'):
            _template = Template(test_config_file)
            _config_file = _template.safe_substitute(os.environ)
            test_config_path = os.path.join(self.source_dir, _config_file)
            logger.info(f'test_config_path = {test_config_path}')
            if os.path.exists(test_config_path):
                return test_config_path
        return None


class Shell(Pytest):
    def generate_command(self):
        config = self.instance.testsuite.harness_config
        pytest_root = [os.path.join(ZEPHYR_BASE, 'scripts', 'pylib', 'shell-twister-harness')]
        config['pytest_root'] = pytest_root

        command = super().generate_command()
        if test_shell_file := self._get_shell_commands_file(config):
            command.append(f'--testdata={test_shell_file}')
        else:
            logger.warning('No shell commands provided')
        return command

    def _get_shell_commands_file(self, harness_config):
        if shell_commands := harness_config.get('shell_commands'):
            test_shell_file = os.path.join(self.running_dir, 'test_shell.yml')
            with open(test_shell_file, 'w') as f:
                yaml.dump([asdict(cmd) for cmd in shell_commands], f)
            return test_shell_file

        test_shell_file = harness_config.get('shell_commands_file', 'test_shell.yml')
        test_shell_file = os.path.join(
            self.source_dir, os.path.expanduser(os.path.expandvars(test_shell_file))
        )
        if os.path.exists(test_shell_file):
            return test_shell_file
        return None


class Power(Pytest):
    def generate_command(self):
        config = self.instance.testsuite.harness_config
        pytest_root = [os.path.join(ZEPHYR_BASE, 'scripts', 'pylib', 'power-twister-harness')]
        config['pytest_root'] = pytest_root

        command = super().generate_command()

        if self.instance.testsuite.harness == 'power':
            measurements = config.get('power_measurements')
            command.append(f'--testdata={measurements}')
        return command


class Gtest(Harness):
    ANSI_ESCAPE = re.compile(r'\x1B(?:[@-Z\\-_]|\[[0-?]*[ -/]*[@-~])')
    # Google Test prints a test as <suite part>.<test part>. Either part can carry "/"-separated
    # segments (an index or a name from a generator). The name shapes are:
    # - TEST, TEST_F:                         Suite.Test
    # - TYPED_TEST, index as type name:       Suite/0.Test
    # - TYPED_TEST, custom type name:         Suite/Int.Test
    # - TYPED_TEST_P, index as type name:     Prefix/Suite/0.Test
    # - TYPED_TEST_P, custom type name:       Prefix/Suite/Int.Test
    # - TEST_P, index as parameter name:      Prefix/Suite.Test/0
    # - TEST_P, custom parameter name:        Prefix/Suite.Test/Name
    # - TEST_P, empty instantiation prefix:   Suite.Test/0
    # The internal test name is this token with "/" replaced by ".".
    _NAME_PATTERN = "[a-zA-Z_][a-zA-Z0-9_]*"
    _SEGMENT_PATTERN = "[a-zA-Z0-9_]+"
    _SUITE_TEST_NAME_PATTERN = (
            f"(?P<full_name>(?P<suite_name>{_NAME_PATTERN})(?:/{_SEGMENT_PATTERN})*"
            f"\\.{_NAME_PATTERN}(?:/{_SEGMENT_PATTERN})*)"
            )
    TEST_START_PATTERN = f".*\\[ RUN      \\] {_SUITE_TEST_NAME_PATTERN}"
    TEST_PASS_PATTERN = f".*\\[       OK \\] {_SUITE_TEST_NAME_PATTERN}"
    # A test skipped at run time (GTEST_SKIP()) starts with "[ RUN      ]" like any other test.
    TEST_SKIP_PATTERN = f".*\\[  SKIPPED \\] {_SUITE_TEST_NAME_PATTERN}"
    # A disabled test (DISABLED_ name prefix) never starts: this line is all Google Test prints.
    TEST_DISABLED_PATTERN = f".*\\[ DISABLED \\] {_SUITE_TEST_NAME_PATTERN}"
    TEST_FAIL_PATTERN = f".*\\[  FAILED  \\] {_SUITE_TEST_NAME_PATTERN}"
    FINISHED_PATTERN = (
        ".*(?:\\[==========\\] Done running all tests\\.|"
        + "\\[----------\\] Global test environment tear-down)"
    )

    def __init__(self):
        super().__init__()
        self.tc = None
        self.has_failures = False

    def handle(self, line):
        # Strip the ANSI characters, they mess up the patterns
        non_ansi_line = self.ANSI_ESCAPE.sub('', line)

        if self.status != TwisterStatus.NONE:
            return

        # Check if we started running a new test
        test_start_match = re.search(self.TEST_START_PATTERN, non_ansi_line)
        if test_start_match:
            # Add the suite name
            suite_name = test_start_match.group("suite_name")
            if suite_name not in self.detected_suite_names:
                self.detected_suite_names.append(suite_name)

            # Generate the internal name of the test
            name = self._internal_name(test_start_match)

            # Assert that we don't already have a running test
            assert (
                self.tc is None
            ), f"gTest error, {self.tc} didn't finish"

            # Check that the instance doesn't exist yet (prevents re-running)
            tc = self.instance.get_case_by_name(name)
            assert tc is None, f"gTest error, {tc} running twice"

            # Create the test instance and set the context
            tc = self.instance.get_case_or_create(name)
            self.tc = tc
            self.tc.status = TwisterStatus.STARTED
            self.testcase_output += line + "\n"
            self._match = True

        # Check if the test run finished
        finished_match = re.search(self.FINISHED_PATTERN, non_ansi_line)
        if finished_match:
            tc = self.instance.get_case_or_create(self.id)
            if self.has_failures or self.tc is not None:
                self.status = TwisterStatus.FAIL
                if self.tc is not None and not self.has_failures:
                    self.reason = f"Gtest failure - test {self.tc} did not finish"
                else:
                    failed = sum(
                        1 for t in self.instance.testcases if t.status == TwisterStatus.FAIL
                    )
                    self.reason = "Gtest failure"
                    if failed > 1:
                        self.reason += f" - {failed} tests failed"
                tc.status = TwisterStatus.FAIL
            else:
                self.status = TwisterStatus.PASS
                tc.status = TwisterStatus.PASS
            return

        # Check if a disabled test was reported. It has no "[ RUN      ]" line, so there is
        # no running test to match it against and the running test, if any, is not affected.
        disabled_match = re.search(self.TEST_DISABLED_PATTERN, non_ansi_line)
        if disabled_match:
            tc = self.instance.get_case_or_create(self._internal_name(disabled_match))
            tc.status = TwisterStatus.SKIP
            tc.reason = "Gtest disabled"
            return

        # Check if the individual test finished
        state, name = self._check_result(non_ansi_line)
        if state == TwisterStatus.NONE or name is None:
            # Nothing finished, keep processing lines
            return

        # Get the matching test and make sure it's the same as the current context
        tc = self.instance.get_case_by_name(name)
        assert (
            tc is not None and tc == self.tc
        ), f"gTest error, mismatched tests. Expected {self.tc} but got {tc}"

        # Test finished, clear the context
        self.tc = None

        # Update the status of the test
        tc.status = state
        if tc.status == TwisterStatus.SKIP:
            tc.reason = "Gtest skip"
        elif tc.status == TwisterStatus.FAIL:
            self.has_failures = True
            self.reason = f"Gtest failure - failed test {tc}"
            tc.output = self.testcase_output
        self.testcase_output = ""
        self._match = False

    def _internal_name(self, match):
        return f"{self.id}.{match.group('full_name').replace('/', '.')}"

    def _check_result(self, line):
        for pattern, status in (
            (self.TEST_PASS_PATTERN, TwisterStatus.PASS),
            (self.TEST_SKIP_PATTERN, TwisterStatus.SKIP),
            (self.TEST_FAIL_PATTERN, TwisterStatus.FAIL),
        ):
            match = re.search(pattern, line)
            if match:
                return status, self._internal_name(match)
        return None, None


class Test(Harness):
    __test__ = False  # for pytest to skip this class when collects tests

    # Ztest log patterns don't require to match the line start exactly: there are platforms
    # where there is some logging prefix at each console line whereas on other platforms
    # without prefixes the leading space is stripped.
    test_suite_start_pattern = re.compile(r"Running TESTSUITE (?P<suite_name>\w*)")
    test_suite_end_pattern = re.compile(
        r"TESTSUITE (?P<suite_name>\S*)\s+(?P<suite_status>succeeded|failed)"
    )
    test_case_start_pattern = re.compile(r"START - (test_)?(\S+)")
    test_case_end_pattern = re.compile(
        r".*(PASS|FAIL|SKIP) - (test_)?(\S*) in (\d*[.,]?\d*) seconds"
    )
    test_suite_summary_pattern = re.compile(
        r"SUITE (?P<suite_status>\S*) - .* \[(?P<suite_name>\S*)\]:"
        r" .* duration = (\d*[.,]?\d*) seconds"
    )
    test_case_summary_pattern = re.compile(
        r".*- (PASS|FAIL|SKIP) - \[([^\.]*).(test_)?(\S*)\] duration = (\d*[.,]?\d*) seconds"
    )
    # Secondary restart signal: Ztest prints this at the start of every run
    # (TC_PRINT_RUNID_START), so it is emitted on every (re)boot and, unlike the
    # boot banner, is part of the test output rather than an application artifact.
    test_runid_start_pattern = re.compile(r"RunID started:")


    def get_testcase(self, tc_name, phase, ts_name=None):
        """ Search a Ztest case among detected in the test image binary
            expecting the same test names as already known from the ELF.
            Track suites and cases unexpectedly found in the log.
        """
        ts_names = self.started_suites.keys()
        if ts_name:
            if self.trace and ts_name not in self.instance.testsuite.ztest_suite_names:
                # This can happen if a ZTEST_SUITE name is macro-generated
                # in the test source files, e.g. based on DT information.
                logger.debug(f"{phase}: unexpected Ztest suite '{ts_name}' is "
                             f"not present among: {self.instance.testsuite.ztest_suite_names}")
            if ts_name not in self.detected_suite_names:
                if self.trace:
                    logger.debug(f"{phase}: detected new Ztest suite '{ts_name}'")
                self.detected_suite_names.append(ts_name)
            ts_names = [ ts_name ] if ts_name in ts_names else []

        # First, try to match the test case ID to the first running Ztest suite with this test name.
        for ts_name_ in ts_names:
            if self.started_suites[ts_name_]['count'] < (0 if phase == 'TS_SUM' else 1):
                continue
            tc_fq_id = self.instance.testsuite.compose_case_name(f"{ts_name_}.{tc_name}")
            if tc := self.instance.get_case_by_name(tc_fq_id):
                if self.trace:
                    logger.debug(f"{phase}: Ztest case '{tc_name}' matched to '{tc_fq_id}")
                return tc
        logger.debug(
            f"{phase}: Ztest case '{tc_name}' is not known"
            f" in {self.started_suites} running suite(s)."
        )
        tc_id = self.instance.testsuite.compose_case_name(tc_name)
        return self.instance.get_case_or_create(tc_id)

    def discard_stale_ztest_state(self, phase, reason):
        """ Drop Ztest state left pending by an image that has restarted.

            Such state is console output captured from a previously-programmed
            image -- the default flash_before=False opens the serial port before
            flashing -- or from a run interrupted by a reboot. Attributing it to
            this run leaves phantom 'started' cases that never end.
        """
        logger.debug(f"{phase}: {reason}; discarding stale Ztest state"
                     f" suites={self.started_suites} cases={self.started_cases}")
        for tc in self.instance.testcases:
            if tc.status == TwisterStatus.STARTED:
                tc.status = TwisterStatus.NONE
        self.started_suites = {}
        self.started_cases = {}
        self.detected_suite_names = []
        self.testcase_output = ""
        self._match = False
        self.ztest = False

    def start_suite(self, suite_name, phase='TS_START'):
        if self.started_suites.get(suite_name, {}).get('count', 0) > 0 \
           and not self.expect_reboot:
            # A suite cannot start while it is already running, so the image
            # restarted. Ztest emits this marker itself, so the restart evidence
            # is present with no dependency on any Kconfig.
            self.discard_stale_ztest_state(phase, f"suite '{suite_name}' already STARTED")
        if suite_name not in self.detected_suite_names:
            self.detected_suite_names.append(suite_name)
        if self.trace and suite_name not in self.instance.testsuite.ztest_suite_names:
            # This can happen if a ZTEST_SUITE name is macro-generated
            # in the test source files, e.g. based on DT information.
            logger.debug(f"{phase}: unexpected Ztest suite '{suite_name}' is "
                         f"not present among: {self.instance.testsuite.ztest_suite_names}")
        if suite_name in self.started_suites:
            if self.trace:
                logger.debug(f"{phase}: START suite '{suite_name}'")
            self.started_suites[suite_name]['count'] += 1
            self.started_suites[suite_name]['repeat'] += 1
        else:
            self.started_suites[suite_name] = { 'count': 1, 'repeat': 0 }

    def end_suite(self, suite_name, phase='TS_END', suite_status=None):
        if suite_name in self.started_suites:
            if phase == 'TS_SUM' and self.started_suites[suite_name]['count'] == 0:
                return
            if self.started_suites[suite_name]['count'] < 1:
                logger.error(
                    f"{phase}: already ENDED suite '{suite_name}':{self.started_suites[suite_name]}"
                )
            elif self.trace:
                logger.debug(f"{phase}: END suite '{suite_name}':{self.started_suites[suite_name]}")
            self.started_suites[suite_name]['count'] -= 1
        elif suite_status == 'SKIP':
            self.start_suite(suite_name, phase)  # register skipped suites at their summary end
            self.started_suites[suite_name]['count'] -= 1
        else:
            logger.warning(f"{phase}: END suite '{suite_name}' without START detected")

    def start_case(self, tc_name, phase='TC_START'):
        if self.started_cases.get(tc_name, {}).get('count', 0) > 0 and not self.expect_reboot:
            self.discard_stale_ztest_state(phase, f"case '{tc_name}' already STARTED")
        if tc_name in self.started_cases:
            self.started_cases[tc_name]['count'] += 1
        else:
            self.started_cases[tc_name] = { 'count': 1 }

    def end_case(self, tc_name, phase='TC_END'):
        if tc_name in self.started_cases:
            if phase == 'TS_SUM' and self.started_cases[tc_name]['count'] == 0:
                return
            if self.started_cases[tc_name]['count'] < 1:
                logger.error(
                    f"{phase}: already ENDED case '{tc_name}':{self.started_cases[tc_name]}"
                )
            elif self.trace:
                logger.debug(f"{phase}: END case '{tc_name}':{self.started_cases[tc_name]}")
            self.started_cases[tc_name]['count'] -= 1
        elif phase != 'TS_SUM':
            logger.warning(f"{phase}: END case '{tc_name}' without START detected")

    def handle(self, line):
        testcase_match = None
        if self._match:
            self.testcase_output += line + "\n"
        if (
            not self.expect_reboot
            and (self.started_suites or self.started_cases)
            and self.test_runid_start_pattern.search(line)
        ):
            # Ztest emits this at the start of every run, so a second one seen
            # while markers are still pending proves the image restarted. Catches
            # a restart that never re-emits a marker that is still pending.
            self.discard_stale_ztest_state('RUNID', 'RunID start marker while Ztest state pending')
        if test_suite_start_match := re.search(self.test_suite_start_pattern, line):
            self.start_suite(test_suite_start_match.group("suite_name"))
        elif test_suite_end_match := re.search(self.test_suite_end_pattern, line):
            suite_name=test_suite_end_match.group("suite_name")
            self.end_suite(suite_name)
            self.ztest = True
        elif testcase_match := re.search(self.test_case_start_pattern, line):
            tc_name = testcase_match.group(2)
            tc = self.get_testcase(tc_name, 'TC_START')
            self.start_case(tc.name)
            # Mark the test as started, if something happens here, it is mostly
            # due to this tests, for example timeout. This should in this case
            # be marked as failed and not blocked (not run).
            tc.status = TwisterStatus.STARTED
            if not self._match:
                self.testcase_output += line + "\n"
                self._match = True
        # some testcases are skipped based on predicates and do not show up
        # during test execution, however they are listed in the summary. Parse
        # the summary for status and use that status instead.
        elif result_match := self.test_case_end_pattern.match(line):
            matched_status = result_match.group(1)
            tc_name = result_match.group(3)
            tc = self.get_testcase(tc_name, 'TC_END')
            self.end_case(tc.name)
            tc.status = TwisterStatus[matched_status]
            if tc.status == TwisterStatus.SKIP:
                tc.reason = "ztest skip"
            tc.duration = float(result_match.group(4))
            if tc.status == TwisterStatus.FAIL:
                tc.output = self.testcase_output
            self.testcase_output = ""
            self._match = False
            self.ztest = True
        elif test_suite_summary_match := self.test_suite_summary_pattern.match(line):
            suite_name=test_suite_summary_match.group("suite_name")
            suite_status=test_suite_summary_match.group("suite_status")
            self._match = False
            self.ztest = True
            self.end_suite(suite_name, 'TS_SUM', suite_status=suite_status)
        elif test_case_summary_match := self.test_case_summary_pattern.match(line):
            matched_status = test_case_summary_match.group(1)
            suite_name = test_case_summary_match.group(2)
            tc_name = test_case_summary_match.group(4)
            tc = self.get_testcase(tc_name, 'TS_SUM', suite_name)
            self.end_case(tc.name, 'TS_SUM')
            if tc.status not in [TwisterStatus.NONE, TwisterStatus[matched_status]]:
                # TestCase miss its END log entry, so its status is from the Suite summary.
                logger.warning(
                    f"TS_SUM: {tc.name} force status: {tc.status}->{TwisterStatus[matched_status]}"
                )
            tc.status = TwisterStatus[matched_status]
            if tc.status == TwisterStatus.SKIP:
                tc.reason = "ztest skip"
            tc.duration = float(test_case_summary_match.group(5))
            if tc.status == TwisterStatus.FAIL:
                tc.output = self.testcase_output
            self.testcase_output = ""
            self._match = False
            self.ztest = True

        self.process_test(line)

        if not self.ztest and self.status != TwisterStatus.NONE:
            logger.debug(f"{self.id} is not a Ztest, status:{self.status}")
            tc = self.instance.get_case_or_create(self.id)
            if self.status == TwisterStatus.PASS:
                tc.status = TwisterStatus.PASS
            else:
                tc.status = TwisterStatus.FAIL
                tc.reason = "Test failure"


class Ztest(Test):
    pass


class Bsim(Script):

    def build(self):
        """
        Copying the application executable to BabbleSim's bin directory enables
        running multidevice bsim tests after twister has built them.
        """

        if self.instance is None:
            return

        original_exe_path: str = os.path.join(self.instance.build_dir, 'zephyr', 'zephyr.exe')
        if not os.path.exists(original_exe_path):
            logger.warning('Cannot copy bsim exe - cannot find original executable.')
            return

        bsim_out_path: str = os.getenv('BSIM_OUT_PATH', '')
        if not bsim_out_path:
            logger.warning('Cannot copy bsim exe - BSIM_OUT_PATH not provided.')
            return

        new_exe_name: str = self.instance.testsuite.harness_config.get('bsim_exe_name', '')
        if new_exe_name:
            new_exe_name = f'bs_{self.instance.platform.name}_{new_exe_name}'
        else:
            new_exe_name = self.instance.name
            new_exe_name = f'bs_{new_exe_name}'

        new_exe_name = new_exe_name.replace(os.path.sep, '_').replace('.', '_').replace('@', '_')

        new_exe_path: str = os.path.join(bsim_out_path, 'bin', new_exe_name)
        logger.debug(f'Copying executable from {original_exe_path} to {new_exe_path}')
        shutil.copy(original_exe_path, new_exe_path)


class Ctest(ReportHarness):

    report_tool = 'Ctest'

    def configure(self, instance: TestInstance):
        super().configure(instance)
        self.report_file = os.path.join(self.running_dir, 'report.xml')

    def generate_command(self):
        config = self.instance.testsuite.harness_config
        handler: Handler = self.instance.handler
        ctest_args_yaml = config.get('ctest_args', []) if config else []
        command = [
            'ctest',
            '--build-nocmake',
            '--test-dir',
            self.running_dir,
            '--output-junit',
            self.report_file,
            '--output-log',
            self.log_file_path,
            '--output-on-failure',
        ]
        base_timeout = handler.get_test_timeout()
        command.extend(['--timeout', str(base_timeout)])
        command.extend(ctest_args_yaml)

        if handler.options.ctest_args:
            command.extend(handler.options.ctest_args)

        return command

    def _parse_report_file(self, report):
        suite = junit.JUnitXml.fromfile(report)
        if suite is None:
            self.status = TwisterStatus.SKIP
            self.instance.reason = 'No tests collected'
            return

        if not isinstance(suite, junit.TestSuite):
            suite = junit.TestSuite.fromelem(suite)

        if suite.failures and suite.failures > 0:
            self.status = TwisterStatus.FAIL
            self.instance.reason = f"{suite.failures}/{suite.tests} ctest scenario(s) failed"
        elif suite.errors and suite.errors > 0:
            self.status = TwisterStatus.ERROR
            self.instance.reason = 'Error during ctest execution'
        elif suite.skipped == suite.tests:
            self.status = TwisterStatus.SKIP
        else:
            self.status = TwisterStatus.PASS
        self.instance.execution_time = suite.time

        for case in suite:
            tc = self.instance.add_testcase(f"{self.id}.{case.name}")
            tc.duration = case.time
            if any(isinstance(r, junit.Failure) for r in case.result):
                tc.status = TwisterStatus.FAIL
                tc.output = case.system_out
            elif any(isinstance(r, junit.Error) for r in case.result):
                tc.status = TwisterStatus.ERROR
                tc.output = case.system_out
            elif any(isinstance(r, junit.Skipped) for r in case.result):
                tc.status = TwisterStatus.SKIP
                tc.reason = next((r.message for r in case.result \
                        if isinstance(r, junit.Skipped)), 'Ctest skip')
            else:
                tc.status = TwisterStatus.PASS


class HarnessImporter:

    @staticmethod
    def get_harness(harness_name):
        thismodule = sys.modules[__name__]
        try:
            if harness_name:
                harness_class = getattr(thismodule, harness_name)
            else:
                harness_class = thismodule.Test
            return harness_class()
        except AttributeError as e:
            logger.debug(f"harness {harness_name} not implemented: {e}")
            return None
