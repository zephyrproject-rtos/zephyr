# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

import argparse
import itertools
import json
import subprocess
from unittest.mock import patch

import pytest

from runners.blhost import BlhostBinaryRunner
from runners.core import FileType

TEST_PID = '0x15a2:0x0073'
TEST_EXE = 'test-blhost'
TEST_PORT = '/dev/ttyACM0'
SECTOR_SIZE = 1024
IMAGE_SIZE = 2500  # Erased as 3 sectors.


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
    BlhostBinaryRunner.add_parser(parser)
    runner = BlhostBinaryRunner.create(config, parser.parse_args(argv))
    with (
        patch.object(BlhostBinaryRunner, 'require', side_effect=lambda program: program),
        patch.object(BlhostBinaryRunner, 'check_output', side_effect=check_output) as query,
        patch.object(BlhostBinaryRunner, 'check_call') as call,
        patch('runners.blhost.time.sleep'),
    ):
        runner.run('flash')
    return [c.args[0] for c in query.call_args_list], [c.args[0] for c in call.call_args_list]


@pytest.mark.parametrize('argv', [['--pid', TEST_PID], ['-i', TEST_PID]])
def test_flash_usb(config, argv):
    _, calls = flash(config, argv)
    usb = ['blhost', '--usb', TEST_PID, '--']
    assert calls == [
        usb + ['flash-erase-region', '0x0', str(3 * SECTOR_SIZE)],
        usb + ['write-memory', '0x0', config.bin_file],
        usb + ['reset'],
    ]


def test_flash_erase_all_no_reset(config):
    _, calls = flash(config, ['--pid', TEST_PID, '--erase', '--no-reset'])
    usb = ['blhost', '--usb', TEST_PID, '--']
    assert calls == [usb + ['flash-erase-all'], usb + ['write-memory', '0x0', config.bin_file]]


def test_flash_serial_port(config):
    queries, calls = flash(config, ['--port', TEST_PORT, '--baud-rate', '115200'])
    assert all(cmd[1:3] == ['--port', f'{TEST_PORT},115200'] for cmd in queries + calls)


def test_blhost_executable(config):
    queries, calls = flash(config, ['--pid', TEST_PID, '--blhost', TEST_EXE])
    assert all(cmd[0] == TEST_EXE for cmd in queries + calls)


def test_waits_for_bootloader(config):
    attempts = []

    def late_bootloader(cmd, **kwargs):
        if cmd[-2:] == ['get-property', '1'] and len(attempts) < 2:
            attempts.append(cmd)
            raise subprocess.CalledProcessError(1, cmd)
        return bootloader(cmd, **kwargs)

    _, calls = flash(config, ['--pid', TEST_PID], late_bootloader)
    assert len(attempts) == 2
    assert calls[-1][-1] == 'reset'


def test_dry_run_does_not_query(config):
    queries, calls = flash(config, ['--pid', TEST_PID, '--dry-run'])
    assert queries == []
    assert calls[0][-3:] == ['flash-erase-region', '0x0', str(IMAGE_SIZE)]


def test_no_bootloader_given(config):
    with pytest.raises(RuntimeError, match='--dev-id'):
        flash(config, [])


def test_flash_given_file(config, tmp_path):
    image = tmp_path / 'release.bin'
    image.write_bytes(bytes(SECTOR_SIZE + 1))  # Erased as 2 sectors.
    config = config._replace(file=str(image), file_type=FileType.BIN)
    _, calls = flash(config, ['--pid', TEST_PID])
    assert calls[0][-3:] == ['flash-erase-region', '0x0', str(2 * SECTOR_SIZE)]
    assert calls[1][-3:] == ['write-memory', '0x0', str(image)]


def test_flash_given_file_not_bin(config):
    config = config._replace(file='zephyr.hex', file_type=FileType.HEX)
    with pytest.raises(ValueError, match='only supports bin type'):
        flash(config, ['--pid', TEST_PID])


def test_flash_usb_device_path(config):
    _, calls = flash(config, ['-i', '1-1.1'])
    assert all(cmd[1:3] == ['--usb', '1-1.1'] for cmd in calls)


def test_tool_opt(config):
    queries, calls = flash(config, ['--pid', TEST_PID, '--tool-opt', '--timeout 10000'])
    assert all(cmd[3:5] == ['--timeout', '10000'] for cmd in queries + calls)


def test_recover(config):
    _, calls = flash(config, ['--pid', TEST_PID, '--recover'])
    assert [cmd[-1] for cmd in calls] == ['flash-erase-all-unsecure', config.bin_file, 'reset']


def no_bootloader(cmd, **kwargs):
    raise subprocess.CalledProcessError(2, cmd, stderr=b'SpsdkNoDeviceFoundError: No devices\n')


@pytest.mark.parametrize(
    'argv, seconds',
    [(['--pid', TEST_PID], '30'), (['--pid', TEST_PID, '--bootloader-timeout', '5'], '5')],
)
def test_bootloader_timeout(config, argv, seconds):
    with (
        patch('runners.blhost.time.monotonic', side_effect=itertools.count(0, 10)),
        pytest.raises(RuntimeError, match=f'within {seconds} s.*SpsdkNoDeviceFoundError'),
    ):
        flash(config, argv, no_bootloader)


def test_port_overrides_dev_id(config, caplog):
    _, calls = flash(config, ['--pid', TEST_PID, '--port', TEST_PORT])
    assert all(cmd[1:3] == ['--port', TEST_PORT] for cmd in calls)
    assert '--dev-id is ignored' in caplog.text


def test_baud_rate_without_port(config, caplog):
    flash(config, ['--pid', TEST_PID, '--baud-rate', '115200'])
    assert '--baud-rate is only used with --port' in caplog.text


def test_invalid_sector_size(config):
    def zero_sector(cmd, **kwargs):
        if cmd[-3:] == ['get-property', '5', '0']:
            return response(0)
        return bootloader(cmd, **kwargs)

    with pytest.raises(RuntimeError, match='Invalid flash sector size'):
        flash(config, ['--pid', TEST_PID], zero_sector)
