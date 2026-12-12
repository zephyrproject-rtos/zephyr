#!/usr/bin/env python3
# Copyright (c) 2023 Intel Corporation
#
# SPDX-License-Identifier: Apache-2.0
"""
Tests for hardwaremap.py classes' methods
"""

import os
import signal
import subprocess
import sys
from pathlib import Path
from unittest import mock

import pytest
from twisterlib.hardwaremap import DUT, HardwareMap


@pytest.fixture
def mocked_hm():
    duts = [
        DUT(platform='p1', id=1, serial='s1', product='pr1', connected=True),
        DUT(platform='p2', id=2, serial='s2', product='pr2', connected=False),
        DUT(platform='p3', id=3, serial='s3', product='pr3', connected=True),
        DUT(platform='p4', id=4, serial='s4', product='pr4', connected=False),
        DUT(platform='p5', id=5, serial='s5', product='pr5', connected=True),
        DUT(platform='p6', id=6, serial='s6', product='pr6', connected=False),
        DUT(platform='p7', id=7, serial='s7', product='pr7', connected=True),
        DUT(platform='p8', id=8, serial='s8', product='pr8', connected=False)
    ]

    hm = HardwareMap(options=mock.Mock())
    hm.duts = duts

    return hm


TESTDATA_1 = [
    (
        {},
        {'serial_baud': 115200, 'flash_timeout': 60},
        '<None (None) on None>'
    ),
    (
        {
            'id': 'dummy id',
            'serial': 'dummy serial',
            'serial_baud': 4400,
            'platform': 'dummy platform',
            'product': 'dummy product',
            'serial_pty': 'dummy serial pty',
            'connected': True,
            'base_params': ['dummy', 'base', 'params'],
            'runner_params': ['dummy', 'runner', 'params'],
            'runner': 'dummy runner',
            'flash_timeout': 30,
            'flash_with_test': True,
        },
        {
            'id': 'dummy id',
            'serial': 'dummy serial',
            'serial_baud': 4400,
            'platform': 'dummy platform',
            'product': 'dummy product',
            'serial_pty': 'dummy serial pty',
            'connected': True,
            'base_params': ['dummy', 'base', 'params'],
            'runner_params': ['dummy', 'runner', 'params'],
            'runner': 'dummy runner',
            'flash_timeout': 30,
            'flash_with_test': True,
        },
        '<dummy platform (dummy product) on dummy serial>'
    ),
]


@pytest.mark.parametrize(
    'kwargs, expected_dict, expected_repr',
    TESTDATA_1,
    ids=['no information', 'full information']
)
def test_dut(kwargs, expected_dict, expected_repr):
    d = DUT(**kwargs)

    assert d.available
    assert d.counter == 0

    d.available = False
    d.counter = 1

    assert not d.available
    assert d.counter == 1

    assert d.to_dict() == expected_dict
    assert d.__repr__() == expected_repr


TESTDATA_2 = [
    ('ghm.yaml', mock.ANY, mock.ANY, [], mock.ANY, mock.ANY, mock.ANY, 0,
     True, True, False, False, False, False, []),
    (None, False, 'hm.yaml', [], mock.ANY, mock.ANY, mock.ANY, 0,
     False, False, True, True, False, False, []),
    (None, True, 'hm.yaml', [], mock.ANY, mock.ANY, ['fix'], 1,
     False, False, True, False, False, True, ['p1', 'p3', 'p5', 'p7']),
    (None, True, 'hm.yaml', ['pX'], mock.ANY, mock.ANY, ['fix'], 1,
     False, False, True, False, False, True, ['pX']),
    (None, True, None, ['p'], 's', None, ['fix'], 1,
     False, False, False, False, True, True, ['p']),
    (None, True, None, ['p'], None, 'spty', ['fix'], 1,
     False, False, False, False, True, True, ['p']),
]


@pytest.mark.parametrize(
    'generate_hardware_map, device_testing, hardware_map, platform,' \
    ' device_serial, device_serial_pty, fixtures,' \
    ' return_code, expect_scan, expect_save, expect_load,' \
    ' expect_dump, expect_add_device, expect_fixtures, expected_platforms',
    TESTDATA_2,
    ids=['generate hardware map', 'existing hardware map',
         'device testing with hardware map, no platform',
         'device testing with hardware map with platform',
         'device testing with device serial',
         'device testing with device serial pty']
)
def test_hardwaremap_discover(
    caplog,
    mocked_hm,
    generate_hardware_map,
    device_testing,
    hardware_map,
    platform,
    device_serial,
    device_serial_pty,
    fixtures,
    return_code,
    expect_scan,
    expect_save,
    expect_load,
    expect_dump,
    expect_add_device,
    expect_fixtures,
    expected_platforms
):
    def mock_load(*args):
        mocked_hm.platform = platform

    mocked_hm.scan = mock.Mock()
    mocked_hm.save = mock.Mock()
    mocked_hm.load = mock.Mock(side_effect=mock_load)
    mocked_hm.dump = mock.Mock()
    mocked_hm.add_device = mock.Mock()

    mocked_hm.options.device_flash_with_test = True
    mocked_hm.options.device_flash_timeout = 15
    mocked_hm.options.pre_script = 'dummy pre script'
    mocked_hm.options.platform = platform
    mocked_hm.options.device_serial = device_serial
    mocked_hm.options.device_serial_pty = device_serial_pty
    mocked_hm.options.device_testing = device_testing
    mocked_hm.options.hardware_map = hardware_map
    mocked_hm.options.persistent_hardware_map = mock.Mock()
    mocked_hm.options.generate_hardware_map = generate_hardware_map
    mocked_hm.options.fixture = fixtures

    returncode = mocked_hm.discover()

    assert returncode == return_code

    if expect_scan:
        mocked_hm.scan.assert_called_once_with(
            persistent=mocked_hm.options.persistent_hardware_map
        )
    if expect_save:
        mocked_hm.save.assert_called_once_with(
            mocked_hm.options.generate_hardware_map, mock.ANY
        )
    if expect_load:
        mocked_hm.load.assert_called_once_with(
            mocked_hm.options.hardware_map
        )
    if expect_dump:
        mocked_hm.dump.assert_called_once_with(
            connected_only=True
        )
    if expect_add_device:
        mocked_hm.add_device.assert_called_once()

    if expect_fixtures:
        assert all(
            [all(
                    [fixture in dut.fixtures for fixture in fixtures]
            ) for dut in mocked_hm.duts]
        )

    assert sorted(expected_platforms) == sorted(mocked_hm.options.platform)


def test_hardwaremap_summary(capfd, mocked_hm):
    selected_platforms = ['p0', 'p1', 'p6', 'p7']

    mocked_hm.summary(selected_platforms)

    expected = """
Hardware distribution summary:

| Board   |   ID |   Counter |   Failures |
|---------|------|-----------|------------|
| p1      |    1 |         0 |          0 |
| p7      |    7 |         0 |          0 |
"""

    out, err = capfd.readouterr()
    sys.stdout.write(out)
    sys.stderr.write(err)

    assert expected in out


TESTDATA_3 = [
    (True),
    (False)
]


@pytest.mark.parametrize(
    'is_pty',
    TESTDATA_3,
    ids=['pty', 'not pty']
)
def test_hardwaremap_add_device(is_pty):
    hm = HardwareMap(options=mock.Mock())

    serial = 'dummy'
    platform = 'p0'
    pre_script = 'dummy pre script'
    hm.add_device(serial, platform, pre_script, is_pty)

    assert len(hm.duts) == 1
    if is_pty:
        assert hm.duts[0].serial_pty == 'dummy' if is_pty else None
        assert hm.duts[0].serial is None
    else:
        assert hm.duts[0].serial_pty is None
        assert hm.duts[0].serial == 'dummy'


def test_hardwaremap_load():
    map_file = \
"""
- id: id0
  probe_id: pid0
  platform: p0
  product: pr0
  runner: r0
  flash_with_test: True
  flash_timeout: 15
  serial_baud: 14400
  fixtures:
  - dummy fixture 1
  - dummy fixture 2
  run_with_fixture_only: true
  connected: True
  serial: 'dummy'
- id: id1
  platform: p1
  product: pr1
  runner: r1
  connected: True
  serial_pty: 'dummy'
- id: id2
  platform: p2
  product: pr2
  runner: r2
  connected: True
"""
    map_filename = 'map-file.yaml'

    builtin_open = open

    def mock_open(*args, **kwargs):
        if args[0] == map_filename:
            return mock.mock_open(read_data=map_file)(*args, **kwargs)
        return builtin_open(*args, **kwargs)

    hm = HardwareMap(options=mock.Mock())
    hm.options.device_flash_timeout = 30
    hm.options.device_flash_with_test = False

    with mock.patch('builtins.open', mock_open):
        hm.load(map_filename)

    expected = {
        'id0': {
            'probe_id': 'pid0',
            'platform': 'p0',
            'product': 'pr0',
            'runner': 'r0',
            'flash_timeout': 15,
            'flash_with_test': True,
            'serial_baud': 14400,
            'fixtures': ['dummy fixture 1', 'dummy fixture 2'],
            'run_with_fixture_only': True,
            'connected': True,
            'serial': 'dummy',
            'serial_pty': None,
        },
        'id1': {
            'probe_id': None,
            'platform': 'p1',
            'product': 'pr1',
            'runner': 'r1',
            'flash_timeout': 30,
            'flash_with_test': False,
            'serial_baud': 115200,
            'fixtures': [],
            'run_with_fixture_only': False,
            'connected': True,
            'serial_pty': 'dummy',
        },
    }

    for dut in hm.duts:
        assert dut.id in expected
        assert all([getattr(dut, k) == v for k, v in expected[dut.id].items()])


TESTDATA_4 = [
    (
        True,
        'Linux',
        ['<unknown (TI product) on /dev/serial/by-id/basic-file1>',
         '<unknown (product123) on dummy device>',
         '<unknown (unknown) on /dev/serial/by-id/basic-file2-link>']
    ),
    (
        True,
        'nt',
        ['<unknown (TI product) on /dev/serial/by-id/basic-file1>',
         '<unknown (product123) on dummy device>',
         '<unknown (unknown) on /dev/serial/by-id/basic-file2>']
    ),
    (
        False,
        'Linux',
        ['<unknown (TI product) on /dev/serial/by-id/basic-file1>',
         '<unknown (product123) on dummy device>',
         '<unknown (unknown) on /dev/serial/by-id/basic-file2>']
    )
]


@pytest.mark.parametrize(
    'persistent, system, expected_reprs',
    TESTDATA_4,
    ids=['linux persistent map', 'no map (not linux)', 'no map (nonpersistent)']
)
def test_hardwaremap_scan(
    caplog,
    mocked_hm,
    persistent,
    system,
    expected_reprs
):
    def mock_resolve(path):
        if str(path).endswith('-link'):
            return Path(str(path)[:-5])
        return path

    def mock_iterdir(path):
        return [
            Path(path / 'basic-file1'),
            Path(path / 'basic-file2-link')
        ]

    def mock_exists(path):
        return True

    mocked_hm.manufacturer = ['dummy manufacturer', 'Texas Instruments']
    mocked_hm.runner_mapping = {
        'dummy runner': ['product[0-9]+',],
        'other runner': ['other TI product', 'TI product']
    }

    comports_mock = [
        mock.Mock(
            manufacturer='wrong manufacturer',
            location='wrong location',
            serial_number='wrong number',
            product='wrong product',
            device='wrong device'
        ),
        mock.Mock(
            manufacturer='dummy manufacturer',
            location='dummy location',
            serial_number='dummy number',
            product=None,
            device='/dev/serial/by-id/basic-file2'
        ),
        mock.Mock(
            manufacturer='dummy manufacturer',
            location='dummy location',
            serial_number='dummy number',
            product='product123',
            device='dummy device'
        ),
        mock.Mock(
            manufacturer='Texas Instruments',
            location='serial1',
            serial_number='TI1',
            product='TI product',
            device='TI device1'
        ),
        mock.Mock(
            manufacturer='Texas Instruments',
            location='serial0',
            serial_number='TI0',
            product='TI product',
            device='/dev/serial/by-id/basic-file1'
        ),
    ]

    with mock.patch('platform.system', return_value=system), \
         mock.patch('serial.tools.list_ports.comports',
                    return_value=comports_mock), \
         mock.patch('twisterlib.hardwaremap.Path.resolve',
                    autospec=True, side_effect=mock_resolve), \
         mock.patch('twisterlib.hardwaremap.Path.iterdir',
                    autospec=True, side_effect=mock_iterdir), \
         mock.patch('twisterlib.hardwaremap.Path.exists',
                    autospec=True, side_effect=mock_exists):
        detected = mocked_hm.scan(persistent)

    assert sorted([d.__repr__() for d in detected]) == \
           sorted(expected_reprs)

    assert 'Scanning connected hardware...' in caplog.text
    assert 'Unsupported device (wrong manufacturer): %s' % comports_mock[0] \
           in caplog.text


TESTDATA_5 = [
    (
        None,
        [{
            'platform': 'p1',
            'id': 1,
            'runner': mock.ANY,
            'serial': 's1',
            'product': 'pr1',
            'connected': True
        },
        {
            'platform': 'p2',
            'id': 2,
            'runner': mock.ANY,
            'serial': 's2',
            'product': 'pr2',
            'connected': False
        },
        {
            'platform': 'p3',
            'id': 3,
            'runner': mock.ANY,
            'serial': 's3',
            'product': 'pr3',
            'connected': True
        },
        {
            'platform': 'p4',
            'id': 4,
            'runner': mock.ANY,
            'serial': 's4',
            'product': 'pr4',
            'connected': False
        },
        {
            'platform': 'p5',
            'id': 5,
            'runner': mock.ANY,
            'serial': 's5',
            'product': 'pr5',
            'connected': True
        }]
    ),
    (
        '',
        [{
            'serial': 's1',
            'serial_baud': 115200,
            'platform': 'p1',
            'connected': True,
            'id': 1,
            'product': 'pr1',
            'flash_timeout': 60
        },
        {
            'serial': 's2',
            'serial_baud': 115200,
            'platform': 'p2',
            'id': 2,
            'product': 'pr2',
            'flash_timeout': 60
        },
        {
            'serial': 's3',
            'serial_baud': 115200,
            'platform': 'p3',
            'connected': True,
            'id': 3,
            'product': 'pr3',
            'flash_timeout': 60
        },
        {
            'serial': 's4',
            'serial_baud': 115200,
            'platform': 'p4',
            'id': 4,
            'product': 'pr4',
            'flash_timeout': 60
        },
        {
            'serial': 's5',
            'serial_baud': 115200,
            'platform': 'p5',
            'connected': True,
            'id': 5,
            'product': 'pr5',
            'flash_timeout': 60
        }]
    ),
    (
"""
- id: 4
  platform: p4
  product: pr4
  connected: True
  serial: s4
- id: 0
  platform: p0
  product: pr0
  connected: True
  serial: s0
- id: 10
  platform: p10
  product: pr10
  connected: False
  serial: s10
- id: 5
  platform: p5-5
  product: pr5-5
  connected: True
  serial: s5-5
""",
        [{
            'id': 0,
            'platform': 'p0',
            'product': 'pr0',
            'connected': False,
        },
        {
            'id': 4,
            'platform': 'p4',
            'product': 'pr4',
            'connected': True,
            'serial': 's4'
        },
        {
            'id': 5,
            'platform': 'p5-5',
            'product': 'pr5-5',
            'connected': False,
        },
        {
            'id': 10,
            'platform': 'p10',
            'product': 'pr10',
            'connected': False,
        },
        {
            'serial': 's1',
            'serial_baud': 115200,
            'platform': 'p1',
            'connected': True,
            'id': 1,
            'product': 'pr1',
            'flash_timeout': 60
        },
        {
            'serial': 's2',
            'serial_baud': 115200,
            'platform': 'p2',
            'id': 2,
            'product': 'pr2',
            'flash_timeout': 60
        },
        {
            'serial': 's3',
            'serial_baud': 115200,
            'platform': 'p3',
            'connected': True,
            'id': 3,
            'product': 'pr3',
            'flash_timeout': 60
        },
        {
            'serial': 's5',
            'serial_baud': 115200,
            'platform': 'p5',
            'connected': True,
            'id': 5,
            'product': 'pr5',
            'flash_timeout': 60
        }]
    ),
]


@pytest.mark.parametrize(
    'hwm, expected_dump',
    TESTDATA_5,
    ids=['no map', 'empty map', 'map exists']
)
def test_hardwaremap_save(mocked_hm, hwm, expected_dump):
    read_mock = mock.mock_open(read_data=hwm)
    write_mock = mock.mock_open()

    def mock_open(filename, mode='r'):
        if mode == 'r':
            return read_mock()
        elif mode == 'w':
            return write_mock()


    mocked_hm.load = mock.Mock()
    mocked_hm.dump = mock.Mock()

    open_mock = mock.Mock(side_effect=mock_open)
    dump_mock = mock.Mock()

    with mock.patch('os.path.exists', return_value=hwm is not None), \
         mock.patch('builtins.open', open_mock), \
         mock.patch('twisterlib.hardwaremap.yaml.dump', dump_mock):
        mocked_hm.save('hwm.yaml', detected=mocked_hm.duts[:5])

    dump_mock.assert_called_once_with(expected_dump, mock.ANY, Dumper=mock.ANY,
                                      default_flow_style=mock.ANY)


TESTDATA_6 = [
    (
        ['p1', 'p3', 'p5', 'p7'],
        [],
        True,
        True,
"""
| Platform   |   ID | Serial device   |
|------------|------|-----------------|
| p1         |    1 | s1              |
| p3         |    3 | s3              |
| p5         |    5 | s5              |
"""
    ),
    (
        [],
        ['?', '??', '???'],
        False,
        False,
"""
| ?   |   ?? | ???   |
|-----|------|-------|
| p1  |    1 | s1    |
| p2  |    2 | s2    |
| p3  |    3 | s3    |
| p4  |    4 | s4    |
| p5  |    5 | s5    |
| p6  |    6 | s6    |
| p7  |    7 | s7    |
| p8  |    8 | s8    |
"""
    ),
]


@pytest.mark.parametrize(
    'filtered, header, connected_only, detected, expected_out',
    TESTDATA_6,
    ids=['detected no header', 'all with header']
)
def test_hardwaremap_dump(
    capfd,
    mocked_hm,
    filtered,
    header,
    connected_only,
    detected,
    expected_out
):
    detected_duts = mocked_hm.duts[:5] if detected else None
    mocked_hm.dump(filtered, header, connected_only, detected_duts)

    out, err = capfd.readouterr()
    sys.stdout.write(out)
    sys.stderr.write(err)

    assert out.strip() == expected_out.strip()

def _run_save_and_get_dump(mocked_hm, *, exists, filename='hwm.yaml', read_data=None):
    """
    Run HardwareMap.save() with mocked file I/O and return the object passed to yaml.dump()
    """
    dump_mock = mock.Mock()

    if read_data is None:
        write_mock = mock.mock_open()
        open_mock = mock.Mock(return_value=write_mock())
    else:
        read_mock = mock.mock_open(read_data=read_data)
        write_mock = mock.mock_open()

        def mock_open(filename, mode='r'):
            if mode == 'r':
                return read_mock()
            if mode == 'w':
                return write_mock()
            raise AssertionError(f"unexpected mode {mode}")

        open_mock = mock.Mock(side_effect=mock_open)

    mocked_hm.load = mock.Mock()
    mocked_hm.dump = mock.Mock()

    with mock.patch('os.path.exists', return_value=exists), \
         mock.patch('builtins.open', open_mock), \
         mock.patch('twisterlib.hardwaremap.yaml.dump', dump_mock):
        mocked_hm.save(filename, detected=mocked_hm.duts[:5])

    return dump_mock.call_args.args[0]

def test_hardwaremap_save_omits_serial_when_none(mocked_hm):
    """
    Verify 'serial' key is omitted when from the generated hardware map
    when it is unknown. 'serial' is not required.
    """
    # Force one detected device to have no serial
    mocked_hm.duts = list(mocked_hm.duts)
    mocked_hm.duts[1].serial = None  # id=2 in mocked_hm fixture

    dumped = _run_save_and_get_dump(mocked_hm, exists=False, filename='hwm.yaml')

    entry = next(d for d in dumped if d['id'] == 2)
    assert 'serial' not in entry

    # And ensure nobody writes serial=None
    assert all(d.get('serial') is not None for d in dumped if 'serial' in d)

def test_hardwaremap_save_existing_map_disconnect_omits_serial(mocked_hm):
    """
    If the hardware map contained a 'serial' value, then the next time a
    hardmap is generated and the device is disconnected, and the serial value
    is unknown, then the new file should not contain the 'serial'.
    """
    mocked_hm.duts = []  # simulate unplugged

    hwm = """
- id: 4
  platform: p4
  product: pr4
  runner: r4
  connected: True
  serial: s4
"""

    dumped = _run_save_and_get_dump(
        mocked_hm,
        exists=True,
        filename='hwmap1.yaml',
        read_data=hwm,
    )

    entry = next(d for d in dumped if d['id'] == 4)
    assert entry['connected'] is False
    assert 'serial' not in entry

    # And ensure nobody writes serial=None
    assert all(d.get('serial') is not None for d in dumped if 'serial' in d)


# ── run_hook tests ──────────────────────────────────────────────────────────

@pytest.fixture
def dut_with_hooks():
    """Return a DUT with a set of hooks for testing."""
    hooks = {
        'pre': {
            'script': '/usr/bin/pre_script.sh',
            'args': ['--verbose'],
            'timeout': 10,
        },
        'post': {'script': '/usr/bin/post_script.sh'},
        'pre_flash': {
            'script': '/usr/bin/flash.sh',
            'args': ['-b', '115200'],
            'timeout': 30,
        },
        'post_flash': {
            'script': '/usr/bin/post_flash.sh',
            'args': [],
            'timeout': 5,
        },
    }
    return DUT(platform='test_platform', id='test_id', serial='s0',
               product='test_product', runner='test_runner',
               connected=True, hooks=hooks)


def test_run_hook_no_matching_hook():
    """run_hook should return None when no hook matches."""
    dut = DUT(platform='p', id='1', serial='s', product='pr',
              runner='r', connected=True, hooks={})

    with mock.patch('subprocess.Popen') as popen_mock:
        result = dut.run_hook('pre')
        popen_mock.assert_not_called()
    assert result is None


def test_run_hook_no_matching_type(dut_with_hooks):
    """run_hook should return immediately when hook_type is not in hooks list."""
    with mock.patch('subprocess.Popen') as popen_mock:
        dut_with_hooks.run_hook('nonexistent')
        popen_mock.assert_not_called()


def test_run_hook_success(dut_with_hooks):
    """run_hook should execute the script and pass args for a matching hook."""
    proc_mock = mock.Mock()
    proc_mock.communicate.return_value = (b'output\n', b'')
    proc_mock.returncode = 0
    proc_mock.__enter__ = mock.Mock(return_value=proc_mock)
    proc_mock.__exit__ = mock.Mock(return_value=False)

    with mock.patch('subprocess.Popen', return_value=proc_mock) as popen_mock:
        dut_with_hooks.run_hook('pre')

    popen_mock.assert_called_once_with(
        ['/usr/bin/pre_script.sh', '--verbose'],
        stderr=subprocess.PIPE,
        stdout=subprocess.PIPE,
        env=mock.ANY,
        start_new_session=True,
    )
    proc_mock.communicate.assert_called_once_with(timeout=10)


def test_run_hook_default_args_and_timeout(dut_with_hooks):
    """Hook without 'args' or 'timeout' should use defaults ([] and 60)."""
    proc_mock = mock.Mock()
    proc_mock.communicate.return_value = (b'', b'')
    proc_mock.returncode = 0
    proc_mock.__enter__ = mock.Mock(return_value=proc_mock)
    proc_mock.__exit__ = mock.Mock(return_value=False)

    with mock.patch('subprocess.Popen', return_value=proc_mock) as popen_mock:
        # 'post' hook has no args/timeout defined
        dut_with_hooks.run_hook('post')

    popen_mock.assert_called_once_with(
        ['/usr/bin/post_script.sh'],
        stderr=subprocess.PIPE,
        stdout=subprocess.PIPE,
        env=mock.ANY,
        start_new_session=True,
    )
    proc_mock.communicate.assert_called_once_with(timeout=60)


def test_run_hook_nonzero_returncode(caplog, dut_with_hooks):
    """run_hook should log an error when the script exits with non-zero code."""
    proc_mock = mock.Mock()
    proc_mock.communicate.return_value = (b'', b'something went wrong')
    proc_mock.returncode = 1
    proc_mock.__enter__ = mock.Mock(return_value=proc_mock)
    proc_mock.__exit__ = mock.Mock(return_value=False)

    with mock.patch('subprocess.Popen', return_value=proc_mock):
        dut_with_hooks.run_hook('pre')

    assert 'Custom script failure: something went wrong' in caplog.text


def test_run_hook_timeout(caplog, dut_with_hooks):
    """run_hook should kill the process group and log an error on timeout."""
    proc_mock = mock.Mock()
    proc_mock.pid = 12345
    proc_mock.communicate.side_effect = [
        subprocess.TimeoutExpired(cmd='cmd', timeout=10),
        (b'', b''),  # second call after killpg
    ]
    proc_mock.__enter__ = mock.Mock(return_value=proc_mock)
    proc_mock.__exit__ = mock.Mock(return_value=False)

    with mock.patch('subprocess.Popen', return_value=proc_mock), \
         mock.patch('os.killpg') as killpg_mock, \
         mock.patch('os.getpgid', return_value=12345):
        dut_with_hooks.run_hook('pre')

    killpg_mock.assert_called_once_with(12345, signal.SIGKILL)
    assert '/usr/bin/pre_script.sh timed out' in caplog.text


def test_run_hook_uses_os_environ(dut_with_hooks):
    """run_hook should use os.environ as the subprocess environment."""
    proc_mock = mock.Mock()
    proc_mock.communicate.return_value = (b'', b'')
    proc_mock.returncode = 0
    proc_mock.__enter__ = mock.Mock(return_value=proc_mock)
    proc_mock.__exit__ = mock.Mock(return_value=False)

    with mock.patch('subprocess.Popen', return_value=proc_mock) as popen_mock, \
         mock.patch.dict('os.environ', {'HOST_VAR': 'host_val'}, clear=True):
        dut_with_hooks.run_hook('pre')

    call_env = popen_mock.call_args.kwargs['env']
    assert call_env['HOST_VAR'] == 'host_val'


def test_run_hook_pre_flash_with_args(dut_with_hooks):
    """Verify pre_flash hook passes the correct args and timeout."""
    proc_mock = mock.Mock()
    proc_mock.communicate.return_value = (b'flashed\n', b'')
    proc_mock.returncode = 0
    proc_mock.__enter__ = mock.Mock(return_value=proc_mock)
    proc_mock.__exit__ = mock.Mock(return_value=False)

    with mock.patch('subprocess.Popen', return_value=proc_mock) as popen_mock:
        dut_with_hooks.run_hook('pre_flash')

    popen_mock.assert_called_once_with(
        ['/usr/bin/flash.sh', '-b', '115200'],
        stderr=subprocess.PIPE,
        stdout=subprocess.PIPE,
        env=mock.ANY,
        start_new_session=True,
    )
    proc_mock.communicate.assert_called_once_with(timeout=30)


def test_run_hook_file_not_found(caplog, dut_with_hooks):
    """run_hook should log an error when the script is not found."""
    with mock.patch('subprocess.Popen', side_effect=FileNotFoundError):
        dut_with_hooks.run_hook('pre')

    assert 'Hook script not found: /usr/bin/pre_script.sh' in caplog.text


def test_run_hook_subprocess_error(caplog, dut_with_hooks):
    """run_hook should log an error on a general subprocess failure."""
    with mock.patch(
        'subprocess.Popen',
        side_effect=subprocess.SubprocessError('unexpected error'),
    ):
        dut_with_hooks.run_hook('pre')

    assert 'Hook script failed: unexpected error' in caplog.text


def test_run_hook_string_shorthand():
    """A hook defined as a plain string should be treated as {'script': string}."""
    dut = DUT(platform='p', id='1', serial='s', product='pr',
              runner='r', connected=True,
              hooks={'pre': '/usr/bin/my_hook.sh'})

    proc_mock = mock.Mock()
    proc_mock.communicate.return_value = (b'', b'')
    proc_mock.returncode = 0
    proc_mock.__enter__ = mock.Mock(return_value=proc_mock)
    proc_mock.__exit__ = mock.Mock(return_value=False)

    with mock.patch('subprocess.Popen', return_value=proc_mock) as popen_mock:
        dut.run_hook('pre')

    popen_mock.assert_called_once_with(
        ['/usr/bin/my_hook.sh'],
        stderr=subprocess.PIPE,
        stdout=subprocess.PIPE,
        env=mock.ANY,
        start_new_session=True,
    )
    proc_mock.communicate.assert_called_once_with(timeout=60)


def test_run_hook_expandvars():
    """Environment variables in script path and args should be expanded."""
    dut = DUT(platform='p', id='1', serial='s', product='pr',
              runner='r', connected=True,
              hooks={'pre': {
                  'script': '$MY_DIR/hook.sh',
                  'args': ['--out=$OUT'],
                  'timeout': 5,
              }})

    proc_mock = mock.Mock()
    proc_mock.communicate.return_value = (b'', b'')
    proc_mock.returncode = 0
    proc_mock.__enter__ = mock.Mock(return_value=proc_mock)
    proc_mock.__exit__ = mock.Mock(return_value=False)

    with mock.patch('subprocess.Popen', return_value=proc_mock) as popen_mock, \
         mock.patch.dict('os.environ', {'MY_DIR': '/opt', 'OUT': '/tmp/out'}):
        dut.run_hook('pre')

    popen_mock.assert_called_once_with(
        ['/opt/hook.sh', '--out=/tmp/out'],
        stderr=subprocess.PIPE,
        stdout=subprocess.PIPE,
        env=mock.ANY,
        start_new_session=True,
    )


def test_run_hook_extra_env(dut_with_hooks):
    """extra_env should be merged into the subprocess environment."""
    proc_mock = mock.Mock()
    proc_mock.communicate.return_value = (b'', b'')
    proc_mock.returncode = 0
    proc_mock.__enter__ = mock.Mock(return_value=proc_mock)
    proc_mock.__exit__ = mock.Mock(return_value=False)

    with mock.patch('subprocess.Popen', return_value=proc_mock) as popen_mock:
        dut_with_hooks.run_hook('pre', extra_env={'TWISTER_BUILD_DIR': '/b'})

    call_env = popen_mock.call_args.kwargs['env']
    assert call_env['TWISTER_BUILD_DIR'] == '/b'


def test_hook_env_sets_dut_fields():
    """_hook_env should set TWISTER_HOOK, PLATFORM, DUT_ID, DUT_SERIAL, RUNNER."""
    dut = DUT(platform='nrf52dk', id='abc123', serial='/dev/ttyACM0',
              product='pr', runner='jlink', connected=True)

    with mock.patch.dict('os.environ', {}, clear=True):
        env = dut._hook_env('pre_flash')

    assert env['TWISTER_HOOK'] == 'pre_flash'
    assert env['TWISTER_PLATFORM'] == 'nrf52dk'
    assert env['TWISTER_DUT_ID'] == 'abc123'
    assert env['TWISTER_DUT_SERIAL'] == '/dev/ttyACM0'
    assert env['TWISTER_RUNNER'] == 'jlink'


def test_hook_env_skips_none_fields():
    """_hook_env should not set env vars for DUT fields that are None."""
    dut = DUT(platform=None, id=None, serial=None,
              product='pr', runner=None, connected=True)

    with mock.patch.dict('os.environ', {}, clear=True):
        env = dut._hook_env('pre')

    assert env['TWISTER_HOOK'] == 'pre'
    assert 'TWISTER_PLATFORM' not in env
    assert 'TWISTER_DUT_ID' not in env
    assert 'TWISTER_DUT_SERIAL' not in env
    assert 'TWISTER_RUNNER' not in env


# ── _resolve_hook_scripts tests ────────────────────────────────────────────

def test_resolve_hook_scripts_relative_dict():
    """Relative script paths in dict hooks should be resolved against hwmap dir."""
    hooks = {
        'pre': {'script': 'hooks/pre.sh', 'args': [], 'timeout': 10},
        'post': {'script': '/abs/post.sh', 'args': [], 'timeout': 10},
    }
    HardwareMap._resolve_hook_scripts(hooks, Path('/home/user/maps'))

    assert hooks['pre']['script'] == '/home/user/maps/hooks/pre.sh'
    assert hooks['post']['script'] == '/abs/post.sh'


def test_resolve_hook_scripts_relative_string():
    """Relative script paths in string hooks should be resolved against hwmap dir."""
    hooks = {
        'pre': './pre.sh',
        'post': '/abs/post.sh',
    }
    HardwareMap._resolve_hook_scripts(hooks, Path('/maps'))

    assert hooks['pre'] == '/maps/pre.sh'
    assert hooks['post'] == '/abs/post.sh'


def test_resolve_hook_scripts_bare_command():
    """Bare command names without dir separator should be left for PATH lookup."""
    hooks = {
        'pre': 'python3',
        'post': {'script': 'bash', 'args': ['-c', 'echo ok'], 'timeout': 10},
    }
    HardwareMap._resolve_hook_scripts(hooks, Path('/maps'))

    assert hooks['pre'] == 'python3'
    assert hooks['post']['script'] == 'bash'


def test_resolve_hook_scripts_expands_env_vars(monkeypatch):
    """Environment variables in script paths should be expanded before resolution."""
    monkeypatch.setenv('MY_BASE', '/opt/zephyr')
    hooks = {
        'pre': '${MY_BASE}/hooks/pre.sh',
        'post': {'script': '${MY_BASE}/hooks/post.sh', 'args': [], 'timeout': 10},
    }
    HardwareMap._resolve_hook_scripts(hooks, Path('/maps'))

    assert hooks['pre'] == '/opt/zephyr/hooks/pre.sh'
    assert hooks['post']['script'] == '/opt/zephyr/hooks/post.sh'


def test_resolve_hook_scripts_empty():
    """Empty hooks dict should be handled without error."""
    hooks = {}
    HardwareMap._resolve_hook_scripts(hooks, Path('/maps'))
    assert hooks == {}


# ── run_hook return value tests ────────────────────────────────────────────

def test_run_hook_returns_true_on_success(dut_with_hooks):
    """run_hook should return True when the script exits with code 0."""
    proc_mock = mock.Mock()
    proc_mock.communicate.return_value = (b'', b'')
    proc_mock.returncode = 0
    proc_mock.__enter__ = mock.Mock(return_value=proc_mock)
    proc_mock.__exit__ = mock.Mock(return_value=False)

    with mock.patch('subprocess.Popen', return_value=proc_mock):
        result = dut_with_hooks.run_hook('pre')

    assert result is True


def test_run_hook_returns_false_on_nonzero(dut_with_hooks):
    """run_hook should return False when the script exits with non-zero code."""
    proc_mock = mock.Mock()
    proc_mock.communicate.return_value = (b'', b'error')
    proc_mock.returncode = 1
    proc_mock.__enter__ = mock.Mock(return_value=proc_mock)
    proc_mock.__exit__ = mock.Mock(return_value=False)

    with mock.patch('subprocess.Popen', return_value=proc_mock):
        result = dut_with_hooks.run_hook('pre')

    assert result is False


def test_run_hook_returns_false_on_timeout(dut_with_hooks):
    """run_hook should return False on timeout."""
    proc_mock = mock.Mock()
    proc_mock.pid = 12345
    proc_mock.communicate.side_effect = [
        subprocess.TimeoutExpired(cmd='cmd', timeout=10),
        (b'', b''),
    ]
    proc_mock.__enter__ = mock.Mock(return_value=proc_mock)
    proc_mock.__exit__ = mock.Mock(return_value=False)

    with mock.patch('subprocess.Popen', return_value=proc_mock), \
         mock.patch('os.killpg'), \
         mock.patch('os.getpgid', return_value=12345):
        result = dut_with_hooks.run_hook('pre')

    assert result is False


def test_run_hook_returns_false_on_file_not_found(dut_with_hooks):
    """run_hook should return False when the script is not found."""
    with mock.patch('subprocess.Popen', side_effect=FileNotFoundError):
        result = dut_with_hooks.run_hook('pre')

    assert result is False


def test_run_hook_returns_false_on_permission_error(dut_with_hooks):
    """run_hook should return False when the script lacks execute permission."""
    with mock.patch('subprocess.Popen', side_effect=PermissionError):
        result = dut_with_hooks.run_hook('pre')

    assert result is False


def test_run_hook_returns_none_for_missing_type(dut_with_hooks):
    """run_hook should return None for a hook type not in hooks."""
    with mock.patch('subprocess.Popen') as popen_mock:
        result = dut_with_hooks.run_hook('nonexistent')
        popen_mock.assert_not_called()

    assert result is None


def test_run_hook_timeout_without_killpg(caplog, dut_with_hooks):
    """run_hook should fall back to proc.kill() where os.killpg is missing."""
    proc_mock = mock.Mock()
    proc_mock.pid = 12345
    proc_mock.communicate.side_effect = [
        subprocess.TimeoutExpired(cmd='cmd', timeout=10),
        (b'', b''),
    ]
    proc_mock.__enter__ = mock.Mock(return_value=proc_mock)
    proc_mock.__exit__ = mock.Mock(return_value=False)

    with mock.patch('subprocess.Popen', return_value=proc_mock), \
         mock.patch('twisterlib.hardwaredata.os', wraps=os) as os_mock:
        del os_mock.killpg
        result = dut_with_hooks.run_hook('pre')

    assert result is False
    proc_mock.kill.assert_called_once()
    assert '/usr/bin/pre_script.sh timed out' in caplog.text


def test_resolve_hook_scripts_forward_slash_with_backslash_sep(monkeypatch):
    """Forward slashes should mark a relative path even if os.sep is a backslash."""
    monkeypatch.setattr('twisterlib.hardwaremap.os.sep', '\\')
    hooks = {'pre': 'hooks/pre.sh'}
    HardwareMap._resolve_hook_scripts(hooks, Path('/maps'))

    assert hooks['pre'] == str(Path('/maps') / 'hooks/pre.sh')


# ── HardwareMap.load hook handling tests ───────────────────────────────────

def _load_map(map_file, map_filename='/maps/map-file.yaml'):
    builtin_open = open

    def mock_open(*args, **kwargs):
        if args[0] == map_filename:
            return mock.mock_open(read_data=map_file)(*args, **kwargs)
        return builtin_open(*args, **kwargs)

    hm = HardwareMap(options=mock.Mock())
    hm.options.device_flash_timeout = 30
    hm.options.device_flash_with_test = False

    with mock.patch('builtins.open', mock_open):
        hm.load(map_filename)
    return hm


def test_hardwaremap_load_legacy_scripts():
    """Legacy script fields are converted to hooks, keep CWD-relative paths and warn."""
    map_file = """
- id: id0
  platform: p0
  product: pr0
  runner: r0
  connected: True
  serial: 'dummy'
  pre_script: scripts/pre.sh
  post_flash_script: /abs/post_flash.sh
  post_script: /abs/post.sh
  script_param:
    pre_script_timeout: 5
    post_flash_timeout: 6
    post_script_timeout: 7
"""
    with pytest.warns(DeprecationWarning) as record:
        hm = _load_map(map_file)

    messages = [str(w.message) for w in record]
    for field_name in ('pre_script', 'post_script', 'post_flash_script', 'script_param'):
        assert f"DUT 'id0': '{field_name}' is deprecated, use 'hooks' instead" in messages

    assert hm.duts[0].hooks == {
        'pre': {'script': 'scripts/pre.sh', 'args': [], 'timeout': 5, 'device_args': True},
        'post_flash': {
            'script': '/abs/post_flash.sh', 'args': [], 'timeout': 6, 'device_args': True
        },
        'post': {'script': '/abs/post.sh', 'args': [], 'timeout': 7, 'device_args': True},
    }


def test_hardwaremap_load_hooks_resolved_against_map_dir():
    """Relative hook paths are resolved against the hardware map directory."""
    map_file = """
- id: id0
  platform: p0
  product: pr0
  runner: r0
  connected: True
  serial: 'dummy'
  hooks:
    pre: scripts/pre.sh
    post:
      script: python3
      args: [post.py]
"""
    hm = _load_map(map_file)

    hooks = hm.duts[0].hooks
    assert hooks['pre'] == str(Path('/maps').resolve() / 'scripts/pre.sh')
    assert hooks['post']['script'] == 'python3'


def test_hardwaremap_load_mixed_legacy_and_hooks():
    """Mixing legacy script fields with hooks is a load error."""
    map_file = """
- id: id0
  platform: p0
  product: pr0
  runner: r0
  connected: True
  serial: 'dummy'
  pre_script: /abs/pre.sh
  hooks:
    post: /abs/post.sh
"""
    with pytest.raises(ValueError, match="DUT 'id0': cannot mix legacy script fields"):
        _load_map(map_file)


@pytest.mark.parametrize(
    'hook, expected_cmd',
    [
        ({'script': '/s.sh', 'args': ['-a'], 'device_args': True},
         ['/s.sh', '-a', '--build-dir', 'b', '--board-id', 'id']),
        ({'script': '/s.sh', 'args': ['-a']}, ['/s.sh', '-a']),
    ],
    ids=['legacy hook', 'hook'],
)
def test_run_hook_device_args(hook, expected_cmd):
    """device_args are appended only to hooks converted from the legacy fields."""
    dut = DUT(platform='p', id='id', serial='s', product='pr',
              runner='r', connected=True, hooks={'pre': hook})
    proc_mock = mock.Mock(returncode=0)
    proc_mock.communicate.return_value = (b'', b'')
    proc_mock.__enter__ = mock.Mock(return_value=proc_mock)
    proc_mock.__exit__ = mock.Mock(return_value=False)

    with mock.patch('subprocess.Popen', return_value=proc_mock) as popen_mock:
        dut.run_hook('pre', device_args=['--build-dir', 'b', '--board-id', 'id'])

    assert popen_mock.call_args.args[0] == expected_cmd
