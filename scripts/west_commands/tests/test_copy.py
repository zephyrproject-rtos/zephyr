# Copyright (c) 2026 Analog Devices, Inc.
#
# SPDX-License-Identifier: Apache-2.0

import argparse
from unittest.mock import patch

import pytest

from runners.copy import CopyBinaryRunner


def make_runner(runner_config, tmp_path, args, file=None):
    image = tmp_path / 'zephyr.bin'
    image.write_bytes(b'zephyr')
    cfg = runner_config._replace(build_dir=str(tmp_path), bin_file=str(image), file=file)
    parser = argparse.ArgumentParser(allow_abbrev=False)
    CopyBinaryRunner.add_parser(parser)
    return CopyBinaryRunner.create(cfg, parser.parse_args(args))


@pytest.fixture
def dest(tmp_path):
    d = tmp_path / 'dest'
    d.mkdir()
    return d


@pytest.fixture
def mountpoint(dest):
    with patch('os.path.ismount', side_effect=lambda p: str(p) == str(dest)):
        yield dest


def test_copy_bin(runner_config, tmp_path, dest):
    runner = make_runner(runner_config, tmp_path, ['--dest-dir', str(dest)])
    runner.run('flash')
    assert (dest / 'zephyr.bin').read_bytes() == b'zephyr'


def test_copy_dest_name(runner_config, tmp_path, dest):
    runner = make_runner(
        runner_config, tmp_path, ['--dest-dir', str(dest), '--dest-name', 'app.bin']
    )
    runner.run('flash')
    assert (dest / 'app.bin').read_bytes() == b'zephyr'


def test_copy_file(runner_config, tmp_path, dest):
    other = tmp_path / 'other.elf'
    other.write_bytes(b'elf')
    runner = make_runner(runner_config, tmp_path, ['--dest-dir', str(dest)], file=str(other))
    runner.run('flash')
    assert (dest / 'other.elf').read_bytes() == b'elf'


def test_copy_dry_run(runner_config, tmp_path, dest):
    runner = make_runner(runner_config, tmp_path, ['--dest-dir', str(dest), '--dry-run'])
    runner.run('flash')
    assert not (dest / 'zephyr.bin').exists()


def test_copy_no_dest_dir(runner_config, tmp_path):
    with pytest.raises(SystemExit):
        make_runner(runner_config, tmp_path, [])


def test_copy_missing_dest_dir(runner_config, tmp_path):
    runner = make_runner(runner_config, tmp_path, ['--dest-dir', str(tmp_path / 'missing')])
    with pytest.raises(RuntimeError, match='not a directory'):
        runner.run('flash')


def test_copy_check_mountpoint(runner_config, tmp_path, mountpoint):
    runner = make_runner(
        runner_config, tmp_path, ['--dest-dir', str(mountpoint), '--check-mountpoint']
    )
    runner.run('flash')
    assert (mountpoint / 'zephyr.bin').read_bytes() == b'zephyr'


def test_copy_check_mountpoint_not_mounted(runner_config, tmp_path, mountpoint):
    unmounted = tmp_path / 'empty'
    unmounted.mkdir()
    runner = make_runner(
        runner_config, tmp_path, ['--dest-dir', str(unmounted), '--check-mountpoint']
    )
    with pytest.raises(RuntimeError, match='not a mount point'):
        runner.run('flash')
    assert not (unmounted / 'zephyr.bin').exists()
