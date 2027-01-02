# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

"""Shared shell helpers and fixtures for the PBAP board-to-board suites."""

import errno
import logging
import re
import time
from dataclasses import dataclass

import pytest
from twister_harness import DeviceAdapter, Shell
from twister_harness.fixtures import get_ready_shell

logger = logging.getLogger(__name__)

BT_PBAP_PULL_PHONEBOOK_TYPE = 'x-bt/phonebook'
BT_PBAP_PULL_VCARD_LISTING_TYPE = 'x-bt/vcard-listing'
BT_PBAP_PULL_VCARD_ENTRY_TYPE = 'x-bt/vcard'

# The shell adds line breaks at fragment boundaries and the serial reader strips them.
EXPECTED_PULL_BODIES = {
    BT_PBAP_PULL_PHONEBOOK_TYPE: ''.join(
        f'BEGIN:VCARDVERSION:2.1FN;CHARSET=UTF-8:descvs_{i}N;CHARSET=UTF-8:descvs_{i}END:VCARD'
        for i in range(1, 5)
    ),
    BT_PBAP_PULL_VCARD_LISTING_TYPE: (
        '<?xml version="1.0"?><!DOCTYPE vcard-listing SYSTEM "vcard-listing.dtd">'
        '<vCard-listing version="1.0"><card handle="1.vcf" name="qwe"/>'
        '<card handle="2.vcf" name="qwe1"/><card handle="3.vcf" name="qwe2"/>'
        '<card handle="4.vcf" name="qwe3"/><card handle="5.vcf" name="qwe4"/>'
        '</vCard-listing>'
    ),
    BT_PBAP_PULL_VCARD_ENTRY_TYPE: (
        'BEGIN:VCARD'
        'VERSION:2.1'
        'FN:'
        'N:'
        'TEL;X-0:1155'
        'Photo;dasdasfajdkanskjdhaskjhdkjashdkjahdjkas'
        'dasjkljdhaksjhdkjhqwiuoydakjshdkjashdkjashrfkjah'
        'djaskldhiuoasydkjashfijahdkjashdjkashdkjashdkjash'
        'uywhdsuhhfjkahuwkjashfkjhakushfqoihjakshdkjashdjk'
        'sdjhkqhwdkjahskdjhasuiwqehkjashdkjashdiuqwhdjkasi'
        'dhasjkhdajskhduiqhdjkashdiuashdjkqhkjsahd'
        'X-IRMC-CALL-DATETIME;DIALED:20220913T110607'
        'END:VCARD'
    ),
}


class ShellResponseTimeout(AssertionError):
    """The device did not print the expected asynchronous response."""


class BluetoothBoard:
    def __init__(self, shell: Shell, dut: DeviceAdapter):
        self.shell = shell
        self.dut = dut
        self.iexpect('bt init', 'Bluetooth initialized')
        self.addr = self._get_address()

    def _get_address(self) -> str:
        for line in self.shell.exec_command('bt id-show'):
            if match := re.search(r'[PR]:((?:[0-9A-Fa-f]{2}:){5}[0-9A-Fa-f]{2})', line):
                return match[1]
        pytest.fail('Bluetooth address not found in bt id-show output')

    def _wait_for_shell_response(
        self, response: str, timeout: float = 10
    ) -> tuple[bool, list[str]]:
        try:
            lines = self.dut.readlines_until(regex=response, timeout=timeout)
        except AssertionError as exc:
            raise ShellResponseTimeout(str(exc)) from exc
        return True, lines

    def iexpect(self, command: str, response: str | None = None, timeout: float = 10) -> list[str]:
        lines = self.shell.exec_command(command)
        if response is not None and not any(re.search(response, line) for line in lines):
            _, response_lines = self._wait_for_shell_response(response, timeout)
            lines.extend(response_lines)
        return lines

    def exec_checked(self, command: str, allowed_status: tuple[int, ...] = (0,)) -> int:
        self.shell.exec_command(command)
        lines = self.shell.get_filtered_output(self.shell.exec_command('retval'))
        statuses = [int(line) for line in lines if re.fullmatch(r'-?\d+', line.strip())]
        assert len(statuses) == 1, f'{command}: could not read shell return value from {lines!r}'
        assert statuses[0] in allowed_status, f'{command}: returned {statuses[0]}'
        return statuses[0]

    def connect_acl(self, peer: 'BluetoothBoard') -> None:
        addr = re.escape(peer.addr)
        result = re.compile(
            rf'(?P<connected>Connected: {addr}\b)|'
            rf'Failed to connect to {addr} (?P<status>0x[0-9a-f]{{2}}).*|'
            r'Connection failed'
        )
        attempts = 3
        for attempt in range(1, attempts + 1):
            try:
                # The configured BR page timeout can take up to 41 seconds.
                lines = self.iexpect(f'br connect {peer.addr}', result.pattern, timeout=45)
            except ShellResponseTimeout as exc:
                if attempt == attempts:
                    raise
                failure = str(exc)
            else:
                match = next(match for line in lines if (match := result.search(line)))
                if match['connected']:
                    peer._wait_for_shell_response(rf'Connected: {re.escape(self.addr)}\b')
                    return

                failure = match[0]
                if match['status'] not in ('0x04', '0x08') or attempt == attempts:
                    pytest.fail(f'BR ACL connection to {peer.addr}, attempt {attempt}: {failure}')

            logger.warning('Retrying BR ACL connection to %s: %s', peer.addr, failure)
            time.sleep(5)

    def _acl_state(self, peer_addr: str) -> str | None:
        lines = self.shell.exec_command('bt connections')
        assert any(re.fullmatch(r'Total \d+', line.strip()) for line in lines), (
            f'Could not read the ACL connection list: {lines!r}'
        )
        pattern = rf'\[BR\]\[[^]]+\] {re.escape(peer_addr)} \(([^)]+)\)'
        for line in lines:
            if match := re.search(pattern, line):
                return match[1] if match[1] != 'Disconnected' else None
        return None

    def disconnect_acl(self, peer_addr: str) -> None:
        state = self._acl_state(peer_addr)
        if state is None:
            return

        addr = re.escape(peer_addr)
        response = rf'Disconnected: {addr}\b'
        try:
            if state == 'Disconnecting':
                self._wait_for_shell_response(response)
            else:
                lines = self.iexpect(
                    f'br select {peer_addr}',
                    rf'Selected conn is now: {addr}\b|No matching connection found',
                )
                if any('No matching connection found' in line for line in lines):
                    return
                if state == 'Connecting':
                    response += rf'|Failed to connect to {addr}\b'
                self.iexpect('bt disconnect', response)
        except ShellResponseTimeout:
            # The other controller may have already disconnected the link.
            if self._acl_state(peer_addr) is not None:
                raise

    def read_pull_body(self, operation: str, status: str) -> str:
        marker = r'^\s*=========body=========\s*$'
        self._wait_for_shell_response(
            rf'pbap pull {re.escape(operation)} result {re.escape(status)}\s*$', timeout=5
        )
        self._wait_for_shell_response(marker, timeout=5)
        _, lines = self._wait_for_shell_response(marker, timeout=5)
        body = ''.join(lines[:-1])
        assert body, f'{operation}: empty {status} payload'
        return body


@dataclass
class PbapBoards:
    pce: BluetoothBoard
    pse: BluetoothBoard
    transports: tuple[str, ...]
    needs_restart: bool = False

    def register_server(self) -> None:
        self.pse.iexpect('br pscan on', 'connectable done')
        self.pse.iexpect('br iscan on', 'discoverable done')
        self.pse.exec_checked('pbap pse register')
        for transport in self.transports:
            self.pse.iexpect(f'pbap pse {transport}_register', r'(?i)server.*is registered')

    def restart_if_needed(self) -> None:
        if not self.needs_restart:
            return

        logger.warning('Restarting both PBAP DUTs after incomplete test cleanup')
        pce_dut, pse_dut = self.pce.dut, self.pse.dut
        pce_dut.launch()
        pse_dut.launch()
        self.pce = BluetoothBoard(get_ready_shell(pce_dut), pce_dut)
        self.pse = BluetoothBoard(get_ready_shell(pse_dut), pse_dut)
        self.register_server()
        self.needs_restart = False

    def release_buffer(self, board: BluetoothBoard) -> None:
        already_dirty = self.needs_restart
        self.needs_restart = True
        status = board.exec_checked('pbap release_buf', (0, -errno.EINVAL))
        # Releasing an unsent buffer does not discard the shell's queued application parameters.
        self.needs_restart = already_dirty or status == 0

    def disconnect(self, board: BluetoothBoard, peer: BluetoothBoard) -> None:
        already_dirty = self.needs_restart
        self.needs_restart = True
        board.disconnect_acl(peer.addr)
        self.needs_restart = already_dirty


def prepare_boards(
    duts: list[DeviceAdapter],
    shells: list[Shell],
    *,
    pce_index: int,
    transports: tuple[str, ...],
) -> PbapBoards:
    if len(duts) != 2 or len(shells) != 2:
        pytest.fail('PBAP requires two DUTs reserved by Twister in one hardware map')
    pce = BluetoothBoard(shells[pce_index], duts[pce_index])
    pse = BluetoothBoard(shells[1 - pce_index], duts[1 - pce_index])
    boards = PbapBoards(pce, pse, transports)
    boards.register_server()
    return boards


@pytest.fixture
def pbap_acl(
    request: pytest.FixtureRequest, pbap_boards: PbapBoards
) -> tuple[BluetoothBoard, BluetoothBoard]:
    pbap_boards.restart_if_needed()
    pce, pse = pbap_boards.pce, pbap_boards.pse
    request.addfinalizer(lambda: pbap_boards.disconnect(pse, pce))
    request.addfinalizer(lambda: pbap_boards.disconnect(pce, pse))
    # Release any unsent buffers on both boards before disconnecting the transport.
    request.addfinalizer(lambda: pbap_boards.release_buffer(pse))
    request.addfinalizer(lambda: pbap_boards.release_buffer(pce))

    pse.iexpect('br clear all', 'Pairings successfully cleared')
    pce.iexpect('br clear all', 'Pairings successfully cleared')
    pce.connect_acl(pse)
    return pce, pse


@pytest.fixture
def pbap_pce(pbap_acl: tuple[BluetoothBoard, BluetoothBoard]) -> BluetoothBoard:
    return pbap_acl[0]


@pytest.fixture
def pbap_pse(pbap_acl: tuple[BluetoothBoard, BluetoothBoard]) -> BluetoothBoard:
    return pbap_acl[1]
