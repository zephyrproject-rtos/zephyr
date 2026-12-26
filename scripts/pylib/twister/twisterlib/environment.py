#!/usr/bin/env python3
# vim: set syntax=python ts=4 :
#
# Copyright (c) 2018-2025 Intel Corporation
# Copyright 2022 NXP
# Copyright (c) 2024 Arm Limited (or its affiliates). All rights reserved.
#
# SPDX-License-Identifier: Apache-2.0

import argparse
import functools
import json
import logging
import os
import re
import shutil
import subprocess
import sys
from collections.abc import Generator
from datetime import UTC, datetime
from importlib import metadata
from pathlib import Path
from typing import Any

import zephyr_module
from twisterlib import results
from twisterlib.constants import SUPPORTED_SIMS, ZEPHYR_BASE
from twisterlib.coverage import supported_coverage_formats
from twisterlib.hardwaremap import HardwareMap
from twisterlib.log_helper import log_command

logger = logging.getLogger('twister')

# Cache the results of the git/cmake queries below so that repeated
# twister_main() calls inside a single process (as the blackbox tests do) do not
# re-run the same slow subprocesses. Both are keyed on nothing but ZEPHYR_BASE,
# which is fixed for the lifetime of the process.
_VERSION_CACHE: dict = {}
_TOOLCHAIN_CACHE: dict = {}


def _get_installed_packages() -> Generator[str, None, None]:
    """Return list of installed python packages."""
    for dist in metadata.distributions():
        yield dist.metadata['Name']


def python_version_guard():
    min_ver = (3, 10)
    if sys.version_info < min_ver:
        min_ver_str = '.'.join([str(v) for v in min_ver])
        cur_ver_line = f"{sys.version_info.major}.{sys.version_info.minor}.{sys.version_info.micro}"
        print(f"Unsupported Python version {cur_ver_line}.")
        print(f"Currently, Twister requires at least Python {min_ver_str}.")
        print("Install a newer Python version and retry.")
        sys.exit(1)


installed_packages: list[str] = list(_get_installed_packages())
PYTEST_PLUGIN_INSTALLED = 'pytest-twister-harness' in installed_packages


def norm_path(astring):
    newstring = os.path.normpath(astring).replace(os.sep, '/')
    return newstring


@functools.cache
def _parse_modules(zephyr_base: str = ZEPHYR_BASE):
    """Cached wrapper around zephyr_module.parse_modules.

    parse_modules() walks the workspace for module manifests. Twister needs the
    result both when building the --board-root default and when TwisterEnv
    computes its *_roots, so cache the read-only result to avoid scanning twice.
    """
    return zephyr_module.parse_modules(zephyr_base)


def add_parse_arguments(parser = None) -> argparse.ArgumentParser:
    if parser is None:
        parser = argparse.ArgumentParser(
            description=__doc__,
            formatter_class=argparse.RawDescriptionHelpFormatter,
            allow_abbrev=False)
    parser.fromfile_prefix_chars = "+"

    case_select = parser.add_argument_group("Test case selection",
                                            """
Artificially long but functional example:
    $ ./scripts/twister -v     \\
      --testsuite-root tests/ztest/base    \\
      --testsuite-root tests/kernel   \\
      --test      tests/ztest/base/testing.ztest.verbose_0  \\
      --test      tests/kernel/fifo/fifo_api/kernel.fifo

   "kernel.fifo.poll" is one of the test section names in
                                 __/fifo_api/testcase.yaml
    """)

    test_plan_report = parser.add_argument_group(
        title="Test plan reporting",
        description="Report the composed test plan details and exit (dry-run)."
    )

    test_plan_report_xor = test_plan_report.add_mutually_exclusive_group()

    platform_group_option = parser.add_mutually_exclusive_group()

    run_group_option = parser.add_mutually_exclusive_group()

    device = parser.add_mutually_exclusive_group()

    test_or_build = parser.add_mutually_exclusive_group()

    test_xor_subtest = case_select.add_mutually_exclusive_group()

    test_xor_generator = case_select.add_mutually_exclusive_group()

    valgrind_asan_group = parser.add_mutually_exclusive_group()

    footprint_group = parser.add_argument_group(
       title="Memory footprint",
       description="Collect and report ROM/RAM size footprint for the test instance images built.")

    coverage_group = parser.add_argument_group(
        title="Code coverage",
        description="Build with code coverage support, collect code coverage statistics "
                    "executing tests, compose code coverage report at the end.\n"
                    "Effective for devices with 'HAS_COVERAGE_SUPPORT'.")

    test_plan_report_xor.add_argument(
        "-E",
        "--save-tests",
        metavar="FILENAME",
        action="store",
        help="Write a list of tests and platforms to be run to %(metavar)s file and stop execution."
             " The resulting file will have the same content as 'testplan.json'."
    )

    case_select.add_argument(
        "-F",
        "--load-tests",
        metavar="FILENAME",
        action="store",
        help="Load a list of tests and platforms to be run "
             "from a JSON file ('testplan.json' schema)."
    )

    case_select.add_argument(
        "-T", "--testsuite-root", action="append", default=[], type = norm_path,
        help="Base directory to recursively search for test cases. All "
             "testcase.yaml files under here will be processed. May be "
             "called multiple times. Defaults to the 'samples/' and "
             "'tests/' directories at the base of the Zephyr tree.")

    case_select.add_argument(
        "-f",
        "--only-failed",
        action="store_true",
        help="Run only those tests that failed the previous twister run "
             "invocation.")

    test_plan_report_xor.add_argument("--list-tests", action="store_true",
                             help="""List of all sub-test functions recursively found in
        all --testsuite-root arguments. The output is flattened and reports detailed
        sub-test names without their directories.
        Note: sub-test names can share the same test scenario identifier prefix
        (section.subsection) even if they are from different test projects.
        """)

    test_plan_report_xor.add_argument("--test-tree", action="store_true",
                             help="""Output the test plan in a tree form.""")

    platform_group_option.add_argument(
        "-G",
        "--integration",
        action="store_true",
        help="Run integration tests")

    platform_group_option.add_argument(
        "--emulation-only", action="store_true",
        help="Only build and run emulation platforms")

    run_group_option.add_argument(
        "--simulation", dest="sim_name", choices=SUPPORTED_SIMS,
        help="Selects which simulation to use. Must match one of the names defined in the board's "
             "manifest. If multiple simulator are specified in the selected board and this "
             "argument is not passed, then the first simulator is selected.")

    run_group_option.add_argument(
        "--device-testing", action="store_true",
        help="Test on device directly. Specify the serial device to "
             "use with the --device-serial option.")

    parser.add_argument("--pre-script",
                        help="""specify a pre script. This will be executed
                        before device handler open serial port and invoke runner.
                        """)

    device.add_argument("--device-serial", action="append", default=[],
                        help="""Serial device for accessing the board
                        (e.g., /dev/ttyACM0)
                        """)

    parser.add_argument(
        "--device-serial-baud", action="store", default=None,
        help="Serial device baud rate (default 115200)")

    device.add_argument("--device-serial-pty",
                        help="""Script for controlling pseudoterminal.
                        Twister believes that it interacts with a terminal
                        when it actually interacts with the script.

                        E.g "twister --device-testing
                        --device-serial-pty <script>
                        """)

    run_group_option.add_argument("--generate-hardware-map",
                        help="""Probe serial devices connected to this platform
                        and create a hardware map file to be used with
                        --device-testing
                        """)

    device.add_argument("--hardware-map",
                        help="""Load hardware map from a file. This will be used
                        for testing on hardware that is listed in the file.
                        """)

    parser.add_argument("--persistent-hardware-map", action='store_true',
                        help="""With --generate-hardware-map, tries to use
                        persistent names for serial devices on platforms
                        that support this feature (currently only Linux).
                        """)

    parser.add_argument("--device-flash-with-test", action="store_true",
                        help="""Add a test case timeout to the flash operation timeout
                        when flash operation also executes test case on the platform.
                        """)

    parser.add_argument("--device-flash-timeout", type=int, default=60,
                        help="""Set timeout for the device flash operation in seconds.
                        """)

    parser.add_argument("--flash-before", action="store_true", default=False,
                        help="""Flash device before attaching to serial port.
                        This is useful for devices that share the same port for programming
                        and serial console, or use soft-USB, where flash must come first.
                        Also, it skips reading remaining logs from the old image run.
                        """)

    parser.add_argument(
        "--flash-command",
        help="""Instead of 'west flash', uses a custom flash command to flash
            when running with --device-testing. Supports comma-separated
            argument list, the script is also passed a --build-dir flag with
            the build directory as an argument, and a --board-id flag with the
            board or probe id if available.
        """
    )

    parser.add_argument(
        "--west-flash", nargs='?', const=[],
        help="""Comma separated list of additional flags passed to west when
            running with --device-testing.

        E.g "twister --device-testing --device-serial /dev/ttyACM0
                         --west-flash="--board-id=foobar,--erase"
        will translate to "west flash -- --board-id=foobar --erase"
        """
    )

    parser.add_argument(
        "--west-runner",
        help="""Uses the specified west runner instead of default when running
             with --west-flash.

        E.g "twister --device-testing --device-serial /dev/ttyACM0
                         --west-flash --west-runner=pyocd"
        will translate to "west flash --runner pyocd"
        """
    )

    parser.add_argument(
        "--west-flash-cmd", choices=['flash', 'debug'],
        help="""Uses the specified west command. twister will use flash if not set

        E.g "twister --device-testing --device-serial /dev/ttyACM0
                         --west-flash-cmd="flash"
        will translate to "west flash ..."
        """
    )

    parser.add_argument(
        "-a", "--arch", action="append",
        help="Arch filter for testing. Takes precedence over --platform. "
             "When combined with --vendor or --platform-filter, those filters "
             "select the initial platform scope and --arch narrows the "
             "resulting instances. If unspecified, test all arches. "
             "Multiple invocations are treated as a logical 'or' relationship")

    parser.add_argument(
            "--vendor", action="append", default=[],
            help="Vendor filter for testing")

    parser.add_argument(
        "--platform-filter", metavar="EXPR",
        help="Filter platforms using an expression over their static metadata "
             "attributes: name, arch, vendor, soc, soc_series and soc_family "
             "(soc, soc_series and soc_family as declared in the SoC's soc.yml "
             "file, empty for platforms that do not resolve to a known SoC). "
             "Uses the same expression syntax as a testsuite's 'filter:' key "
             "(==, !=, and, or, not, in, parentheses - all attributes are "
             "strings), without access to the devicetree/Kconfig-based "
             "predicates, which are not available until build time. E.g. "
             "--platform-filter 'soc_family == \"stm32\"' or "
             "--platform-filter 'arch == \"arm\" and vendor == \"st\"'. "
             "May be combined with --vendor, in which case a platform must "
             "match both. Use 'and'/'or'/parentheses inside the expression "
             "to combine multiple conditions.")

    parser.add_argument(
        "-p", "--platform", action="append", default=[],
        help="Platform filter for testing. This option may be used multiple "
             "times. Test suites will only be built/run on the platforms "
             "specified. If this option is not used, then platforms marked "
             "as default in the platform metadata file will be chosen "
             "to build and test. ")

    parser.add_argument("-P", "--exclude-platform", action="append", default=[],
            help="""Exclude platforms and do not build or run any tests
            on those platforms. This option can be called multiple times.
            """
            )

    parser.add_argument(
        "--platform-pattern", action="append", default=[],
        help="""Platform regular expression filter for testing. This option may be used multiple
        times. Test suites will only be built/run on the platforms
        matching the specified patterns. If this option is not used, then platforms marked
        as default in the platform metadata file will be chosen
        to build and test.
        """)

    parser.add_argument(
        "--test-pattern", action="append",
        help="""Run only the tests matching the specified pattern. The pattern
        can include regular expressions.
        """)

    parser.add_argument(
        "--filter", choices=['buildable', 'runnable'],
        default='runnable' if "--device-testing" in sys.argv else 'buildable',
        help="""Filter tests to be built and executed. By default everything is
        built and if a test is runnable (emulation or a connected device), it
        is run. This option allows for example to only build tests that can
        actually be run. Runnable is a subset of buildable.""")

    parser.add_argument(
        "-t", "--tag", action="append",
        help="Specify tags to restrict which tests to run by tag value. "
             "Default is to not do any tag filtering. Multiple invocations "
             "are treated as a logical 'or' relationship.")

    parser.add_argument("-e", "--exclude-tag", action="append",
                        help="Specify tags of tests that should not run. "
                             "Default is to run all tests with all tags.")

    test_xor_subtest.add_argument(
        "-s", "--test", "--scenario", action="append", type = norm_path,
        help="""Run only the specified test suite scenario. These are named by
        'path/relative/to/Zephyr/base/section.subsection_in_testcase_yaml',
        or just 'section.subsection' identifier. With '--testsuite-root' option
        the scenario will be found faster.
        """)

    test_xor_subtest.add_argument(
        "--sub-test", action="append",
        help="""Recursively find sub-test functions (test cases) and run the entire
        test scenario (section.subsection) where they were found, including all sibling test
        functions. Sub-tests are named by:
        'section.subsection_in_testcase_yaml.ztest_suite.ztest_without_test_prefix'.
        Example_1: 'kernel.fifo.fifo_api_1cpu.fifo_loop' where 'kernel.fifo' is a test scenario
        name (section.subsection) and 'fifo_api_1cpu.fifo_loop' is a Ztest 'suite_name.test_name'.
        Example_2: 'debug.coredump.logging_backend' is a standalone test scenario name.
        Note: This selection mechanism works only for Ztest suite and test function names in
        the source files which are not generated by macro-substitutions.
        """)

    parser.add_argument(
        "-K", "--force-platform", action="store_true",
        help="""Force testing on selected platforms,
        even if they are excluded in the test configuration (testcase.yaml)."""
    )

    parser.add_argument("--ignore-platform-key", action="store_true",
                        help="Do not filter based on platform key")

    parser.add_argument("--level", action="store",
        help="Test level to be used. By default, no levels are used for filtering "
             "and do the selection based on existing filters.")

    test_or_build.add_argument(
        "-b",
        "--build-only",
        action="store_true",
        default="--prep-artifacts-for-testing" in sys.argv,
        help="Only build the code, do not attempt to run the code on targets."
    )

    test_or_build.add_argument(
        "--prep-artifacts-for-testing", action="store_true",
        help="Generate artifacts for testing, do not attempt to run the "
              "code on targets.")

    parser.add_argument(
        "--package-artifacts",
        help="Package artifacts needed for flashing in a file to be used with --test-only"
        )

    test_or_build.add_argument(
        "--test-only", action="store_true",
        help="""Only run device tests with current artifacts, do not build
             the code""")

    parser.add_argument(
        "--post-build-checks", action="store_true",
        help="""Run post-build checks on each build directory once a build
             completes, for example detecting git repositories accidentally
             cloned into a build directory. Disabled by default; intended to
             be enabled in CI.""")

    parser.add_argument("--timeout-multiplier", type=float, default=1,
        help="""Globally adjust tests timeouts by specified multiplier. The resulting test
        timeout would be multiplication of test timeout value, board-level timeout multiplier
        and global timeout multiplier (this parameter)""")

    parser.add_argument(
        "--pytest-args", action="append",
        help="""Pass additional arguments to the pytest subprocess. This parameter
        will extend the pytest_args from the harness_config in YAML file.
        """)

    parser.add_argument(
        "--ctest-args", action="append",
        help="""Pass additional arguments to the ctest subprocess. This parameter
        will extend the ctest_args from the harness_config in YAML file.
        """)

    valgrind_asan_group.add_argument(
        "--enable-valgrind", action="store_true",
        help="""Run binary through valgrind and check for several memory access
        errors. Valgrind needs to be installed on the host. This option only
        works with host binaries such as those generated for the native_sim
        configuration and is mutual exclusive with --enable-asan.
        """)

    valgrind_asan_group.add_argument(
        "--enable-asan", action="store_true",
        help="""Enable address sanitizer to check for several memory access
        errors. Libasan needs to be installed on the host. This option only
        works with host binaries such as those generated for the native_sim
        configuration and is mutual exclusive with --enable-valgrind.
        """)

    # Start of individual args place them in alpha-beta order

    board_root_list = [f"{ZEPHYR_BASE}/boards", f"{ZEPHYR_BASE}/subsys/testsuite/boards"]

    modules = _parse_modules()
    for module in modules:
        board_root = module.meta.get("build", {}).get("settings", {}).get("board_root")
        if board_root:
            board_root_list.append(os.path.join(module.project, board_root, "boards"))

    parser.add_argument(
        "-A", "--board-root", action="append", default=board_root_list,
        help="""Directory to search for board configuration files. All .yaml
files in the directory will be processed. The directory should have the same
structure in the main Zephyr tree: boards/<vendor>/<board_name>/""")

    parser.add_argument(
        "--allow-installed-plugin", action="store_true", default=None,
        help="Allow to use pytest plugin installed by pip for pytest tests."
    )

    parser.add_argument(
        "-B", "--subset",
        help="Only run a subset of the tests, 1/4 for running the first 25%%, "
             "3/5 means run the 3rd fifth of the total. "
             "This option is useful when running a large number of tests on "
             "different hosts to speed up execution time.")

    parser.add_argument(
        "--shuffle-tests", action="store_true", default=None,
        help="Shuffle test execution order to get randomly distributed tests.")

    parser.add_argument(
        "--shuffle-tests-seed", action="store", default=None,
        help="""Seed value for random generator used to shuffle tests.
                If not provided, seed in generated by system.
                Used only when --shuffle-tests is provided.""")

    parser.add_argument(
        "-c", "--clobber-output", action="store_true",
        help="Cleaning the output directory will simply delete it instead "
             "of the default policy of renaming.")

    parser.add_argument(
        "--cmake-only", action="store_true",
        help="Only run cmake, do not build or run.")

    coverage_group.add_argument("--enable-coverage", action="store_true",
                     help="Enable code coverage collection using gcov.")

    coverage_group.add_argument("-C", "--coverage", action="store_true",
                     help="Generate coverage reports. Implies "
                          "--enable-coverage to collect the coverage data first.")

    coverage_group.add_argument("--gcov-tool", type=Path, default=None,
                     help="Path to the 'gcov' tool to use for code coverage reports. "
                          "By default it will be chosen in the following order:"
                          " using ZEPHYR_TOOLCHAIN_VARIANT ('llvm': from LLVM_TOOLCHAIN_PATH),"
                          " gcov installed on the host - for 'native' or 'unit' platform types,"
                          " using ZEPHYR_SDK_INSTALL_DIR.")

    coverage_group.add_argument("--coverage-basedir", default=ZEPHYR_BASE,
                    help="Base source directory for coverage report.")

    coverage_group.add_argument("--coverage-platform", action="append", default=[],
                    help="Platforms to run coverage reports on. "
                         "This option may be used multiple times. "
                         "Default to what was selected with --platform.")

    coverage_group.add_argument("--coverage-tool", choices=['lcov', 'gcovr'], default='gcovr',
                    help="Tool to use to generate coverage reports (%(default)s - default).")

    coverage_group.add_argument("--coverage-formats", action="store", default=None,
                    help="Output formats to use for generated coverage reports " +
                         "as a comma-separated list without spaces. " +
                         "Valid options for 'gcovr' tool are: " +
                         ','.join(supported_coverage_formats['gcovr']) + " (html - default)." +
                         " Valid options for 'lcov' tool are: " +
                         ','.join(supported_coverage_formats['lcov']) + " (html,lcov - default).")

    coverage_group.add_argument("--coverage-per-instance", action="store_true", default=False,
                help="""Compose individual coverage reports for each test suite
                        when coverage reporting is enabled; it might run in addition to
                        the default aggregation mode which produces one coverage report for
                        all executed test suites. Default: %(default)s""")

    coverage_group.add_argument("--disable-coverage-aggregation",
                action="store_true", default=False,
                help="""Don't aggregate coverage report statistics for all the test suites
                        selected to run with enabled coverage. Requires another reporting mode to be
                        active (`--coverage-per-instance`) to have at least one of these reporting
                        modes. Default: %(default)s""")

    coverage_group.add_argument("--coverage-per-test", action="store_true", default=False,
                help="""Collect a separate coverage artifact for every individual Ztest
                        test case, enabling a per-test to source-code coverage matrix.
                        Requires the 'lcov' coverage tool. Implies --coverage. On platforms
                        that support semihosting (e.g. mps2/*) the per-test data is written
                        straight to the host filesystem, avoiding console traffic.
                        Default: %(default)s""")

    parser.add_argument(
        "--test-config",
        action="store",
        default=os.path.join(ZEPHYR_BASE, "tests", "test_config.yaml"),
        help="Path to file with plans and test configurations."
    )

    parser.add_argument(
        "--disable-suite-name-check", action="store_true", default=False,
        help="Disable extended test suite name verification at the beginning "
             "of Ztest test. This option could be useful for tests or "
             "platforms, which from some reasons cannot print early logs.")

    parser.add_argument(
        "--enable-lsan", action="store_true",
        help="""Enable leak sanitizer to check for heap memory leaks.
        Libasan needs to be installed on the host. This option only
        works with host binaries such as those generated for the native_sim
        configuration and when --enable-asan is given.
        """)

    parser.add_argument(
        "--enable-ubsan", action="store_true",
        help="""Enable undefined behavior sanitizer to check for undefined
        behaviour during program execution. It uses an optional runtime library
        to provide better error diagnostics. This option only works with host
        binaries such as those generated for the native_sim configuration.
        """)

    parser.add_argument("--force-color", action="store_true",
                        help="Always output ANSI color escape sequences "
                             "even when the output is redirected (not a tty)")

    parser.add_argument("--force-toolchain", action="store_true",
                        help="Do not filter based on toolchain, use the set "
                             " toolchain unconditionally")

    footprint_group.add_argument(
        "--create-rom-ram-report",
        action="store_true",
        help="Generate detailed json reports with ROM/RAM symbol sizes for each test image built "
             "using additional build option `--target footprint`.")

    footprint_group.add_argument(
        "--footprint-report",
        nargs="?",
        default=None,
        choices=['all', 'ROM', 'RAM'],
        const="all",
        help="Select which memory area symbols' data to collect as 'footprint' property "
             "of each test suite built, and report in 'twister_footprint.json' together "
             "with the relevant execution metadata the same way as in `twister.json`. "
             "Implies '--create-rom-ram-report' to generate the footprint data files. "
             "No value means '%(const)s'. Default: %(default)s""")

    footprint_group.add_argument(
        "--enable-size-report",
        action="store_true",
        help="Collect and report ROM/RAM section sizes for each test image built.")

    footprint_group.add_argument(
        "--footprint-from-buildlog",
        action = "store_true",
        help="Take ROM/RAM sections footprint summary values from the 'build.log' "
             "instead of 'objdump' results used otherwise."
             "Requires --enable-size-report or one of the baseline comparison modes."
             "Warning: the feature will not work correctly with sysbuild.")

    compare_group_option = footprint_group.add_mutually_exclusive_group()

    compare_group_option.add_argument(
        "-m", "--last-metrics",
        action="store_true",
        help="Compare footprints to the previous twister invocation as a baseline "
             "running in the same output directory. "
             "Implies --enable-size-report option.")

    compare_group_option.add_argument(
        "--compare-report",
        help="Use this report file as a baseline for footprint comparison. "
             "The file should be of 'twister.json' schema. "
             "Implies --enable-size-report option.")

    footprint_group.add_argument(
        "--show-footprint",
        action="store_true",
        help="With footprint comparison to a baseline, log ROM/RAM section deltas. ")

    footprint_group.add_argument(
        "-H", "--footprint-threshold",
        type=float,
        default=5.0,
        help="With footprint comparison to a baseline, "
             "warn the user for any of the footprint metric change which is greater or equal "
             "to the specified percentage value. "
             "Default is %(default)s for %(default)s%% delta from the new footprint value. "
             "Use zero to warn on any footprint metric increase.")

    footprint_group.add_argument(
        "-D", "--all-deltas",
        action="store_true",
        help="With footprint comparison to a baseline, "
             "warn on any footprint change, increase or decrease. "
             "Implies --footprint-threshold=0")

    footprint_group.add_argument(
        "-z", "--size",
        action="append",
        metavar='FILENAME',
        help="Ignore all other command line options and just produce a report to "
             "stdout with ROM/RAM section sizes on the specified binary images.")

    parser.add_argument(
        "-i", "--inline-logs", action="store_true",
        help="Upon test failure, print relevant log data to stdout "
             "instead of just a path to it.")

    parser.add_argument(
        "-j", "--jobs", type=int,
        help="Number of jobs for building, defaults to number of CPU threads, "
             "overcommitted by factor 2 when --build-only.")

    parser.add_argument(
        "-l", "--all", action="store_true",
        help="Build/test on all platforms. Any --platform arguments "
             "ignored.")

    test_plan_report_xor.add_argument("--list-tags", action="store_true",
                        help="List all tags occurring in selected tests.")

    parser.add_argument("--log-file", metavar="FILENAME", action="store",
                        help="Specify a file where to save logs.")

    parser.add_argument(
        "-M", "--runtime-artifact-cleanup", choices=['pass', 'all'],
        default=None, const='pass', nargs='?',
        help="""Cleanup test artifacts. The default behavior is 'pass'
        which only removes artifacts of passing tests. If you wish to
        remove all artificats including those of failed tests, use 'all'.""")

    parser.add_argument(
        "--keep-artifacts", action="append", default=[],
        help="""Keep specified artifacts when cleaning up at runtime. Multiple invocations
        are possible."""
    )
    test_xor_generator.add_argument(
        "-N", "--ninja", action="store_true",
        help="Use the Ninja generator with CMake. (This is the default)")

    test_xor_generator.add_argument(
        "-k", "--make", action="store_true",
        help="Use the unix Makefile generator with CMake.")

    parser.add_argument(
        "-n", "--no-clean", action="store_true",
        help="Re-use the outdir before building. Will result in "
             "faster compilation since builds will be incremental.")

    parser.add_argument(
        "--aggressive-no-clean", action="store_true",
        help="Re-use the outdir before building and do not re-run cmake. Will result in "
             "much faster compilation since builds will be incremental. This option might "
             " result in build failures and inconsistencies if dependencies change or when "
             " applied on a significantly changed code base. Use on your own "
             " risk. It is recommended to only use this option for local "
             " development and when testing localized change in a subsystem.")

    parser.add_argument(
        '--detailed-test-id', action='store_true',
        help="Compose each test Suite name from its configuration path (relative to root) and "
             "the appropriate Scenario name using PATH_TO_TEST_CONFIG/SCENARIO_NAME schema.")

    parser.add_argument(
        "--no-detailed-test-id", dest='detailed_test_id', action="store_false",
        help="Don't prefix each test Suite name with its configuration path, "
             "so it is the same as the appropriate Scenario name.")

    # Do not include paths in names by default.
    parser.set_defaults(detailed_test_id=False)

    parser.add_argument(
        "--detailed-skipped-report", action="store_true",
        help="Generate a detailed report with all skipped test cases "
             "including those that are filtered based on testsuite definition."
        )

    parser.add_argument(
        "-O", "--outdir",
        default=os.path.join(os.getcwd(), "twister-out"),
        type=os.path.normpath,
        help="Output directory for logs and binaries. "
             "Default is 'twister-out' in the current directory. "
             "This directory will be cleaned unless '--no-clean' is set. "
             "The '--clobber-output' option controls what cleaning does.")

    parser.add_argument(
        "-o", "--report-dir",
        help="""Output reports containing results of the test run into the
        specified directory.
        The output will be both in JSON and JUNIT format
        (twister.json and twister.xml).
        """)

    parser.add_argument("--overflow-as-errors", action="store_true",
                        help="Treat RAM/SRAM overflows as errors.")

    parser.add_argument("--report-filtered", action="store_true",
                        help="Include filtered tests in the reports.")

    parser.add_argument(
        "--platform-reports", action="store_true",
        help="""Create individual reports for each platform.
        """)

    parser.add_argument(
        "--quarantine-list",
        action="append",
        metavar="FILENAME",
        help="Load list of test scenarios under quarantine. The entries in "
             "the file need to correspond to the test scenarios names as in "
             "corresponding tests .yaml files. These scenarios "
             "will be skipped with quarantine as the reason.")

    parser.add_argument(
        "--quarantine-verify",
        action="store_true",
        help="Use the list of test scenarios under quarantine and run them "
             "to verify their current status.")

    parser.add_argument(
        "--quit-on-failure",
        action="store_true",
        help="""quit twister once there is build / run failure
        """)

    parser.add_argument(
        "--report-name",
        help="""Create a report with a custom name.
        """)

    parser.add_argument(
        "--report-summary", action="store", nargs='?', type=int, const=0,
        help="Show failed/error report from latest run. Default shows all items found. "
             "However, you can specify the number of items (e.g. --report-summary 15). "
             "It also works well with the --outdir switch.")

    parser.add_argument(
        "--report-suffix",
        help="""Add a suffix to all generated file names, for example to add a
        version or a commit ID.
        """)

    parser.add_argument(
        "--report-all-options", action="store_true",
        help="""Show all command line options applied, including defaults, as
        environment.options object in twister.json. Default: show only non-default settings.
        """)

    parser.add_argument(
        "--report-ci", action="store_true",
        help="""Also write zephyr-results.json, a results document for hardware
        test results, next to twister.json. Needs --report-ci-origin. The CI
        context is taken from the GitHub Actions or GitLab CI environment, else
        from git. See doc/develop/twister/test_results.rst.
        """)

    parser.add_argument(
        "--report-ci-origin", metavar="ORIGIN",
        help="Origin (organisation) that submits the results document, as listed "
             "in the origins registry. Lower case letters, digits and '_'.")

    parser.add_argument(
        "--report-ci-lab", metavar="LAB",
        help="Lab of the origin where the tests ran. Leave out for build-only runs.")

    parser.add_argument(
        "--report-ci-trigger", choices=results.TRIGGERS,
        help="Why the run happened. Default: taken from the CI event, else 'manual'.")

    parser.add_argument(
        "--report-ci-lab-events", metavar="FILENAME",
        help="JSON file with lab facts per test suite (flashed image digest, "
             "recorded lab events such as a console or power failure).")

    parser.add_argument(
        "--report-ci-flash-file", metavar="NAME",
        help="Name of the image file the lab flashes, e.g. zephyr.hex. "
             "Default: the first of zephyr.elf, zephyr.hex, zephyr.bin, zephyr.exe.")

    parser.add_argument(
        "--retry-failed", type=int, default=0,
        help="Retry failing tests again, up to the number of times specified.")

    parser.add_argument(
        "--retry-interval", type=int, default=60,
        help="Retry failing tests after specified period of time.")

    parser.add_argument(
        "--retry-build-errors", action="store_true",
        help="Retry build errors as well.")

    parser.add_argument(
        "-S", "--enable-slow", action="store_true",
        default="--enable-slow-only" in sys.argv,
        help="Execute time-consuming test cases that have been marked "
             "as 'slow' in testcase.yaml. Normally these are only built.")

    parser.add_argument(
        "--enable-slow-only", action="store_true",
        help="Execute time-consuming test cases that have been marked "
             "as 'slow' in testcase.yaml only. This also set the option --enable-slow")

    parser.add_argument(
        "--seed", type=int,
        help="Seed for native_sim pseudo-random number generator")

    parser.add_argument(
        "--short-build-path",
        action="store_true",
        help="Create shorter build directory paths based on symbolic links. "
             "The shortened build path will be used by CMake for generating "
             "the build system and executing the build. Use this option if "
             "you experience build failures related to path length, for "
             "example on Windows OS. This option can be used only with "
             "'--ninja' argument (to use Ninja build generator).")

    parser.add_argument("--timestamps",
                        action="store_true",
                        help="Print all messages with time stamps.")

    parser.add_argument(
        "-u",
        "--no-update",
        action="store_true",
         help="Do not update the results of the last run. This option "
              "is only useful when reusing the same output directory of "
              "twister, for example when re-running failed tests with --only-failed "
              "or --no-clean. This option is for debugging purposes only.")

    parser.add_argument(
        "-v",
        "--verbose",
        action="count",
        default=0,
        help="Call multiple times to increase verbosity.")

    parser.add_argument(
        "--console-monitor", action="store_true",
        help="Show a live full-screen dashboard for the run in this terminal "
             "instead of the normal scrolling output: progress, in-flight "
             "jobs with their pipeline stage, and a filterable instance "
             "table with per-instance details and logs. Requires an "
             "interactive terminal (ignored otherwise). Press q to leave "
             "the dashboard; while the run is still going, normal console "
             "output resumes, and after it finishes, reports are written as "
             "usual. Normal log output goes to twister.log while the "
             "dashboard is shown.")

    parser.add_argument(
        "-ll",
        "--log-level",
        type=str.upper,
        default='INFO',
        choices=['NOTSET', 'DEBUG', 'INFO', 'WARNING', 'ERROR', 'CRITICAL'],
        help="Select the threshold event severity for which you'd like to receive logs in console."
             " Default is INFO.")

    parser.add_argument("-W", "--disable-warnings-as-errors", action="store_true",
                        help="Do not treat warning conditions as errors.")

    parser.add_argument(
        "-X", "--fixture", action="append", default=[],
        help="Specify a fixture that a board might support.")

    parser.add_argument(
        "-x", "--extra-args", action="append", default=[],
        help="""Extra CMake cache entries to define when building test cases.
        May be called multiple times. The key-value entries will be
        prefixed with -D before being passed to CMake.
        E.g
        "twister -x=USE_CCACHE=0"
        will translate to
        "cmake -DUSE_CCACHE=0"
        which will ultimately disable ccache.
        """
    )

    parser.add_argument(
        "-y", "--dry-run", action="store_true",
        help="""Create the filtered list of test cases, but don't actually
        run them. Useful if you're just interested in the test plan
        generated for every run and saved in the specified output
        directory (testplan.json). Prints how many test configurations
        would be built and run.
        """)

    parser.add_argument("extra_test_args", nargs=argparse.REMAINDER,
        help="Additional args following a '--' are passed to the test binary")

    parser.add_argument("--alt-config-root", action="append", default=[],
        help="Alternative test configuration root/s. When a test is found, "
             "Twister will check if a test configuration file exist in any of "
             "the alternative test configuration root folders. For example, "
             "given $test_root/tests/foo/testcase.yaml, Twister will use "
             "$alt_config_root/tests/foo/testcase.yaml if it exists")

    return parser


def parse_arguments(
    parser: argparse.ArgumentParser,
    args,
    options = None,
    on_init=True
) -> argparse.Namespace:
    if options is None:
        options = parser.parse_args(args)

    # Ninja is the default generator; --make is the only way to opt out. Derive
    # this from the parsed arguments rather than from sys.argv, which is not the
    # caller's argument list when twister_main() is invoked in-process.
    options.ninja = not options.make

    # Very early error handling
    if options.short_build_path and not options.ninja:
        logger.error("--short-build-path requires Ninja to be enabled")
        sys.exit(1)

    if options.device_serial_pty and os.name == "nt":  # OS is Windows
        logger.error("--device-serial-pty is not supported on Windows OS")
        sys.exit(1)

    if not options.testsuite_root:
        # if we specify a test scenario which is part of a suite directly, do
        # not set testsuite root to default, just point to the test directory
        # directly.
        if options.test:
            for scenario in options.test:
                if dirname := os.path.dirname(scenario):
                    options.testsuite_root.append(dirname)

        # check again and make sure we have something set
        if not options.testsuite_root:
            options.testsuite_root = [os.path.join(ZEPHYR_BASE, "tests"),
                                     os.path.join(ZEPHYR_BASE, "samples")]

    if options.last_metrics or options.compare_report:
        options.enable_size_report = True

    if options.footprint_report:
        options.create_rom_ram_report = True

    if options.aggressive_no_clean:
        options.no_clean = True

    if options.coverage_per_test:
        options.coverage = True
        if options.coverage_tool != "lcov":
            logger.error("--coverage-per-test requires the 'lcov' coverage tool.")
            sys.exit(1)

    if options.report_ci:
        if not options.report_ci_origin:
            logger.error("--report-ci requires --report-ci-origin.")
            sys.exit(1)
        if not re.fullmatch(r'[a-z0-9_]+', options.report_ci_origin):
            logger.error("--report-ci-origin must match [a-z0-9_]+.")
            sys.exit(1)
        if options.report_ci_lab and not re.fullmatch(r'[a-z0-9][a-z0-9-]*', options.report_ci_lab):
            logger.error("--report-ci-lab must match [a-z0-9][a-z0-9-]*.")
            sys.exit(1)
        if options.report_ci_lab_events:
            try:
                with open(options.report_ci_lab_events, encoding='utf-8') as f:
                    json.load(f)
            except (OSError, ValueError) as e:
                logger.error(
                    f"--report-ci-lab-events: cannot read {options.report_ci_lab_events}: {e}"
                )
                sys.exit(1)

    if options.coverage:
        options.enable_coverage = True

    if options.enable_coverage and not options.coverage_platform:
        options.coverage_platform = options.platform

    if (
        (not options.coverage)
        and (options.disable_coverage_aggregation or options.coverage_per_instance)
    ):
        logger.error("Enable coverage reporting to set its aggregation mode.")
        sys.exit(1)

    if (
        options.coverage
        and options.disable_coverage_aggregation and (not options.coverage_per_instance)
    ):
        logger.error("At least one coverage reporting mode should be enabled: "
                     "either aggregation, or per-instance, or both.")
        sys.exit(1)

    if options.coverage_formats:
        for coverage_format in options.coverage_formats.split(','):
            if coverage_format not in supported_coverage_formats[options.coverage_tool]:
                logger.error(f"Unsupported coverage report formats:'{options.coverage_formats}' "
                             f"for {options.coverage_tool}")
                sys.exit(1)

    if options.enable_valgrind and not shutil.which("valgrind"):
        logger.error("valgrind enabled but valgrind executable not found")
        sys.exit(1)

    if (
        (not options.device_testing)
        and (options.device_serial or options.device_serial_pty or options.hardware_map)
    ):
        logger.error(
            "Use --device-testing with --device-serial, or --device-serial-pty, or --hardware-map."
        )
        sys.exit(1)

    if (
        options.device_testing
        and (options.device_serial or options.device_serial_pty) and len(options.platform) != 1
    ):
        logger.error("When --device-testing is used with --device-serial "
                     "or --device-serial-pty, exactly one platform must "
                     "be specified")
        sys.exit(1)

    if options.device_flash_with_test and not options.device_testing:
        logger.error("--device-flash-with-test requires --device_testing")
        sys.exit(1)

    if options.flash_before and options.device_flash_with_test:
        logger.error("--device-flash-with-test does not apply when --flash-before is used")
        sys.exit(1)

    if options.shuffle_tests_seed and options.shuffle_tests is None:
        logger.error("--shuffle-tests-seed requires --shuffle-tests")
        sys.exit(1)

    if options.size:
        from twisterlib.size_calc import SizeCalculator
        for fn in options.size:
            sc = SizeCalculator(fn, [])
            sc.size_report()
        sys.exit(0)

    if options.footprint_from_buildlog:
        logger.warning("WARNING: Using --footprint-from-buildlog will give inconsistent results "
                       "for configurations using sysbuild. It is recommended to not use this flag "
                       "when building configurations using sysbuild.")
        if not options.enable_size_report:
            logger.error("--footprint-from-buildlog requires --enable-size-report")
            sys.exit(1)

    if len(options.extra_test_args) > 0:
        # extra_test_args is a list of CLI args that Twister did not recognize
        # and are intended to be passed through to the ztest executable. This
        # list should begin with a "--". If not, there is some extra
        # unrecognized arg(s) that shouldn't be there. Tell the user there is a
        # syntax error.
        if options.extra_test_args[0] != "--":
            try:
                double_dash = options.extra_test_args.index("--")
            except ValueError:
                double_dash = len(options.extra_test_args)
            unrecognized = " ".join(options.extra_test_args[0:double_dash])

            logger.error(
                f"Unrecognized arguments found: '{unrecognized}'."
                " Use -- to delineate extra arguments for test binary or pass -h for help."
            )

            sys.exit(1)

        # Strip off the initial "--" following validation.
        options.extra_test_args = options.extra_test_args[1:]

    if on_init and not options.allow_installed_plugin and PYTEST_PLUGIN_INSTALLED:
        logger.error("By default Twister should work without pytest-twister-harness "
                     "plugin being installed, so please, uninstall it by "
                     "`pip uninstall pytest-twister-harness` and `git clean "
                     "-dxf scripts/pylib/pytest-twister-harness`.")
        sys.exit(1)
    elif on_init and options.allow_installed_plugin and PYTEST_PLUGIN_INSTALLED:
        logger.warning("You work with installed version of "
                       "pytest-twister-harness plugin.")

    return options


def strip_ansi_sequences(s: str) -> str:
    """Remove ANSI escape sequences from a string."""
    return re.sub(r'\x1B(?:[@-Z\\-_]|\[[0-?]*[ -/]*[@-~])', "", s)


class TwisterEnv:

    def __init__(self, options : argparse.Namespace, default_options=None) -> None:
        self.version = "Unknown"
        self.toolchain = None
        self.commit_date = "Unknown"
        self.run_date = None
        self.options = options
        self.default_options = default_options

        if options.ninja:
            self.generator_cmd = "ninja"
            self.generator = "Ninja"
        else:
            self.generator_cmd = "make"
            self.generator = "Unix Makefiles"
        logger.info(f"Using {self.generator}..")

        self.test_roots = options.testsuite_root

        if not isinstance(options.board_root, list):
            self.board_roots = [options.board_root]
        else:
            self.board_roots = options.board_root
        self.outdir = os.path.abspath(options.outdir)
        self._setup_ccache()

        self.snippet_roots = [Path(ZEPHYR_BASE)]
        self.soc_roots = [Path(ZEPHYR_BASE), Path(ZEPHYR_BASE) / 'subsys' / 'testsuite']
        self.dts_roots = [Path(ZEPHYR_BASE)]
        self.arch_roots = [Path(ZEPHYR_BASE)]

        # module build.settings key -> the *_roots list it extends
        root_settings = {
            "snippet_root": self.snippet_roots,
            "soc_root": self.soc_roots,
            "dts_root": self.dts_roots,
            "arch_root": self.arch_roots,
        }
        modules = _parse_modules()
        for module in modules:
            settings = module.meta.get("build", {}).get("settings", {})
            project = Path(module.project)
            for setting_key, roots in root_settings.items():
                root = settings.get(setting_key)
                if root:
                    roots.append(project / Path(root))

        self.modules = [m.meta for m in modules]
        self.hwm: HardwareMap | None = None

        self.test_config = options.test_config

        self.alt_config_root = options.alt_config_root

    def _setup_ccache(self) -> None:
        """Let ccache reuse objects between the per-test build directories.

        The build directory otherwise appears in the compiler command line and,
        because Zephyr builds with -g, in the hash that separates debug info.
        The trade-off is that a reused object carries the debug info of the
        build directory it came from. That is of little consequence for test
        builds, and is limited to files generated into the build directory, as
        Zephyr refers to the rest by absolute path. Settings already in the
        environment win.

        Coverage builds are left alone: ccache hashes the working directory
        whenever it generates a .gcno file, so there is nothing to reuse, while
        rewriting the paths would leave gcov unable to find the generated
        headers.
        """
        if self.options.enable_coverage:
            return

        os.environ.setdefault("CCACHE_BASEDIR", self.outdir)
        if not {"CCACHE_HASHDIR", "CCACHE_NOHASHDIR"} & os.environ.keys():
            os.environ["CCACHE_NOHASHDIR"] = "true"

    def non_default_options(self) -> dict:
        """Returns current command line options which are set to non-default values."""
        diff = {}
        if not self.default_options:
            return diff
        dict_options = vars(self.options)
        dict_default = vars(self.default_options)
        for k in dict_options:
            if k not in dict_default or dict_options[k] != dict_default[k]:
                diff[k] = dict_options[k]
        return diff

    def discover(self):
        self.check_zephyr_version()
        self.get_toolchain()
        self.run_date = datetime.now(UTC).isoformat(timespec='seconds')

    def check_zephyr_version(self):
        if _VERSION_CACHE:
            self.version = _VERSION_CACHE['version']
            self.commit_date = _VERSION_CACHE['commit_date']
            if self.version != "Unknown":
                logger.info(f"Zephyr version: {self.version}")
            return

        try:
            subproc = subprocess.run(["git", "describe", "--abbrev=12", "--always"],
                                     stdout=subprocess.PIPE,
                                     text=True,
                                     cwd=ZEPHYR_BASE)
            if subproc.returncode == 0:
                _version = subproc.stdout.strip()
                if _version:
                    self.version = _version
                    logger.info(f"Zephyr version: {self.version}")
        except OSError:
            logger.exception("Failure while reading Zephyr version.")

        if self.version == "Unknown":
            logger.warning("Could not determine version")

        try:
            subproc = subprocess.run(["git", "show", "-s", "--format=%cI", "HEAD"],
                                        stdout=subprocess.PIPE,
                                        text=True,
                                        cwd=ZEPHYR_BASE)
            if subproc.returncode == 0:
                self.commit_date = subproc.stdout.strip()
        except OSError:
            logger.exception("Failure while reading head commit date.")

        # Populate in one step so the cache is never partially filled.
        _VERSION_CACHE.update(version=self.version, commit_date=self.commit_date)

    @staticmethod
    def run_cmake_script(args: list[str]) -> dict[str, Any]:
        if not args:
            raise ValueError("args list cannot be empty")
        script = os.fspath(args[0])

        logger.debug(f"Running cmake script {script}")

        cmake_args = ["-D{}".format(a.replace('"', '')) for a in args[1:]]
        cmake_args.extend(['-P', script])

        cmake = shutil.which('cmake')
        if not cmake:
            msg = "Unable to find `cmake` in path"
            logger.error(msg)
            raise Exception(msg)
        cmd = [cmake] + cmake_args
        log_command(logger, "Calling cmake", cmd)

        kwargs = dict()
        kwargs['stdout'] = subprocess.PIPE
        # CMake sends the output of message() to stderr unless it's STATUS
        kwargs['stderr'] = subprocess.STDOUT

        p = subprocess.Popen(cmd, **kwargs)
        out, _ = p.communicate()

        # It might happen that the environment adds ANSI escape codes like \x1b[0m,
        # for instance if twister is executed from inside a makefile. In such a
        # scenario it is then necessary to remove them, as otherwise the JSON decoding
        # will fail.
        out = strip_ansi_sequences(out.decode())

        if p.returncode == 0:
            msg = f"Finished running {args[0]}"
            logger.debug(msg)
            results = {"returncode": p.returncode, "msg": msg, "stdout": out}

        else:
            logger.error(f"CMake script failure: {args[0]}")
            results = {"returncode": p.returncode, "returnmsg": out}

        return results

    def get_toolchain(self):
        if _TOOLCHAIN_CACHE:
            self.toolchain = _TOOLCHAIN_CACHE['toolchain']
            self.compiler = _TOOLCHAIN_CACHE['compiler']
            logger.info(f"Using '{self.toolchain}' toolchain variant.")
            return

        toolchain_script = Path(ZEPHYR_BASE) / Path('cmake/verify-toolchain.cmake')
        result = self.run_cmake_script([toolchain_script, "FORMAT=json"])

        if result['returncode'] != 0:
            print(f"E: {result['returnmsg']}")
            sys.exit(2)
        _variant = json.loads(result['stdout'])['ZEPHYR_TOOLCHAIN_VARIANT']
        self.compiler = json.loads(result['stdout'])['TOOLCHAIN_VARIANT_COMPILER']
        self.toolchain = f"{_variant}"
        if self.compiler:
            # Only add "/..." if TOOLCHAIN_VARIANT_COMPILER is not empty
            self.toolchain += f"/{self.compiler}"
        logger.info(f"Using '{self.toolchain}' toolchain variant.")

        # Populate in one step so the cache is never partially filled.
        _TOOLCHAIN_CACHE.update(toolchain=self.toolchain, compiler=self.compiler)
