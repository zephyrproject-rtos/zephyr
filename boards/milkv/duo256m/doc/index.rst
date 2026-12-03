.. SPDX-License-Identifier: Apache-2.0

.. zephyr:board:: milkv_duo256m

Overview
********

The Milk-V Duo 256M is a small development board based on the Sophgo SG2002 SoC
with 256 MB of DRAM. The SoC can boot either an Arm Cortex-A53 or a RISC-V core
as its main core. Zephyr currently supports the Cortex-A53.

.. image:: img/milkv_duo256m.webp
   :align: center
   :alt: Milk-V Duo 256M

See the `Milk-V Duo 256M documentation`_ for the pinout.

Hardware
********

Supported Features
==================

.. zephyr:board-supported-hw::

Serial Port
===========

The console is UART0 at 115200 8N1, with 3.3 V levels: TX on pin 16 (GP12), RX on
pin 17 (GP13) and ground on pin 18.

Programming and Debugging
*************************

.. zephyr:board-supported-runners::

There is no ``west flash`` or ``west debug`` support for this board.

Selecting the Cortex-A53
========================

Connect pin 35 (Boot-Switch) to ground before powering the board.

Building
========

.. zephyr-app-commands::
   :zephyr-app: samples/hello_world
   :board: milkv_duo256m/sg2002/a53
   :goals: build

Preparing the SD Card
=====================

Zephyr is started by the U-Boot of the vendor SD card image for Arm. Download
``milkv-duo256m-glibc-arm64-sd_<version>.img.zip`` from the
`Milk-V Duo SDK releases`_ page, extract it and write the image to a microSD
card. Writing the image erases the card. On Linux, replace ``/dev/sdX`` with the
device of the card:

.. code-block:: console

   unzip milkv-duo256m-glibc-arm64-sd_<version>.img.zip
   sudo dd if=milkv-duo256m-glibc-arm64-sd_<version>.img of=/dev/sdX bs=4M conv=fsync

These instructions were tested with version ``v2.0.1`` of the image.

Flashing
========

Copy ``zephyr.bin`` to the ``boot`` partition of the card, insert the card and
power the board. Press a key on the serial console during startup to stop at the
U-Boot prompt, then run:

.. code-block:: console

   fatload mmc 0 0x80200000 zephyr.bin
   dcache flush; dcache off
   icache flush; icache off
   go 0x80200000

The following output appears on the console for ``samples/hello_world``:

.. code-block:: console

   *** Booting Zephyr OS build vx.x.x ***
   Hello World! milkv_duo256m/sg2002/a53

Applications built with :kconfig:option:`CONFIG_REBOOT` can reset the board with
:c:func:`sys_reboot`, which uses the PSCI interface of the Arm trusted firmware.

References
**********

.. target-notes::

.. _Milk-V Duo 256M documentation:
   https://milkv.io/docs/duo/getting-started/duo256m

.. _Milk-V Duo SDK releases:
   https://github.com/milkv-duo/duo-buildroot-sdk-v2/releases
