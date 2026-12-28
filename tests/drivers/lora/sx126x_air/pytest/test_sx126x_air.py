# SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
# SPDX-License-Identifier: Apache-2.0

"""Packets between an emulated SX1262 and an emulated SX1276, each in its own process."""

import random
import socket

import pytest
from twister_harness import DeviceAdapter

# Below the Linux ephemeral port range
UDP_PORT_MIN = 10000
UDP_PORT_MAX = 32000

# Real time, in seconds: far more than needed, for a loaded machine
TIMEOUT = 30


def find_free_udp_ports() -> int:
    """Return the first of two consecutive free UDP ports on the loopback interface."""
    for _ in range(100):
        port = random.randrange(UDP_PORT_MIN, UDP_PORT_MAX)
        try:
            with (
                socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as first,
                socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as second,
            ):
                first.bind(('127.0.0.1', port))
                second.bind(('127.0.0.1', port + 1))
        except OSError:
            continue
        return port
    raise RuntimeError('No free UDP ports')


def launch(node: DeviceAdapter, args: list[str]) -> None:
    node.generate_command()
    node.command += ['--rt', '--sx127x-air-nodes=2', *args]
    node.launch()


@pytest.mark.parametrize('sx1262_sends', [False, True], ids=['to_sx1262', 'from_sx1262'])
@pytest.mark.parametrize(
    'modem_args, length',
    [
        pytest.param(['--gfsk'], 32, id='gfsk'),
        pytest.param([], 32, id='lora'),
        # With its 12 bytes of parameters, more than the 256 data bytes a datagram holds
        pytest.param([], 255, id='lora_split'),
    ],
)
def test_packet(
    unlaunched_duts: list[DeviceAdapter], modem_args: list[str], length: int, sx1262_sends: bool
):
    sx1262, sx1276 = unlaunched_duts
    sender, receiver = (sx1262, sx1276) if sx1262_sends else (sx1276, sx1262)
    packet = bytes(range(length))
    args = [f'--sx127x-air-port={find_free_udp_ports()}', *modem_args]

    launch(receiver, [*args, '--sx127x-air-id=0'])
    receiver.readlines_until(regex='^Listening$', timeout=TIMEOUT)

    launch(sender, [*args, '--sx127x-air-id=1', f'--send={packet.hex()}'])
    sender.readlines_until(regex='^Sent ', timeout=TIMEOUT)

    received = receiver.readlines_until(regex='^Received: ', timeout=TIMEOUT)[-1]
    assert bytes.fromhex(received.removeprefix('Received: ')) == packet
