.. zephyr:board:: ch32x035evt

Overview
********

The WCH CH32X035EVT is the official evaluation board for the CH32X035
family (QingKe V4C RISC-V core running at a fixed 48 MHz HSI clock).
The board exposes the CH32X035 peripherals and provides a user LED on
PA0 and a USART1 console on PB10 (TX) / PB11 (RX) at 115200 baud.

Hardware
********

The QingKe V4C 32-bit RISC-V processor of the WCH CH32X035EVT is clocked by
the internal fixed 48 MHz HSI oscillator; the CH32X035 has no HSE, PLL or
LSI. The SoC features USART1-4, 3 GPIO ports with up to 24 pins each, SPI1,
I2C1, USB device, 8 DMA channels, ADC, advanced and general timers, and the
PIOC programmable IO controller.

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
