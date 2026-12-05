.. SPDX-FileCopyrightText: Copyright 2026 NXP
.. SPDX-License-Identifier: Apache-2.0

.. zephyr:board:: frdm_mcxw71

Overview
********

The FRDM-MCXW71 is a compact and scalable development board for rapid
prototyping of the MCX W71 wireless MCU. It offers easy evaluation of the MCX
W71's multiprotocol wireless support for Bluetooth LE, Zigbee, Thread and
Matter. The board includes an on-board MCU-Link debugger, industry standard
headers for easy access to the MCU’s I/Os, an accelerometer, a light sensor and
external SPI flash memory.

The MCX W71x family features a 96 MHz Arm® Cortex®-M33 core coupled with a
multiprotocol radio subsystem supporting Matter, Thread, Zigbee and Bluetooth
LE. The independent radio subsystem, with a dedicated core and memory, offloads
the main CPU, preserving it for the primary application and allowing firmware
updates to support future wireless standards.

Hardware
********

- MCXW71 Arm Cortex-M33 microcontroller running up to 96 MHz
- 1MB on-chip Flash memory unit
- 128 KB TCM RAM
- On-board MCU-Link debugger with CMSIS-DAP

For more information about the MCXW71 SoC and FRDM-MCXW71 board, see:

- `MCXW71 SoC Website`_
- `FRDM-MCXW71 Website`_

Supported Features
==================

.. zephyr:board-supported-hw::

Suspend-to-RAM
==============

Suspend-to-RAM is opt-in on ``frdm_mcxw71/mcxw716c`` application core0.
It uses MAIN Power Down, WAKE Deep Sleep and Radio Power Down.
Enable the ``powerdown`` power-state node and add it to ``cpu0``'s
``cpu-power-states``; the board's default sleep states are unchanged.
The supported configuration requires standalone secure internal-flash XIP,
``CONFIG_NXP_NBU=n``, software CRC dispatch (``CONFIG_CRC_HW_HANDLER=n``),
and factory ROM fast-wake eligibility without NPX/FLW reconstruction.

The MCXW71 Reference Manual, Rev. 3, sections 14.3.2 and 15.2 reserve the
first 16 KiB of STCM for ROM; section 14.3.2 also specifies initialization
on Power Down wake. Section 17.1's flash/SPI-NOR/kb API workspace lies within
that area. S2RAM therefore excludes ``[0x30000000, 0x30004000)`` and its
non-secure alias from every allocated application section. Kernel SRAM must
start at or above ``0x30004000``. The common PM test overlay uses 32 KiB at
``0x30008000`` so the same window also fits W72's larger reservation.

The ``s2ram_reserved`` DT node supplies both aliases to the retention logic
and final-ELF checker. The checker also rejects allocated sections in
powered-off banks or unsupported memory. Other live state may use retained
CTCM or STCM, including named regions; ``__noinit`` alone does not establish
retention or protect against ROM writes. Disable unused radio SMU2 in the
standalone S2RAM overlay. See the PM test README below for static bank selection.
Ordinary PM, cold ECC initialization and the default RAM layout are unchanged.

LPTMR0 through WUU supplies automatic timed wake. Enable system-managed
device PM to restore the default UART1 console through its MAIN power domain
and existing UART/PORT callbacks; applications do not repair UART or pinctrl
after resume. No extra UART0 connection or button is required. Other
MAIN-domain peripherals need their own register and pinctrl restoration
support. REGFILE1 REG[0] and REGFILE0 REG[6] are reserved
while S2RAM is enabled; REGFILE1 REG[1]/[2] are not modified. See
:zephyr_file:`tests/subsys/pm/power_mgmt_soc/README.rst` for the opt-in
retained-execution scenarios. These scenarios do not qualify actual POR/ECC
behavior or complete peripheral recovery.

Fetch Binary Blobs
******************

To support Bluetooth, frdm_mcxw71 requires fetching binary blobs, which can be
achieved by running the following command:

.. code-block:: console

   west blobs fetch hal_nxp -l "mcxw71"

.. note::

   The ``-l`` option takes a Python regular expression that is matched against
   each blob's path. Passing ``"mcxw71"`` limits the download to the blobs
   required by this board instead of fetching every NXP blob. Omit the option
   (``west blobs fetch hal_nxp``) to fetch all NXP blobs.

Programming and Debugging
*************************

.. zephyr:board-supported-runners::

Build and flash applications as usual (see :ref:`build_an_application` and
:ref:`application_run` for more details).

Configuring a Debug Probe
=========================

A debug probe is used for both flashing and debugging the board. This board is
configured by default to use the MCU-Link CMSIS-DAP Onboard Debug Probe.

Using LinkServer
----------------

Linkserver is the default runner for this board, and supports the factory
default MCU-Link firmware. Follow the instructions in
:ref:`mcu-link-cmsis-onboard-debug-probe` to reprogram the default MCU-Link
firmware. This only needs to be done if the default onboard debug circuit
firmware was changed. To put the board in ``DFU mode`` to program the firmware,
short jumper J5.

Using J-Link
------------

There are two options. The onboard debug circuit can be updated with Segger
J-Link firmware by following the instructions in
:ref:`mcu-link-jlink-onboard-debug-probe`.
To be able to program the firmware, you need to put the board in ``DFU mode``
by shortening the jumper JP5.
The second option is to attach a :ref:`jlink-external-debug-probe` to the
10-pin SWD connector (J12) of the board.
For both options use the ``-r jlink`` option with west to use the jlink runner.

.. code-block:: console

   west flash -r jlink

Configuring a Console
=====================

Connect a USB cable from your PC to J10, and use the serial terminal of your choice
(minicom, putty, etc.) with the following settings:

- Speed: 115200
- Data: 8 bits
- Parity: None
- Stop bits: 1

Application Building
====================

Openthread applications
-----------------------

.. zephyr-app-commands::
   :zephyr-app: samples/net/sockets/echo_server
   :board: frdm_mcxw71
   :goals: build
   :gen-args: -DEXTRA_CONF_FILE=ot.conf

.. zephyr-app-commands::
   :zephyr-app: samples/net/sockets/echo_client
   :board: frdm_mcxw71
   :goals: build
   :gen-args: -DEXTRA_CONF_FILE=ot.conf

Application Flashing
====================

Here is an example for the :zephyr:code-sample:`hello_world` application.

.. zephyr-app-commands::
   :zephyr-app: samples/hello_world
   :board: frdm_mcxw71/mcxw716c
   :goals: flash

Open a serial terminal, reset the board (press the RESET button), and you should
see the following message in the terminal:

.. code-block:: console

   *** Booting Zephyr OS build v3.7.0-xxx-xxxx ***
   Hello World! frdm_mcxw71/mcxw716c

Debugging
=========

Here is an example for the :zephyr:code-sample:`hello_world` application.

.. zephyr-app-commands::
   :zephyr-app: samples/hello_world
   :board: frdm_mcxw71/mcxw716c
   :goals: debug

Open a serial terminal, step through the application in your debugger, and you
should see the following message in the terminal:

.. code-block:: console

   *** Booting Zephyr OS build v3.7.0-xxx-xxxx ***
   Hello World! frdm_mcxw71/mcxw716c

Entering ISP Mode
=================

To boot the MCU in ISP mode, follow these steps:

   * Disconnect the ``FRDM-MCXW71`` board from all power sources.
   * Keep the ``SW3`` button on the board pressed, while connecting
     the board to the host computer USB port.
   * Release the ``SW3`` button. The MCXW72 MCU boots in ISP mode.
   * Reconnect any external power supply, if needed.

Flashing with Low Power Mode
============================

When running an application with low power mode enabled (``CONFIG_PM=y``), flashing
via the standard debug probe (MCU-Link or J-Link) may fail. This is because the
MCU enters low power states where the SWD debug interface becomes unresponsive.

To flash a board running a low power image, enter ISP mode (see ``Entering ISP Mode``).

NBU Flashing
============

BLE functionality requires to fetch binary blobs, so make sure to follow
the ``Fetch Binary Blobs`` section first.

Two images must be written to the board: one for the host (CM33) and one for the NBU (CM3).

- To flash the application (CM33) refer to the ``Application Flashing`` section above.

- To flash the NBU, follow the instructions below:

   * Install ``blhost`` from NXP's website. This is the tool that will allow you to flash the NBU.
   * Enter ISP mode (see ``Entering ISP Mode``).
   * Pick the NBU image for the protocols you need from the board's blobs folder
     (``<zephyr workspace>/modules/hal/nxp/zephyr/blobs/mcxw71/``), for example a
     BLE-only image or a dynamic BLE + 802.15.4 image, then flash it:

.. tabs::

   .. group-tab:: Windows

      .. code-block:: console

         blhost.exe -p COMxx -- receive-sb-file <nbu-image>

   .. group-tab:: Linux

      .. code-block:: console

         ./blhost -p /dev/ttyxx -- receive-sb-file <nbu-image>

Replace ``COMxx``/``ttyxx`` with the serial port used by your board and
``<nbu-image>`` with the file selected from the ``blobs/mcxw71/`` folder.

For more details:

.. _MCXW71 In-System Programming Utility:
   https://docs.nxp.com/bundle/AN14427/page/topics/introduction.html

.. _blhost Website:
   https://www.nxp.com/search?keyword=blhost&start=0

Troubleshooting
===============

.. include:: ../../common/segger-ecc-systemview.rst.inc

.. include:: ../../common/board-footer.rst.inc

References
**********

.. target-notes::

.. _MCXW71 SoC Website:
   https://www.nxp.com/products/processors-and-microcontrollers/arm-microcontrollers/general-purpose-mcus/mcx-arm-cortex-m/mcx-w-series-microcontrollers/mcx-w71x-secure-and-ultra-low-power-mcus-for-matter-thread-zigbee-and-bluetooth-le:MCX-W71X

.. _FRDM-MCXW71 Website:
   https://www.nxp.com/design/design-center/development-boards-and-designs/general-purpose-mcus/frdm-development-board-for-mcx-w71x-wireless-mcus:FRDM-MCXW71
