.. SPDX-FileCopyrightText: Copyright (c) 2026 Texas Instruments Incorporated
.. SPDX-License-Identifier: Apache-2.0

.. zephyr:board:: am261x_lp

Overview
********

The AM261x LaunchPad is a development board based on the AM2612 SoC, which
contains a dual-core Cortex-R5F cluster running at up to 500 MHz, 1.5 MB of
on-chip SRAM and two OSPI interfaces. The board includes an OSPI NOR flash,
DIP switches for boot mode selection, an XDS110 debug probe and two
BoosterPack headers.

More information can be found at the `AM261x LaunchPad product page`_ and in the
`AM261x Technical Reference Manual`_.

Hardware
********

* Processor: dual-core Arm Cortex-R5F at up to 500 MHz, 128 KB ATCM and
  128 KB BTCM per core in dual-core mode
* Memory: 1.5 MB on-chip L2 SRAM (OCRAM)
* Debug: XDS110 JTAG emulator with a virtual COM port connected to UART0

The two cores are available as separate board targets:

* ``am261x_lp/am2612/r5f0_0``: R5FSS0 core 0
* ``am261x_lp/am2612/r5f0_1``: R5FSS0 core 1

Supported Features
==================

.. zephyr:board-supported-hw::

System Clock
============

Each core uses its own RTI instance as the system timer: RTI0 for core 0 and
RTI1 for core 1. The RTI functional clock is the 25 MHz XTALCLK, the reset
default, which the RTI timer driver divides by 2.

Serial Port
===========

UART0 is used as console on both cores and is routed to the XDS110 virtual COM
port. The default settings are 115200 baud, 8 data bits, no parity and 1 stop
bit. The UART0 functional clock (160 MHz, DPLL_PER_HSDIV0_CLKOUT2) is set up by
the secondary bootloader (SBL).

Memory Map
==========

Zephyr runs from OCRAM. The vector table is placed at address ``0x0`` in the
ATCM of the core.

.. list-table::
   :header-rows: 1

   * - Target
     - SRAM
   * - ``r5f0_0``
     - ``0x70000000`` - ``0x700fffff`` (1 MB, L2OCRAM banks 0 and 1)
   * - ``r5f0_1``
     - ``0x70100000`` - ``0x7017ffff`` (512 KB, L2OCRAM bank 2)


Programming and Debugging
*************************

The AM2612 boot ROM loads a secondary bootloader that sets up the PLLs and
peripheral clocks before Zephyr starts. Install the `AM261x MCU+ SDK`_ which
provides prebuilt SBLs and the flashing tools.

Building
========

.. zephyr-app-commands::
   :zephyr-app: samples/hello_world
   :board: am261x_lp/am2612/r5f0_0
   :goals: build

Loading through JTAG
====================

The SBL_NULL bootloader initializes the SoC and leaves the cores idle, so that
an application can be loaded into RAM with a debugger.

#. Set the boot mode switches to UART boot mode and power cycle the board.

#. Flash SBL_NULL to the OSPI flash, from ``<mcu_plus_sdk>/tools/boot``:

   .. code-block:: console

      python uart_uniflash.py -p /dev/ttyACM0 --cfg=sbl_prebuilt/am261x-lp/default_sbl_null.cfg

#. Set the boot mode switches to OSPI boot mode and power cycle the board.

#. Load and run the application on the selected core through the on-board
   XDS110 and OpenOCD:

   .. zephyr-app-commands::
      :zephyr-app: samples/hello_world
      :board: am261x_lp/am2612/r5f0_0
      :goals: flash

   The image is loaded into RAM, so it has to be loaded again after a power
   cycle.

The boot mode switch settings are described in the `AM261x LaunchPad User Guide`_.

.. note::
   Some AM261x LaunchPads are populated with a GigaDevice GD25LX256 OSPI flash
   instead of the Macronix MX25UW064 the prebuilt SBLs are configured for. On
   these boards, rebuild the flash writer and the SBL with GD25LX256 selected in
   SysConfig and boot with the OSPI 8S boot mode.

Debugging
=========

The ``debug`` goal loads the application and starts a GDB session on the
selected core:

.. zephyr-app-commands::
   :zephyr-app: samples/hello_world
   :board: am261x_lp/am2612/r5f0_0
   :maybe-skip-config:
   :goals: debug

.. note::
   AM261x support is available in `upstream OpenOCD`_.

References
**********

.. target-notes::

.. _AM261x LaunchPad product page:
   https://www.ti.com/tool/LP-AM261

.. _AM261x Technical Reference Manual:
   https://www.ti.com/lit/ug/sprujb6b/sprujb6b.pdf

.. _AM261x MCU+ SDK:
   https://www.ti.com/tool/MCU-PLUS-SDK-AM261X

.. _AM261x LaunchPad User Guide:
   https://www.ti.com/lit/pdf/SPRUJF1

.. _upstream OpenOCD:
   https://github.com/openocd-org/openocd
