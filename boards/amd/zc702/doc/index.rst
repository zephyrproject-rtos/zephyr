.. Copyright (c) 2026 Ozan Ağma
.. SPDX-License-Identifier: Apache-2.0

.. zephyr:board:: zc702

Overview
********

The `AMD ZC702 Evaluation Kit`_ is a development board for the AMD (formerly Xilinx) Zynq 7000 SoC.
It is built around the XC7Z020-1CLG484C device, which combines a dual-core Arm Cortex-A9 processing
system (PS) with 7-series programmable logic (PL) on a single die.

Zephyr runs on the first Cortex-A9 core of the processing system.

Hardware
********

- XC7Z020-1CLG484C SoC, Cortex-A9 cores running at 666.67 MHz
- 1 GB DDR3 memory (32-bit)
- 128 Mb quad-SPI flash
- USB-UART bridge (Silicon Labs CP2103) connected to PS UART1 (MIO48/49)
- 10/100/1000 Mbit/s Ethernet (Marvell 88E1116R PHY, RGMII on MIO16-27)
- SD card slot, USB 2.0 OTG, I2C bus with an 8-channel I2C multiplexer
- PS user LED DS23 (MIO10) and PS user push buttons SW13 (MIO14) and SW14 (MIO12)
- Two FMC low pin count connectors, PMOD headers and further user I/O connected to the PL

For details, see the `ZC702 Evaluation Board User Guide (UG850)`_.

Supported Features
==================

.. zephyr:board-supported-hw::

Only the processing system peripherals listed above are described in the board devicetree. The
pin multiplexing of the Ethernet and GPIO MIO pins is configured by the boot loader (see below).

Programming and Debugging
*************************

The Zynq 7000 SoC needs to be initialized (clocks, DDR memory, MIO pins) before a Zephyr application
can run. This can be done in a number of ways, for example with the AMD First Stage Boot Loader
(FSBL), the AMD Vivado generated ``ps7_init.tcl`` JTAG script, or the Das U-Boot Secondary Program
Loader (SPL).

Flashing
========

The ``xsdb`` runner loads an application via JTAG with the ``xsdb`` tool of AMD Vitis, which has to
be in the ``PATH``. It resets the system, optionally programs the PL with a bitstream, initializes
the processing system with the ``ps7_init.tcl`` script of a ZC702 hardware design and starts the
application on CPU0. ``ps7_init.tcl`` is part of any hardware design exported from Vivado for the
ZC702, e.g. inside the ``.xsa`` file.

Connect the USB JTAG and USB-UART ports to the host, set the boot mode switch (SW16) to JTAG boot as
described in UG850 and power on the board. Build and flash the :zephyr:code-sample:`hello_world`
application:

.. zephyr-app-commands::
   :zephyr-app: samples/hello_world
   :board: zc702
   :goals: build flash
   :flash-args: --param ps7_init /path/to/ps7_init.tcl

To program the PL as well, add ``--bitstream /path/to/design.bit``. A remote ``hw_server`` is
selected with the ``HW_SERVER_URL`` environment variable, e.g. ``TCP:<host>:3121``.

Open a serial terminal (115200 8N1) on the USB-UART port to see the output:

.. code-block:: console

   *** Booting Zephyr OS build vx.xx.x-xxx-gxxxxxxxxxxxx ***
   Hello World! zc702/xc7z020

Debugging
=========

``west debug`` performs the same steps without starting the application, sets a breakpoint at
``main`` and leaves an interactive ``xsdb`` session open:

.. zephyr-app-commands::
   :zephyr-app: samples/hello_world
   :board: zc702
   :goals: debug
   :debug-args: --param ps7_init /path/to/ps7_init.tcl

.. _AMD ZC702 Evaluation Kit:
   https://www.amd.com/en/products/adaptive-socs-and-fpgas/evaluation-boards/ek-z7-zc702-g.html

.. _ZC702 Evaluation Board User Guide (UG850):
   https://docs.amd.com/v/u/en-US/ug850-zc702-eval-bd
