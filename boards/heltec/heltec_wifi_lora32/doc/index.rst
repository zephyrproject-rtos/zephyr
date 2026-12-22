.. zephyr:board:: heltec_wifi_lora32

Overview
********

Heltec WiFi LoRa 32 is a classic IoT dev-board designed & produced by Heltec Automation(TM), it's a highly
integrated product based on ESP32-S3 + SX1262, it has Wi-Fi, BLE, LoRa functions, also Li-Po battery management
system, 0.96" OLED are also included. See the `Heltec WiFi LoRa (V3) pages`_ and the
`Heltec WiFi LoRa 32 (V4) pages`_ for more details.

The hardware versions are board revisions. The version is printed on the back of the V4 boards:

.. list-table::
   :header-rows: 1

   * - Hardware
     - Board target
   * - V3
     - ``heltec_wifi_lora32@3.0.0/esp32s3/procpu``
   * - V4.2
     - ``heltec_wifi_lora32@4.2.0/esp32s3/procpu``
   * - V4.3 (default)
     - ``heltec_wifi_lora32@4.3.0/esp32s3/procpu``

The V3 features include the following:

- ESP32-S3FN8 low-power MCU-based SoC (dual-core 32-bit MCU + ULP core)
- Semtech SX1262 LoRa node chip
- Type-C USB interface with a complete voltage regulator, ESD protection, short circuit protection,
  RF shielding, and other protection measures
- Onboard SH1.25-2 battery interface, integrated lithium battery management system
- Integrated WiFi, LoRa, Bluetooth three network connections, onboard Wi-Fi, Bluetooth dedicated 2.4GHz
  metal 3D antenna, reserved IPEX (U.FL) interface for LoRa use
- Onboard 0.96-inch 128*64 dot matrix OLED display
- Integrated CP2102 USB to serial port chip

The V4 keeps the form factor and header pinout of the V3 and adds an external RF front-end module,
more memory, a solar input and a GNSS connector. See the `Heltec WiFi LoRa 32 (V4) documentation`_
for schematics and datasheets. Its features include the following:

- ESP32-S3R2 SoC (dual-core Xtensa LX7, Wi-Fi and Bluetooth LE) with 2 MB of in-package PSRAM
- 16 MB external SPI flash
- Semtech SX1262 LoRa transceiver followed by an external PA/LNA front-end module,
  up to 28 dBm output power in the 863-928 MHz band
- Onboard 0.96-inch 128x64 OLED display (SSD1315)
- USB Type-C connected to the ESP32-S3 native USB Serial/JTAG controller (no USB-UART bridge)
- SH1.25-2P battery connector with charger, SH1.25-2P solar panel input
- SH1.25-8P GNSS connector for the optional GNSS module of the expansion kit
- IPEX (U.FL) connector for the LoRa antenna, FPC antenna for 2.4 GHz

.. figure:: heltec_wifi_lora32_v4.webp
   :align: center
   :alt: Heltec WiFi LoRa 32 (V4)

   Heltec WiFi LoRa 32 (V4)

Hardware
********

.. include:: ../../../espressif/common/soc-esp32s3-features.rst
   :start-after: espressif-soc-esp32s3-features

Supported Features
==================

.. zephyr:board-supported-hw::

V4 Connections and IOs
======================

LoRa front-end
--------------

The SX1262 output goes through a KCT8103L front-end module (PA and LNA):

- GPIO2 drives CSD and is the radio ``antenna-enable-gpios``: the front-end is shut down while GPIO2
  is driven low. On V4.3 a pull-up turns it back on when GPIO2 is not driven, as in system sleep or
  when the native LoRa driver suspends the radio.
- GPIO5 drives CTX and is the radio ``tx-enable-gpios``: high while transmitting, low in receive,
  which selects the LNA.
- DIO2 drives CPS.
- GPIO7 enables the front-end LDO, described as the ``vfem`` fixed regulator. A pull-up keeps the
  LDO on from reset, and with no LoRa driver in control the front-end stays in receive mode.
  Before entering a low-power mode, disable ``vfem`` and hold GPIO7 with ``gpio_hold_en()``,
  otherwise the pull-up turns the LDO back on during sleep. Release it with ``gpio_hold_dis()``
  after wake-up.

This matches the V4.3 hardware, marked ``HTIT-WB32LAF V4.3`` on the back of the board, which is the
default revision. V4.2 boards use a GC1109 front-end where GPIO46 drives CPS and DIO2 drives CTX, so
revision ``4.2.0`` moves ``tx-enable-gpios`` to GPIO46. To build :zephyr:code-sample:`blinky` for
V4.2:

.. zephyr-app-commands::
   :zephyr-app: samples/basic/blinky
   :board: heltec_wifi_lora32@4.2.0/esp32s3/procpu
   :goals: build
   :compact:

.. warning::

   The V4 reaches up to 28 dBm at the antenna. The ``tx_power`` value passed to the LoRa API is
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

The V3 console is on UART0, through the CP2102. The V4 console is on the ESP32-S3 USB Serial/JTAG
interface exposed by the Type-C connector. If a V4 board does not enter the ROM bootloader
automatically, hold the PRG button while pressing RST.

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

.. _`Heltec WiFi LoRa (V3) pages`: https://heltec.org/project/wifi-lora-32-v3/
.. _`Heltec WiFi LoRa (v3) documentation`: https://resource.heltec.cn/download/WiFi_LoRa_32_V3
.. _`Heltec WiFi LoRa 32 (V4) pages`: https://heltec.org/project/wifi-lora-32-v4/
.. _`Heltec WiFi LoRa 32 (V4) documentation`: https://resource.heltec.cn/download/WiFi_LoRa_32_V4
.. _`ESP-IDF Programming Guide`: https://docs.espressif.com/projects/esp-idf/en/latest/esp32s3/api-reference/index.html
