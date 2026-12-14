# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

import argparse
import itertools
import json
import logging
import subprocess
from unittest.mock import patch

import pytest

from runners.core import FileType
from runners.spsdk import SPSDKBinaryRunner

TEST_PID = '0x15a2:0x0073'
TEST_EXE = 'test-blhost'
TEST_PORT = '/dev/ttyACM0'
SECTOR_SIZE = 1024
IMAGE_SIZE = 2500  # Erased as 3 sectors.

NXPUUU_ARGS = [
    '--family',
    'mimx9352',
    '--bootloader',
    'imx-boot.bin',
    '--flashbin',
    'flash.bin',
    '--containers',
    'one',
]


def response(*values):
    return json.dumps({'response': list(values), 'status': {'value': 0}}).encode()


def bootloader(cmd, **kwargs):
    if cmd[-2:] == ['get-property', '1']:
        return response(0x4B020100)
    if cmd[-3:] == ['get-property', '5', '0']:
        return response(SECTOR_SIZE)
    raise AssertionError(f'unexpected command {cmd}')


@pytest.fixture
def config(runner_config, tmp_path):
    image = tmp_path / 'zephyr.bin'
    image.write_bytes(bytes(IMAGE_SIZE))
    return runner_config._replace(bin_file=str(image))


def flash(config, argv, check_output=bootloader):
    parser = argparse.ArgumentParser(allow_abbrev=False)
    SPSDKBinaryRunner.add_parser(parser)
    runner = SPSDKBinaryRunner.create(config, parser.parse_args(argv))
    with (
        patch.object(SPSDKBinaryRunner, 'require', side_effect=lambda program: program),
        patch.object(SPSDKBinaryRunner, 'check_output', side_effect=check_output) as query,
        patch.object(SPSDKBinaryRunner, 'check_call') as call,
        patch('runners.spsdk.time.sleep'),
    ):
        runner.run('flash')
    return [c.args[0] for c in query.call_args_list], [c.args[0] for c in call.call_args_list]


@pytest.mark.parametrize(
    'argv, cmds',
    [
        (NXPUUU_ARGS, [['run', 'SDPS[-t 10000]: boot -f flash.bin']]),
        (
            NXPUUU_ARGS[:-1] + ['two'],
            [
                ['run', 'SDPS[-t 10000]: boot -f flash.bin'],
                ['run', 'SDPV: delay 1000'],
                ['run', 'SDPV: write -f flash.bin -skipspl'],
                ['run', 'SDPV: jump'],
            ],
        ),
        (
            NXPUUU_ARGS + ['--bootdevice', 'emmc'],
            [['write', '-b', 'emmc', '-f', 'mimx9352', 'imx-boot.bin', 'flash.bin']],
        ),
    ],
)
def test_flash_nxpuuu(config, argv, cmds):
    queries, calls = flash(config, argv)
    assert queries == []
    assert [cmd[1:] for cmd in calls] == cmds


def test_flash_nxpuuu_serial_number(config):
    _, calls = flash(config, NXPUUU_ARGS + ['-i', '1234'])
    assert calls[0][1] == '-us=1234'


def test_flash_nxpuuu_missing_args(config):
    with pytest.raises(RuntimeError, match='Missing nxpuuu arguments: --bootloader, --containers'):
        flash(config, ['--family', 'mimx9352', '--flashbin', 'flash.bin'])


def test_flash_nxpuuu_ignores_blhost_options(config, caplog):
    flash(config, NXPUUU_ARGS + ['--erase'])
    assert '--erase: only used with blhost' in caplog.text


def test_flash_nxpuuu_missing_family(config):
    with pytest.raises(RuntimeError, match='Missing nxpuuu arguments: --family$'):
        flash(config, NXPUUU_ARGS[2:])


def test_flash_blhost_ignores_family(config, caplog):
    _, calls = flash(config, ['--pid', TEST_PID, '--family', 'mcxc243'])
    assert calls[-1] == ['blhost', '--usb', TEST_PID, '--', 'reset']
    assert '--family is only used with nxpuuu' in caplog.text


@pytest.mark.parametrize('argv', [['--pid', TEST_PID], ['-i', TEST_PID]])
def test_flash_blhost_usb(config, argv):
    _, calls = flash(config, argv)
    usb = ['blhost', '--usb', TEST_PID, '--']
    assert calls == [
        usb + ['flash-erase-region', '0x0', str(3 * SECTOR_SIZE)],
        usb + ['write-memory', '0x0', config.bin_file],
        usb + ['reset'],
    ]


def test_flash_blhost_erase_all_no_reset(config):
    _, calls = flash(config, ['--pid', TEST_PID, '--erase', '--no-reset'])
    usb = ['blhost', '--usb', TEST_PID, '--']
    assert calls == [usb + ['flash-erase-all'], usb + ['write-memory', '0x0', config.bin_file]]


def test_flash_blhost_serial_port(config):
    queries, calls = flash(config, ['--port', TEST_PORT, '--baud-rate', '115200'])
    assert all(cmd[1:3] == ['--port', f'{TEST_PORT},115200'] for cmd in queries + calls)


def test_blhost_executable(config):
    queries, calls = flash(config, ['--pid', TEST_PID, '--blhost', TEST_EXE])
    assert all(cmd[0] == TEST_EXE for cmd in queries + calls)


def test_blhost_waits_for_bootloader(config, caplog):
    attempts = []

    def late_bootloader(cmd, **kwargs):
        if cmd[-2:] == ['get-property', '1'] and len(attempts) < 2:
            attempts.append(cmd)
            raise subprocess.CalledProcessError(1, cmd, stderr=b'No devices')
        return bootloader(cmd, **kwargs)

    caplog.set_level(logging.DEBUG)
    _, calls = flash(config, ['--pid', TEST_PID], late_bootloader)
    assert len(attempts) == 2
    assert calls[-1][-1] == 'reset'
    assert 'No bootloader yet (No devices), retrying' in caplog.text


def test_blhost_dry_run_does_not_query(config):
    queries, calls = flash(config, ['--pid', TEST_PID, '--dry-run'])
    assert queries == []
    assert calls[0][-3:] == ['flash-erase-region', '0x0', str(IMAGE_SIZE)]


def test_no_board_arguments(config):
    with pytest.raises(RuntimeError, match='--dev-id'):
        flash(config, [])


def test_flash_blhost_given_file(config, tmp_path):
    image = tmp_path / 'release.bin'
    image.write_bytes(bytes(SECTOR_SIZE + 1))  # Erased as 2 sectors.
    config = config._replace(file=str(image), file_type=FileType.BIN)
    _, calls = flash(config, ['--pid', TEST_PID])
    assert calls[0][-3:] == ['flash-erase-region', '0x0', str(2 * SECTOR_SIZE)]
    assert calls[1][-3:] == ['write-memory', '0x0', str(image)]


def test_flash_blhost_given_file_not_bin(config):
    config = config._replace(file='zephyr.hex', file_type=FileType.HEX)
    with pytest.raises(ValueError, match='only supports bin type'):
        flash(config, ['--pid', TEST_PID])


def test_flash_blhost_usb_device_path(config):
    _, calls = flash(config, ['-i', '1-1.1'])
    assert all(cmd[1:3] == ['--usb', '1-1.1'] for cmd in calls)


def test_blhost_tool_opt(config):
    queries, calls = flash(config, ['--pid', TEST_PID, '--tool-opt', '--timeout 10000'])
    assert all(cmd[3:5] == ['--timeout', '10000'] for cmd in queries + calls)


def test_blhost_recover(config):
    _, calls = flash(config, ['--pid', TEST_PID, '--recover'])
    assert [cmd[-1] for cmd in calls] == ['flash-erase-all-unsecure', config.bin_file, 'reset']


def no_bootloader(cmd, **kwargs):
    raise subprocess.CalledProcessError(2, cmd, stderr=b'SpsdkNoDeviceFoundError: No devices\n')


@pytest.mark.parametrize(
    'argv, seconds',
    [(['--pid', TEST_PID], '30'), (['--pid', TEST_PID, '--bootloader-timeout', '5'], '5')],
)
def test_blhost_bootloader_timeout(config, argv, seconds):
    with (
        patch('runners.spsdk.time.monotonic', side_effect=itertools.count(0, 10)),
        pytest.raises(RuntimeError, match=f'within {seconds} s.*SpsdkNoDeviceFoundError'),
    ):
        flash(config, argv, no_bootloader)


def test_blhost_port_overrides_dev_id(config, caplog):
    _, calls = flash(config, ['--pid', TEST_PID, '--port', TEST_PORT])
    assert all(cmd[1:3] == ['--port', TEST_PORT] for cmd in calls)
    assert '--dev-id is ignored' in caplog.text


def test_blhost_baud_rate_without_port(config, caplog):
    flash(config, ['--pid', TEST_PID, '--baud-rate', '115200'])
    assert '--baud-rate is only used with --port' in caplog.text


def test_blhost_invalid_sector_size(config):
    def zero_sector(cmd, **kwargs):
        if cmd[-3:] == ['get-property', '5', '0']:
            return response(0)
        return bootloader(cmd, **kwargs)

    with pytest.raises(RuntimeError, match='Invalid flash sector size'):
        flash(config, ['--pid', TEST_PID], zero_sector)
