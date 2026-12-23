.. zephyr:board:: esp32c5_mini_kit

Overview
********

`Waveshare ESP32-C5-MINI-KIT`_ is a compact development board based on the ESP32-C5-MINI-1
module, with dual-band (2.4 GHz and 5 GHz) Wi-Fi 6, Bluetooth LE and IEEE 802.15.4
(Zigbee/Thread) support. It provides a USB Type-C connector wired to the SoC USB Serial/JTAG
controller for programming and debugging, a Li-Po battery charger, an addressable RGB LED and
two rows of 11 castellated pins.

Hardware
********

The board uses the ESP32-C5-MINI-1 module with 4 MB of flash and no PSRAM.

Waveshare sells the board in four variants: with the module PCB antenna (ESP32-C5-MINI-KIT) or
with an external antenna connector (ESP32-C5-MINI-KIT-U), each with or without pre-soldered pin
headers (the ``-M`` suffix). This board definition was written for and tested on the PCB antenna
variant.

Battery charging is handled by an ETA6098 charger connected to the ``BAT`` pin, with the charge
current set to 0.27 A.

.. include:: ../../../espressif/common/soc-esp32c5-features.rst
   :start-after: espressif-soc-esp32c5-features

Supported Features
==================

.. zephyr:board-supported-hw::

Connections and IOs
===================

The following SoC pins are used on the board itself and are not routed to the pin headers:

- GPIO6 : battery voltage sense (``BAT_ADC``), VBAT through a 200 kΩ / 100 kΩ divider
- GPIO27 : WS2812B RGB LED data input
- GPIO28 : BOOT button, active low. Holding the button while resetting the board enters the
  ROM download mode

Default pin assignment of the peripherals enabled in the board devicetree:

- UART0 TX : GPIO11
- UART0 RX : GPIO12
- I2C0 SDA : GPIO23
- I2C0 SCL : GPIO24
- SPI2 SCLK : GPIO8
- SPI2 MISO : GPIO9
- SPI2 MOSI : GPIO10
- SPI2 CS0 : GPIO15

The board vendor does not assign the I2C and SPI signals to specific header pins. The
assignment above can be changed with a devicetree overlay.

The console is routed to the USB Serial/JTAG controller, as the board has no USB to UART bridge.
The LP core uses the LP UART as its console, on GPIO5 (TX) and GPIO4 (RX).

The charge indicator LED is driven by the battery charger and is not connected to the SoC.

System Requirements
*******************

.. include:: ../../../espressif/common/system-requirements.rst
   :start-after: espressif-system-requirements

Programming and Debugging
*************************

.. zephyr:board-supported-runners::

.. include:: ../../../espressif/common/building-flashing.rst
   :start-after: espressif-building-flashing

Debugging
=========

.. include:: ../../../espressif/common/openocd-debugging.rst
   :start-after: espressif-openocd-debugging

References
**********

.. target-notes::

.. _`Waveshare ESP32-C5-MINI-KIT`: https://docs.waveshare.com/ESP32-C5-MINI-KIT
