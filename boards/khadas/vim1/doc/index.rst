.. zephyr:board:: vim1

Overview
********

The Khadas VIM1 is a single-board computer with an Amlogic S905X (Meson GXL)
SoC. This Zephyr port targets the VIM1 Basic, which has 2 GB of RAM, 8 GB of
eMMC and an AP6212 wireless module, and runs on a single core.

.. figure:: images/vim1.webp
   :align: center
   :alt: Khadas VIM1 Basic

   Khadas VIM1 Basic

Hardware
********

* Amlogic S905X (Meson GXL) SoC with four Arm Cortex-A53 cores
* Arm Mali-450 GPU
* 2 GB DDR3 memory
* 8 GB eMMC storage and a microSD card slot
* 10/100 Mbps Ethernet (RJ45)
* Wi-Fi 802.11 b/g/n and Bluetooth 4.2 (AP6212 module)
* Two USB 2.0 Type-A host ports and one USB Type-C port for data, OTG,
  and 5V power input
* HDMI 2.0 output
* 40-pin GPIO header exposing the ``uart_ao`` debug console, I2C, I2S, SPDIF,
  PWM, ADC, and GPIOs
* Power, Function, and Reset buttons, IR receiver, and LEDs

Supported Features
==================

.. zephyr:board-supported-hw::

The devicetree lists all four CPU cores. By default, Zephyr runs on the boot
Cortex-A53 and uses the Arm architected timer, GIC-400 interrupt controller,
and ``uart_ao`` console.

Connections and IOs
===================

Connect to the ``uart_ao`` debug console on the 40-pin GPIO header. Set the
terminal to 115200 baud with 8 data bits, no parity, and 1 stop bit.

.. list-table:: Debug UART Pinout (40-Pin GPIO Header)
   :widths: 15 25 25 35
   :header-rows: 1

   * - Pin
     - Header Signal
     - SoC Pin
     - Function
   * - 17
     - ``GND``
     - N/A
     - Ground
   * - 18
     - ``Linux_RX``
     - ``GPIOAO_1``
     - ``uart_ao`` RX
   * - 19
     - ``Linux_TX``
     - ``GPIOAO_0``
     - ``uart_ao`` TX

The UART driver supports polling. Enable
:kconfig:option:`CONFIG_UART_INTERRUPT_DRIVEN` for interrupt-driven operation.
Zephyr configures the ``uart_ao`` baud rate from the 24 MHz crystal; U-Boot
must leave the UART bus clock enabled and the ``uart_ao`` pins muxed.

Programming and Debugging
*************************

Load Zephyr at ``0x08000000`` in U-Boot. The 64 MiB RAM window avoids the
boot firmware reservations; it ends at ``0x0bffffff``, below the Meson GX
BL31 reservation at ``0x10000000``.

Use a U-Boot build with ``dcache``, ``icache``, and ``go``. If you build U-Boot
yourself, set ``CONFIG_CMD_CACHE=y`` to include the cache commands.

Building and Running Zephyr
===========================

From the Zephyr source directory, build :zephyr:code-sample:`hello_world`.

.. zephyr-app-commands::
   :zephyr-app: samples/hello_world
   :host-os: unix
   :board: vim1
   :goals: build

TFTP
----

Load the raw binary over TFTP at the U-Boot prompt. Turn off both caches
before jumping to Zephyr. On Arm64, ``dcache off`` also disables the MMU for
Zephyr's early boot code.

.. code-block:: console

   => tftpboot 0x08000000 zephyr.bin
   => dcache off
   => icache off
   => go 0x08000000

Console Output
--------------

Hello World prints the Zephyr version and board target on ``uart_ao``.

.. code-block:: none

   *** Booting Zephyr OS build v4.5.99 ***
   Hello World! vim1/s905x

Debugging
=========

No debug runner is configured. Use the ``uart_ao`` console at 115200 baud for
diagnostics.

References
**********

* `Khadas VIM1 product page`_
* `Khadas VIM1 documentation`_

.. _Khadas VIM1 product page:
   https://www.khadas.com/vim1
.. _Khadas VIM1 documentation:
   https://docs.khadas.com/products/sbc/vim1/start
