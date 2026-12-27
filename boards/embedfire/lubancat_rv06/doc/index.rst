.. zephyr:board:: lubancat_rv06

Overview
********

The EmbedFire LubanCat RV06 is a development board based on the Rockchip
RV1106 SoC. The ``lubancat_rv06/rv1106/scr1`` target runs Zephyr on the
32-bit Syntacore SCR1 RISC-V core. The Arm Cortex-A7 can run Linux and
load the Zephyr image into the SCR1's memory.

Hardware
********

The board configuration assumes a 297 MHz SCR1 clock and uses 256 KiB of
on-chip SRAM starting at ``0xff6c0000`` for code and data. The RISC-V machine
timer supplies the system tick. External interrupts reach the SCR1 through
the RV1106 interrupt multiplexer (INTMUX) and the SCR1 interrupt controller
(IPIC).

Supported Features
==================

.. zephyr:board-supported-hw::

Serial Console
==============

Zephyr uses UART0 with the M0 pin assignment. Connect a USB-to-UART adapter
to the board as shown below. See the `LubanCat RV06 user guide`_ for the
board pinout.

.. list-table::
   :header-rows: 1

   * - Board signal
     - RV1106 pin
     - Adapter
   * - UART0 TX
     - GPIO0_A1
     - RX
   * - UART0 RX
     - GPIO0_A0
     - TX
   * - Ground
     - GND
     - GND

Open a serial terminal at 115200 baud with 8 data bits, no parity, 1 stop
bit and no flow control. Make sure Linux does not use UART0 or its pins.

Programming and Debugging
*************************

Building Hello World
====================

Build the :zephyr:code-sample:`hello_world` sample on the development host.

.. zephyr-app-commands::
   :zephyr-app: samples/hello_world
   :board: lubancat_rv06/rv1106/scr1
   :goals: build

Running from Linux
==================

The board has no ``west flash`` runner. Use an RV1106 MCU loader on the
Cortex-A7 to copy the raw binary into SRAM and start the SCR1. The image
must be reloaded after a power cycle.

.. warning::

   Zephyr uses the entire SRAM range from ``0xff6c0000`` through ``0xff6fffff``.
   Some RV1106 Linux device trees assign part of this range to the image
   signal processor (ISP). Check the Linux device tree and ensure that no
   other driver or firmware uses this memory before loading Zephyr.

#. Boot Linux on the Cortex-A7 with the SRAM reserved for Zephyr. Stop any
   other firmware running on the SCR1.
#. Build `mcutool`_ using the Cortex-A7 Linux toolchain as described in its
   README. Copy the executable and ``build/zephyr/zephyr.bin`` to the same
   directory on the board.
#. Open the UART0 terminal before starting the SCR1 so that you can see the
   first line of output.
#. On the board, run the following command as root from that directory.

   .. code-block:: shell

      ./mcutool execute 0xff6c0000 zephyr.bin

.. note::

   HubLay's version of `mcutool`_ is based on `Yi Lu's RV1106 MCU loader`_.
   It enables the MCU core and RTC clocks before releasing the SCR1 from
   reset.

The expected output on UART0 is:

.. code-block:: text

   Hello World! lubancat_rv06/rv1106/scr1

.. _LubanCat RV06 user guide:
   https://doc.embedfire.com/linux/rv110x/quick_start/zh/latest/

.. _mcutool:
   https://github.com/HubLay/rv1106_load_mcu/tree/06c353842887cc00b22f2422e017a00db8091fda

.. _Yi Lu's RV1106 MCU loader:
   https://github.com/luyi1888/rv1106-mcu/tree/a72209af76abc32f5d88e1292cbb023a6b0ada9b
