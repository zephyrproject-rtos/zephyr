.. SPDX-FileCopyrightText: Copyright (c) 2026 Chen Ren
.. SPDX-License-Identifier: Apache-2.0

.. zephyr:board:: ch32x035evt

Overview
********

The WCH CH32X035EVT is the official evaluation board for the CH32X035.
The SoC has a QingKe V4C RISC-V core and is clocked by the internal 48 MHz
HSI oscillator. The board provides a user LED on PA0 and a USART1 console
on PB10 (TX) / PB11 (RX) at 115200 baud.

Hardware
********

The SoC has no HSE, PLL, or LSI. It features four UARTs, three GPIO ports
with up to 24 pins each, one SPI, one I2C, a USB device, eight DMA channels,
an ADC, advanced and general timers, and a programmable I/O controller
(PIOC).

Supported Features
==================

.. zephyr:board-supported-hw::

Programming and Debugging
*************************

.. zephyr:board-supported-runners::

Applications for the ``ch32x035evt`` board target can be built and flashed
in the usual way (see :ref:`build_an_application` and
:ref:`application_run` for more details); however, an external programmer
such as a WCH-LinkE connected to the SWD pins is required since the board
does not have any built-in debug support.

.. zephyr-app-commands::
   :zephyr-app: samples/basic/blinky
   :board: ch32x035evt
   :goals: build flash

Debugging
=========

This board can be debugged via OpenOCD or ``minichlink``. Console messages
are written to USART1 by default, but can also be sent via the debug module
and read by an SDI compatible debugger such as ``minichlink``. See
:kconfig:option:`CONFIG_WCH_SDI_CONSOLE` for more.
