.. SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
.. SPDX-License-Identifier: Apache-2.0

.. zephyr:board:: heltec_wifi_lora32_v4

Overview
********

Heltec WiFi LoRa 32 (V4) is a development board from Heltec Automation(TM) built around an
ESP32-S3R2 and a Semtech SX1262 LoRa transceiver. It keeps the form factor and header pinout of
the WiFi LoRa 32 (V3) and adds an external RF front-end module, more memory, a solar input and a
GNSS connector. See the `Heltec WiFi LoRa 32 (V4) pages`_ for more details, and the
`Heltec WiFi LoRa 32 (V4) documentation`_ for schematics and datasheets.

The features include the following:

- ESP32-S3R2 SoC (dual-core Xtensa LX7, Wi-Fi and Bluetooth LE) with 2 MB of in-package PSRAM
- 16 MB external SPI flash
- Semtech SX1262 LoRa transceiver followed by an external PA/LNA front-end module,
  up to 28 dBm output power in the 863-928 MHz band
- Onboard 0.96-inch 128x64 OLED display (SSD1315)
- USB Type-C connected to the ESP32-S3 native USB Serial/JTAG controller (no USB-UART bridge)
- SH1.25-2P battery connector with charger, SH1.25-2P solar panel input
- SH1.25-8P GNSS connector for the optional GNSS module of the expansion kit
- IPEX (U.FL) connector for the LoRa antenna, FPC antenna for 2.4 GHz

Hardware
********

.. include:: ../../../espressif/common/soc-esp32s3-features.rst
   :start-after: espressif-soc-esp32s3-features

Supported Features
==================

.. zephyr:board-supported-hw::

Connections and IOs
===================

LoRa front-end
--------------

The SX1262 output goes through a KCT8103L front-end module (PA and LNA):

- GPIO2 drives CSD and is the radio ``antenna-enable-gpios``: the front-end is on while the SX1262
  is awake and shut down when it sleeps.
- GPIO5 drives CTX and is the radio ``tx-enable-gpios``: high while transmitting, low in receive,
  which selects the LNA.
- DIO2 drives CPS.
- GPIO7 enables the front-end LDO, described as the ``vfem`` fixed regulator. A pull-up keeps the
  LDO on from reset, and with no LoRa driver in control the front-end stays in receive mode.
  Disable ``vfem`` before entering a low-power mode.

This matches the V4.3 hardware, marked ``HTIT-WB32LAF V4.3`` on the back of the board. Earlier V4.2
boards use a GC1109 front-end with different control lines and are not supported.

.. warning::

   The board reaches up to 28 dBm at the antenna. The ``tx_power`` value passed to the LoRa API is
   the SX1262 output, not the power at the antenna. Choose it so the radiated power stays within
   the limits of your region, and never transmit without an antenna attached.

Power and peripherals
---------------------

- GPIO36 (active low) switches the ``Vext`` rail that powers the OLED display. It is described as
  the ``vext_ctrl`` power domain.
- The battery voltage is read on GPIO1 (ADC1 channel 0) through a 390 kΩ / 100 kΩ divider. GPIO37
  (active high) connects the divider and is used as ``power-gpios`` of the ``vbatt`` node.
- The white LED is on GPIO35 and the user button on GPIO0.
- The GNSS connector uses GPIO38 (MCU TX), GPIO39 (MCU RX), GPIO40 (wake-up), GPIO41 (PPS) and
  GPIO42 (reset). GPIO34 (active low) powers the connector. No GNSS node is defined because the
  module is not part of the board.

System Requirements
*******************

.. include:: ../../../espressif/common/system-requirements.rst
   :start-after: espressif-system-requirements

Programming and Debugging
*************************

.. zephyr:board-supported-runners::

The console is on the ESP32-S3 USB Serial/JTAG interface exposed by the Type-C connector. If the
board does not enter the ROM bootloader automatically, hold the PRG button while pressing RST.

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

.. _`Heltec WiFi LoRa 32 (V4) pages`: https://heltec.org/project/wifi-lora-32-v4/
.. _`Heltec WiFi LoRa 32 (V4) documentation`: https://resource.heltec.cn/download/WiFi_LoRa_32_V4
