.. zephyr:board:: opi_plus2e

Overview
********

The Xunlong Orange Pi Plus 2E uses the Allwinner H3 SoC with four Arm Cortex-A7
cores and 2 GiB of DDR3 memory. Zephyr uses one core and UART0 for the console.

Supported Features
******************

.. zephyr:board-supported-hw::

Programming and Debugging
*************************

Use a bootloader that initializes DDR3 and UART0 before starting Zephyr.
For U-Boot, use the ``orangepi_plus2e_defconfig`` target and follow the
`U-Boot Allwinner instructions <https://docs.u-boot.org/en/latest/board/allwinner/sunxi.html>`_.

Building
========

.. zephyr-app-commands::
   :zephyr-app: samples/hello_world
   :board: opi_plus2e/sun8i_h3
   :goals: build

Loading with U-Boot
===================

Connect the serial console to UART0 at 115200 baud, 8N1. The following example
assumes a FAT partition at ``mmc 0:1`` containing ``/boot/zephyr.bin``.
Check that the load region starting at ``0x40000000`` is available before loading
the image. Start it only if the load succeeds.

.. code-block:: console

   => fatload mmc 0:1 0x40000000 /boot/zephyr.bin
   => go 0x40000000
