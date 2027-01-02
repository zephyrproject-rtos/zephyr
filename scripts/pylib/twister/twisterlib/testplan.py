#!/usr/bin/env python3
# vim: set syntax=python ts=4 :
#
# Copyright (c) 2018-2024 Intel Corporation
# Copyright (c) 2024 Arm Limited (or its affiliates). All rights reserved.
#
# SPDX-License-Identifier: Apache-2.0
import collections
import copy
import glob
import json
import logging
import os
import random
import re
import subprocess
import sys
import time
from argparse import Namespace
from collections import OrderedDict
from itertools import islice
from pathlib import Path

import list_shields
from twisterlib import ZEPHYR_BASE
from twisterlib.testsuitedata import RequiredApplication

import snippets

try:
    from anytree import Node, RenderTree, find
except ImportError:
    print("Install the anytree module to use the --test-tree option")

import expr_parser
import scl
from devicetree import edtlib  # pylint: disable=unused-import
from twisterlib.config_parser import TwisterConfigParser
from twisterlib.environment import TwisterEnv
from twisterlib.error import TwisterRuntimeError
from twisterlib.hardwaremap import HardwareMap
from twisterlib.modulevars import expand_zephyr_vars
from twisterlib.platform import Platform, generate_platforms, split_board_revision
from twisterlib.quarantine import Quarantine
from twisterlib.sidecars import sidecar_config_schema
from twisterlib.statuses import TwisterStatus
from twisterlib.testinstance import TestInstance
from twisterlib.testsuite import TestSuite, scan_testsuite_path

logger = logging.getLogger('twister')

# Directory holding twister's YAML schemas.
TWISTER_SCHEMA_DIR = os.path.join(ZEPHYR_BASE, "scripts", "schemas", "twister")

# Filter reason set for a required application that built but cannot run on the
# selected device. apply_changes_for_required_applications() matches on it, so
# the producer and consumer must agree on the exact string.
NOT_RUNNABLE_ON_DEVICE_REASON = "Not runnable on device"


class Filters:
    # platform keys
    PLATFORM_KEY = 'platform key filter'
    # filters provided on command line by the user/tester
    CMD_LINE = 'command line filter'
    # filters in the testsuite yaml definition
    TESTSUITE = 'testsuite filter'
    # filters in the testplan yaml definition
    TESTPLAN = 'testplan filter'
    # filters related to platform definition
    PLATFORM = 'Platform related filter'
    # in case a test suite is skipped intentionally .
    SKIP = 'Skip filter'
    # in case of incompatibility between selected and allowed toolchains.
    TOOLCHAIN = 'Toolchain filter'
    # in case where an optional module is not available
    MODULE = 'Module filter'
    # in case of missing env. variable required for a platform
    ENVIRONMENT = 'Environment filter'


class TestLevel:
    name = None
    levels = []
    scenarios = []


class TestConfiguration:
    __test__ = False
    tc_schema_path = os.path.join(TWISTER_SCHEMA_DIR, "test-config-schema.yaml")

    def __init__(self, config_file):
        self.test_config = None
        self.override_default_platforms = False
        self.increased_platform_scope = True
        self.default_platforms = []
        self.build_toolchains = {}
        self.parse(config_file)

    def parse(self, config_file):
        if os.path.exists(config_file):
            tc_schema = scl.yaml_load(self.tc_schema_path)
            self.test_config = scl.yaml_load_verify(config_file, tc_schema)
        else:
            raise TwisterRuntimeError(f"File {config_file} not found.")

        platform_config = self.test_config.get('platforms', {})

        self.override_default_platforms = platform_config.get('override_default_platforms', False)
        self.increased_platform_scope = platform_config.get('increased_platform_scope', True)
        self.default_platforms = platform_config.get('default_platforms', [])
        self.build_toolchains = platform_config.get('build_toolchains', {})

        self.options = self.test_config.get('options', {})


    @staticmethod
    def get_level(levels, name):
        level = next((lvl for lvl in levels if lvl.name == name), None)
        return level

    def get_levels(self, scenarios):
        levels = []
        configured_levels = self.test_config.get('levels', [])

        # Do first pass on levels to get initial data.
        for level in configured_levels:
            adds = []
            for s in  level.get('adds', []):
                r = re.compile(s)
                adds.extend(list(filter(r.fullmatch, scenarios)))

            test_level = TestLevel()
            test_level.name = level['name']
            test_level.scenarios = adds
            test_level.levels = level.get('inherits', [])
            levels.append(test_level)

        # Go over levels again to resolve inheritance.
        for level in configured_levels:
            inherit = level.get('inherits', [])
            _level = self.get_level(levels, level['name'])
            if inherit:
                for inherted_level in inherit:
                    _inherited = self.get_level(levels, inherted_level)
                    assert _inherited, "Unknown inherited level {inherted_level}"
                    _inherited_scenarios = _inherited.scenarios
                    level_scenarios = _level.scenarios if _level else []
                    level_scenarios.extend(_inherited_scenarios)

        return levels


class TestPlan:
    __test__ = False  # for pytest to skip this class when collects tests
    config_re = re.compile('(CONFIG_[A-Za-z0-9_]+)[=]\"?([^\"]*)\"?$')
    dt_re = re.compile('([A-Za-z0-9_]+)[=]\"?([^\"]*)\"?$')

    suite_schema = scl.yaml_load(
        os.path.join(TWISTER_SCHEMA_DIR, "testsuite-schema.yaml"))
    # Fill in the per-sidecar `sidecar_config` schema from the registered
    # sidecars, so adding a sidecar needs no change to the schema file. The file
    # keeps a permissive placeholder for consumers that load it directly.
    suite_schema['$defs']['scenario']['properties']['sidecar_config'] = sidecar_config_schema()
    quarantine_schema = scl.yaml_load(
        os.path.join(TWISTER_SCHEMA_DIR, "quarantine-schema.yaml"))

    TEST_DEFINITION_FILENAME = [
            'testcase.yaml',
            'tests.yaml',
            'sample.yaml'
            ]

    def __init__(self, env: TwisterEnv):

        self.options = env.options
        self.env = env

        # Keep track of which test cases we've filtered out and why
        self.testsuites: dict[str, TestSuite] = {}
        self.quarantine = None
        self.platforms = []
        self._custom_revision_platforms: dict[str, Platform] = {}
        self.platform_names = []
        self.selected_platforms = []
        self.default_platforms = []
        self.shields = {}
        self.load_errors = 0
        self.instances: dict[str, TestInstance] = {}
        self.instance_fail_count = 0
        self.warnings = 0

        self.scenarios = []

        self.hwm: HardwareMap = env.hwm
        # used during creating shorter build paths
        self.link_dir_counter = 0
        self.modules = [module.get('name') for module in self.env.modules]

        self.run_individual_testsuite = []
        self.levels = []
        self.test_config =  None

        self.name = "unnamed"

    def find_subtests(self):
        sub_tests = self.options.sub_test
        if sub_tests:
            for subtest in sub_tests:
                _subtests = self.get_testcase(subtest)
                for _subtest in _subtests:
                    self.run_individual_testsuite.append(_subtest.name)

            if self.run_individual_testsuite:
                logger.info("Running the following tests:")
                for test in self.run_individual_testsuite:
                    print(f" - {test}")
            else:
                raise TwisterRuntimeError("Tests not found")

    def discover(self):
        self.test_config = TestConfiguration(self.env.test_config)

        self.add_configurations()
        num = self.add_testsuites(testsuite_filter=self.options.test,
                                testsuite_pattern=self.options.test_pattern)

        if self.load_errors:
            logger.error(f"Found {self.load_errors} errors loading {num} test configurations.")
            raise SystemExit(1)

        if num == 0:
            logger.warning("No testsuites found at the specified location...")
            raise SystemExit(0)

        self.add_testsuites_for_required_applications()

        # check for error and exit if any were found during loading of testsuites in
        # add_testsuites_for_required_applications, which is also calls add_testsuites.
        if self.load_errors:
            logger.error(f"Found {self.load_errors} errors loading {num} test configurations.")
            raise SystemExit(1)

        self.find_subtests()
        # get list of scenarios we have parsed into one list
        for _, ts in self.testsuites.items():
            self.scenarios.append(ts.id)

        self.report_duplicates()
        self.levels = self.test_config.get_levels(self.scenarios)

        # handle quarantine
        ql = self.options.quarantine_list
        qv = self.options.quarantine_verify
        if qv and not ql:
            logger.error("No quarantine list given to be verified")
            raise SystemExit("No quarantine list given to be verified")
        if ql:
            for quarantine_file in ql:
                try:
                    # validate quarantine yaml file against the provided schema
                    scl.yaml_load_verify(quarantine_file, self.quarantine_schema)
                except scl.EmptyYamlFileException:
                    logger.debug(f'Quarantine file {quarantine_file} is empty')
            self.quarantine = Quarantine(ql)

    def get_level(self, name):
        level = next((lvl for lvl in self.levels if lvl.name == name), None)
        return level

    def _refresh_selected_platforms(self):
        """Recompute selected_platforms from the platforms of current instances."""
        self.selected_platforms = set(p.platform.name for p in self.instances.values())

    def _create_overlay(self, instance):
        """Create the sanitizer/coverage overlay for an instance from options."""
        instance.create_overlay(
            instance.platform,
            self.options.enable_asan,
            self.options.enable_ubsan,
            self.options.enable_coverage,
            self.options.coverage_platform,
            self.options.coverage_per_test
        )

    def load(self):

        if self.options.report_suffix:
            last_run = os.path.join(
                self.options.outdir,
                f"twister_{self.options.report_suffix}.json"
            )
        else:
            last_run = os.path.join(self.options.outdir, "twister.json")

        if self.options.only_failed or self.options.report_summary is not None:
            self.load_from_file(last_run)
            self._refresh_selected_platforms()
        elif self.options.load_tests:
            self.load_from_file(self.options.load_tests)
            self._refresh_selected_platforms()
        elif self.options.test_only:
            # Get list of connected hardware and filter tests to only be run on connected hardware.
            # If the platform does not exist in the hardware map or was not specified by --platform,
            # just skip it.

            connected_list = []
            excluded_list = []
            for _cp in self.options.platform:
                if (_cp in self.platform_names or split_board_revision(_cp)) and (
                    p := self.get_platform(_cp)
                ):
                    connected_list.append(p.name)

            if self.options.exclude_platform:
                for _p in self.options.exclude_platform:
                    if (_p in self.platform_names or split_board_revision(_p)) and (
                        p := self.get_platform(_p)
                    ):
                        excluded_list.append(p.name)
                for excluded in excluded_list:
                    if excluded in connected_list:
                        connected_list.remove(excluded)

            self.load_from_file(last_run, filter_platform=connected_list)
            self._refresh_selected_platforms()
        else:
            self.apply_filters()

        if self.options.subset:
            s =  self.options.subset
            try:
                subset, sets = (int(x) for x in s.split("/"))
            except ValueError as err:
                raise TwisterRuntimeError("Bad subset value.") from err

            if subset > sets:
                raise TwisterRuntimeError("subset should not exceed the total number of sets")

            if int(subset) > 0 and int(sets) >= int(subset):
                logger.info(f"Running only a subset: {subset}/{sets}")
            else:
                raise TwisterRuntimeError(
                    f"You have provided a wrong subset value: {self.options.subset}."
                )

            self.generate_subset(subset, int(sets))

        elif self.options.shuffle_tests:
            self._shuffle_instances()

    def generate_subset(self, subset, sets):
        self.instances = OrderedDict(sorted(self.instances.items(),
                                key=lambda x: (x[1].testsuite.name, x[0])))

        if self.options.shuffle_tests:
            if sets > 1 and self.options.shuffle_tests_seed is None:
                logger.warning(
                    "Shuffling with a random seed across multiple subsets might not cover all "
                    "tests. Consider providing a fixed seed with --shuffle-tests-seed."
                )
            self._shuffle_instances()

        # Do calculation based on what is actually going to be run and evaluated
        # at runtime, ignore the cases we already know going to be skipped.
        # This fixes an issue where some sets would get majority of skips and
        # basically run nothing beside filtering.
        to_run = {k : v for k,v in self.instances.items() if v.status == TwisterStatus.NONE}
        total = len(to_run)
        per_set = int(total / sets)
        num_extra_sets = total - (per_set * sets)

        # Try and be more fair for rounding error with integer division
        # so the last subset doesn't get overloaded, we add 1 extra to
        # subsets 1..num_extra_sets.
        if subset <= num_extra_sets:
            start = (subset - 1) * (per_set + 1)
            end = start + per_set + 1
        else:
            base = num_extra_sets * (per_set + 1)
            start = ((subset - num_extra_sets - 1) * per_set) + base
            end = start + per_set

        sliced_instances = islice(to_run.items(), start, end)
        skipped = {k : v for k,v in self.instances.items() if v.status == TwisterStatus.SKIP}
        errors = {k : v for k,v in self.instances.items() if v.status == TwisterStatus.ERROR}
        self.instances = OrderedDict(sliced_instances)
        if subset == 1:
            # add all pre-filtered tests that are skipped or got error status
            # to the first set to allow for better distribution among all sets.
            self.instances.update(skipped)
            self.instances.update(errors)

    def _shuffle_instances(self):
        """Shuffle test execution order to get randomly distributed tests."""
        if self.options.shuffle_tests_seed is not None:
            seed_value = self.options.shuffle_tests_seed
        else:
            seed_value = int.from_bytes(os.urandom(8), byteorder="big")

        logger.info(f"Shuffle tests with seed: {seed_value}")
        random.seed(seed_value)
        temp_list = list(self.instances.items())
        random.shuffle(temp_list)
        self.instances = OrderedDict(temp_list)

    def report(self):
        if self.options.test_tree:
            self.report_test_tree()
            return 0
        elif self.options.list_tests:
            self.report_test_list()
            return 0
        elif self.options.list_tags:
            self.report_tag_list()
            return 0

        return 1

    def report_duplicates(self):
        dupes = [item for item, count in collections.Counter(self.scenarios).items() if count > 1]
        if dupes:
            msg = "Duplicated test scenarios found:\n"
            for dupe in dupes:
                msg += (f"- {dupe} found in:\n")
                for dc in self.get_testsuite(dupe):
                    msg += (f"  - {dc.yamlfile}\n")
            raise TwisterRuntimeError(msg)
        else:
            logger.debug("No duplicates found.")

    def report_tag_list(self):
        tags = set()
        for _, tc in self.testsuites.items():
            tags = tags.union(tc.tags)

        for t in tags:
            print(f"- {t}")

    def report_test_tree(self):
        tests_list = self.get_tests_list()

        testsuite = Node("Testsuite")
        samples = Node("Samples", parent=testsuite)
        tests = Node("Tests", parent=testsuite)

        for test in sorted(tests_list):
            if test.startswith("sample."):
                sec = test.split(".")
                area = find(
                    samples,
                    lambda node, sname=sec[1]: node.name == sname and node.parent == samples
                )
                if not area:
                    area = Node(sec[1], parent=samples)

                Node(test, parent=area)
            else:
                sec = test.split(".")
                area = find(
                    tests,
                    lambda node, sname=sec[0]: node.name == sname and node.parent == tests
                )
                if not area:
                    area = Node(sec[0], parent=tests)

                if area and len(sec) > 2:
                    subarea = find(
                        area, lambda node, sname=sec[1], sparent=area: node.name == sname
                        and node.parent == sparent
                    )
                    if not subarea:
                        subarea = Node(sec[1], parent=area)
                    Node(test, parent=subarea)

        for pre, _, node in RenderTree(testsuite):
            print(f"{pre}{node.name}")

    def report_test_list(self):
        tests_list = self.get_tests_list()

        cnt = 0
        for test in sorted(tests_list):
            cnt = cnt + 1
            print(f" - {test}")
        print(f"{cnt} total.")


    # Debug Functions
    @staticmethod
    def info(what):
        sys.stdout.write(what + "\n")
        sys.stdout.flush()

    def add_configurations(self):
        # Create a list of board roots as defined by the build system in general
        # Note, internally in twister a board root includes the `boards` folder
        # but in Zephyr build system, the board root is without the `boards` in folder path.
        board_roots = [Path(os.path.dirname(root)) for root in self.env.board_roots]
        soc_roots = self.env.soc_roots
        arch_roots = self.env.arch_roots

        shield_args = Namespace(board_roots=board_roots)
        self.shields = {
            shield.name: shield for shield in list_shields.find_shields(shield_args)
        }

        for platform in generate_platforms(board_roots, soc_roots, arch_roots):
            self.platforms.append(platform)

            # Platforms with `twister: false` are kept in the platform list so
            # that references to them in test definitions still resolve (and
            # twister does not abort on unidentified platforms), but they are
            # never assigned tests nor used as default platforms.
            if not platform.twister:
                continue

            # The test configuration may request extra toolchains for a platform,
            # or disable the ones the board yaml asks for (empty list). This lets
            # multi-toolchain coverage be enabled for CI only.
            for pp, toolchains in self.test_config.build_toolchains.items():
                if pp == platform.name or pp in platform.aliases:
                    logger.debug(f"building {platform.name} with toolchains: {toolchains}")
                    platform.build_toolchains = toolchains

            if not self.test_config.override_default_platforms:
                if platform.default:
                    self.default_platforms.append(platform.name)
                continue
            for pp in self.test_config.default_platforms:
                if pp in platform.aliases:
                    logger.debug(f"adding {platform.name} to default platforms (override  mode)")
                    self.default_platforms.append(platform.name)

        self.platform_names = [a for p in self.platforms for a in p.aliases]

        # Convert short platform names from hardware map to full target names.
        for d in self.hwm.duts:
            if (d.platform in self.platform_names or split_board_revision(d.platform)) and (
                p := self.get_platform(d.platform)
            ):
                d.platform = p.name
            self._add_mounted_shields(d)
            self._check_dut_shields(d)

    def get_all_tests(self):
        testcases = []
        for _, ts in self.testsuites.items():
            for case in ts.testcases:
                testcases.append(case.name)

        return testcases

    def get_tests_list(self):
        testcases = []
        if tag_filter := self.options.tag:
            for _, ts in self.testsuites.items():
                if ts.tags.intersection(tag_filter):
                    for case in ts.testcases:
                        testcases.append(case.name)
        else:
            for _, ts in self.testsuites.items():
                for case in ts.testcases:
                    testcases.append(case.name)

        if exclude_tag := self.options.exclude_tag:
            for _, ts in self.testsuites.items():
                if ts.tags.intersection(exclude_tag):
                    for case in ts.testcases:
                        if case.name in testcases:
                            testcases.remove(case.name)
        return testcases

    def _register_testsuite(self, suite: TestSuite) -> None:
        """Add a suite to testsuites, raising on duplicate from a different file."""
        if suite.id in self.testsuites:
            msg = (
                f"test suite '{suite.name}' in '{suite.yamlfile}' is already added"
            )
            if suite.yamlfile == self.testsuites[suite.id].yamlfile:
                logger.debug(f"Skip - {msg}")
            else:
                msg = (
                    f"Duplicate {msg} from '{self.testsuites[suite.id].yamlfile}'"
                )
                raise TwisterRuntimeError(msg)
        else:
            self.testsuites[suite.id] = suite

    def _is_testsuite_selected(self, suite: TestSuite, testsuite_filter, testsuite_patterns_r):
        """Check if the testsuite is selected by the user."""
        if not testsuite_filter and not testsuite_patterns_r:
            # no matching requested, include all testsuites
            return True
        if testsuite_filter:
            scenario = os.path.basename(suite.name)
            if (
                suite.name
                and (suite.name in testsuite_filter or scenario in testsuite_filter)
            ):
                return True
        if testsuite_patterns_r:
            for r in testsuite_patterns_r:
                if r.search(suite.id):
                    return True
        return False

    def _resolve_suite_platform_names(self, suite: TestSuite) -> None:
        """Resolve all platform name fields in a suite to fully qualified names."""
        suite.integration_platforms = self.verify_platforms_existence(
            suite.integration_platforms,
            f"integration_platforms in {suite.name}")
        suite.platform_scope = self.verify_platforms_existence(
            suite.platform_scope,
            f"platform_scope in {suite.name}")
        suite.platform_exclude = self.verify_platforms_existence(
            suite.platform_exclude,
            f"platform_exclude in {suite.name}")
        suite.platform_allow = self.verify_platforms_existence(
            suite.platform_allow,
            f"platform_allow in {suite.name}")

        for req_dev in suite.harness_config.required_devices:
            if req_dev.platform:
                req_dev.platform = self.verify_platforms_existence(
                    [req_dev.platform],
                    f"required_devices.platform in {suite.name}"
                )[0]

        for req_app in suite.required_applications:
            if platform := req_app.platform:
                req_app.platform = self.verify_platforms_existence(
                    [platform],
                    f"required_applications.platform in {suite.name}"
                )[0]

    def _resolve_suite_yaml_path(self, dirpath: str, filename: str, root: str) -> tuple[str, str]:
        """Resolve the path to the test yaml file, considering alternative configuration roots."""
        suite_yaml_path = os.path.join(dirpath, filename)
        suite_path = os.path.dirname(suite_yaml_path)

        for alt_config_root in self.env.alt_config_root:
            alt_config = os.path.join(os.path.abspath(alt_config_root),
                                      os.path.relpath(suite_path, root),
                                      filename)
            if os.path.exists(alt_config):
                logger.info(
                    f"Using alternative configuration from {os.path.normpath(alt_config)}"
                )
                suite_yaml_path = alt_config
                break

        return suite_yaml_path, suite_path

    def add_testsuites(
        self,
        testsuite_filter: list[str] | None = None,
        testsuite_pattern: list[str] | None = None,
        test_roots: list[str] | None = None
    ) -> int:
        """Scan test_roots and register matching testsuite definitions."""

        testsuite_filter = testsuite_filter or []
        testsuite_pattern = testsuite_pattern or []
        testsuite_patterns_r = []
        for pattern in testsuite_pattern:
            testsuite_patterns_r.append(re.compile(pattern))

        test_roots = test_roots or self.env.test_roots

        for root in test_roots:
            root = os.path.abspath(root)

            logger.debug(f"Reading testsuite configuration files under {root}...")

            for dirpath, _, filenames in os.walk(root, topdown=True):
                filename = next(
                    (f for f in self.TEST_DEFINITION_FILENAME if f in filenames), None
                )
                if filename is None:
                    continue

                logger.debug("Found possible testsuite in " + dirpath)

                suite_yaml_path, suite_path = self._resolve_suite_yaml_path(dirpath, filename, root)

                try:
                    parsed_data = TwisterConfigParser(suite_yaml_path, self.suite_schema)
                    parsed_data.load()
                    subcases = None
                    ztest_suite_names = None

                    for name in parsed_data.scenarios:
                        suite_dict = parsed_data.get_scenario(name)
                        suite = TestSuite(
                            root,
                            suite_path,
                            name,
                            data=suite_dict,
                            detailed_test_id=self.options.detailed_test_id
                        )

                        if not self._is_testsuite_selected(suite, testsuite_filter,
                                                       testsuite_patterns_r):
                            # skip testsuite if they were not selected directly by the user
                            continue

                        self._resolve_suite_platform_names(suite)

                        suite.resolve_required_applications()

                        if suite.harness in ['ztest', 'test']:
                            if subcases is None:
                                # scan it only once per testsuite
                                subcases, ztest_suite_names = scan_testsuite_path(suite_path)
                            suite.add_subcases(suite_dict, subcases, ztest_suite_names)
                        else:
                            suite.add_subcases(suite_dict)

                        self._register_testsuite(suite)

                except Exception as e:
                    logger.error(f"{suite_path}: can't load (skipping): {e!r}")
                    self.load_errors += 1
        return len(self.testsuites)

    def add_testsuites_for_required_applications(self) -> None:
        """Add test suites for required applications if they are not already added."""
        required_apps = set()
        testroots = set()
        for suite in self.testsuites.values():
            for req_app in suite.required_applications:
                if req_app.application not in self.testsuites:
                    required_apps.add(req_app.application)
                    if req_app.path:
                        req_app_path = expand_zephyr_vars(os.path.expandvars(req_app.path))
                        if os.path.isabs(req_app_path):
                            testroots.add(req_app_path)
                        else:
                            testroots.add(os.path.join(suite.source_dir, req_app_path))
                    else:
                        testroots.add(suite.source_dir)
        if not required_apps:
            return

        self.add_testsuites(
            testsuite_filter=list(required_apps),
            test_roots=list(testroots)
        )
        # Mark as build_only and clear required applications to prevent
        # recursive dependency resolution.
        for req_app in required_apps:
            if req_app in self.testsuites:
                self.testsuites[req_app].build_only = True
                self.testsuites[req_app].required_applications = []
            else:
                logger.debug(f"Required application {req_app} not found among test suites.")

    def __str__(self):
        return self.name

    def get_platform(self, name):
        for platform in self.platforms:
            if name in platform.aliases:
                return platform
        for platform in self._custom_revision_platforms.values():
            if name in platform.aliases:
                return platform

        parsed = split_board_revision(name)
        if parsed is None:
            return None

        base_name, revision = parsed
        base_platform = None
        for platform in self.platforms:
            if base_name in platform.aliases:
                base_platform = platform
                break

        if base_platform is None:
            for platform in self.platforms:
                if getattr(platform, "revision_format", None) != "custom":
                    continue
                for alias in platform.aliases:
                    alias_parsed = split_board_revision(alias)
                    if alias_parsed is not None and alias_parsed[0] == base_name:
                        base_platform = platform
                        break
                if base_platform is not None:
                    break

        if base_platform is None or getattr(base_platform, "revision_format", None) != "custom":
            return None

        custom_platform = base_platform.with_revision(revision)
        self._custom_revision_platforms[custom_platform.name] = custom_platform
        return custom_platform

    def _get_platforms_by_names(self, names):
        """Resolve platform names to unique Platform objects, including custom revisions."""
        resolved = []
        seen = set()
        for name in names:
            platform = self.get_platform(name)
            if platform and platform.name not in seen:
                seen.add(platform.name)
                resolved.append(platform)
        return resolved

    def handle_quarantined_tests(self, instance: TestInstance, plat: Platform):
        if self.quarantine:
            sim_name = plat.simulation
            if sim_name != "na" and (simulator := plat.simulator_by_name(self.options.sim_name)):
                sim_name = simulator.name
            matched_quarantine = self.quarantine.get_matched_quarantine(
                instance.testsuite.id,
                plat.name,
                plat.arch,
                sim_name
            )
            if matched_quarantine and not self.options.quarantine_verify:
                instance.status = TwisterStatus.SKIP
                instance.reason = "Quarantine: " + matched_quarantine
                return
            if not matched_quarantine and self.options.quarantine_verify:
                instance.add_filter("Not under quarantine", Filters.CMD_LINE)

    def load_from_file(self, file, filter_platform=None):
        if filter_platform is None:
            filter_platform = []
        try:
            with open(file) as json_test_plan:
                jtp = json.load(json_test_plan)
                instance_list = []
                for ts in jtp.get("testsuites", []):
                    logger.debug(f"loading {ts['name']}...")
                    testsuite = ts["name"]
                    toolchain = ts["toolchain"]

                    platform = self.get_platform(ts["platform"])
                    if platform is None:
                        raise TwisterRuntimeError(
                            f"{file}: unknown platform {ts['platform']} "
                            f"for test {ts['name']}"
                        )
                    if filter_platform and platform.name not in filter_platform:
                        continue
                    testsuite_id = testsuite.rsplit('/', 1)[-1]
                    instance = TestInstance(
                        self.testsuites[testsuite_id],
                        platform,
                        toolchain,
                        self.env.outdir,
                        cmake_extra_args=self.options.extra_args,
                    )
                    if self.options.test_only:
                        # Nothing is built, use the shields of the run that built the test
                        instance.required_shields = ts.get("shields", [])
                    if ts.get("run_id"):
                        instance.run_id = ts.get("run_id")

                    instance.run = instance.check_runnable(
                        self.options,
                        self.hwm
                    )

                    if self.options.test_only and not instance.run:
                        continue

                    instance.metrics['handler_time'] = ts.get('execution_time', 0)
                    instance.metrics['used_ram'] = ts.get("used_ram", 0)
                    instance.metrics['used_rom']  = ts.get("used_rom",0)
                    instance.metrics['available_ram'] = ts.get('available_ram', 0)
                    instance.metrics['available_rom'] = ts.get('available_rom', 0)

                    status = TwisterStatus(ts.get('status'))
                    reason = ts.get("reason", "Unknown")
                    if status in [TwisterStatus.ERROR, TwisterStatus.FAIL]:
                        if self.options.report_summary is not None:
                            instance.status = status
                            instance.reason = reason
                            self.instance_fail_count += 1
                        else:
                            instance.status = TwisterStatus.NONE
                            instance.reason = None
                            instance.retries += 1
                    # test marked as built only can run when --test-only is used.
                    # Reset status to capture new results.
                    elif status == TwisterStatus.NOTRUN and instance.run and self.options.test_only:
                        instance.status = TwisterStatus.NONE
                        instance.reason = None
                    elif status == TwisterStatus.NONE:
                        # Not run yet: whatever reason the plan carries
                        # (older twister versions wrote a placeholder)
                        # must not survive into this run's results.
                        instance.status = status
                        instance.reason = None
                    else:
                        instance.status = status
                        instance.reason = reason

                    self.handle_quarantined_tests(instance, platform)

                    for tc in ts.get('testcases', []):
                        identifier = tc['identifier']
                        tc_status = TwisterStatus(tc.get('status'))
                        tc_reason = None
                        # we set reason only if status is valid, it might have been
                        # reset above...
                        if instance.status != TwisterStatus.NONE:
                            tc_reason = tc.get('reason')
                        if tc_status != TwisterStatus.NONE:
                            case = instance.set_case_status_by_name(
                                identifier,
                                tc_status,
                                tc_reason
                            )
                            case.duration = tc.get('execution_time', 0)
                            if tc.get('log'):
                                case.output = tc.get('log')

                    self._create_overlay(instance)
                    instance_list.append(instance)
                self.add_instances(instance_list)
        except FileNotFoundError as e:
            logger.error(f"{e}")
            return 1
        self.apply_changes_for_required_applications()

    def check_platform(self, platform, platform_list):
        return any(p in platform.aliases for p in platform_list)

    @staticmethod
    def _platform_attr_env(platform):
        """Build the flat environment used to evaluate --platform-filter
        expressions, exposing a platform's static metadata attributes.
        """
        return {
            "name": platform.name,
            "arch": platform.arch or "",
            "vendor": platform.vendor or "",
            "soc": platform.soc or "",
            "soc_series": platform.soc_series or "",
            "soc_family": platform.soc_family or "",
        }

    def _platform_matches_filters(self, platform, attr_filters, expr_filter):
        """Return True if platform matches every --vendor/attribute filter in
        attr_filters (all must match) and the --platform-filter expression
        expr_filter, if any (must evaluate to true).
        """
        if attr_filters and not all(
            getattr(platform, attr) in values for attr, values in attr_filters.items()
        ):
            return False
        if expr_filter:
            env = self._platform_attr_env(platform)
            try:
                if not expr_parser.parse(expr_filter, env, None):
                    return False
            except AttributeError as e:
                raise ValueError(
                    "Devicetree predicates are not supported in --platform-filter"
                ) from e
        return True

    def get_toolchains(self, ts, plat):
        """Return the toolchains a testsuite should be built with on a platform.

        This is normally a single toolchain, but a testsuite (integration_toolchains)
        or a platform (build_toolchains) may ask for the same test to be built with
        several toolchains, which yields one test instance per toolchain.
        """
        if ts.integration_toolchains:
            return ts.integration_toolchains
        if plat.build_toolchains:
            return plat.build_toolchains
        if plat.arch in ['posix', 'unit']:
            return ['host/llvm'] if self.env.toolchain in ['host/llvm'] else ['host/gnu']
        if plat.preferred_toolchain:
            return [plat.preferred_toolchain]
        return [self.env.toolchain if self.env.toolchain else "zephyr"]

    def _get_required_shields(self, instance: TestInstance) -> list:
        """Return the shield metadata of the shields required by the instance."""
        shields = []
        for name in instance.required_shields:
            shield = self.shields.get(name)
            if shield is None:
                logger.debug(f"{instance.name}: no metadata found for shield '{name}'")
                continue
            shields.append(shield)
        return shields

    def _effective_supported_features(self, instance: TestInstance) -> set[str]:
        """Return the platform features extended with the ones of the required shields."""
        effective = set(instance.platform.supported)
        for shield in self._get_required_shields(instance):
            for feature in shield.supported_features or []:
                effective.update(feature.split(":"))
        return effective

    @staticmethod
    def _board_targets(platform: Platform) -> set[str]:
        """Return the board targets a shield can list in supported_boards for a platform."""
        targets = {platform.name, *platform.aliases}
        # A board target listed without revision applies to all board revisions
        targets.update(re.sub(r"@[^/]+", "", target) for target in list(targets))
        return targets

    def _add_mounted_shields(self, dut) -> None:
        """Add the shields given with --mounted-shield to a DUT of the selected platform."""
        if not self.options.mounted_shield:
            return
        # --mounted-shield is only accepted with exactly one platform
        platform = self.get_platform(self.options.platform[0])
        if platform is not None and dut.platform == platform.name:
            # DUTs of the same hardware map entry share the list, do not modify it
            dut.shields = [*dut.shields, *self.options.mounted_shield]

    def _check_dut_shields(self, dut) -> None:
        """Warn about mounted shields that do not support the platform of the DUT."""
        if not dut.shields:
            return
        platform = self.get_platform(dut.platform)
        if platform is None:
            return
        targets = self._board_targets(platform)
        for name in dut.shields:
            shield = self.shields.get(name)
            if (
                shield is not None
                and shield.supported_boards
                and not targets.intersection(shield.supported_boards)
            ):
                logger.warning(
                    f"Shield '{name}' of DUT '{dut.id or dut.serial}' does not support "
                    f"platform '{dut.platform}'"
                )

    def _validate_required_shields(self, instance: TestInstance) -> None:
        """Filter the instance out if a required shield does not support its platform."""
        targets = self._board_targets(instance.platform)
        for shield in self._get_required_shields(instance):
            if shield.supported_boards and not targets.intersection(shield.supported_boards):
                instance.add_filter(
                    f"Shield '{shield.name}' does not support platform "
                    f"'{instance.platform.name}'",
                    Filters.PLATFORM
                )

    def apply_filters(self, **kwargs):

        platform_filter = self.options.platform
        platform_pattern = self.options.platform_pattern
        vendor_filter = self.options.vendor
        platform_expr_filter = self.options.platform_filter
        exclude_platform = self.options.exclude_platform
        testsuite_filter = self.run_individual_testsuite
        arch_filter = self.options.arch
        tag_filter = self.options.tag
        exclude_tag = self.options.exclude_tag
        all_filter = self.options.all
        runnable = (self.options.device_testing or self.options.filter == 'runnable')
        force_toolchain = self.options.force_toolchain
        force_platform = self.options.force_platform
        slow_only = self.options.enable_slow_only
        ignore_platform_key = self.options.ignore_platform_key
        emu_filter = self.options.emulation_only

        # Platform attribute filters (--vendor, --platform-filter) compose with
        # each other: a platform must match every attribute for which a filter
        # was given, and any one of the values given for that attribute.
        attr_filters = {
            attr: values for attr, values in (
                ('vendor', vendor_filter),
            ) if values
        }

        logger.debug("     platform filter: " + str(platform_filter))
        logger.debug("    platform_pattern: " + str(platform_pattern))
        logger.debug("       vendor filter: " + str(vendor_filter))
        logger.debug("platform_filter expr: " + str(platform_expr_filter))
        logger.debug("         arch_filter: " + str(arch_filter))
        logger.debug("          tag_filter: " + str(tag_filter))
        logger.debug("         exclude_tag: " + str(exclude_tag))

        default_platforms = False
        attribute_platforms = False
        emulation_platforms = False

        if all_filter:
            logger.info("Selecting all possible platforms per testsuite scenario")
            # When --all used, any --platform arguments ignored
            platform_filter = []
        elif (not platform_filter and not emu_filter and not attr_filters
                and not platform_expr_filter and not platform_pattern):
            logger.info("Selecting default platforms per testsuite scenario")
            default_platforms = True
        elif emu_filter:
            logger.info("Selecting emulation platforms per testsuite scenario")
            emulation_platforms = True
        elif attr_filters or platform_expr_filter:
            attribute_platforms = True

        _platforms = []
        if platform_filter:
            logger.debug(f"Checking platform filter: {platform_filter}")
            # find in aliases and rename
            platform_filter = self.verify_platforms_existence(platform_filter, "platform_filter")
            platforms = self._get_platforms_by_names(platform_filter)
        elif platform_pattern:
            platforms = list(
                filter(lambda p: any(re.match(pat, alias) for pat in platform_pattern \
                                    for alias in p.aliases), self.platforms)
            )
        elif emu_filter:
            platforms = list(
                filter(lambda p: bool(p.simulator_by_name(self.options.sim_name)), self.platforms)
            )
        elif attribute_platforms:
            try:
                platforms = list(
                    filter(
                        lambda p: self._platform_matches_filters(
                            p, attr_filters, platform_expr_filter
                        ),
                        self.platforms
                    )
                )
            except (SyntaxError, ValueError) as se:
                logger.error(f"Invalid --platform-filter expression: {se}")
                sys.exit(2)
            if attr_filters:
                logger.info(
                    "Selecting platforms by " + ", ".join(
                        f"{attr}: {','.join(values)}" for attr, values in attr_filters.items()
                    )
                )
            if platform_expr_filter:
                logger.info(
                    f"Selecting platforms by --platform-filter: {platform_expr_filter}"
                )
        elif arch_filter:
            platforms = list(filter(lambda p: p.arch in arch_filter, self.platforms))
        elif default_platforms:
            _platforms = list(filter(lambda p: p.name in self.default_platforms, self.platforms))
            platforms = []
            # default platforms that can't be run are dropped from the list of
            # the default platforms list. Default platforms should always be
            # runnable.
            for p in _platforms:
                sim = p.simulator_by_name(self.options.sim_name)
                if (not sim) or sim.is_runnable():
                    platforms.append(p)
        else:
            platforms = self.platforms

        # No option names platforms or a class of platforms: twister selects
        # them, the default platforms or, with --all, all of them. A test
        # configuration that replaces the default platforms, or that turns off
        # increased_platform_scope, names the platforms of a run as well.
        twister_selects_platforms = not (
            platform_filter or platform_pattern or platform_expr_filter or emu_filter
            or vendor_filter or arch_filter
        ) and self.test_config.increased_platform_scope and (
            all_filter or not self.test_config.override_default_platforms
        )

        # test configuration options
        test_config_options = self.test_config.options
        integration_mode_list = test_config_options.get('integration_mode', [])

        logger.info("Building initial testsuite list...")
        build_list_start = time.time()

        keyed_tests = {}
        for _, ts in self.testsuites.items():
            if ts.integration_platforms:
                _integration_platforms = self._get_platforms_by_names(ts.integration_platforms)
            else:
                _integration_platforms = []

            # A scenario that sets platform_scope replaces the platforms twister
            # would select on its own, and stands in for integration_platforms
            # when the scenario has none. Platforms requested on the command
            # line or set by the test configuration are not affected.
            scenario_scope = False
            integration_mode = bool(ts.integration_platforms) and any(
                ts.id.startswith(i) for i in integration_mode_list
            )

            if (ts.build_on_all and not platform_filter and not platform_pattern and
                self.test_config.increased_platform_scope):
                # if build_on_all is set, we build on all platforms
                platform_scope = self.platforms
            elif ts.integration_platforms and self.options.integration:
                # if integration is set, we build on integration platforms
                platform_scope = _integration_platforms
            elif ts.platform_scope and twister_selects_platforms and not integration_mode:
                scenario_scope = True
                platform_scope = list(dict.fromkeys(
                    self._get_platforms_by_names(ts.platform_scope) + _integration_platforms
                ))
            elif ts.integration_platforms and not platform_filter and not platform_pattern:
                # if integration platforms are set, we build on those and integration mode is set
                # for this test suite, we build on integration platforms
                if integration_mode:
                    platform_scope = _integration_platforms
                else:
                    # A platform in both lists must be visited once only, or
                    # platform_key filters it as already covered by itself.
                    platform_scope = list(dict.fromkeys(platforms + _integration_platforms))
            else:
                platform_scope = platforms

            integration = self.options.integration and ts.integration_platforms

            # If there isn't any overlap between the platform_allow list and the platform_scope
            # we set the scope to the platform_allow list
            if (
                ts.platform_allow
                and not platform_filter
                and not integration
                and self.test_config.increased_platform_scope
            ):
                a = set(platform_scope)
                allowed_platforms = self._get_platforms_by_names(ts.platform_allow)
                b = set(allowed_platforms)
                c = a.intersection(b)
                if not c:
                    platform_scope = allowed_platforms

            # Discover required snippet YAML files and load them once per testsuite
            found_snippets = None
            snippet_args = None
            missing_required_snippet = None

            if ts.required_snippets:
                snippet_args = {"snippets": ts.required_snippets}
                found_snippets = snippets.find_snippets_in_roots(
                    snippet_args,
                    [*self.env.snippet_roots, Path(ts.source_dir)]
                )
                for this_snippet in snippet_args["snippets"]:
                    if this_snippet not in found_snippets:
                        missing_required_snippet = this_snippet
                        break

            # Platforms with `twister: false` are listed only so test
            # references to them resolve; they are never assigned tests.
            platform_scope = [plat for plat in platform_scope if plat.twister]

            # list of instances per testsuite, aka configurations.
            instance_list = []
            # A platform may ask to build every test with more than one
            # toolchain, yielding one instance per (platform, toolchain) pair.
            platform_toolchains = [
                (p, tc) for p in platform_scope for tc in self.get_toolchains(ts, p)
            ]
            for plat, toolchain in platform_toolchains:
                if (plat.arch == "unit") != (ts.type == "unit"):
                    # Discard silently
                    continue

                instance = TestInstance(
                    ts, plat, toolchain, self.env.outdir, cmake_extra_args=self.options.extra_args
                )
                instance.run = instance.check_runnable(
                    self.options,
                    self.hwm
                )

                if not force_platform and self.check_platform(plat,exclude_platform):
                    instance.add_filter("Platform is excluded on command line.", Filters.CMD_LINE)

                if ts.modules and self.modules and not set(ts.modules).issubset(set(self.modules)):
                    instance.add_filter(
                        f"one or more required modules not available: {','.join(ts.modules)}",
                        Filters.MODULE
                    )

                if self.options.level:
                    tl = self.get_level(self.options.level)
                    if tl is None:
                        instance.add_filter(
                            f"Unknown test level '{self.options.level}'",
                            Filters.TESTPLAN
                        )
                    else:
                        planned_scenarios = tl.scenarios
                        if (
                            ts.id not in planned_scenarios
                            and not set(ts.levels).intersection(set(tl.levels))
                        ):
                            instance.add_filter("Not part of requested test plan", Filters.TESTPLAN)

                if (runnable or not ts.build) and not instance.run:
                    instance.add_filter(NOT_RUNNABLE_ON_DEVICE_REASON, Filters.CMD_LINE)

                if (
                    self.options.integration
                    and ts.integration_platforms
                    and plat.name not in ts.integration_platforms
                ):
                    instance.add_filter("Not part of integration platforms", Filters.TESTSUITE)

                if ts.skip:
                    instance.add_filter("Skip filter", Filters.SKIP)

                if tag_filter and not ts.tags.intersection(tag_filter):
                    instance.add_filter("Command line testsuite tag filter", Filters.CMD_LINE)

                if slow_only and not ts.slow:
                    instance.add_filter("Not a slow test", Filters.CMD_LINE)

                if exclude_tag and ts.tags.intersection(exclude_tag):
                    instance.add_filter("Command line testsuite exclude filter", Filters.CMD_LINE)

                if testsuite_filter:
                    normalized_f = [os.path.basename(_ts) for _ts in testsuite_filter]
                    if ts.id not in normalized_f:
                        instance.add_filter("Testsuite name filter", Filters.CMD_LINE)

                if arch_filter and plat.arch not in arch_filter:
                    instance.add_filter("Command line testsuite arch filter", Filters.CMD_LINE)

                if not force_platform:

                    if ts.arch_allow and plat.arch not in ts.arch_allow:
                        instance.add_filter("Not in testsuite arch allow list", Filters.TESTSUITE)

                    if ts.arch_exclude and plat.arch in ts.arch_exclude:
                        instance.add_filter("In testsuite arch exclude", Filters.TESTSUITE)

                    if ts.vendor_allow and plat.vendor not in ts.vendor_allow:
                        instance.add_filter(
                            "Not in testsuite vendor allow list",
                            Filters.TESTSUITE
                        )

                    if ts.vendor_exclude and plat.vendor in ts.vendor_exclude:
                        instance.add_filter("In testsuite vendor exclude", Filters.TESTSUITE)

                    if ts.platform_exclude and plat.name in ts.platform_exclude:
                        instance.add_filter("In testsuite platform exclude", Filters.TESTSUITE)

                if ts.toolchain_exclude and toolchain in ts.toolchain_exclude:
                    instance.add_filter("In testsuite toolchain exclude", Filters.TOOLCHAIN)

                if platform_filter and plat.name not in platform_filter:
                    instance.add_filter("Command line platform filter", Filters.CMD_LINE)

                if ts.platform_allow \
                        and plat.name not in ts.platform_allow \
                        and not (platform_filter and force_platform):
                    instance.add_filter("Not in testsuite platform allow list", Filters.TESTSUITE)

                if ts.platform_type and plat.type not in ts.platform_type:
                    instance.add_filter("Not in testsuite platform type list", Filters.TESTSUITE)

                if ts.toolchain_allow and toolchain not in ts.toolchain_allow:
                    instance.add_filter("Not in testsuite toolchain allow list", Filters.TOOLCHAIN)

                if not plat.env_satisfied:
                    instance.add_filter(
                        "Environment ({}) not satisfied".format(", ".join(plat.env)),
                        Filters.ENVIRONMENT
                    )
                if plat.type == 'native' and sys.platform != 'linux':
                    instance.add_filter("Native platform requires Linux", Filters.ENVIRONMENT)

                if not force_toolchain \
                        and toolchain and (toolchain not in plat.supported_toolchains) and \
                                        (toolchain.split('/')[0] not in plat.supported_toolchains):

                    instance.add_filter(
                        f"Not supported by the toolchain: {toolchain}",
                        Filters.PLATFORM
                    )

                if plat.ram < ts.min_ram:
                    instance.add_filter("Not enough RAM", Filters.PLATFORM)

                if ts.harness:
                    sim = plat.simulator_by_name(self.options.sim_name)
                    robot_targets = [
                        'renode',
                        'native',
                        'qemu'
                    ]
                    if ts.harness == 'robot' and not (sim and sim.name in robot_targets):
                        instance.add_filter(
                            "No robot support for the selected platform",
                            Filters.SKIP
                        )

                if not (platform_filter and force_platform):
                    self._validate_required_shields(instance)

                if ts.depends_on:
                    effective_supported = self._effective_supported_features(instance)
                    dep_intersection = ts.depends_on.intersection(effective_supported)
                    if dep_intersection != set(ts.depends_on):
                        instance.add_filter(
                            f"No hardware support for {set(ts.depends_on)-dep_intersection}",
                            Filters.PLATFORM
                        )

                if plat.flash < ts.min_flash:
                    instance.add_filter("Not enough FLASH", Filters.PLATFORM)

                if set(plat.ignore_tags) & ts.tags:
                    instance.add_filter(
                        "Excluded tags per platform (exclude_tags)",
                        Filters.PLATFORM
                    )

                if plat.only_tags and not set(plat.only_tags) & ts.tags:
                    instance.add_filter("Excluded tags per platform (only_tags)", Filters.PLATFORM)

                if ts.required_snippets:
                    if missing_required_snippet:
                        logger.error(
                            f"Can't find snippet '{missing_required_snippet}' for test '{ts.name}'"
                        )
                        instance.status = TwisterStatus.ERROR
                        instance.reason = f"Snippet {missing_required_snippet} not found"
                    else:
                        # Look for required snippets and check that they are applicable for these
                        # platforms/boards
                        for this_snippet in snippet_args['snippets']:
                            matched_snippet_board = False

                            # If the "appends" key is present with at least one entry then this
                            # snippet applies to all boards and further platform-specific checks
                            # are not required
                            if found_snippets[this_snippet].appends:
                                continue

                            for this_board in found_snippets[this_snippet].board2appends:
                                if this_board.startswith('/'):
                                    match = re.fullmatch(this_board[1:-1], plat.name)
                                    if match is not None:
                                        matched_snippet_board = True
                                        break
                                elif this_board == plat.name:
                                    matched_snippet_board = True
                                    break

                            if matched_snippet_board is False:
                                instance.add_filter("Snippet not supported", Filters.PLATFORM)
                                break

                if not ts.build:
                    self._apply_no_self_build_filters(instance)

                # handle quarantined tests
                self.handle_quarantined_tests(instance, plat)

                # platform_key is a list of unique platform attributes that form a unique key
                # a test will match against to determine if it should be scheduled to run.
                # A key containing a field name that the platform does not have
                # will filter the platform.
                #
                # A simple example is keying on arch and simulation
                # to run a test once per unique (arch, simulation) platform.
                if (
                    not ignore_platform_key
                    and hasattr(ts, 'platform_key')
                    and len(ts.platform_key) > 0
                ):
                    key_fields = sorted(set(ts.platform_key))
                    keys = [getattr(plat, key_field, None) for key_field in key_fields]
                    for key in keys:
                        if key is None or key == 'na':
                            instance.add_filter(
                                "Excluded platform missing key fields"
                                f" demanded by test {key_fields}",
                                Filters.PLATFORM
                            )
                            break
                    else:
                        test_keys = copy.deepcopy(keys)
                        test_keys.append(ts.name)
                        # The key deduplicates platforms, not toolchains: when a
                        # test is deliberately built with several toolchains, each
                        # of them is covered separately.
                        test_keys.append(toolchain)
                        test_keys = tuple(test_keys)
                        keyed_test = keyed_tests.get(test_keys)
                        if keyed_test is not None:
                            plat_key = {
                                key_field: getattr(
                                    keyed_test['plat'],
                                    key_field
                                ) for key_field in key_fields
                            }
                            instance.add_filter(
                                f"Already covered for key {key}"
                                f" by platform {keyed_test['plat'].name} having key {plat_key}",
                                Filters.PLATFORM_KEY
                            )
                        else:
                            # do not add a platform to keyed tests if previously
                            # filtered

                            if not instance.filters:
                                keyed_tests[test_keys] = {'plat': plat, 'ts': ts}

                # if nothing stopped us until now, it means this configuration
                # needs to be added.
                instance_list.append(instance)

            # no configurations, so jump to next testsuite
            if not instance_list:
                continue

            # if twister was launched with no platform options at all, we
            # take all default platforms
            if scenario_scope:
                self.add_instances(instance_list)
            elif default_platforms and not ts.build_on_all and not integration:
                if ts.platform_allow:
                    _default_p = set(self.default_platforms)
                    _platform_allow = set(ts.platform_allow)
                    _intersection = _default_p.intersection(_platform_allow)
                    if _intersection:
                        aa = list(
                            filter(
                                lambda _scenario: _scenario.platform.name in _intersection,
                                instance_list
                            )
                        )
                        self.add_instances(aa)
                    else:
                        self.add_instances(instance_list)
                else:
                    # add integration platforms to the list of default
                    # platforms, even if we are not in integration mode
                    _platforms = self.default_platforms + ts.integration_platforms
                    instances = list(
                        filter(lambda ts: ts.platform.name in _platforms, instance_list)
                    )
                    self.add_instances(instances)
            elif integration:
                instances = list(
                    filter(
                        lambda item:  item.platform.name in ts.integration_platforms,
                        instance_list
                    )
                )
                self.add_instances(instances)

            elif emulation_platforms:
                self.add_instances(instance_list)
                for instance in list(
                    filter(
                        lambda inst: not inst.platform.simulator_by_name(self.options.sim_name),
                        instance_list
                    )
                ):
                    instance.add_filter("Not an emulated platform", Filters.CMD_LINE)
            elif attribute_platforms:
                self.add_instances(instance_list)
                try:
                    for instance in instance_list:
                        if not self._platform_matches_filters(
                            instance.platform, attr_filters, platform_expr_filter
                        ):
                            instance.add_filter(
                                "Not matching --vendor/--platform-filter filters",
                                Filters.CMD_LINE
                            )
                except (SyntaxError, ValueError) as se:
                    logger.error(f"Invalid --platform-filter expression: {se}")
                    sys.exit(2)
            else:
                self.add_instances(instance_list)

        self.apply_changes_for_required_applications()

        for _, case in self.instances.items():
            # Do not create files for filtered instances
            if case.status == TwisterStatus.FILTER:
                continue
            # set run_id for each unfiltered instance
            case.setup_run_id()
            self._create_overlay(case)

        self._refresh_selected_platforms()

        filtered_and_skipped_instances = list(
            filter(
            lambda item: item.status in [TwisterStatus.FILTER, TwisterStatus.SKIP],
            self.instances.values()
            )
        )
        for inst in filtered_and_skipped_instances:
            change_skip_to_error_if_integration(self.options, inst)
            inst.add_missing_case_status(inst.status)

        build_list_duration = time.time() - build_list_start
        logger.info(f"Built testsuite list in {build_list_duration:.2f} seconds")

    def _apply_no_self_build_filters(self, instance: TestInstance) -> None:
        """Apply filters for testsuites with `build: false`."""
        if instance.platform.type == "qemu":
            logger.debug(f"{instance.testsuite.name}: `build: false` not supported on QEMU")
            instance.add_filter("build: false - not supported on QEMU", Filters.TESTSUITE)
        platform = instance.testsuite.required_applications[0].platform
        if platform and platform != instance.platform.name:
            logger.warning(f"{instance.testsuite.name}: with `build: false`, platform "
                           "of the first required application must match instance platform.")
            instance.add_filter("build: false - platform mismatch", Filters.TESTSUITE)

    def _should_instance_be_processed(self, instance: TestInstance) -> bool:
        """Check if instance will be added to processing queue by runner."""
        # Based on add_tasks_to_queue from runner.py,
        # removed FILTER status to process HW with build_only
        do_not_process = [
            TwisterStatus.PASS,
            TwisterStatus.SKIP,
            TwisterStatus.NOTRUN
        ]
        if not self.options.retry_build_errors:
            do_not_process.append(TwisterStatus.ERROR)

        return instance.status not in do_not_process

    def report_plan_stats(self) -> None:
        """Log how many configurations the runner would build and run."""
        statuses = collections.Counter(i.status for i in self.instances.values())
        logger.info(
            f"{len(self.testsuites)} test scenarios ({len(self.instances)} configurations)"
            f" selected, {statuses[TwisterStatus.FILTER]} configurations filtered,"
            f" {statuses[TwisterStatus.SKIP]} skipped, {statuses[TwisterStatus.ERROR]} errored."
        )

        built = run = built_only = cases = runtime_filter = 0
        platforms = set()
        for instance in self.instances.values():
            if (
                instance.status == TwisterStatus.FILTER
                or not self._should_instance_be_processed(instance)
            ):
                continue

            will_run = instance.run and not (self.options.build_only or self.options.cmake_only)
            if will_run:
                # The runner also needs a usable handler, e.g. an installed simulator.
                instance.setup_handler(self.env)
                will_run = instance.handler.ready
            will_build = instance.testsuite.build and not (self.options.test_only and instance.run)
            if not (will_build or will_run):
                continue

            platforms.add(instance.platform.name)
            if will_run:
                run += 1
                cases += len(instance.testcases)
            if will_build:
                built += 1
                built_only += not will_run
                runtime_filter += bool(instance.testsuite.filter)

        if self.options.cmake_only:
            logger.info(
                f"{built} test configurations would be configured (CMake only)"
                f" on {len(platforms)} platforms."
            )
        else:
            logger.info(
                f"{built} test configurations would be built ({built_only} only built) and"
                f" {run} run ({cases} test cases) on {len(platforms)} platforms."
            )
        if runtime_filter:
            logger.info(
                f"{runtime_filter} of these configurations have a filter expression evaluated"
                " at build time and may still be filtered."
            )

    def _find_required_instance(
            self, required_app: RequiredApplication, instance: TestInstance
    ) -> TestInstance | None:
        req_platform = required_app.platform or instance.platform.name
        for inst in self.instances.values():
            if required_app.application == inst.testsuite.id and req_platform == inst.platform.name:
                if self._should_instance_be_processed(inst):
                    return inst
                break
        return None

    def _find_required_application_in_outdir(
            self, required_app: RequiredApplication, instance: TestInstance
    ) -> str | None:
        """Check if required application exists in build directory."""
        if not (
            self.options.no_clean
            or self.options.only_failed
            or self.options.test_only
            or self.options.report_summary
        ):
            return None

        if platform := required_app.platform:
            platform = self.get_platform(platform)
        else:
            platform = instance.platform
        pattern = f"{self.options.outdir}/{platform.normalized_name}/**/{required_app.application}"
        build_dirs = glob.glob(pattern.replace(os.sep, "/"), recursive=True)
        if not build_dirs:
            return None
        if not os.path.exists(os.path.join(build_dirs[0], "zephyr")):
            # application was only pre-built
            return None
        logger.debug(f"Found existing build directory for required app: {build_dirs[0]}")
        return build_dirs[0]

    def apply_changes_for_required_applications(self) -> None:
        # check if required applications are in scope
        for instance in self.instances.values():
            if not instance.testsuite.required_applications:
                continue
            if instance.status == TwisterStatus.FILTER:
                # do not proceed if the test is already filtered
                continue

            if self.options.subset:
                instance.add_filter(
                    "Required applications are not supported with --subsets",
                    Filters.CMD_LINE
                )
                continue

            if self.options.runtime_artifact_cleanup:
                instance.add_filter(
                    "Required applications are not supported with --runtime-artifact-cleanup",
                    Filters.CMD_LINE
                )
                continue

            for required_app in instance.testsuite.required_applications:
                req_instance = self._find_required_instance(required_app, instance)
                if not req_instance:
                    # check if required application exists in build directory
                    if req_build_dir := self._find_required_application_in_outdir(
                        required_app,
                        instance
                    ):
                        # keep path to required build directory to use it in harness module
                        instance.required_build_dirs.append(req_build_dir)
                        continue

                    instance.add_filter(f"Missing required application {required_app.application}",
                                        Filters.TESTSUITE)
                    logger.debug(
                        f"{instance.name}: Required application '{required_app.application}' was"
                        " not found. Please verify if required test is provided with"
                        " --testsuite-root or build all required applications and rerun twister"
                        " with --no-cleanup option."
                    )
                    break

                if req_instance.status == TwisterStatus.FILTER:
                    # check if required application is filtered because is not runnable
                    if (
                        self.options.device_testing
                        and not req_instance.run
                        and len(req_instance.filters) == 1
                        and req_instance.reason == NOT_RUNNABLE_ON_DEVICE_REASON
                    ):
                        # clear status flag to build required application
                        self.instances[req_instance.name].status = TwisterStatus.NONE
                    else:
                        instance.add_filter(f"Required app {req_instance.name} is filtered",
                                            Filters.TESTSUITE)
                        logger.debug(f"{instance.name}: Required application '{req_instance.name}'"
                                     " is filtered")
                        break

                # keep dependencies to use it in the runner module to synchronize
                # building of applications
                instance.required_applications.append(req_instance.name)
                instance.required_build_dirs.append(req_instance.build_dir)

    def add_instances(self, instance_list):
        for instance in instance_list:
            self.instances[instance.name] = instance


    def get_testsuite(self, identifier):
        results = []
        for _, ts in self.testsuites.items():
            if ts.id == identifier:
                results.append(ts)
        return results

    def get_testcase(self, identifier):
        results = []
        for _, ts in self.testsuites.items():
            for case in ts.testcases:
                if case.name == identifier:
                    results.append(ts)
        return results

    def verify_platforms_existence(self, platform_names_to_verify, log_info=""):
        """
        Verify if platform name (passed by --platform option, or in yaml file
        as platform_allow or integration_platforms options) is correct. If not -
        log and raise error.
        """
        _platforms = []
        for platform in platform_names_to_verify:
            if platform in self.platform_names:
                p = self.get_platform(platform)
                if p:
                    _platforms.append(p.name)
            elif (p := self.get_platform(platform)):
                _platforms.append(p.name)
            else:
                logger.error(f"{log_info} - unrecognized platform - {platform}")
                sys.exit(2)
        return _platforms

    def create_build_dir_links(self):
        """
        Iterate through all no-skipped instances in suite and create links
        for each one build directories. Those links will be passed in the next
        steps to the CMake command.
        """

        links_dir_name = "twister_links"  # folder for all links
        links_dir_path = os.path.join(self.env.outdir, links_dir_name)
        if not os.path.exists(links_dir_path):
            os.mkdir(links_dir_path)

        for instance in self.instances.values():
            if instance.status != TwisterStatus.SKIP:
                self._create_build_dir_link(links_dir_path, instance)

    def _create_build_dir_link(self, links_dir_path, instance):
        """
        Create build directory with original "long" path. Next take shorter
        path and link them with original path - create link. At the end
        replace build_dir to created link. This link will be passed to CMake
        command. This action helps to limit path length which can be
        significant during building by CMake on Windows OS.
        """

        os.makedirs(instance.build_dir, exist_ok=True)

        link_name = f"test_{self.link_dir_counter}"
        link_path = os.path.join(links_dir_path, link_name)

        if os.name == "nt":  # if OS is Windows
            command = ["mklink", "/J", f"{link_path}", os.path.normpath(instance.build_dir)]
            subprocess.call(command, shell=True)
        else:  # for Linux and MAC OS
            os.symlink(instance.build_dir, link_path)

        # Here original build directory is replaced with symbolic link. It will
        # be passed to CMake command
        instance.build_dir = link_path

        self.link_dir_counter += 1


def change_skip_to_error_if_integration(options, instance):
    ''' All skips on integration_platforms are treated as errors.'''
    if instance.platform.name in instance.testsuite.integration_platforms:
        # Do not treat this as error if filter type is among ignore_filters
        filters = {t['type'] for t in instance.filters}
        ignore_filters ={Filters.CMD_LINE, Filters.SKIP, Filters.PLATFORM_KEY,
                         Filters.TOOLCHAIN, Filters.MODULE, Filters.TESTPLAN,
                         Filters.ENVIRONMENT}
        if filters.intersection(ignore_filters):
            return
        if "quarantine" in instance.reason.lower():
            return
        instance.status = TwisterStatus.ERROR
        instance.reason += " but is one of the integration platforms"
        logger.debug(
            f"Changing status of {instance.name} to ERROR because it is an integration platform"
        )
