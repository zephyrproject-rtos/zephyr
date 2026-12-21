# Copyright (c) 2026 Baochip contributors
#
# SPDX-License-Identifier: Apache-2.0

import argparse
from pathlib import Path
from unittest.mock import patch

from conftest import RC_KERNEL_BIN

from runners.dabao import DabaoBinaryRunner

TEST_PORT = '/dev/ttyACM1'
TEST_DTR_PORT = '/dev/ttyUSB1'
TEST_UF2 = str(Path(RC_KERNEL_BIN).with_suffix('.signed.uf2'))


def require_patch(program):
    assert program == 'dabao-serial-flash'


@patch('runners.core.ZephyrBinaryRunner.require', side_effect=require_patch)
@patch('runners.core.ZephyrBinaryRunner.check_call')
@patch('runners.dabao.Path.is_file', return_value=True)
def test_dabao_init(is_file, cc, req, runner_config):
    runner = DabaoBinaryRunner(runner_config, TEST_PORT)
    runner.run('flash')
    assert cc.call_args_list[0].args[0] == ['dabao-serial-flash', TEST_PORT, TEST_UF2]


@patch('runners.core.ZephyrBinaryRunner.require', side_effect=require_patch)
@patch('runners.core.ZephyrBinaryRunner.check_call')
@patch('runners.dabao.Path.is_file', return_value=True)
def test_dabao_create(is_file, cc, req, runner_config):
    parser = argparse.ArgumentParser(allow_abbrev=False)
    DabaoBinaryRunner.add_parser(parser)
    args = parser.parse_args(['--port', TEST_PORT, '--dtr-port', TEST_DTR_PORT])
    runner = DabaoBinaryRunner.create(runner_config, args)
    runner.run('flash')
    assert cc.call_args_list[0].args[0] == [
        'dabao-serial-flash',
        '--icsp',
        TEST_DTR_PORT,
        TEST_PORT,
        TEST_UF2,
    ]
