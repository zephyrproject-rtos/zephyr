#!/usr/bin/env python3
# vim: set syntax=python ts=4 :
#
# Copyright (c) 2018-2022 Intel Corporation
# Copyright 2022 NXP
# Copyright (c) 2024 Arm Limited (or its affiliates). All rights reserved.
#
# SPDX-License-Identifier: Apache-2.0
from __future__ import annotations

import argparse
import codecs
import contextlib
import csv
import logging
import math
import os
import re
import select
import shlex
import signal
import subprocess
import sys
import threading
import time
from enum import Enum
from pathlib import Path
from queue import Empty, Queue
from typing import TYPE_CHECKING

import psutil
from domains import Domains
from twisterlib import ZEPHYR_BASE
from twisterlib.constants import FAULT_REASON
from twisterlib.environment import strip_ansi_sequences
from twisterlib.hardwaredata import CompoundHardwareData
from twisterlib.platform import Platform
from twisterlib.runmonitor import console_ui_active
from twisterlib.statuses import TwisterStatus

if TYPE_CHECKING:
    from twisterlib.testinstance import TestInstance

try:
    import serial
    from serial.tools import list_ports
except ImportError:
    print("Install pyserial python module with pip to use --device-testing option.")

try:
    import pty

except ImportError as capture_error:
    if os.name == "nt":  # "nt" means that program is running on Windows OS
        pass  # "--device-serial-pty" option is not supported on Windows OS
    else:
        raise capture_error

logger = logging.getLogger('twister')

# Once a test reports its first status, the QEMU monitor keeps reading briefly
# to catch late output. Coverage dumps take much longer than a normal tail.
COVERAGE_TIMEOUT_EXTENSION = 30
POST_STATUS_TIMEOUT_EXTENSION = 2


def terminate_process(proc):
    """
    encapsulate terminate functionality so we do it consistently where ever
    we might want to terminate the proc.  We need try_kill_process_by_pid
    because of both how newer ninja (1.6.0 or greater) and .NET / renode
    work.  Newer ninja's don't seem to pass SIGTERM down to the children
    so we need to use try_kill_process_by_pid.
    """

    children = []

    with contextlib.suppress(ProcessLookupError, psutil.NoSuchProcess):
        children = psutil.Process(proc.pid).children(recursive=True)
        for child in children:
            with contextlib.suppress(ProcessLookupError, psutil.NoSuchProcess):
                os.kill(child.pid, signal.SIGTERM)

    if children:
        _, alive = psutil.wait_procs(children, timeout=5, callback=None)
        for p in alive:
            with contextlib.suppress(psutil.NoSuchProcess, psutil.AccessDenied):
                p.kill()

    proc.terminate()
    # sleep for a while before attempting to kill
    time.sleep(0.5)
    proc.kill()


class Handler:
    class FailureType(Enum):
        TIMEOUT = "Timeout"
        CRASH = "Crash"
        FLASH = "Flash Error"
        NONE = "None"
    def __init__(self, instance: TestInstance, type_str: str, options: argparse.Namespace,
                 generator_cmd: str | None = None, suite_name_check: bool = True):
        """Constructor

        """
        self.options = options

        self.run = False
        self.type_str = type_str

        self.pid_fn = None
        self.call_make_run = True

        self.name = instance.name
        self.instance = instance
        self.sourcedir = instance.testsuite.source_dir
        self.build_dir = instance.build_dir
        self.log = os.path.join(self.build_dir, "handler.log")
        self.returncode = 0
        self.generator_cmd = generator_cmd
        self.suite_name_check = suite_name_check
        self.ready = False
        self.ignore_crash = False
        self.ignore_unexpected_eof = False
        self.execution_time = 0

        self.args = []
        self.terminated = False

    def get_test_timeout(self):
        return math.ceil(self.instance.testsuite.timeout *
                         self.instance.platform.timeout_multiplier *
                         self.options.timeout_multiplier)

    def terminate(self, proc):
        terminate_process(proc)
        self.terminated = True

    def _verify_ztest_suite_name(self, harness_status, detected_suite_names):
        """
        If test suite names was found in test's C source code, then verify if
        detected suite names from output correspond to expected suite names
        (and not in reverse).
        """
        expected_suite_names = self.instance.testsuite.ztest_suite_names
        logger.debug(f"Expected suite names:{expected_suite_names}")
        logger.debug(f"Detected suite names:{detected_suite_names}")
        if not expected_suite_names or \
                harness_status != TwisterStatus.PASS:
            return
        if not detected_suite_names:
            self._missing_suite_name(expected_suite_names)
            return
        # compare the expect and detect from end one by one without order
        _d_suite = detected_suite_names[-len(expected_suite_names):]
        if (
            set(_d_suite) != set(expected_suite_names)
            and not set(_d_suite).issubset(set(expected_suite_names))
        ):
            self._missing_suite_name(expected_suite_names)

    def _missing_suite_name(self, expected_suite_names):
        """
        Change result of performed test if problem with missing or unpropper
        suite name was occurred.
        """
        self.instance.status = TwisterStatus.FAIL
        self.instance.execution_time = self.execution_time
        for tc in self.instance.testcases:
            tc.status = TwisterStatus.FAIL
        self.instance.reason = "Testsuite mismatch"
        logger.debug(
            "Test suite names were not printed or some of them in output"
            f" do not correspond with expected: {str(expected_suite_names)}",
        )

    def _final_handle_actions(self, harness):

        # only for Ztest tests:
        harness_class_name = type(harness).__name__
        if self.suite_name_check and harness_class_name == "Test":
            self._verify_ztest_suite_name(
                harness.status,
                harness.detected_suite_names
                )
            if self.instance.status == TwisterStatus.FAIL:
                return
            if not harness.matched_run_id and harness.run_id_exists:
                self.instance.status = TwisterStatus.FAIL
                self.instance.execution_time = self.execution_time
                self.instance.reason = "RunID mismatch"
                for tc in self.instance.testcases:
                    tc.status = TwisterStatus.FAIL

        self.instance.record(harness.recording)

    def get_default_domain_build_dir(self):
        if self.instance.sysbuild:
            # Load domain yaml to get default domain build directory
            # Note: for targets using QEMU, we assume that the target will
            # have added any additional images to the run target manually
            domain_path = os.path.join(self.build_dir, "domains.yaml")
            domains = Domains.from_file(domain_path)
            logger.debug(f"Loaded sysbuild domain data from {domain_path}")
            build_dir = domains.get_default_domain().build_dir
        else:
            build_dir = self.build_dir
        return build_dir

    def _update_instance_info(self, harness, failure_type=FailureType.NONE):
        self.instance.execution_time = self.execution_time
        if (not self.terminated and self.returncode != 0 and not self.ignore_crash) or \
            harness.status == TwisterStatus.NONE:

            # In case of a crash, we set the status to Fail
            self.instance.status = TwisterStatus.FAIL

            # Depending on the failure type, we set the reason
            if self.options.enable_valgrind and self.returncode == 2:
                self.instance.reason = "Valgrind error"
            elif harness.fault:
                # The console showed an unexpected fatal error: the test
                # crashed. A crash typically also makes the run time out or
                # the simulator exit with an error, so report the crash
                # itself rather than those side effects.
                self.instance.reason = FAULT_REASON
            elif failure_type == self.FailureType.TIMEOUT:
                self.instance.reason = "Timeout"
            elif failure_type == self.FailureType.FLASH:
                self.instance.reason = "Timeout during flashing"

            # In case none of the above applies, we set a generic error
            if not self.instance.reason and self.returncode != 0:
                self.instance.reason = f"Exited with {self.returncode}"
            else:
                self.instance.reason = self.instance.reason or "Unknown Error"
        elif harness.status != TwisterStatus.NONE:
            self.instance.status = harness.status
            if harness.status in [TwisterStatus.FAIL, TwisterStatus.ERROR]:
                self.instance.reason = harness.reason
        elif failure_type in [self.FailureType.TIMEOUT]:
            self.instance.reason = "Timeout"
        else:
            self.instance.reason = "Unknown Error"

        if self.instance.status in [TwisterStatus.ERROR, TwisterStatus.FAIL]:
            self.instance.add_missing_case_status(TwisterStatus.BLOCK, self.instance.reason)

class BinaryHandler(Handler):
    def __init__(
        self,
        instance,
        type_str: str,
        options: argparse.Namespace,
        generator_cmd: str | None = None,
        suite_name_check: bool = True
    ):
        """Constructor

        @param instance Test Instance
        """
        super().__init__(instance, type_str, options, generator_cmd, suite_name_check)

        self.seed = None
        self.extra_test_args = None
        self.line = ""
        self.binary: str | None = None

    def try_kill_process_by_pid(self):
        if self.pid_fn:
            with open(self.pid_fn) as pid_file:
                pid = int(pid_file.read())
            os.unlink(self.pid_fn)
            self.pid_fn = None  # clear so we don't try to kill the binary twice
            with contextlib.suppress(ProcessLookupError, psutil.NoSuchProcess):
                os.kill(pid, signal.SIGKILL)

    def _output_reader(self, proc):
        self.line = proc.stdout.readline()

    def _output_handler(self, proc, harness):
        suffix = '\\r\\n'

        with open(self.log, "w") as log_out_fp:
            timeout_extended = False
            timeout_time = time.time() + self.get_test_timeout()
            while True:
                this_timeout = timeout_time - time.time()
                if this_timeout < 0:
                    break
                reader_t = threading.Thread(target=self._output_reader, args=(proc,), daemon=True)
                reader_t.start()
                reader_t.join(this_timeout)
                if not reader_t.is_alive() and self.line != "":
                    stripped_line = self.line.rstrip()
                    if stripped_line.endswith(suffix):
                        stripped_line = stripped_line[:-len(suffix)].rstrip()
                    logger.debug(f"OUTPUT: {stripped_line}")
                    log_out_fp.write(strip_ansi_sequences(self.line))
                    log_out_fp.flush()
                    harness.handle(stripped_line)
                    # A harness status means the run reached a verdict; a
                    # fault means it crashed and no verdict is coming. In
                    # both cases stop after a short grace period to catch
                    # late output instead of waiting for the full timeout.
                    if (
                        (harness.status != TwisterStatus.NONE or harness.fault)
                        and not timeout_extended
                        or harness.capture_coverage
                    ):
                        timeout_extended = True
                        if harness.capture_coverage or self.options.enable_coverage:
                            timeout_time = time.time() + COVERAGE_TIMEOUT_EXTENSION
                        else:
                            timeout_time = time.time() + POST_STATUS_TIMEOUT_EXTENSION
                else:
                    reader_t.join(0)
                    break
            try:
                # POSIX arch based ztests end on their own,
                # so let's give it up to 100ms to do so
                proc.wait(0.1)
            except subprocess.TimeoutExpired:
                self.terminate(proc)

    def _create_command(self, robot_test):

        if robot_test:
            keywords = os.path.join(self.options.coverage_basedir, 'tests/robot/common.robot')
            elf = os.path.join(self.build_dir, "zephyr/zephyr.elf")
            command = [self.generator_cmd]
            resc = ""
            uart = ""
            # os.path.join cannot be used on a Mock object, so we are
            # explicitly checking the type
            plat = self.instance.platform
            if isinstance(plat, Platform):
                if plat.resc:
                    for board_dir in self.options.board_root:
                        path = os.path.join(Path(board_dir).parent, plat.resc)
                        if os.path.exists(path):
                            resc = path
                            break
                uart = plat.uart
                sim = plat.simulator_by_name(None)
                if resc:
                    # Renode-based robot test (existing behavior)
                    command = ["renode-test",
                                "--variable", "KEYWORDS:" + keywords,
                                "--variable", "ELF:@" + elf,
                                "--variable", "RESC:@" + resc,
                                "--variable", "UART:" + uart]
                elif sim.name in ['native']:
                    # native_sim support
                    binary = os.path.join(self.build_dir, "zephyr", "zephyr.exe")
                    robot_dir = os.path.join(ZEPHYR_BASE, 'tests', 'robot')
                    native_keywords = os.path.join(robot_dir, 'common_native.robot')
                    command = ["robot",
                               "--pythonpath", robot_dir,
                               "--outputdir", self.build_dir,
                               "--variable", "KEYWORDS:" + native_keywords,
                               "--variable", "ELF:@" + elf,
                               "--variable", "BINARY:" + binary,
                               "--variable", "BUILD_DIR:" + self.build_dir]
                else:
                    raise ValueError(f"Unsupported platform for robot test: {plat.name}")

        elif self.call_make_run:
            if self.options.sim_name:
                target = f"run_{self.options.sim_name}"
            else:
                target = "run"

            command = [self.generator_cmd, "-C", self.get_default_domain_build_dir(), target]
        elif self.instance.testsuite.type == "unit":
            assert self.binary, "Missing binary in unit testsuite."
            command = [self.binary]
        else:
            binary = os.path.join(self.get_default_domain_build_dir(), "zephyr", "zephyr.exe")
            command = [binary]

        if self.options.enable_valgrind:
            command = ["valgrind", "--error-exitcode=2",
                       "--leak-check=full",
                       "--suppressions=" + ZEPHYR_BASE + "/scripts/valgrind.supp",
                       "--log-file=" + self.build_dir + "/valgrind.log",
                       "--track-origins=yes",
                       ] + command

        # Only valid for native_sim
        if self.seed is not None:
            command.append(f"--seed={self.seed}")
        if self.extra_test_args is not None:
            command.extend(self.extra_test_args)

        return command

    def _create_env(self):
        env = os.environ.copy()
        if self.options.enable_asan:
            env["ASAN_OPTIONS"] = "log_path=stdout:" + \
                                  env.get("ASAN_OPTIONS", "")
            if not self.options.enable_lsan:
                env["ASAN_OPTIONS"] += "detect_leaks=0"

        if self.options.enable_ubsan:
            env["UBSAN_OPTIONS"] = "log_path=stdout:halt_on_error=1:" + \
                                  env.get("UBSAN_OPTIONS", "")

        return env

    def handle(self, harness):
        robot_test = getattr(harness, "is_robot_test", False) is True

        command = self._create_command(robot_test)

        logger.debug("Spawning process: " +
                     " ".join(shlex.quote(word) for word in command) + os.linesep +
                     "in directory: " + self.build_dir)

        start_time = time.time()

        env = self._create_env()

        if robot_test:
            harness.run_robot_test(command, self)
            return

        stderr_log = f"{self.instance.build_dir}/handler_stderr.log"
        # Keep the binary away from the terminal's stdin while the
        # --console-monitor UI owns it, so it cannot steal or re-mode it.
        stdin = subprocess.DEVNULL if console_ui_active() else None
        with open(stderr_log, "w+") as stderr_log_fp, subprocess.Popen(
            command, stdin=stdin, stdout=subprocess.PIPE, stderr=stderr_log_fp,
            cwd=self.build_dir, env=env, text=True, encoding="utf-8", errors="replace"
        ) as proc:
            logger.debug(f"Spawning BinaryHandler Thread for {self.name}")
            t = threading.Thread(target=self._output_handler, args=(proc, harness,), daemon=True)
            t.start()
            t.join()
            if t.is_alive():
                self.terminate(proc)
                t.join()
            proc.wait()
            self.returncode = proc.returncode
            if proc.returncode != 0:
                self.instance.status = TwisterStatus.ERROR
                self.instance.reason = f"rc={proc.returncode}"
            self.try_kill_process_by_pid()

        self.execution_time = time.time() - start_time

        # FIXME: This is needed when killing the simulator, the console is
        # garbled and needs to be reset. Did not find a better way to do that.
        # Must not run while the --console-monitor curses UI owns the
        # terminal: stty sane would knock it out of cbreak/noecho mode and
        # kill its keyboard handling.
        if sys.stdout.isatty() and not console_ui_active():
            subprocess.call(["stty", "sane"], stdin=sys.stdout)

        self._update_instance_info(harness)

        self._final_handle_actions(harness)


class SimulationHandler(BinaryHandler):
    def __init__(
        self,
        instance,
        type_str: str,
        options: argparse.Namespace,
        generator_cmd: str | None = None,
        suite_name_check: bool = True,
    ):
        """Constructor

        @param instance Test Instance
        """
        super().__init__(instance, type_str, options, generator_cmd, suite_name_check)

        if type_str == 'renode':
            self.pid_fn = os.path.join(instance.build_dir, "renode.pid")
        elif type_str == 'native':
            self.call_make_run = False
            self.ready = True


class DeviceHandler(Handler):
    def get_test_timeout(self):
        timeout = super().get_test_timeout()
        if self.options.enable_coverage:
            # wait more for gcov data to be dumped on console
            timeout += 120
        return timeout

    def monitor_serial(self, ser, halt_event, harness):
        if self.options.enable_coverage:
            # Set capture_coverage to True to indicate that right after
            # test results we should get coverage data, otherwise we exit
            # from the test.
            harness.capture_coverage = True

        # Wait for serial connection
        while not ser.isOpen():
            if halt_event.is_set():
                return
            time.sleep(0.1)

        # Clear serial leftover.
        ser.reset_input_buffer()

        with open(self.log, "w", encoding="utf-8") as log_out_fp:
            while ser.isOpen():
                if halt_event.is_set():
                    logger.debug('halted')
                    break

                try:
                    if not ser.in_waiting:
                        # no incoming bytes are waiting to be read from
                        # the serial input buffer, let other threads run
                        time.sleep(0.001)
                        continue
                # maybe the serial port is still in reset
                # check status may cause error
                # wait for more time
                except OSError:
                    time.sleep(0.001)
                    continue
                except TypeError:
                    # This exception happens if the serial port was closed and
                    # its file descriptor cleared in between of ser.isOpen()
                    # and ser.in_waiting checks.
                    logger.debug("Serial port is already closed, stop reading.")
                    break

                serial_line = None
                # SerialException may happen during the serial device power off/on process.
                with contextlib.suppress(TypeError, serial.SerialException):
                    serial_line = ser.readline()

                # Just because ser_fileno has data doesn't mean an entire line
                # is available yet.
                if serial_line:
                    # can be more lines in serial_line so split them before handling
                    for sl in serial_line.decode('utf-8', 'replace').splitlines(keepends=True):
                        log_out_fp.write(strip_ansi_sequences(sl))
                        log_out_fp.flush()
                        if sl := sl.strip():
                            logger.debug(f"DEVICE: {sl}")
                            harness.handle(sl)

                if harness.status != TwisterStatus.NONE and not harness.capture_coverage:
                    break

    @staticmethod
    def _stop_monitor(thread, ser, halt_event):
        # Only handle() closes the serial port, and only once monitor_serial()
        # stopped reading it. Closing it under a readline() waiting for the
        # rest of a line would not wake that readline() up: cancel it.
        halt_event.set()
        if ser.isOpen():
            ser.cancel_read()
        thread.join(5)

    def _create_device_args(self, hardware):
        """Arguments with the build directory and the board id, as given to the scripts."""
        args = ['--build-dir', self.build_dir]

        board_id = hardware.probe_id or hardware.id
        if board_id:
            args.extend(['--board-id', board_id])

        return args

    def run_custom_script(self, script, timeout):
        hardware = self.instance.reserved_duts[0]
        command = [script, *self._create_device_args(hardware)]
        with subprocess.Popen(command, stderr=subprocess.PIPE, stdout=subprocess.PIPE) as proc:
            try:
                stdout, stderr = proc.communicate(timeout=timeout)
                logger.debug(stdout.decode())
                if proc.returncode != 0:
                    logger.error(f"Custom script failure: {stderr.decode(errors='ignore')}")

            except subprocess.TimeoutExpired:
                proc.kill()
                proc.communicate()
                logger.error(f"{script} timed out")

    def _create_flash_command(self, hardware):
        flash_command = next(csv.reader([self.options.flash_command]))

        command = [flash_command[0], *self._create_device_args(hardware)]
        command.extend(flash_command[1:])

        return command

    def _create_command(self, runner, hardware):
        if self.options.flash_command:
            return self._create_flash_command(hardware)

        command = ["west"]
        command_extra_args = []
        if self.options.verbose > 2:
            command.append(f"-{'v' * (self.options.verbose - 2)}")

        west_flash_cmd = self.options.west_flash_cmd or hardware.west_flash_cmd or "flash"
        if west_flash_cmd == "debug":
            command_extra_args.append('--batch')
        command.extend([west_flash_cmd, "--no-rebuild", "-d", self.build_dir])

        # There are three ways this option is used.
        # 1) bare: default flags
        #    This results in options.west_flash == []
        # 2) with a value: --west-flash="--board-id=42"
        #    This results in options.west_flash == "--board-id=42"
        # 3) Multiple values: --west-flash="--board-id=42,--erase"
        #    This results in options.west_flash == "--board-id=42 --erase"
        if self.options.west_flash and self.options.west_flash != []:
            command_extra_args.extend(next(csv.reader([self.options.west_flash])))

        if runner:
            command.append("--runner")
            command.append(runner)

            board_id = hardware.probe_id or hardware.id
            product = hardware.product
            if board_id is not None:
                if "nrf" in runner or runner in ("pyocd", "spsdk"):
                    command_extra_args.append("--dev-id")
                    command_extra_args.append(board_id)
                elif runner == "esp32":
                    command_extra_args.append("--esp-device")
                    command_extra_args.append(board_id)
                elif runner == 'openocd' and product in [
                    'STM32 STLink',
                    'STLINK-V3',
                ]:
                    command_extra_args.append("--cmd-pre-init")
                    command_extra_args.append(f"hla_serial {board_id}")
                elif runner == 'openocd' and product == "Raspberry Pi Debug Probe (CMSIS-DAP)":
                    command_extra_args.append("--cmd-pre-init")
                    command_extra_args.append(f"cmsis_dap_serial {board_id}")
                elif runner == "openocd" and (product in ("EDBG CMSIS-DAP", "LPC-LINK2 CMSIS-DAP")):
                    command_extra_args.append("--cmd-pre-init")
                    command_extra_args.append(f"adapter serial {board_id}")
                elif runner in ("jlink", "mplab_ipe"):
                    command.append("--dev-id")
                    command.append(board_id)
                elif runner == "linkserver":
                    # for linkserver
                    # --probe=#<number> select by probe index
                    # --probe=<serial number> select by probe serial number
                    command.append(f"--probe={board_id}")
                elif runner == "stm32cubeprogrammer" and product != "BOOT-SERIAL":
                    command.append('--dev-id')
                    command.append(board_id)

                # Receive parameters from base_params field.
                if hardware.base_params:
                    for param in hardware.base_params:
                        command.append(param)

                # Receive parameters from runner_params field.
                if hardware.runner_params:
                    for param in hardware.runner_params:
                        command_extra_args.append(param)

        if command_extra_args:
            command.append('--')
            command.extend(command_extra_args)

        return command

    def _terminate_pty(self, ser_pty, ser_pty_process):
        logger.debug(f"Terminating serial-pty:'{ser_pty}'")
        terminate_process(ser_pty_process)
        try:
            (stdout, stderr) = ser_pty_process.communicate(timeout=self.get_test_timeout())
            logger.debug(f"Terminated serial-pty:'{ser_pty}', stdout:'{stdout}', stderr:'{stderr}'")
        except subprocess.TimeoutExpired:
            logger.debug(f"Terminated serial-pty:'{ser_pty}'")
    #

    def _create_serial_connection(self, serial_device, hardware_baud,
                                  flash_timeout, serial_pty, ser_pty_process):
        try:
            ser = serial.Serial(
                serial_device,
                baudrate=hardware_baud,
                parity=serial.PARITY_NONE,
                stopbits=serial.STOPBITS_ONE,
                bytesize=serial.EIGHTBITS,
                # the worst case of no serial input
                timeout=max(flash_timeout, self.get_test_timeout())
            )
        except serial.SerialException as e:
            self._handle_serial_exception(e, serial_pty, ser_pty_process)
            raise

        return ser

    def _handle_serial_exception(self, exception, serial_pty, ser_pty_process):
        self.instance.status = TwisterStatus.FAIL
        self.instance.reason = "Serial Device Error"
        logger.error(f"Serial device error: {exception!s}")

        self.instance.add_missing_case_status(TwisterStatus.BLOCK, "Serial Device Error")
        if serial_pty and ser_pty_process:
            self._terminate_pty(serial_pty, ser_pty_process)

    def _start_serial_pty(self, serial_pty, serial_pty_master):
        ser_pty_process = None
        try:
            # Pass environment variables including platform name to serial PTY script
            env = os.environ.copy()
            if hasattr(self, 'instance') and hasattr(self.instance, 'platform'):
                env['TWISTER_PLATFORM'] = self.instance.platform.name
            ser_pty_process = subprocess.Popen(
                re.split('[, ]', serial_pty),
                stdout=serial_pty_master,
                stdin=serial_pty_master,
                stderr=serial_pty_master,
                env=env
            )
        except subprocess.CalledProcessError as error:
            logger.error(
                f"Failed to run subprocess {serial_pty}, error {error.output}"
            )

        return ser_pty_process

    def _handle_robot_test(self, harness, hardware, command, serial_device, serial_pty,
                            post_flash_script, post_script, script_param, flash_timeout):
        """Flash device and run Robot Framework test directly without serial monitoring."""
        start_time = time.time()
        d_log = f"{self.instance.build_dir}/device.log"
        logger.debug(f'Flash command: {command}')
        failure_type = Handler.FailureType.NONE
        stderr = b""

        try:
            with subprocess.Popen(
                command, stderr=subprocess.PIPE, stdout=subprocess.PIPE
            ) as proc:
                try:
                    stdout, stderr = proc.communicate(timeout=flash_timeout)
                    logger.debug(stdout.decode(errors="ignore"))
                    if proc.returncode != 0:
                        self.instance.status = TwisterStatus.ERROR
                        self.instance.reason = "Device issue (Flash error?)"
                        failure_type = Handler.FailureType.FLASH
                        with open(d_log, "w") as dlog_fp:
                            dlog_fp.write(stderr.decode())
                except subprocess.TimeoutExpired:
                    logger.warning("Flash operation timed out.")
                    self.terminate(proc)
                    proc.communicate()
                    self.instance.status = TwisterStatus.ERROR
                    self.instance.reason = "Device issue (Flash timeout)"
                    failure_type = Handler.FailureType.FLASH
        except subprocess.CalledProcessError:
            self.instance.status = TwisterStatus.ERROR
            self.instance.reason = "Device issue (Flash error)"
            failure_type = Handler.FailureType.FLASH

        if stderr:
            with open(d_log, "w") as dlog_fp:
                dlog_fp.write(stderr.decode())

        if post_flash_script:
            timeout = 30
            if script_param:
                timeout = script_param.get("post_flash_timeout", timeout)
            self.run_custom_script(post_flash_script, timeout)

        self.execution_time = time.time() - start_time

        if failure_type == Handler.FailureType.NONE:
            robot_command = ["robot",
                             "--variable", f"SERIAL:{serial_device}",
                             "--variable", f"BAUD:{hardware.serial_baud}",
                             "--variable", f"BUILD_DIR:{self.build_dir}"]
            harness.run_robot_test(robot_command, self)

        if post_script:
            timeout = 30
            if script_param:
                timeout = script_param.get("post_script_timeout", timeout)
            self.run_custom_script(post_script, timeout)

    def handle(self, harness):
        robot_test = getattr(harness, "is_robot_test", False) is True
        hardware: CompoundHardwareData = self.instance.reserved_duts[0]

        # Run pre-script BEFORE starting serial PTY to avoid conflicts
        pre_script = hardware.pre_script
        script_param = hardware.script_param

        if pre_script:
            timeout = 30
            if script_param:
                timeout = script_param.get("pre_script_timeout", timeout)
            self.run_custom_script(pre_script, timeout)

        runner = hardware.runner or self.options.west_runner
        serial_pty = hardware.serial_pty

        if not serial_pty:
            serial_device = hardware.serial
        else:
            ser_pty_master, slave = pty.openpty()
            serial_device = os.ttyname(slave)

        logger.debug(f"Using serial device {serial_device} @ {hardware.serial_baud} baud")

        command = self._create_command(runner, hardware)

        post_flash_script = hardware.post_flash_script
        post_script = hardware.post_script

        flash_timeout = hardware.flash_timeout
        if hardware.flash_with_test:
            flash_timeout += self.get_test_timeout()

        if robot_test:
            # For robot tests: flash the device, then hand off to Robot Framework
            # directly. Robot Framework will open the serial port itself.
            self._handle_robot_test(
                harness, hardware, command, serial_device, serial_pty,
                post_flash_script, post_script, script_param, flash_timeout
            )
            return

        serial_port = None
        ser_pty_process = None
        if hardware.flash_before is False:
            if serial_pty:
                ser_pty_process = self._start_serial_pty(serial_pty, ser_pty_master)
            serial_port = serial_device

        try:
            ser = self._create_serial_connection(
                serial_port,
                hardware.serial_baud,
                flash_timeout,
                serial_pty,
                ser_pty_process
            )
        except serial.SerialException:
            return

        halt_monitor_evt = threading.Event()

        t = threading.Thread(target=self.monitor_serial, daemon=True,
                             args=(ser, halt_monitor_evt, harness))
        start_time = time.time()
        t.start()

        d_log = f"{self.instance.build_dir}/device.log"
        logger.debug(f'Flash command: {command}', )
        failure_type = Handler.FailureType.NONE
        try:
            stdout = stderr = None
            with subprocess.Popen(command, stderr=subprocess.PIPE, stdout=subprocess.PIPE) as proc:
                try:
                    (stdout, stderr) = proc.communicate(timeout=flash_timeout)
                    # ignore unencodable unicode chars
                    logger.debug(stdout.decode(errors="ignore"))

                    if proc.returncode != 0:
                        self.instance.status = TwisterStatus.ERROR
                        self.instance.reason = "Device issue (Flash error?)"
                        failure_type = Handler.FailureType.FLASH
                        with open(d_log, "w") as dlog_fp:
                            dlog_fp.write(stderr.decode())
                        halt_monitor_evt.set()
                except subprocess.TimeoutExpired:
                    logger.warning("Flash operation timed out.")
                    self.terminate(proc)
                    (stdout, stderr) = proc.communicate()
                    self.instance.status = TwisterStatus.ERROR
                    self.instance.reason = "Device issue (Timeout)"
                    failure_type = Handler.FailureType.FLASH

            with open(d_log, "w") as dlog_fp:
                dlog_fp.write(stderr.decode())

        except subprocess.CalledProcessError:
            halt_monitor_evt.set()
            self.instance.status = TwisterStatus.ERROR
            self.instance.reason = "Device issue (Flash error)"
            failure_type = Handler.FailureType.FLASH

        if post_flash_script:
            timeout = 30
            if script_param:
                timeout = script_param.get("post_flash_timeout", timeout)
            self.run_custom_script(post_flash_script, timeout)

        # Connect to device after flashing it
        if hardware.flash_before:
            try:
                logger.debug(f"Attach serial device {serial_device} @ {hardware.serial_baud} baud")
                ser.port = serial_device

                if serial_pty:
                    ser_pty_process = self._start_serial_pty(serial_pty, ser_pty_master)
                    ser.open()
                elif runner == "esp32":
                    # Apply ESP32-specific RTS/DTR reset logic
                    logger.debug("Applying ESP32 RTS/DTR reset sequence")

                    # Prepare: IO0=HIGH (DTR=True), EN=HIGH (RTS=False)
                    ser.dtr = True
                    ser.rts = False

                    ser.open()

                    # Reset pulse: IO0=LOW (DTR=False), EN=LOW (RTS=True)
                    ser.dtr = False
                    ser.rts = True
                    time.sleep(0.1)

                    # Return to normal boot
                    ser.rts = False
                else:
                    # Wait for serial port to appear after flashing
                    # To keep dependency between flash_timeout proposed 20% of this value
                    # but not less than 10s. TO keep clarity of measurement,
                    # declare new start time instead of using existing one start_time.
                    serial_wait_timeout = max(10, int(flash_timeout * 0.2))
                    flash_start_time = time.time()
                    while os.path.realpath(ser.port) not in (
                        os.path.realpath(p.device) for p in list_ports.comports()
                    ):
                        time.sleep(0.1)
                        if time.time() - flash_start_time > serial_wait_timeout:
                            break
                    ser.open()

            except serial.SerialException as e:
                self._handle_serial_exception(e, serial_pty, ser_pty_process)
                self._stop_monitor(t, ser, halt_monitor_evt)
                return

        if failure_type != Handler.FailureType.FLASH:
            # Always wait at most the test timeout here after flashing.
            t.join(self.get_test_timeout())
            if t.is_alive():
                logger.debug(
                    f"Timed out while monitoring serial output on {self.instance.platform.name}"
                )

        self._stop_monitor(t, ser, halt_monitor_evt)
        if ser.isOpen():
            ser.close()

        if serial_pty:
            self._terminate_pty(serial_pty, ser_pty_process)

        self.execution_time = time.time() - start_time

        self._update_instance_info(harness, failure_type=failure_type)

        self._final_handle_actions(harness)

        if post_script:
            timeout = 30
            if script_param:
                timeout = script_param.get("post_script_timeout", timeout)
            self.run_custom_script(post_script, timeout)


class _QEMUConsoleDecoder:
    """Incremental UTF-8 decoder for the QEMU console byte stream.

    Both QEMU handlers read the console one byte at a time, from a fifo or
    from a named pipe, so a multi-byte character is always split across
    reads. Decoding each byte on its own can therefore never work: the
    decoder state has to be kept between reads instead, which is what
    ``codecs.getincrementaldecoder()`` provides.

    Invalid input is reported by raising ``UnicodeDecodeError`` instead of
    being replaced, so a corrupted byte still fails the test rather than
    being silently dropped from the log.
    """

    def __init__(self):
        self._decoder = codecs.getincrementaldecoder("utf-8")()

    def decode(self, data: bytes) -> str:
        """Decode the next chunk of the stream.

        @return the text carried by *data*. Empty when *data* holds only the
                first bytes of a character, whose remainder is expected in a
                later call.
        @raises UnicodeDecodeError if *data* cannot be part of valid UTF-8.
        """
        return self._decoder.decode(data)

    def flush(self) -> str:
        """Decode whatever is still buffered when the stream ends.

        @return the text held back by ``decode()``, empty if there is none.
        @raises UnicodeDecodeError if the stream ended in the middle of a
                character.
        """
        return self._decoder.decode(b"", True)


class QEMUHandlerBase(Handler):
    """Shared behaviour for the POSIX and Windows QEMU handlers.

    Both spawn a thread to monitor QEMU console output and decide the test
    result from it. The monitor loops themselves differ per OS (select.poll on
    fifos vs a reader-thread Queue) and are kept in the subclasses; everything
    that does not depend on that mechanism lives here.
    """

    @staticmethod
    def _get_cpu_time(pid):
        """get process CPU time.

        The guest virtual time in QEMU icount mode isn't host time and
        it's maintained by counting guest instructions, so we use QEMU
        process execution time to mostly simulate the time of guest OS.
        """
        proc = psutil.Process(pid)
        cpu_time = proc.cpu_times()
        return cpu_time.user + cpu_time.system

    @staticmethod
    def _thread_update_instance_info(handler, status, reason):
        handler.instance.execution_time = handler.execution_time
        handler.instance.status = status
        if reason:
            handler.instance.reason = reason
        elif status in [TwisterStatus.FAIL, TwisterStatus.ERROR]:
            handler.instance.reason = "Unknown Error"
        else:
            # Not a failure (e.g. a pass): no reason to report. Clear it
            # rather than keep it, so a stale reason from an earlier retry
            # iteration cannot stick to a now-passing instance.
            handler.instance.reason = None

    @staticmethod
    def _extend_timeout_on_status(harness):
        """Return the extended monitor deadline after the first test status.

        Coverage dumps can take a while, so allow much longer when capturing.
        """
        extension = (
            COVERAGE_TIMEOUT_EXTENSION if harness.capture_coverage
            else POST_STATUS_TIMEOUT_EXTENSION
        )
        return time.time() + extension

    def _set_qemu_filenames(self, sysbuild_build_dir):
        # PID file will be created in the main sysbuild app's build dir
        self.pid_fn = os.path.join(sysbuild_build_dir, "qemu.pid")

        if os.path.exists(self.pid_fn):
            os.unlink(self.pid_fn)

        self.log_fn = self.log

    def _create_command(self, sysbuild_build_dir):
        command = [self.generator_cmd]
        command += ["-C", sysbuild_build_dir, "run"]

        return command

    def get_fifo(self):
        return self.fifo_fn


class QEMUHandler(QEMUHandlerBase):
    """Spawns a thread to monitor QEMU output from pipes

    We pass QEMU_PIPE to 'make run' and monitor the pipes for output.
    We need to do this as once qemu starts, it runs forever until killed.
    Test cases emit special messages to the console as they run, we check
    for these to collect whether the test passed or failed.
    """

    def __init__(
        self,
        instance,
        type_str: str,
        options: argparse.Namespace,
        generator_cmd: str | None = None,
        suite_name_check: bool = True,
    ):
        """Constructor

        @param instance Test instance
        """

        super().__init__(instance, type_str, options, generator_cmd, suite_name_check)
        self.fifo_fn = os.path.join(instance.build_dir, "qemu-fifo")

        self.pid_fn = os.path.join(instance.build_dir, "qemu.pid")

        # The run command's stdout is the generator's own output (the failed
        # command line when it fails), its stderr is what QEMU itself
        # reports: a binary that cannot be executed, a bad option, missing
        # firmware. The latter goes to the file the failure reports already
        # read, so it reaches the inline log and twister.json.
        self.stdout_fn = os.path.join(instance.build_dir, "qemu.stdout")

        self.stderr_fn = os.path.join(instance.build_dir, "handler_stderr.log")

        if instance.testsuite.ignore_qemu_crash:
            self.ignore_crash = True
            self.ignore_unexpected_eof = True
        else:
            self.ignore_crash = False
            self.ignore_unexpected_eof = False

    @staticmethod
    def _thread_get_fifo_names(fifo_fn):
        fifo_in = fifo_fn + ".in"
        fifo_out = fifo_fn + ".out"

        return fifo_in, fifo_out

    @staticmethod
    def _thread(handler, timeout, outdir, logfile, fifo_fn, pid_fn,
                harness, ignore_unexpected_eof=False):
        fifo_in, fifo_out = QEMUHandler._thread_get_fifo_names(fifo_fn)

        # These in/out nodes are named from QEMU's perspective, not ours
        if os.path.exists(fifo_in):
            os.unlink(fifo_in)
        os.mkfifo(fifo_in)
        if os.path.exists(fifo_out):
            os.unlink(fifo_out)
        os.mkfifo(fifo_out)

        with (
            # We don't do anything with out_fp but we need to open it for
            # writing so that QEMU doesn't block, due to the way pipes work
            open(fifo_in, "wb") as _,
            # Disable internal buffering, we don't
            # want read() or poll() to ever block if there is data in there
            open(fifo_out, "rb", buffering=0) as in_fp,
            open(logfile, "w", encoding="utf-8") as log_out_fp
        ):
            start_time = time.time()
            timeout_time = start_time + timeout
            p = select.poll()
            p.register(in_fp, select.POLLIN)
            _status = TwisterStatus.NONE
            _reason = None

            line = ""
            timeout_extended = False

            # Output is read one byte at a time, so keep the UTF-8 decoder
            # state across reads to let multibyte characters through.
            decoder = _QEMUConsoleDecoder()
            at_eof = False

            pid = 0
            if os.path.exists(pid_fn):
                with open(pid_fn) as pid_file:
                    pid = int(pid_file.read())

            while True:
                this_timeout = int((timeout_time - time.time()) * 1000)
                if timeout_extended:
                    # Quit early after timeout extension if no more data is being received
                    this_timeout = min(this_timeout, 1000)
                if this_timeout < 0 or not p.poll(this_timeout):
                    try:
                        if pid and this_timeout > 0:
                            # there's possibility we polled nothing because
                            # of not enough CPU time scheduled by host for
                            # QEMU process during p.poll(this_timeout)
                            cpu_time = QEMUHandler._get_cpu_time(pid)
                            if cpu_time < timeout and _status == TwisterStatus.NONE:
                                timeout_time = time.time() + (timeout - cpu_time)
                                continue
                    except psutil.NoSuchProcess:
                        pass
                    except ProcessLookupError:
                        _status = TwisterStatus.FAIL
                        _reason = "Execution error"
                        break

                    if _status == TwisterStatus.NONE:
                        _status = TwisterStatus.FAIL
                        _reason = "timeout"
                    break

                if pid == 0 and os.path.exists(pid_fn):
                    with open(pid_fn) as pid_file:
                        pid = int(pid_file.read())

                raw = in_fp.read(1)
                if not raw:
                    # EOF, this shouldn't happen unless QEMU crashes. QEMU can
                    # go away in the middle of a character or of a line, so
                    # drain the decoder and keep the text already received
                    # before reporting the end of the stream.
                    try:
                        c = decoder.flush()
                    except UnicodeDecodeError:
                        # A character was cut in half: still invalid input
                        _status = TwisterStatus.FAIL
                        _reason = "unexpected byte"
                        break
                    at_eof = True
                else:
                    try:
                        c = decoder.decode(raw)
                    except UnicodeDecodeError:
                        # Test is writing something weird, fail
                        _status = TwisterStatus.FAIL
                        _reason = "unexpected byte"
                        break
                    if not c:
                        # Only the first bytes of a multi-byte character are
                        # in so far, the rest comes with the next read
                        continue
                    at_eof = False

                line = line + c
                if not at_eof and c != "\n":
                    continue
                if at_eof and not line:
                    # Nothing was left pending by QEMU
                    break

                # line contains a full line of data output from QEMU, or the
                # last one when QEMU stopped writing without a newline: both
                # reach the log and the harness
                log_out_fp.write(strip_ansi_sequences(line))
                log_out_fp.flush()
                line = line.rstrip()
                logger.debug(f"QEMU ({pid}): {line}")

                harness.handle(line)

                if harness.fault and _status == TwisterStatus.NONE:
                    # The console showed an unexpected fatal error: the test
                    # crashed and usually halts right after, so no verdict is
                    # coming. Record the crash as the failure now instead of
                    # letting the run expire as a timeout.
                    _status = TwisterStatus.FAIL
                    _reason = FAULT_REASON

                if harness.status != TwisterStatus.NONE and _status != TwisterStatus.FAIL:
                    # if we have registered a fail make sure the status is not
                    # overridden by a false success message coming from the
                    # testsuite
                    _status = harness.status
                    _reason = harness.reason

                # once a verdict (or a crash) is known the test is done;
                # reset the timeout and wait for 2 more seconds to catch
                # anything printed late. We wait much longer if code
                # coverage is enabled since dumping this information can
                # take some time.
                if _status != TwisterStatus.NONE and (
                    not timeout_extended or harness.capture_coverage
                ):
                    timeout_extended = True
                    timeout_time = QEMUHandler._extend_timeout_on_status(harness)
                line = ""

                if at_eof:
                    # The tail of the stream was handed over just above
                    break

            if at_eof and not ignore_unexpected_eof and _status != TwisterStatus.FAIL:
                # Don't overwrite an already-recorded failure (e.g. a fault):
                # that reason is more precise than the EOF that follows it.
                _status = TwisterStatus.FAIL
                _reason = "unexpected eof"

            handler.execution_time = time.time() - start_time
            logger.debug(
                    f"QEMU ({pid}) complete with {_status} ({_reason}) "
                    f"after {handler.execution_time} seconds"
            )

            QEMUHandler._thread_update_instance_info(handler, _status, _reason)

        if pid:
            # Oh well, as long as it's dead! User probably sent Ctrl-C
            with contextlib.suppress(ProcessLookupError, psutil.NoSuchProcess):
                if pid:
                    os.kill(pid, signal.SIGTERM)

        os.unlink(fifo_in)
        os.unlink(fifo_out)

    def _set_qemu_filenames(self, sysbuild_build_dir):
        # We pass this to QEMU which looks for fifos with .in and .out suffixes.
        # QEMU fifo will use main build dir
        self.fifo_fn = os.path.join(self.instance.build_dir, "qemu-fifo")
        super()._set_qemu_filenames(sysbuild_build_dir)

    # Seconds given to the monitor thread to drain the pipe after QEMU
    # exited before it is assumed to be blocked on a fifo open.
    EXIT_GRACE_PERIOD = 1.0

    def _release_thread(self, timeout=5.0):
        """Unblock the monitor thread after QEMU exited without connecting.

        The thread opens the fifos as QEMU's counterpart, and each of those
        opens blocks until QEMU opens the other end. When QEMU never
        starts, for instance because the run command could not execute it,
        the thread sits in open() for the whole test timeout. Connect to
        the fifos in QEMU's place and disconnect again: the thread's
        opens return, it reads EOF and finishes.

        Returns True when the thread was connected to, False when it did
        not open its end within the timeout or was gone already.
        """
        fifo_in, fifo_out = self._thread_get_fifo_names(self.fifo_fn)
        in_fd = None
        out_fd = None
        deadline = time.time() + timeout
        while out_fd is None and self.thread.is_alive() and time.time() < deadline:
            try:
                if in_fd is None:
                    in_fd = os.open(fifo_in, os.O_RDONLY | os.O_NONBLOCK)
                out_fd = os.open(fifo_out, os.O_WRONLY | os.O_NONBLOCK)
            except OSError:
                # ENOENT: the thread has not created the fifos yet, or has
                # finished and removed them. ENXIO: it has not opened its
                # reading end of fifo_out yet.
                time.sleep(0.05)

        if in_fd is not None:
            os.close(in_fd)
        if out_fd is not None:
            os.close(out_fd)
        return out_fd is not None

    def handle(self, harness):
        robot_test = getattr(harness, "is_robot_test", False) is True

        domain_build_dir = self.get_default_domain_build_dir()

        if robot_test:
            # Robot Framework manages QEMU startup via QemuSimLibrary.
            # QEMU_PIPE is already baked into the build as <build_dir>/qemu-fifo,
            # so the library only needs BUILD_DIR and GENERATOR_CMD to start QEMU.
            robot_dir = os.path.join(ZEPHYR_BASE, 'tests', 'robot')
            qemu_keywords = os.path.join(robot_dir, 'common_qemu.robot')
            robot_command = [
                "robot",
                "--pythonpath", robot_dir,
                "--outputdir", self.build_dir,
                "--variable", "KEYWORDS:" + qemu_keywords,
                "--variable", "BUILD_DIR:" + domain_build_dir,
                "--variable", "GENERATOR_CMD:" + (self.generator_cmd or "cmake"),
            ]
            harness.run_robot_test(robot_command, self)
            return

        self.run = True

        command = self._create_command(domain_build_dir)

        self._set_qemu_filenames(domain_build_dir)

        self.thread = threading.Thread(name=self.name, target=QEMUHandler._thread,
                                       args=(self, self.get_test_timeout(), self.build_dir,
                                             self.log_fn, self.fifo_fn,
                                             self.pid_fn, harness,
                                             self.ignore_unexpected_eof))

        self.thread.daemon = True
        logger.debug(f"Spawning QEMUHandler Thread for {self.name}")
        self.thread.start()
        thread_max_time = time.time() + self.get_test_timeout()
        # See BinaryHandler._handle: never reset the terminal while the
        # --console-monitor curses UI owns it.
        if sys.stdout.isatty() and not console_ui_active():
            subprocess.call(["stty", "sane"], stdin=sys.stdout)

        logger.debug(f"Running {self.name} ({self.type_str})")

        failure_type = self.FailureType.NONE
        qemu_pid = None
        never_started = False

        # As in BinaryHandler._handle: no terminal stdin for QEMU while the
        # --console-monitor UI owns the terminal.
        stdin = subprocess.DEVNULL if console_ui_active() else None
        with open(self.stdout_fn, "w") as stdout_fp, \
            open(self.stderr_fn, "w") as stderr_fp, subprocess.Popen(
            command,
            stdin=stdin,
            stdout=stdout_fp,
            stderr=stderr_fp,
            cwd=self.build_dir
        ) as proc:
            logger.debug(f"Spawning QEMUHandler Thread for {self.name}")

            try:
                proc.wait(self.get_test_timeout())
            except subprocess.TimeoutExpired:
                # sometimes QEMU can't handle SIGTERM signal correctly
                # in that case kill -9 QEMU process directly and leave
                # twister to judge testing result by console output

                failure_type = self.FailureType.TIMEOUT
                self.terminate(proc)
                if harness.status == TwisterStatus.PASS:
                    self.returncode = 0
                else:
                    self.returncode = proc.returncode
            else:
                if os.path.exists(self.pid_fn):
                    with open(self.pid_fn) as pid_file:
                        qemu_pid = int(pid_file.read())
                logger.debug(f"No timeout, return code from QEMU ({qemu_pid}): {proc.returncode}")
                self.returncode = proc.returncode
                never_started = qemu_pid is None and proc.returncode != 0

                # QEMU is gone, so the thread has at most buffered output
                # left to read. If it is still around after that, it is
                # blocked opening a fifo QEMU never connected to, which is
                # what a run command that could not start QEMU leaves
                # behind. Connect in QEMU's place so the thread finishes
                # now instead of when the test timeout expires.
                self.thread.join(self.EXIT_GRACE_PERIOD)
                if self.thread.is_alive():
                    logger.debug(
                        f"QEMU exited with {proc.returncode} without connecting: "
                        f"releasing the monitor thread"
                    )
                    self._release_thread()
            # Need to wait for harness to finish processing
            # output from QEMU. Otherwise it might miss some
            # messages.
            self.thread.join(max(thread_max_time - time.time(), 0))
            if self.thread.is_alive():
                logger.debug("Timed out while monitoring QEMU output")
            if never_started:
                # QEMU never wrote its pid file, so the thread saw EOF on
                # a pipe nothing ever wrote to. The exit code names the
                # failure, not that EOF.
                self.instance.reason = None

            if os.path.exists(self.pid_fn):
                try:
                    with open(self.pid_fn) as pid_file:
                        qemu_pid = int(pid_file.read())
                    os.unlink(self.pid_fn)
                except FileNotFoundError:
                    # QEMU may have exited and removed its own pid file
                    # between the existence check above and the unlink
                    # here. Don't let that crash the whole pipeline.
                    pass

        logger.debug(f"return code from QEMU ({qemu_pid}): {self.returncode}")

        self._update_instance_info(harness, failure_type=failure_type)

        self._final_handle_actions(harness)


class QEMUWinHandler(QEMUHandlerBase):
    """Spawns a thread to monitor QEMU output from pipes on Windows OS

     QEMU creates single duplex pipe at //.pipe/path, where path is fifo_fn.
     We need to do this as once qemu starts, it runs forever until killed.
     Test cases emit special messages to the console as they run, we check
     for these to collect whether the test passed or failed.
     """

    def __init__(
        self,
        instance,
        type_str: str,
        options: argparse.Namespace,
        generator_cmd: str | None = None,
        suite_name_check: bool = True,
    ):
        """Constructor

        @param instance Test instance
        """

        super().__init__(instance, type_str, options, generator_cmd, suite_name_check)
        self.pid_fn = os.path.join(instance.build_dir, "qemu.pid")
        self.fifo_fn = os.path.join(instance.build_dir, "qemu-fifo")
        self.pipe_handle = None
        self.pid = 0
        self.thread = None
        self.stop_thread = False

        if instance.testsuite.ignore_qemu_crash:
            self.ignore_qemu_crash = True
            self.ignore_unexpected_eof = True
        else:
            self.ignore_qemu_crash = False
            self.ignore_unexpected_eof = False

    @staticmethod
    def _open_log_file(logfile):
        return open(logfile, "w", encoding="utf-8")

    @staticmethod
    def _close_log_file(log_file):
        log_file.close()

    @staticmethod
    def _stop_qemu_process(pid):
        if pid:
            try:
                if pid:
                    os.kill(pid, signal.SIGTERM)
            except (ProcessLookupError, psutil.NoSuchProcess):
                # Oh well, as long as it's dead! User probably sent Ctrl-C
                pass
            except OSError:
                pass

    def _enqueue_char(self, queue):
        while not self.stop_thread:
            if not self.pipe_handle:
                try:
                    self.pipe_handle = os.open(r"\\.\pipe\\" + self.fifo_fn, os.O_RDONLY)
                except FileNotFoundError as e:
                    if e.args[0] == 2:
                        # Pipe is not opened yet, try again after a delay.
                        time.sleep(1)
                continue

            c = ""
            try:
                c = os.read(self.pipe_handle, 1)
            finally:
                queue.put(c)

    def _monitor_output(
        self,
        queue,
        timeout,
        logfile,
        pid_fn,
        harness,
        ignore_unexpected_eof=False
    ):
        start_time = time.time()
        timeout_time = start_time + timeout
        _status = TwisterStatus.NONE
        _reason = None
        line = ""
        timeout_extended = False
        self.pid = 0

        log_out_fp = self._open_log_file(logfile)

        # Output is read one byte at a time, so keep the UTF-8 decoder state
        # across reads to let multibyte characters through.
        decoder = _QEMUConsoleDecoder()
        at_eof = False

        while True:
            this_timeout = int((timeout_time - time.time()) * 1000)
            if this_timeout < 0:
                try:
                    if self.pid and this_timeout > 0:
                        # there's possibility we polled nothing because
                        # of not enough CPU time scheduled by host for
                        # QEMU process during p.poll(this_timeout)
                        cpu_time = self._get_cpu_time(self.pid)
                        if cpu_time < timeout and _status == TwisterStatus.NONE:
                            timeout_time = time.time() + (timeout - cpu_time)
                            continue
                except psutil.NoSuchProcess:
                    pass
                except ProcessLookupError:
                    _status = TwisterStatus.FAIL
                    _reason = "Execution error"
                    break

                if _status == TwisterStatus.NONE:
                    _status = TwisterStatus.FAIL
                    _reason = "timeout"
                break

            if self.pid == 0 and os.path.exists(pid_fn):
                # pid file probably not contains pid yet, continue
                with (
                    contextlib.suppress(ValueError),
                    open(pid_fn) as pid_file
                ):
                    self.pid = int(pid_file.read())

            try:
                raw = queue.get_nowait()
            except Empty:
                continue

            if not raw:
                # EOF, the reader thread got nothing back from the pipe.
                # QEMU can go away in the middle of a character or of a
                # line, so drain the decoder and keep the text already
                # received before reporting the end of the stream.
                try:
                    c = decoder.flush()
                except UnicodeDecodeError:
                    # A character was cut in half: still invalid input
                    _status = TwisterStatus.FAIL
                    _reason = "unexpected byte"
                    break
                at_eof = True
            else:
                try:
                    c = decoder.decode(raw)
                except UnicodeDecodeError:
                    # Test is writing something weird, fail
                    _status = TwisterStatus.FAIL
                    _reason = "unexpected byte"
                    break
                if not c:
                    # Only the first bytes of a multi-byte character are in
                    # so far, the rest comes with the next read
                    continue
                at_eof = False

            line = line + c
            if not at_eof and c != "\n":
                continue
            if at_eof and not line:
                # Nothing was left pending by QEMU
                break

            # line contains a full line of data output from QEMU, or the last
            # one when QEMU stopped writing without a newline: both reach the
            # log and the harness
            log_out_fp.write(line)
            log_out_fp.flush()
            line = line.rstrip()
            logger.debug(f"QEMU ({self.pid}): {line}")

            harness.handle(line)

            if harness.fault and _status == TwisterStatus.NONE:
                # The console showed an unexpected fatal error: the test
                # crashed and usually halts right after, so no verdict is
                # coming. Record the crash as the failure now instead of
                # letting the run expire as a timeout.
                _status = TwisterStatus.FAIL
                _reason = FAULT_REASON

            if harness.status != TwisterStatus.NONE and _status != TwisterStatus.FAIL:
                # if we have registered a fail make sure the status is not
                # overridden by a false success message coming from the
                # testsuite
                _status = harness.status
                _reason = harness.reason

            # once a verdict (or a crash) is known the test is done;
            # reset the timeout and wait for 2 more seconds to catch
            # anything printed late. We wait much longer if code
            # coverage is enabled since dumping this information can
            # take some time.
            if _status != TwisterStatus.NONE and (
                not timeout_extended or harness.capture_coverage
            ):
                timeout_extended = True
                timeout_time = self._extend_timeout_on_status(harness)
            line = ""

            if at_eof:
                # The tail of the stream was handed over just above
                break

        self.stop_thread = True

        if at_eof and not ignore_unexpected_eof and _status != TwisterStatus.FAIL:
            # Don't overwrite an already-recorded failure (e.g. a fault):
            # that reason is more precise than the EOF that follows it.
            _status = TwisterStatus.FAIL
            _reason = "unexpected eof"

        self.execution_time = time.time() - start_time
        logger.debug(
            f"QEMU ({self.pid}) complete with {_status} ({_reason}) "
            f"after {self.execution_time} seconds"
        )
        self._thread_update_instance_info(self, _status, _reason)
        self._close_log_file(log_out_fp)
        self._stop_qemu_process(self.pid)

    def handle(self, harness):
        self.run = True

        domain_build_dir = self.get_default_domain_build_dir()
        command = self._create_command(domain_build_dir)
        self._set_qemu_filenames(domain_build_dir)

        logger.debug(f"Running {self.name} ({self.type_str})")
        failure_type = self.FailureType.NONE
        self.stop_thread = False
        queue = Queue()

        with subprocess.Popen(command, stdout=subprocess.DEVNULL, stderr=subprocess.STDOUT,
                              cwd=self.build_dir) as proc:
            logger.debug(f"Spawning QEMUHandler Thread for {self.name}")

            self.thread = threading.Thread(target=self._enqueue_char, args=(queue,))
            self.thread.daemon = True
            self.thread.start()

            thread_max_time = time.time() + self.get_test_timeout()

            self._monitor_output(queue, self.get_test_timeout(), self.log_fn, self.pid_fn, harness,
                                 self.ignore_unexpected_eof)

            if (thread_max_time - time.time()) < 0:
                logger.debug("Timed out while monitoring QEMU output")
                failure_type = self.FailureType.TIMEOUT
                proc.terminate()
                # sleep for a while before attempting to kill
                time.sleep(0.5)
                proc.kill()

            if harness.status == TwisterStatus.PASS:
                self.returncode = 0
            else:
                self.returncode = proc.returncode

            if os.path.exists(self.pid_fn):
                os.unlink(self.pid_fn)

        logger.debug(f"return code from QEMU ({self.pid}): {self.returncode}")

        os.close(self.pipe_handle)
        self.pipe_handle = None

        self._update_instance_info(harness, failure_type=failure_type)

        self._final_handle_actions(harness)
