.. Copyright (c) 2026 Process Mission
.. SPDX-License-Identifier: Apache-2.0

.. zephyr:board:: weact_esp32s31_a

Overview
********

WeAct ESP32-S31-A is a development board based on the ESP32-S31-WROOM-3
module, which carries the ESP32-S31, a dual-core RISC-V SoC with 2.4 GHz
Wi-Fi 6, Bluetooth 5.4 (LE and BR/EDR) and IEEE 802.15.4 connectivity,
16 MB of flash and 16 MB of PSRAM.

For more information, check the `WeAct ESP32-S31-A Hardware`_.

.. image:: img/weact_esp32s31_a.webp
   :align: center
   :alt: WeAct ESP32-S31-A development board

Hardware
********

The board exposes two USB Type-C ports: USB@FS provides the built-in
USB Serial/JTAG controller used for flashing, debugging and the serial
console, and USB@HS is wired to the USB 2.0 High-Speed OTG interface,
which is enabled as a USB device controller. UART0 is available on
GPIO58 (TX) and GPIO59 (RX) at 115200 baud.

An addressable WS2812 RGB LED is driven from GPIO42 through the RMT
peripheral. The BOOT button is on GPIO61 and the user KEY button is on
GPIO43, both active low with pull-ups. A microSD card slot is connected
to GPIO24 (CLK), GPIO25 (CMD) and GPIO20-GPIO23 (D0-D3).

Most of the remaining I/O pins are broken out to the H1, H2 and H3
headers. The board has no Ethernet PHY, audio codec or CAN transceiver.

.. include:: ../../../espressif/common/soc-esp32s31-features.rst
   :start-after: espressif-soc-esp32s31-features

Supported Features
==================

.. zephyr:board-supported-hw::

System Requirements
*******************

.. include:: ../../../espressif/common/system-requirements.rst
   :start-after: espressif-system-requirements

Programming and Debugging
*************************

.. zephyr:board-supported-runners::

.. include:: ../../../espressif/common/building-flashing.rst
   :start-after: espressif-building-flashing

.. include:: ../../../espressif/common/board-variants.rst
   :start-after: espressif-board-variants

Debugging
=========

.. include:: ../../../espressif/common/openocd-debugging.rst
   :start-after: espressif-openocd-debugging

References
**********

.. target-notes::

.. _WeAct ESP32-S31-A Hardware:
   https://github.com/WeActStudio/WeActStudio.ESP32S31-A
