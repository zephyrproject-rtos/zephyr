#!/usr/bin/env python3
# Copyright (c) 2023 Intel Corporation
#
# SPDX-License-Identifier: Apache-2.0

'''
This test file contains tests for platform.py module of twister
'''
from contextlib import nullcontext
from unittest import mock

import list_hardware
import pytest
from jsonschema.exceptions import ValidationError
from twisterlib.platform import Platform, Simulator, generate_platforms, split_board_revision

TESTDATA_1 = [
    (
"""\
identifier: dummy empty
arch: arc
""",
        {
            'name': 'dummy empty',
            'arch': 'arc',
            'twister': True,
            'ram': 128,
            'timeout_multiplier': 1.0,
            'ignore_tags': [],
            'only_tags': [],
            'default': False,
            'binaries': [],
            'flash': 512,
            'supported': set(),
            'vendor': '',
            'tier': -1,
            'type': 'na',
            'simulators': [],
            'supported_toolchains': [],
            'env': [],
            'env_satisfied': True
        },
        '<dummy empty on arc>'
    ),
    (
"""\
identifier: dummy full
arch: riscv
twister: true
ram: 1024
testing:
  timeout_multiplier: 2.0
  ignore_tags:
    - tag1
    - tag2
  only_tags:
    - tag3
  default: true
  binaries:
    - dummy.exe
    - dummy.bin
flash: 4096
supported:
  - ble
  - netif:openthread
  - gpio
vendor: vendor1
tier: 1
type: unit
simulation:
- name: nsim
  exec: nsimdrv
toolchain:
  - zephyr
  - llvm
env:
  - dummynonexistentvar
""",
        {
            'name': 'dummy full',
            'arch': 'riscv',
            'twister': True,
            'ram': 1024,
            'timeout_multiplier': 2.0,
            'ignore_tags': ['tag1', 'tag2'],
            'only_tags': ['tag3'],
            'default': True,
            'binaries': ['dummy.exe', 'dummy.bin'],
            'flash': 4096,
            'supported': set(['ble', 'netif', 'openthread', 'gpio']),
            'vendor': 'vendor1',
            'tier': 1,
            'type': 'unit',
            'simulators': [Simulator({'name': 'nsim', 'exec': 'nsimdrv'})],
            'supported_toolchains': ['zephyr', 'llvm', 'cross-compile'],
            'env': ['dummynonexistentvar'],
            'env_satisfied': False
        },
        '<dummy full on riscv>'
    ),
]

# This test is disabled because the Platform loading was changed significantly.
# The test should be updated to reflect the new implementation.

@pytest.mark.parametrize(
    'platform_text, expected_data, expected_repr',
    TESTDATA_1,
    ids=['almost empty specification', 'full specification']
)
def xtest_platform_load(platform_text, expected_data, expected_repr):
    platform = Platform()

    with mock.patch('builtins.open', mock.mock_open(read_data=platform_text)):
        platform.load('dummy.yaml')

    for k, v in expected_data.items():
        if not hasattr(platform, k):
            assert False, f'No key {k} in platform {platform}'
        att = getattr(platform, k)
        if isinstance(v, list) and not isinstance(att, list):
            assert False, f'Value mismatch in key {k} in platform {platform}'
        if isinstance(v, list):
            assert sorted(att) == sorted(v)
        else:
            assert att == v

    assert platform.__repr__() == expected_repr


TESTDATA_2 = [
    (
        ['m0'],
        None,
        None,
        {
            'p1e1/s1', 'p1e2/s1', 'p2/s1', 'p3@A/s2/c1', 'p3@B/s2/c1',
        },
    ),
    (
        ['m0', 'm1'],
        None,
        None,
        {
            'p1e1/s1', 'p1e2/s1', 'p2/s1', 'p3@A/s2/c1', 'p3@B/s2/c1',
            'p1e1/s1/v1', 'p1e1/s1/v2', 'p1e2/s1/v1', 'p2/s1/v1',
        },
    ),
    (
        ['m0', 'm1', 'm2'],
        None,
        None,
        {
            'p1e1/s1', 'p1e2/s1', 'p2/s1', 'p3@A/s2/c1', 'p3@B/s2/c1',
            'p1e1/s1/v1', 'p1e1/s1/v2', 'p1e2/s1/v1', 'p2/s1/v1',
            'p3@A/s2/c2', 'p3@B/s2/c2', 'p4/s1',
        },
    ),
    (
        ['m0', 'm3'],
        Exception,
        "Duplicate platform identifier p1e1/s1 found",
        None,
    ),
    (
        ['m0', 'm1', 'm4'],
        Exception,
        "Duplicate platform identifier p1e2/s1/v1 found",
        None,
    ),
    (
        ['m0', 'm5'],
        ValidationError, # Unknown message as this is raised externally
        None,
        None,
    ),
    (
        ['m0', 'm6'],
        None,
        None,
        {
            'p1e1/s1', 'p1e2/s1', 'p2/s1', 'p3@A/s2/c1', 'p3@B/s2/c1',
            'p1e2/s1/v2',
        },
    ),
    (
        ['m0', 'm7'],
        None,
        None,
        {
            'p1e1/s1', 'p1e2/s1', 'p2/s1', 'p3@A/s2/c1', 'p3@B/s2/c1',
            'p3@A/s2/c1/v1', 'p3@B/s2/c1/v1',
        },
    ),
    (
        ['m0', 'm8'],
        Exception,
        "Duplicate platform identifier p5/s1 found",
        None,
    ),
    (
        ['m0', 'm9'],
        Exception,
        "Duplicate platform identifier p6@A/s2/c1/v1 found",
        None,
    ),
]

@pytest.mark.parametrize(
    'roots, expected_exception, expected_exception_msg, expected_platform_names',
    TESTDATA_2,
    ids=[
        'default board root',
        '1 extra board root',
        '2 extra board roots',
        '1 extra board root, duplicate platform',
        '2 extra board roots, duplicate platform',
        '1 extra board root, malformed yaml',
        '1 extra board root, legacy variant of a twister.yaml-based board',
        '1 extra board root, legacy variant of a revisioned board',
        '1 extra board root, duplicate legacy platform files',
        '1 extra board root, cross-directory collision on a revisioned board',
    ]
)
def test_generate_platforms(
    tmp_path,
    roots,
    expected_exception,
    expected_exception_msg,
    expected_platform_names,
):
    tmp_files = {
        'm0/boards/zephyr/p1/board.yml': """\
boards:
  - name: p1e1
    full_name: p1e1
    vendor: zephyr
    socs:
      - name: s1
  - name: p1e2
    full_name: p1e2
    vendor: zephyr
    socs:
      - name: s1
""",
        'm0/boards/zephyr/p1/twister.yaml': """\
type: native
arch: x86
variants:
  p1e1:
    twister: False
  p1e2:
    sysbuild: True
""",
        'm0/boards/zephyr/p2/board.yml': """\
boards:
  - name: p2
    full_name: p2
    vendor: zephyr
    socs:
      - name: s1
""",
        'm0/boards/zephyr/p2/p2.yaml': """\
identifier: p2/s1
type: sim
arch: x86
vendor: vendor2
testing:
  default: True
""",
        'm0/boards/arm/p3/board.yml': """\
board:
  name: p3
  full_name: p3
  vendor: arm
  revision:
    format: letter
    default: "A"
    revisions:
      - name: "A"
      - name: "B"
  socs:
    - name: s2
""",
        'm0/boards/arm/p3/twister.yaml': """\
type: unit
arch: arm
vendor: vendor3
sysbuild: True
variants:
  p3/s2/c1:
    testing:
      timeout_multiplier: 2.71828
  p3@B/s2/c1:
    testing:
      timeout_multiplier: 3.14159
""",
        'm0/soc/zephyr/soc.yml': """\
family:
  - name: zephyr
    series:
      - name: zephyr_testing
        socs:
          - name: s1
          - name: s2
            cpuclusters:
              - name: c1
""",
        'm1/boards/zephyr/p1e1/board.yml': """\
board:
  extend: p1e1
  variants:
    - name: v1
      qualifier: s1
    - name: v2
      qualifier: s1
""",
        'm1/boards/zephyr/p1e1/twister.yaml': """\
variants:
  p1e1/s1/v1:
    testing:
      default: True
""",
        'm1/boards/zephyr/p1e2/board.yml': """\
board:
  extend: p1e2
  variants:
    - name: v1
      qualifier: s1
""",
        'm1/boards/zephyr/p2/board.yml': """\
board:
  extend: p2
  variants:
    - name: v1
      qualifier: s1
""",
        'm1/boards/zephyr/p2/p2_s1_v1.yaml': """\
identifier: p2/s1/v1
""",
        'm2/boards/misc/board.yml': """\
boards:
  - extend: p3
  - name: p4
    full_name: p4
    vendor: misc
    socs:
      - name: s1
""",
        'm2/boards/misc/twister.yaml': """\
type: qemu
arch: riscv
vendor: vendor4
simulation:
  - name: qemu
variants:
  p3@A/s2/c2:
    sysbuild: False
""",
        'm2/soc/zephyr/soc.yml': """\
socs:
  - extend: s2
    cpuclusters:
      - name: c2
""",
        'm3/boards/zephyr/p1e1/board.yml': """\
board:
  extend: p1e1
""",
        'm3/boards/zephyr/p1e1/twister.yaml': """\
variants:
  p1e1/s1:
    name: Duplicate Platform
""",
        'm4/boards/zephyr/p1e2/board.yml': """\
board:
  extend: p2
""",
        'm4/boards/zephyr/p1e2/p1e2_s1_v1.yaml': """\
identifier: p1e2/s1/v1
""",
        'm5/boards/zephyr/p2/p2-2.yaml': """\
testing:
  ć#@%!#!#^#@%@:1.0
identifier: p2_2
type: sim
arch: x86
vendor: vendor2
""",
        'm5/boards/zephyr/p2/board.yml': """\
board:
  extend: p2
""",
        # p1e2's base directory (m0) has a twister.yaml, but doesn't
        # declare this extension's variant (p1e2/s1/v2). Supplied
        # through the legacy per-target format instead of a twister.yaml
        # variants: map. Also supplies its own Renode uart/resc override,
        # which must still apply despite inheriting arch/type from m0's
        # twister.yaml.
        'm6/boards/zephyr/p1e2/board.yml': """\
board:
  extend: p1e2
  variants:
    - name: v2
      qualifier: s1
""",
        'm6/boards/zephyr/p1e2/p1e2_s1_v2.yaml': """\
identifier: p1e2/s1/v2
testing:
  renode:
    uart: sysbus.uart0
    resc: p1e2_s1_v2.resc
""",
        # p3 (m0) has revisions and a twister.yaml at its base directory.
        # This extension supplies its own variant (p3/s2/c1/v1) through
        # the legacy per-target format, resolving to the
        # revision-qualified target p3@A/s2/c1/v1.
        'm7/boards/arm/p3/board.yml': """\
board:
  extend: p3
  variants:
    - name: v1
      qualifier: s2/c1
""",
        'm7/boards/arm/p3/p3_s2_c1_v1.yaml': """\
identifier: p3/s2/c1/v1
""",
        # Two legacy files declare the same target identifier, for a
        # board with no twister.yaml.
        'm8/boards/zephyr/p5/board.yml': """\
board:
  name: p5
  full_name: p5
  vendor: zephyr
  socs:
    - name: s1
""",
        'm8/boards/zephyr/p5/p5.yaml': """\
identifier: p5/s1
""",
        'm8/boards/zephyr/p5/p5-2.yaml': """\
identifier: p5/s1
""",
        # A revisioned board with no twister.yaml at its primary
        # directory, so the collision below can only be caught through
        # declaring_dir.
        'm9/boards/arm/p6/board.yml': """\
board:
  name: p6
  full_name: p6
  vendor: arm
  revision:
    format: letter
    default: "A"
    revisions:
      - name: "A"
      - name: "B"
  socs:
    - name: s2
""",
        # Declares a new qualifier for it (s2/c1/v1) but supplies no data
        # of its own.
        'm9/boards/arm/p6_ext/board.yml': """\
board:
  extend: p6
  variants:
    - name: v1
      qualifier: s2/c1
""",
        # An unrelated directory, also extending p6, supplies a legacy
        # file resolving to the same target (p6@A/s2/c1/v1) the
        # directory above declared.
        'm9/boards/arm/p6_collision/board.yml': """\
board:
  extend: p6
""",
        'm9/boards/arm/p6_collision/collision.yaml': """\
identifier: p6/s2/c1/v1
""",
    }

    for filename, content in tmp_files.items():
        (tmp_path / filename).parent.mkdir(parents=True, exist_ok=True)
        (tmp_path / filename).write_text(content)

    roots = list(map(tmp_path.joinpath, roots))
    with mock.patch(
        'list_hardware.find_v2_systems',
        wraps=list_hardware.find_v2_systems
    ) as find_v2_systems:
        with pytest.raises(expected_exception) if \
              expected_exception else nullcontext() as exception:
            platforms = list(
                generate_platforms(board_roots=roots, soc_roots=roots, arch_roots=roots)
            )
        assert find_v2_systems.call_count == 1

    if expected_exception:
        if expected_exception_msg:
            assert expected_exception_msg == str(exception.value)
        return

    platform_names = {platform.name for platform in platforms}
    assert len(platforms) == len(platform_names)
    assert platform_names == expected_platform_names

    expected_data = {
        'p1e1/s1': {
            'aliases': ['p1e1/s1', 'p1e1'],
            # m0/boards/zephyr/p1/board.yml
            'vendor': 'zephyr',
            # m0/soc/zephyr/soc.yml
            'soc': 's1',
            'soc_series': 'zephyr_testing',
            'soc_family': 'zephyr',
            # m0/boards/zephyr/p1/twister.yaml (base + variant)
            'twister': False,
            'arch': 'x86',
            'type': 'native',
        },
        'p1e2/s1': {
            'aliases': ['p1e2/s1', 'p1e2'],
            # m0/boards/zephyr/p1/board.yml
            'vendor': 'zephyr',
            # m0/soc/zephyr/soc.yml
            'soc': 's1',
            'soc_series': 'zephyr_testing',
            'soc_family': 'zephyr',
            # m0/boards/zephyr/p1/twister.yaml (base + variant)
            'sysbuild': True,
            'arch': 'x86',
            'type': 'native',
        },
        'p1e1/s1/v1': {
            'aliases': ['p1e1/s1/v1'],
            # m0/boards/zephyr/p1/board.yml
            'vendor': 'zephyr',
            # m0/soc/zephyr/soc.yml
            'soc': 's1',
            'soc_series': 'zephyr_testing',
            'soc_family': 'zephyr',
            # m0/boards/zephyr/p1/twister.yaml (base)
            # m1/boards/zephyr/p1e1/twister.yaml (variant)
            'default': True,
            'arch': 'x86',
            'type': 'native',
        },
        'p1e1/s1/v2': {
            'aliases': ['p1e1/s1/v2'],
            # m0/boards/zephyr/p1/board.yml
            'vendor': 'zephyr',
            # m0/soc/zephyr/soc.yml
            'soc': 's1',
            'soc_series': 'zephyr_testing',
            'soc_family': 'zephyr',
            # m0/boards/zephyr/p1/twister.yaml (base)
            'arch': 'x86',
            'type': 'native',
        },
        'p1e2/s1/v1': {
            'aliases': ['p1e2/s1/v1'],
            # m0/boards/zephyr/p1/board.yml
            'vendor': 'zephyr',
            # m0/soc/zephyr/soc.yml
            'soc': 's1',
            'soc_series': 'zephyr_testing',
            'soc_family': 'zephyr',
            # m0/boards/zephyr/p1/twister.yaml (base)
            'arch': 'x86',
            'type': 'native',
        },
        'p2/s1': {
            'aliases': ['p2/s1', 'p2'],
            # m0/boards/zephyr/p2/board.yml
            'vendor': 'zephyr',
            # m0/soc/zephyr/soc.yml
            'soc': 's1',
            'soc_series': 'zephyr_testing',
            'soc_family': 'zephyr',
            # m0/boards/zephyr/p2/p2.yaml
            'default': True,
            'arch': 'x86',
            'type': 'sim',
        },
        'p2/s1/v1': {
            'aliases': ['p2/s1/v1'],
            # m0/boards/zephyr/p2/board.yml
            'vendor': 'zephyr',
            # m0/soc/zephyr/soc.yml
            'soc': 's1',
            'soc_series': 'zephyr_testing',
            'soc_family': 'zephyr',
            # m1/boards/zephyr/p2/p2_s1_v1.yaml
        },
        'p3@A/s2/c1': {
            'aliases': ['p3@A/s2/c1', 'p3/s2/c1'],
            # m0/boards/arm/p3/board.yml
            'vendor': 'arm',
            # m0/soc/zephyr/soc.yml
            'soc': 's2',
            'soc_series': 'zephyr_testing',
            'soc_family': 'zephyr',
            'revision_format': 'letter',
            # m0/boards/arm/p3/twister.yaml (base + variant)
            'sysbuild': True,
            'timeout_multiplier': 2.71828,
            'arch': 'arm',
            'type': 'unit',
        },
        'p3@B/s2/c1': {
            'aliases': ['p3@B/s2/c1'],
            # m0/boards/arm/p3/board.yml
            'vendor': 'arm',
            # m0/soc/zephyr/soc.yml
            'soc': 's2',
            'soc_series': 'zephyr_testing',
            'soc_family': 'zephyr',
            'revision_format': 'letter',
            # m0/boards/arm/p3/twister.yaml (base + variant)
            'sysbuild': True,
            'timeout_multiplier': 3.14159,
            'arch': 'arm',
            'type': 'unit',
        },
        'p3@A/s2/c2': {
            'aliases': ['p3@A/s2/c2', 'p3/s2/c2'],
            # m0/boards/arm/p3/board.yml
            'vendor': 'arm',
            # m0/soc/zephyr/soc.yml, m2/soc/zephyr/soc.yml
            'soc': 's2',
            'soc_series': 'zephyr_testing',
            'soc_family': 'zephyr',
            'revision_format': 'letter',
            # m0/boards/arm/p3/twister.yaml (base)
            # m2/boards/misc/twister.yaml (variant)
            'sysbuild': False,
            'arch': 'arm',
            'type': 'unit',
        },
        'p3@B/s2/c2': {
            'aliases': ['p3@B/s2/c2'],
            # m0/boards/arm/p3/board.yml
            'vendor': 'arm',
            # m0/soc/zephyr/soc.yml, m2/soc/zephyr/soc.yml
            'soc': 's2',
            'soc_series': 'zephyr_testing',
            'soc_family': 'zephyr',
            'revision_format': 'letter',
            # m0/boards/arm/p3/twister.yaml (base)
            'sysbuild': True,
            'arch': 'arm',
            'type': 'unit',
        },
        'p4/s1': {
            'aliases': ['p4/s1', 'p4'],
            # m2/boards/misc/board.yml
            'vendor': 'misc',
            # m0/soc/zephyr/soc.yml
            'soc': 's1',
            'soc_series': 'zephyr_testing',
            'soc_family': 'zephyr',
            # m2/boards/misc/twister.yaml (base)
            'arch': 'riscv',
            'type': 'qemu',
            'simulators': [Simulator({'name': 'qemu'})],
            'simulation': 'qemu',
        },
        'p1e2/s1/v2': {
            'aliases': ['p1e2/s1/v2'],
            # m0/boards/zephyr/p1/board.yml
            'vendor': 'zephyr',
            # m0/soc/zephyr/soc.yml
            'soc': 's1',
            'soc_series': 'zephyr_testing',
            'soc_family': 'zephyr',
            # m0/boards/zephyr/p1/twister.yaml (base)
            # m6/boards/zephyr/p1e2/p1e2_s1_v2.yaml (overlay: renode uart/resc)
            'arch': 'x86',
            'type': 'native',
            'uart': 'sysbus.uart0',
            'resc': 'p1e2_s1_v2.resc',
        },
        'p3@A/s2/c1/v1': {
            'aliases': ['p3@A/s2/c1/v1', 'p3/s2/c1/v1'],
            # m0/boards/arm/p3/board.yml
            'vendor': 'arm',
            # m0/soc/zephyr/soc.yml
            'soc': 's2',
            'soc_series': 'zephyr_testing',
            'soc_family': 'zephyr',
            'revision_format': 'letter',
            # m0/boards/arm/p3/twister.yaml (base)
            # m7/boards/arm/p3/p3_s2_c1_v1.yaml (overlay, no fields of its own)
            'sysbuild': True,
            'arch': 'arm',
            'type': 'unit',
        },
        'p3@B/s2/c1/v1': {
            'aliases': ['p3@B/s2/c1/v1'],
            # m0/boards/arm/p3/board.yml
            'vendor': 'arm',
            # m0/soc/zephyr/soc.yml
            'soc': 's2',
            'soc_series': 'zephyr_testing',
            'soc_family': 'zephyr',
            'revision_format': 'letter',
            # m0/boards/arm/p3/twister.yaml (base)
            'sysbuild': True,
            'arch': 'arm',
            'type': 'unit',
        },
    }

    init_platform = Platform()
    for platform in platforms:
        expected_platform_data = expected_data[platform.name]
        for attr, default in vars(init_platform).items():
            if attr in {'name', 'normalized_name', 'supported_toolchains'}:
                continue
            expected = expected_platform_data.get(attr, default)
            actual = getattr(platform, attr, None)
            assert expected == actual, \
                f"expected '{platform}.{attr}' to be '{expected}', was '{actual}'"


@pytest.mark.parametrize(
    'name, expected',
    [
        ('my_board@rev_b', ('my_board', 'rev_b')),
        ('my_board@rev_b/stm32c071xx', ('my_board/stm32c071xx', 'rev_b')),
        ('my_board@rev_b/soc/cpu0', ('my_board/soc/cpu0', 'rev_b')),
        ('my_board@1.2.3-rc1+01', ('my_board', '1.2.3-rc1+01')),
        ('my_board', None),
        ('my_board/stm32c071xx', None),
        ('my_board@', None),
        ('my_board@/stm32c071xx', None),
        ('@rev_b', None),
        ('my_board@rev_a@rev_b', None),
        ('my_board@../evil', None),
        ('my_board@rev;bad', None),
        ('my_board@rev bad', None),
        ('my_board@.hidden', None),
    ],
)
def test_split_board_revision(name, expected):
    assert split_board_revision(name) == expected


def test_platform_with_revision_custom_and_immutability():
    base = Platform()
    base.name = 'my_board/stm32c071xx'
    base.normalized_name = 'my_board_stm32c071xx'
    base.aliases = ['my_board/stm32c071xx', 'my_board']
    base.revision_format = 'custom'
    base.supported = {'gpio'}

    rev_platform = base.with_revision('rev_b')

    assert rev_platform.name == 'my_board@rev_b/stm32c071xx'
    assert rev_platform.normalized_name == 'my_board@rev_b_stm32c071xx'
    assert rev_platform.aliases == ['my_board@rev_b/stm32c071xx', 'my_board@rev_b']
    assert 'my_board' not in rev_platform.aliases
    assert 'my_board/stm32c071xx' not in rev_platform.aliases

    # Mutating the cloned platform must not affect the base platform
    rev_platform.supported.add('uart')
    assert 'uart' not in base.supported
    assert base.name == 'my_board/stm32c071xx'


def test_platform_with_revision_multi_soc_no_short_alias():
    base = Platform()
    base.name = 'my_board/soc_a/cpu0'
    base.normalized_name = 'my_board_soc_a_cpu0'
    base.aliases = ['my_board/soc_a/cpu0']
    base.revision_format = 'custom'

    rev_platform = base.with_revision('rev_b')

    assert rev_platform.name == 'my_board@rev_b/soc_a/cpu0'
    assert rev_platform.normalized_name == 'my_board@rev_b_soc_a_cpu0'
    assert rev_platform.aliases == ['my_board@rev_b/soc_a/cpu0']


@pytest.mark.parametrize('rev_format', [None, 'letter', 'number', 'major.minor.patch'])
def test_platform_with_revision_rejects_non_custom(rev_format):
    base = Platform()
    base.name = 'my_board/stm32c071xx'
    base.aliases = ['my_board/stm32c071xx', 'my_board']
    base.revision_format = rev_format

    with pytest.raises(ValueError):
        base.with_revision('rev_b')


@pytest.mark.parametrize('bad_rev', ['', '../evil', 'a/b', 'rev;bad', 'rev bad', '.dot'])
def test_platform_with_revision_rejects_invalid_revision(bad_rev):
    base = Platform()
    base.name = 'my_board/stm32c071xx'
    base.aliases = ['my_board/stm32c071xx', 'my_board']
    base.revision_format = 'custom'

    with pytest.raises(ValueError):
        base.with_revision(bad_rev)
