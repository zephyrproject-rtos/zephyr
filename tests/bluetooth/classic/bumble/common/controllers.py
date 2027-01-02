# Copyright 2021-2022 Google LLC
# Copyright 2025 NXP
#
# SPDX-License-Identifier: Apache-2.0

import asyncio
import logging
import secrets
import socket
import sys

import bumble.logging
from bt_sim_controller import bt_sim_controller as Controller
from bumble.core import PhysicalTransport
from bumble.link import LocalLink
from bumble.transport import open_transport
from bumble.transport.tcp_server import open_tcp_server_transport_with_socket

logger = logging.getLogger(__name__)


class sim_link(LocalLink):
    """Bumble's link, with the source address of LE data that the receiver knows.

    Bumble gives the random address of the sender as the source of LE data, while
    the receiver knows the connection by the address it was made with: the public
    address of a device that uses its public address.
    """

    def send_acl_data(self, sender_controller, destination_address, transport, data):
        connection = None
        if transport == PhysicalTransport.LE:
            connection = sender_controller.le_connections.get(destination_address)
        if connection is None:
            super().send_acl_data(sender_controller, destination_address, transport, data)
            return

        destination = self.find_le_controller(destination_address)
        if destination is not None:
            asyncio.get_running_loop().call_soon(
                destination.on_link_acl_data, connection.self_address, transport, data
            )


def generate_unique_bd_address(existing_addresses: set) -> str:
    """Generate a unique Bluetooth device address.

    Args:
        existing_addresses: Set of already allocated BD addresses

    Returns:
        A unique BD address string in format XX:XX:XX:XX:XX:XX
    """
    prefix = '00:00:01'
    max_attempts = 1000

    for _ in range(max_attempts):
        suffix = ':'.join([f'{secrets.randbelow(256):02X}' for _ in range(3)])
        public_address = f'{prefix}:{suffix}'
        if public_address not in existing_addresses:
            existing_addresses.add(public_address)
            return public_address

    raise RuntimeError("Failed to generate unique BD address after maximum attempts")


def validate_bd_address(bd_address: str) -> bool:
    """Validate BD address format.

    Args:
        bd_address: BD address string to validate

    Returns:
        True if valid, False otherwise
    """
    parts = bd_address.split(':')
    if len(parts) != 6:
        return False

    for part in parts:
        if len(part) != 2:
            return False
        try:
            int(part, 16)
        except ValueError:
            return False

    return True


async def open_controller_transport(transport_name: str):
    """Open a controller transport.

    A ``tcp-server:<host>:0`` transport is bound to a port chosen by the
    kernel, so several controller processes can start concurrently without
    racing for a free port. It needs an explicit host: Bumble's ``_`` and an
    empty host mean every interface, and a simulated controller should not be
    reachable from the network.

    Args:
        transport_name: Transport connection string

    Returns:
        Tuple of (transport, port); port is None unless this is a TCP server
    """
    scheme, _, spec = transport_name.partition(':')
    if scheme != 'tcp-server':
        return await open_transport(transport_name), None

    host, _, port = spec.rpartition(':')
    if int(port) != 0:
        return await open_transport(transport_name), int(port)

    if host in ('_', ''):
        raise ValueError("tcp-server port 0 needs an explicit host, e.g. 127.0.0.1")

    sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    sock.bind((host, 0))
    transport = await open_tcp_server_transport_with_socket(sock)
    return transport, sock.getsockname()[1]


async def create_controller(
    index: int, transport_name: str, link, bd_addresses: set, custom_bd_address: str = None
):
    """Create and configure a single controller.

    Args:
        index: Controller index number
        transport_name: Transport connection string
        link: Shared link object for controllers
        bd_addresses: Set of allocated BD addresses

    Returns:
        Tuple of (transport, controller)
    """
    transport, port = await open_controller_transport(transport_name)

    if custom_bd_address:
        if not validate_bd_address(custom_bd_address):
            raise ValueError(f"Invalid BD address format: {custom_bd_address}")
        if custom_bd_address in bd_addresses:
            raise ValueError(f"Duplicate BD address: {custom_bd_address}")
        public_address = custom_bd_address
        bd_addresses.add(public_address)
    else:
        public_address = generate_unique_bd_address(bd_addresses)

    controller = Controller(
        f'HCI{index}',
        host_source=transport.source,
        host_sink=transport.sink,
        link=link,
        public_address=public_address,
    )

    logger.info(f"HCI{index} BD Address {public_address} port {port}")
    # Ready line for whoever started this process: the transport is listening
    # by now, and this is the only way to learn a kernel-chosen port. Logging
    # goes to stderr, so stdout carries nothing but these lines.
    print(f"HCI{index} {public_address} {port if port is not None else '-'}", flush=True)

    return transport, controller


async def async_sim_controllers():
    """Initialize and run Bluetooth simulation controllers."""
    if len(sys.argv) < 2:
        logger.error(
            "No transport provided. Usage: controllers.py <transport1@bd_address1> \
                     [transport2@bd_address2] ..."
        )
        return

    link = sim_link()
    transports: list = []
    controllers: list = []
    bd_addresses: set = set()

    try:
        # Create all controllers
        for index, arg in enumerate(sys.argv[1:]):
            parts = arg.rsplit('@', 1)
            transport_name = parts[0]
            custom_bd_address = parts[1] if len(parts) > 1 else None

            transport, controller = await create_controller(
                index, transport_name, link, bd_addresses, custom_bd_address
            )
            transports.append(transport)
            controllers.append(controller)

        logger.info(f"Successfully initialized {len(controllers)} controller(s)")

        # Keep running until interrupted
        await asyncio.get_running_loop().create_future()

    except Exception as e:
        logger.error(f"Error during controller initialization: {e}", exc_info=True)
    finally:
        # Cleanup transports
        for transport in transports:
            try:
                transport.close()
            except Exception as e:
                logger.warning(f"Error closing transport: {e}")


def main():
    """Main entry point for the Bluetooth controller simulator."""
    bumble.logging.setup_basic_logging(default_level="DEBUG")

    try:
        asyncio.run(async_sim_controllers())
    except KeyboardInterrupt:
        logger.info("Shutting down controllers...")
    except Exception as e:
        logger.error(f"Fatal error: {e}", exc_info=True)
        sys.exit(1)


if __name__ == '__main__':
    main()
