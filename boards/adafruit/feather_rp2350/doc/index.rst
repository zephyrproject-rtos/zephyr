.. SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
.. SPDX-License-Identifier: Apache-2.0

.. zephyr:board:: adafruit_feather_rp2350

Overview
********

The Adafruit Feather RP2350 is a development board based on the Raspberry Pi RP2350A. This board
definition covers `Adafruit product 6000`_, which has 8 MiB of QSPI flash and no PSRAM. The Zephyr
target ``adafruit_feather_rp2350/rp2350a/m33_0`` runs on Cortex-M33 core 0.

Board image by Liz Clark for Adafruit Industries, licensed under
`CC BY-SA 3.0 <https://creativecommons.org/licenses/by-sa/3.0/>`_.

Hardware
********

The board has Feather headers, a STEMMA QT I2C connector, a USB-C port, and an onboard red LED.
The HSTX connector is present on the board, but this board definition does not configure HSTX.

Supported Features
==================

.. zephyr:board-supported-hw::

Pin Mapping
===========

.. list-table:: Default Zephyr pin assignments
   :header-rows: 1

   * - Interface
     - Pins
   * - UART0 (``feather_serial``)
     - TX: GPIO0, RX: GPIO1 (115200 baud)
   * - I2C1 (``feather_i2c``)
     - SDA: GPIO2, SCL: GPIO3 (shared with STEMMA QT)
   * - SPI0 (``feather_spi``)
     - SCK: GPIO22, MOSI: GPIO23, MISO: GPIO20
   * - ADC (``feather_adc``)
     - A0: GPIO26, A1: GPIO27, A2: GPIO28, A3: GPIO29
   * - Red LED (``led0``)
     - GPIO7 (active high, shared with the D13 header position)

The board does not assign a default SPI chip-select pin. For a peripheral that uses a GPIO chip
select, configure ``cs-gpios`` in the application's devicetree overlay.

In the ``feather_header`` GPIO map, index 11 (the standard Feather D4 position) maps to GPIO8,
labeled ``PCS`` on the board. This pin is available as GPIO on the version without PSRAM.

USB Console
===========

The default Zephyr console uses USB CDC ACM over the USB-C port. The UART0 TX and RX pins on
the Feather header are a separate serial interface.

Programming and Debugging
*************************

.. zephyr:board-supported-runners::

Flashing
========

To enter the UF2 bootloader, connect the board over USB, hold **Boot**, press and release
**Reset**, then release **Boot**. The board appears as a USB mass storage device.

For example, build and flash the :zephyr:code-sample:`blinky` sample:

.. zephyr-app-commands::
   :zephyr-app: samples/basic/blinky
   :board: adafruit_feather_rp2350/rp2350a/m33_0
   :goals: build flash

Alternatively, copy :file:`build/zephyr/zephyr.uf2` to the mounted USB drive.

Debugging
=========

The board has a 3-pin JST SH SWD debug connector. It can be used with the `Raspberry Pi Debug
Probe`_ or another CMSIS-DAP adapter through OpenOCD. Use the Raspberry Pi fork of OpenOCD, which
supports the RP2350.

.. zephyr-app-commands::
   :zephyr-app: samples/basic/blinky
   :board: adafruit_feather_rp2350/rp2350a/m33_0
   :goals: debug

To flash over SWD instead of UF2, use ``west flash --runner openocd``. J-Link, pyOCD and probe-rs
are also configured.

References
**********

- `Adafruit Feather RP2350 pinout <https://learn.adafruit.com/adafruit-feather-rp2350/pinouts>`_
- `Raspberry Pi RP2350 datasheet <https://datasheets.raspberrypi.com/rp2350/rp2350-datasheet.pdf>`_

.. _Adafruit product 6000: https://www.adafruit.com/product/6000

.. _Raspberry Pi Debug Probe:
   https://www.raspberrypi.com/documentation/microcontrollers/debug-probe.html
