# SPDX-FileCopyrightText: Copyright 2026 NXP
# SPDX-License-Identifier: Apache-2.0

"""Shared fixtures and helpers for Bluetooth Classic A2DP board-to-board tests."""

import logging
import random
import re
import time

import pytest

logger = logging.getLogger(__name__)
FIRMWARE_FAULT = re.compile(
    r'ASSERTION FAIL|fatal error|\b(?:hard|memmanage|bus|usage|secure)?fault\b',
    re.IGNORECASE,
)


class BluetoothBoard:
    def __init__(self, shell, dut, role, primary_role):
        self.shell = shell
        self.dut = dut
        self.role = role
        self.iexpect('bt init', 'Bluetooth initialized')
        lines = self.exec_command('bt id-show', print_output=False)
        for line in lines:
            match = re.search(r'P:((?:[0-9A-Fa-f]{2}:){5}[0-9A-Fa-f]{2})', line)
            if match:
                self.addr = match[1]
                break
        else:
            pytest.fail(f'{role}: no public Bluetooth address found')

        if role != primary_role:
            self.iexpect('br pscan on', 'connectable done')
            self.iexpect('br iscan on', 'discoverable done')
        root = f'a2dp_{primary_role}_test'
        self.iexpect(f'{root} register_cb', 'success')
        self.iexpect(f'{root} register_ep {role} sbc', f'SBC {role} endpoint is registered')

    def exec_command(self, command, **kwargs):
        return self.shell.exec_command(command, **kwargs)

    def _wait_for_shell_response(self, response, timeout=10):
        return True, self.dut.readlines_until(regex=response, timeout=timeout)

    def iexpect(self, command, response, timeout=10):
        lines = self.exec_command(command, print_output=not command.startswith('br connect '))
        if not any(response in line or re.search(response, line) for line in lines):
            lines.extend(self.dut.readlines_until(regex=response, timeout=timeout))
        return lines


@pytest.fixture(scope='session')
def boards(shells, duts, primary_role):
    peer_role = 'source' if primary_role == 'sink' else 'sink'
    assert len(duts) == 2, 'A2DP board-to-board tests require two DUTs'
    return {
        primary_role: BluetoothBoard(shells[0], duts[0], primary_role, primary_role),
        peer_role: BluetoothBoard(shells[1], duts[1], peer_role, primary_role),
    }


@pytest.fixture(scope='session')
def sink(boards):
    return boards['sink']


@pytest.fixture(scope='session')
def source(boards):
    return boards['source']


def br_connect(initiator, peer):
    for attempt in range(1, 4):
        try:
            initiator.iexpect(f'br connect {peer.addr}', 'Connected', timeout=35)
        except AssertionError as error:
            if attempt == 3:
                pytest.fail(f'BR/EDR connection failed after {attempt} attempts: {error}')
            logger.info('Retry BR/EDR connection after attempt %d', attempt)
            time.sleep(5)
        else:
            return


def run_random_procedure(initiator, peer, commands):
    seed = 0
    rng = random.Random(seed)
    logger.info('A2DP random procedure seed: %d', seed)

    def check_output(step, board, lines):
        for line in lines:
            assert not FIRMWARE_FAULT.search(line), (
                f'{board.role} fault at step {step}, seed {seed}: {line}'
            )

    for step in range(1, 51):
        cmd = rng.choice(commands)
        logger.info('A2DP random procedure step %d: %s', step, cmd)
        for board in (initiator, peer):
            check_output(step, board, board.dut.readlines())
        check_output(step, initiator, initiator.exec_command(cmd))
        time.sleep(2)
        for board in (initiator, peer):
            check_output(step, board, board.dut.readlines())
