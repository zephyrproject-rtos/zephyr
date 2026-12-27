.. zephyr:code-sample:: eth-ipc
   :name: IPC Ethernet
   :relevant-api: ethernet eth_bridge ipc

   Give a second core its own place on the LAN through an Ethernet link over the IPC service.

Overview
********

The ``zephyr,ipc-ethernet`` driver connects two cores with a point-to-point
Ethernet link. Each frame is one message on an :ref:`IPC service <ipc_service>`
endpoint, so the link works with any IPC service backend, for example ICMsg
over shared memory and MBOX channels. The backend does the handshake between
the cores, so the link comes up in either boot order and again after either
core restarts.

This sample has two applications:

``host``
  Runs on the core that owns the Ethernet port. It bridges the port with the
  IPC link and gets its own address by DHCP on the bridge.

``remote``
  Runs on the other core, which has no Ethernet port. It gets its address by
  DHCP through the host's bridge, so it appears on the LAN with its own MAC and
  IP address and answers ping.

.. code-block:: none

   LAN <--> Ethernet port --+
                            +-- bridge (host, DHCP)
   IPC Ethernet link -------+
          ^
          | IPC service (e.g. ICMsg: shared RAM + MBOX)
          v
   IPC Ethernet link (remote, DHCP)

Requirements
************

* :zephyr:board:`nucleo_h745zi_q`, with jumpers JP6 and JP7 fitted (they connect
  the Ethernet PHY, see UM2408)
* An Ethernet cable to a LAN with a DHCP server
* Both cores enabled at reset (option bytes BCM7 and BCM4 set, the default)
* A USB-to-serial adapter for the M4 console, which is on UART8 (TX PE1,
  RX PE0, 115200 baud)

On this board the link uses ICMsg over SRAM4, split into one 32 KiB region per
direction, with the hardware semaphores (HSEM) as MBOX. The M7 caches SRAM4,
so both sides set ``dcache-alignment``. ICMsg reads each message into a buffer
on its work queue stack and stalls on a larger message, so both apps raise
:kconfig:option:`CONFIG_PBUF_RX_READ_BUF_SIZE` to a full frame and
:kconfig:option:`CONFIG_IPC_SERVICE_BACKEND_ICMSG_WQ_STACK_SIZE` to hold it.

ICMsg carries one endpoint per instance; to share the instance with other IPC
users, use ICBMsg instead. The remote enables the RNG, which both cores share
through a hardware semaphore, for its random MAC address.

Building and Running
********************

Build and flash the host application for the M7:

.. zephyr-app-commands::
   :zephyr-app: samples/drivers/ethernet/eth_ipc/host
   :board: nucleo_h745zi_q/stm32h745xx/m7
   :goals: build flash
   :compact:

Build and flash the remote application for the M4:

.. zephyr-app-commands::
   :zephyr-app: samples/drivers/ethernet/eth_ipc/remote
   :board: nucleo_h745zi_q/stm32h745xx/m4
   :goals: build flash
   :compact:

Reset the board. Both cores print their address once DHCP completes, and both
addresses answer ping from the LAN.

Sample Output
=============

Host (M7, ST-LINK virtual COM port):

.. code-block:: console

   [00:00:00.050,000] <inf> phy_mii: PHY (0) ID 7C131
   [00:00:00.051,000] <inf> eth_ipc: link up
   host: bridge port ethernet@40028000: 0
   [00:00:00.051,000] <inf> net_eth_bridge: Bridge 1 is setup
   host: bridge port ethernet: 0
   [00:00:00.051,000] <inf> net_eth_bridge: Bridge 1 is active
   host: bridge up: 0
   [00:00:01.552,000] <inf> phy_mii: PHY (0) Link speed 100 Mb, full duplex
   [00:00:05.059,000] <inf> net_dhcpv4: Received: 192.0.2.10
   host: bridge address 192.0.2.10

Remote (M4, UART8):

.. code-block:: console

   remote: DHCP started
   [00:00:00.001,000] <inf> eth_ipc: link up
   [00:00:04.009,000] <inf> net_dhcpv4: Received: 192.0.2.11
   remote: address 192.0.2.11

Other Boards
************

Add an overlay for each core with an IPC instance and a ``zephyr,ipc-ethernet``
child node. The two instances use the same shared memory and MBOX channels,
with ``tx`` and ``rx`` swapped. See the overlays in ``host/boards`` and
``remote/boards``.
