.. SPDX-FileCopyrightText: Copyright 2026 NXP
.. SPDX-License-Identifier: Apache-2.0

.. zephyr:board:: frdm_mcxw72

Overview
********

The FRDM-MCXW72

The MCX W72x family features a 96 MHz Arm® Cortex®-M33 core coupled with a
multiprotocol radio subsystem supporting Matter, Thread, Zigbee and
Bluetooth LE. The independent radio subsystem, with a dedicated core and
memory, offloads the main CPU, preserving it for the primary application and
allowing firmware updates to support future wireless standards.

Hardware
********

- MCXW72 Arm Cortex-M33 microcontroller running up to 96 MHz
- 2MB on-chip Flash memory unit
- 256 KB TCM RAM
- On-board MCU-Link debugger with CMSIS-DAP

For more information about the MCXW72 SoC and FRDM-MCXW72 board, see:

- `MCXW72 SoC Website`_
- `FRDM-MCXW72 Website`_

Supported Features
==================

.. zephyr:board-supported-hw::

Suspend-to-RAM
==============

Suspend-to-RAM is opt-in on ``frdm_mcxw72/mcxw727c`` application core0.
It uses MAIN Power Down, WAKE Deep Sleep and Radio Power Down.
Enable the ``powerdown`` power-state node and add it to ``cpu0``'s
``cpu-power-states``; the board's default sleep states are unchanged.
The supported configuration requires standalone secure internal-flash XIP,
``CONFIG_NXP_NBU=n``, software CRC dispatch (``CONFIG_CRC_HW_HANDLER=n``),
and factory ROM fast-wake eligibility without NPX/FLW reconstruction.

The MCXW72 Reference Manual, Rev. 5, section 14.4.2 identifies the first
16 KiB of STCM initialized on Power Down wake, but section 15.2 reserves
the first 32 KiB for the bootloader and some ROM APIs. S2RAM uses the larger
documented range: ``[0x30000000, 0x30008000)`` and its non-secure alias.
Kernel SRAM must start at or above ``0x30008000``; the PM test overlay uses
32 KiB there. This is W72's own ROM requirement, not a bound borrowed from W71.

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

To support Bluetooth, frdm_mcxw72 requires fetching binary blobs, which can be
achieved by running the following command:

.. code-block:: console

   west blobs fetch hal_nxp -l "mcxw72"

.. note::

   The ``-l`` option takes a Python regular expression that is matched against
   each blob's path. Passing ``"mcxw72"`` limits the download to the blobs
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
configured by default to use the J-Link Onboard Debug Probe.

Using J-Link
------------

J-Link is the default runner for this board.
Follow the instructions in :ref:`mcu-link-jlink-onboard-debug-probe`
to reprogram the default MCU-Link firmware. This only needs to be done if
the default onboard debug circuit firmware was changed. To put the board
in ``DFU mode`` to program the firmware, short jumper JP5.
The second option is to attach a :ref:`jlink-external-debug-probe` to the
10-pin SWD connector (J12) of the board.

Using LinkServer
----------------

The onboard debug circuit can be updated with Linkserver firmware by following
the instructions in :ref:`mcu-link-cmsis-onboard-debug-probe`.
To be able to program the firmware, you need to put the board in ``DFU mode``
by shortening the jumper JP5.

Use the ``-r linkserver`` option with west to use the linkserver runner.

.. code-block:: console

   west flash -r linkserver

Configuring a Console
=====================

Connect a USB cable from your PC to J14, and use the serial terminal of your choice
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
   :board: frdm_mcxw72
   :goals: build
   :gen-args: -DEXTRA_CONF_FILE=ot.conf

.. zephyr-app-commands::
   :zephyr-app: samples/net/sockets/echo_client
   :board: frdm_mcxw72
   :goals: build
   :gen-args: -DEXTRA_CONF_FILE=ot.conf

Application Flashing
====================

Here is an example for the :zephyr:code-sample:`hello_world` application.

.. zephyr-app-commands::
   :zephyr-app: samples/hello_world
   :board: frdm_mcxw72
   :goals: flash

Open a serial terminal, reset the board (press the RESET button), and you should
see the following message in the terminal:

.. code-block:: console

   *** Booting Zephyr OS build v3.7.0-xxx-xxxx ***
   Hello World! frdm_mcxw72

Debugging
=========

Here is an example for the :zephyr:code-sample:`hello_world` application.

.. zephyr-app-commands::
   :zephyr-app: samples/hello_world
   :board: frdm_mcxw72
   :goals: debug

Open a serial terminal, step through the application in your debugger, and you
should see the following message in the terminal:

.. code-block:: console

   *** Booting Zephyr OS build v3.7.0-xxx-xxxx ***
   Hello World! frdm_mcxw72

Entering ISP Mode
=================

To boot the MCU in ISP mode, follow these steps:

   * Disconnect the ``FRDM-MCXW72`` board from all power sources.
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

- To flash the ``NBU Flashing``, follow the instructions below:

   * Install ``blhost`` from NXP's website. This is the tool that will allow you to flash the NBU.
   * Enter ISP mode (see ``Entering ISP Mode``).
   * Use the following command to flash NBU file:

.. tabs::

   .. group-tab:: DYN NBU - Windows

      .. code-block:: console
         :caption: Flash Dynamic NBU (BLE + 15.4) on Windows

         blhost.exe -p COMxx flash-erase-all 0
         blhost.exe -p COMxx flash-erase-all 2
         blhost.exe -p COMxx write-memory 0x48800000 <nbu-firmware.bin>

   .. group-tab:: DYN NBU - Linux

      .. code-block:: console
         :caption: Flash Dynamic NBU (BLE + 15.4) on Linux

         ./blhost -p /dev/ttyxx flash-erase-all 0
         /blhost -p /dev/ttyxx flash-erase-all 2
         /blhost -p /dev/ttyxx write-memory 0x48800000 <nbu-firmware.bin>

Please consider changing ``COMxx`` on Windows or ``ttyxx`` on Linux to the serial port used by your board.

The NBU files can be found in : ``<zephyr workspace>/modules/hal/nxp/zephyr/blobs/mcxw72/`` folder.

Troubleshooting
===============

.. include:: ../../common/segger-ecc-systemview.rst.inc

.. include:: ../../common/board-footer.rst.inc

References
**********

.. target-notes::

.. _MCXW72 SoC Website:
   https://www.nxp.com/products/processors-and-microcontrollers/arm-microcontrollers/general-purpose-mcus/mcx-arm-cortex-m/mcx-w-series-microcontrollers/mcx-w72x-secure-and-ultra-low-power-mcus-for-matter-thread-zigbee-and-bluetooth-le:MCX-W72X

.. _FRDM-MCXW72 Website:
