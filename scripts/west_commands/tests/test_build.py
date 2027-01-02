# Copyright (c) 2018 Nordic Semiconductor ASA
#
# SPDX-License-Identifier: Apache-2.0

from argparse import Namespace

from build import Build, SYSBUILD_PROJ_DIR
from build_helpers import DEFAULT_BUILD_DIR
from pathlib import Path
import argparse
import os
import pytest

from conftest import _FakeConfig

TEST_CASES = [
    {'r': [],
     's': None, 'c': []},
    {'r': ['source_dir'],
     's': 'source_dir', 'c': []},
    {'r': ['source_dir', '--'],
     's': 'source_dir', 'c': []},
    {'r': ['source_dir', '--', 'cmake_opt'],
     's': 'source_dir', 'c': ['cmake_opt']},
    {'r': ['source_dir', '--', 'cmake_opt', 'cmake_opt2'],
     's': 'source_dir', 'c': ['cmake_opt', 'cmake_opt2']},
    {'r': ['thing_one', 'thing_two'],
     's': 'thing_one', 'c': ['thing_two']},
    {'r': ['thing_one', 'thing_two', 'thing_three'],
     's': 'thing_one', 'c': ['thing_two', 'thing_three']},
    {'r': ['--'],
     's': None, 'c': []},
    {'r': ['--', '--'],
     's': None, 'c': ['--']},
    {'r': ['--', 'cmake_opt'],
     's': None, 'c': ['cmake_opt']},
    {'r': ['--', 'cmake_opt', 'cmake_opt2'],
     's': None, 'c': ['cmake_opt', 'cmake_opt2']},
    {'r': ['--', 'cmake_opt', 'cmake_opt2', '--'],
     's': None, 'c': ['cmake_opt', 'cmake_opt2', '--']},
    {'r': ['--', 'cmake_opt', 'cmake_opt2', '--', 'tool_opt'],
     's': None, 'c': ['cmake_opt', 'cmake_opt2', '--', 'tool_opt']},
    {'r': ['--', 'cmake_opt', 'cmake_opt2', '--', 'tool_opt', 'tool_opt2'],
     's': None, 'c': ['cmake_opt', 'cmake_opt2', '--', 'tool_opt',
                      'tool_opt2']},
    {'r': ['--', 'cmake_opt', 'cmake_opt2', '--', 'tool_opt', 'tool_opt2',
           '--'],
     's': None, 'c': ['cmake_opt', 'cmake_opt2', '--', 'tool_opt', 'tool_opt2',
                      '--']},
    ]

ARGS = Namespace(board=None, build_dir=None, cmake=False, command='build',
                 force=False, help=None, target=None, verbose=3, version=False,
                 zephyr_base=None)

@pytest.mark.parametrize('test_case', TEST_CASES)
def test_parse_remainder(test_case):
    b = Build()

    b.args = Namespace()
    b._parse_remainder(test_case['r'])
    assert b.args.source_dir == test_case['s']
    assert b.args.cmake_opts == test_case['c']


TEST_CASES_CMAKE_ARGS = [
    # check that given args (a) lead to expected cmake arguments (e) in correct order
    # cmake_opts
    {'a': ['--cmake-opt=-Da=1', '--cmake-opt=-Db=2'],
     'e': ['-Da=1', '-Db=2']},
    {'a': ['--cmake-opt=-Da=1', '--', '-Db=2'],
     'e': ['-Da=1', '-Db=2']},
    # build_dir
    {'a': ['-d', 'test_dir'],
     'e': ['-Btest_dir']},
    {'a': ['--build-dir=test_dir'],
     'e': ['-Btest_dir']},
    # source_dir
    {'a': ['-s', 'test_dir'],
     'e': ['-Stest_dir']},
    {'a': ['--source-dir=test_dir'],
     'e': ['-Stest_dir']},
    # snippets
    {'a': ['-S', 'first', '-Ssecond', '-S=third', '--snippet=fourth', '--snippet', 'fifth'],
     'e': ['-DSNIPPET=first;second;third;fourth;fifth']},
    {'a': ['--cmake-opt=-DSNIPPET=cmake_opt', '-S=arg'],
     'e': ['-DSNIPPET=cmake_opt', '-DSNIPPET=arg']},
    # shields
    {'a': ['--shield', 'first', '--shield=second'],
     'e': ['-DSHIELD=first;second']},
    {'a': ['--cmake-opt=-DSHIELD=cmake_opt', '--shield=arg'],
     'e': ['-DSHIELD=cmake_opt', '-DSHIELD=arg']},
    # extra_conf_files
    {'a': ['--extra-conf', 'first', '--extra-conf=second'],
     'e': ['-DEXTRA_CONF_FILE=first;second']},
    {'a': ['--cmake-opt=-DEXTRA_CONF_FILE=cmake', '--extra-conf=arg'],
     'e': ['-DEXTRA_CONF_FILE=cmake', '-DEXTRA_CONF_FILE=arg']},
    # extra_dtc_overlay_files
    {'a': ['--extra-dtc-overlay', 'first', '--extra-dtc-overlay=second'],
     'e': ['-DEXTRA_DTC_OVERLAY_FILE=first;second']},
    {'a': ['--cmake-opt=-DEXTRA_DTC_OVERLAY_FILE=cmake', '--extra-dtc-overlay=arg'],
     'e': ['-DEXTRA_DTC_OVERLAY_FILE=cmake', '-DEXTRA_DTC_OVERLAY_FILE=arg']},
    # sysbuild
    {'a': ['--sysbuild'],
     'e': [f'-S{SYSBUILD_PROJ_DIR}']},
    {'a': ['--no-sysbuild', '--source-dir=test_dir'],
     'e': ['-Stest_dir']},
    # combination of multiple arguments (in correct order)
    {'a': [
            '--cmake-opt=-Dx',
            '--build-dir=x',
            '--source-dir=x',
            '--snippet=x',
            '--shield=x',
            '--extra-conf=x',
            '--extra-dtc-overlay=x',
            '--',
            '-Dy',
            '-Dz',
          ],
     'e': [
            '-Bx',
            '-Dx',
            '-Dy',
            '-Dz',
            '-DSNIPPET=x',
            '-DSHIELD=x',
            '-DEXTRA_CONF_FILE=x',
            '-DEXTRA_DTC_OVERLAY_FILE=x',
            '-Sx',
          ]},
]

@pytest.mark.parametrize('test_case', TEST_CASES_CMAKE_ARGS)
def test_cmake_args(monkeypatch, test_case):
    """
    Test that 'west build' arguments are correctly forwarded to CMake.
    """
    args = test_case['a']
    expected = test_case['e']

    b = Build()
    b.config = _FakeConfig()

    # --- Setup argument parser ---
    parser = argparse.ArgumentParser(allow_abbrev=False)
    subparser = parser.add_subparsers()
    command_parser = b.do_add_parser(subparser)

    # Parse known args
    b.args, remainder = command_parser.parse_known_args(args)

    # Set some class variables for the test
    b.run_cmake = True
    b.source_dir = b.args.source_dir
    b.build_dir = b.args.build_dir

    # Parse remainder
    b._parse_remainder(remainder)

    # --- Monkeypatch run_cmake ---
    def run_cmake_mock(final_cmake_args, dry_run, env):
        """
        Check that all expected arguments occur in correct order.
        """
        previous_position = -1
        for arg in expected:
            assert arg in final_cmake_args, f"{arg} not found in {final_cmake_args}"
            current_position = final_cmake_args.index(arg)
            assert current_position > previous_position, (
                f"{arg} is out of order in {final_cmake_args}"
            )
            previous_position = current_position

    monkeypatch.setattr('build.run_cmake', run_cmake_mock)
    monkeypatch.setattr('build.west_topdir', lambda start=None, fall_back=True: '/west/topdir')
    monkeypatch.setattr(b, '_banner', lambda _: True)

    # --- Trigger CMake run ---
    b._run_cmake(board='any', origin=None)


@pytest.mark.parametrize(
    'board, expected',
    [
        (
            'native_sim//64',
            ['-DCONFIG_SHELL_PROMPT_UART="a:b"', '-DSNIPPET=example', '-DCONFIG_LOG=y'],
        ),
        ('qemu_cortex_m3', ['-DCONFIG_DEBUG=y', '-DDTC_OVERLAY_FILE=arm.overlay']),
        ('external_board', ['-DEXTRA_CONF_FILE=external.conf']),
    ],
)
def test_test_item_conditional_options(tmp_path, board, expected):
    (tmp_path / 'tests.yaml').write_text(
        'common:\n'
        '  extra_args:\n'
        '    - arch:posix:SNIPPET=example\n'
        '    - arch:posix:CONFIG_SHELL_PROMPT_UART="a:b"\n'
        '    - platform:qemu_cortex_m3/ti_lm3s6965:DTC_OVERLAY_FILE="arm.overlay"\n'
        '    - platform:external_board:EXTRA_CONF_FILE=external.conf\n'
        '    - simulation:qemu:CONFIG_DEBUG=y\n'
        'tests:\n'
        '  sample.test:\n'
        '    extra_configs:\n'
        '      - arch:posix:CONFIG_LOG=y\n'
        '      - CONFIG_PRINTK=y\n'
    )
    build = Build()
    build.config = _FakeConfig()
    build.manifest = Namespace(get_projects=lambda _: [], abspath=None)
    build.args = Namespace(source_dir=str(tmp_path), cmake_opts=[], test_item='sample.test')

    build._resolve_test_item(board)

    assert build.args.cmake_opts == [*expected, '-DCONFIG_PRINTK=y']


def test_test_item_updates_source_dir(tmp_path, monkeypatch):
    """Test: _resolve_test_item sets source_dir from test path, not CWD."""
    sample_dir = tmp_path / 'samples' / 'app'
    sample_dir.mkdir(parents=True)

    sample_yaml = sample_dir / 'sample.yaml'
    sample_yaml.write_text(
        'sample:\n'
        '  name: test\n'
        'tests:\n'
        '  sample.test:\n'
        '    sysbuild: true\n'
        '    build_only: true\n'
        '    platform_allow: native_sim\n'
    )

    b = Build()
    b.config = _FakeConfig()

    parser = argparse.ArgumentParser(allow_abbrev=False)
    subparser = parser.add_subparsers()
    command_parser = b.do_add_parser(subparser)

    test_item = str(sample_dir / 'sample.test')
    b.args, remainder = command_parser.parse_known_args(
        ['-b', 'native_sim', '-T', test_item]
    )
    b._parse_remainder(remainder)

    b.source_dir = os.getcwd()
    b.args.cmake_opts = getattr(b.args, 'cmake_opts', [])

    b._resolve_test_item('native_sim')

    assert Path(b.source_dir) == sample_dir
    assert b.args.sysbuild is True

    captured_env = {}

    def run_cmake_mock(final_cmake_args, dry_run, env):
        captured_env.update(env or {})

    monkeypatch.setattr('build.run_cmake', run_cmake_mock)
    monkeypatch.setattr('build.west_topdir', lambda start=None, fall_back=True: str(tmp_path))
    monkeypatch.setattr(b, '_banner', lambda _: True)
    b.run_cmake = True
    b.build_dir = str(tmp_path / 'build')

    b._run_cmake(board='native_sim', origin=None)
    assert captured_env.get('APP_DIR') == Path(str(sample_dir)).as_posix()


cwd = Path(os.getcwd())

DEFAULT_ARGS = Namespace(
    build_dir=None,
    board='native_sim',
    source_dir=os.path.join("any", "project", "app")
)

BUILD_DIR_FMT_VALID = [
    # dir_fmt, expected
    ('resolvable-{board}', cwd / f'resolvable-{DEFAULT_ARGS.board}'),
    ('my-dir-fmt-build-folder', cwd / 'my-dir-fmt-build-folder'),
]

BUILD_DIR_FMT_INVALID = [
    'unresolvable-because-of-unknown-{board}',
    '{invalid}'
]


def mock_dir_fmt_config(monkeypatch, b, dir_fmt):
    b.config = _FakeConfig({'build.dir-fmt': dir_fmt})

def mock_is_zephyr_build(monkeypatch, func):
    monkeypatch.setattr("build_helpers.is_zephyr_build", func)


@pytest.fixture
def build_instance(monkeypatch):
    """Create a Build instance with default args and patched helpers."""
    b = Build()
    b.args = DEFAULT_ARGS
    b.config_board = None
    b.config = _FakeConfig()

    # mock os.makedirs to avoid filesystem operations during test
    monkeypatch.setattr("os.makedirs", lambda *a, **kw: None)
    # mock is_zephyr_build to always return False
    monkeypatch.setattr("build_helpers.is_zephyr_build", lambda path: False)
    # mock os.environ to make tests independent from environment variables
    monkeypatch.setattr("os.environ", {})

    return b

def test_build_dir_fallback(monkeypatch, build_instance):
    """Test: Fallback to DEFAULT_BUILD_DIR if no build dirs exist"""
    b = build_instance
    b._setup_build_dir()
    assert Path(b.build_dir) == cwd / DEFAULT_BUILD_DIR


@pytest.mark.parametrize('test_case', BUILD_DIR_FMT_VALID)
def test_build_dir_fmt_is_used(monkeypatch, build_instance, test_case):
    """Test: build.dir-fmt is used if it is resolvable (no matter if it exists)"""
    dir_fmt, expected = test_case
    b = build_instance

    # mock the config
    mock_dir_fmt_config(monkeypatch, b, dir_fmt)

    b._setup_build_dir()
    assert Path(b.build_dir) == expected


@pytest.mark.parametrize('dir_fmt', BUILD_DIR_FMT_INVALID)
def test_build_dir_fmt_is_not_resolvable(monkeypatch, build_instance, dir_fmt):
    """Test: Fallback to DEFAULT_BUILD_DIR if build.dir-fmt is not resolvable."""
    b = build_instance
    b.args.board = None

    # mock the config
    mock_dir_fmt_config(monkeypatch, b, dir_fmt)

    b._setup_build_dir()
    assert Path(b.build_dir) == cwd / DEFAULT_BUILD_DIR


def test_dir_fmt_preferred_over_others(monkeypatch, build_instance):
    """Test: build.dir-fmt is preferred over cwd and DEFAULT_BUILD_DIR (if all exist)"""
    b = build_instance
    dir_fmt = "my-dir-fmt-build-folder"

    # mock the config and is_zephyr_build
    mock_dir_fmt_config(monkeypatch, b, dir_fmt)
    mock_is_zephyr_build(monkeypatch,
        lambda path: path in [dir_fmt, cwd, DEFAULT_BUILD_DIR])

    b._setup_build_dir()
    assert Path(b.build_dir) == cwd / dir_fmt

def test_non_existent_dir_fmt_preferred_over_others(monkeypatch, build_instance):
    """Test: build.dir-fmt is preferred over cwd and DEFAULT_BUILD_DIR (if it not exists)"""
    b = build_instance
    dir_fmt = "my-dir-fmt-build-folder"

    # mock the config and is_zephyr_build
    mock_dir_fmt_config(monkeypatch, b, dir_fmt)
    mock_is_zephyr_build(monkeypatch,
        lambda path: path in [cwd, DEFAULT_BUILD_DIR])

    b._setup_build_dir()
    assert Path(b.build_dir) == cwd / dir_fmt


def test_cwd_preferred_over_default_build_dir(monkeypatch, build_instance):
    """Test: cwd is preferred over DEFAULT_BUILD_DIR (if both exist)"""
    b = build_instance

    # mock is_zephyr_build
    mock_is_zephyr_build(monkeypatch,
        lambda path: path in [str(cwd), DEFAULT_BUILD_DIR])

    b._setup_build_dir()
    assert Path(b.build_dir) == cwd

@pytest.mark.parametrize('dir_fmt', BUILD_DIR_FMT_INVALID)
def test_cwd_preferred_over_non_resolvable_dir_fmt(monkeypatch, build_instance, dir_fmt):
    """Test: cwd is preferred over dir-fmt, if dir-fmt is not resolvable"""
    b = build_instance

    # mock the config and is_zephyr_build
    mock_dir_fmt_config(monkeypatch, b, dir_fmt)
    mock_is_zephyr_build(monkeypatch,
        lambda path: path in [str(cwd)])

    b._setup_build_dir()
    assert Path(b.build_dir) == cwd

@pytest.mark.parametrize('test_case', BUILD_DIR_FMT_VALID)
def test_cwd_preferred_over_non_existent_dir_fmt(monkeypatch, build_instance, test_case):
    """Test: cwd is preferred over build.dir-fmt if cwd is a build directory and dir_fmt not"""
    dir_fmt, _ = test_case
    b = build_instance

    # mock the config and is_zephyr_build
    mock_dir_fmt_config(monkeypatch, b, dir_fmt)
    mock_is_zephyr_build(monkeypatch,
        lambda path: path in [str(cwd)])

    b._setup_build_dir()
    assert Path(b.build_dir) == cwd
