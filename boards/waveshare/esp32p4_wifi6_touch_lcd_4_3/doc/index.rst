.. zephyr:board:: esp32p4_wifi6_touch_lcd_4_3

Overview
********

The Waveshare ESP32-P4-WIFI6-Touch-LCD-4.3 is a multimedia development board built around
the ESP32-P4 SoC and a bonded 4.3 inch capacitive touch panel. It pairs 32 MB of stacked
PSRAM with 32 MB of NOR flash and adds a MicroSD slot, USB 2.0 OTG HS, an audio subsystem
and a 40-pin GPIO header. Wireless connectivity comes from an on-board ESP32-C6-MINI-1
module connected over SDIO. See the `ESP32-P4-WIFI6-Touch-LCD-4.3 Wiki`_ and the
`ESP32-P4-WIFI6-Touch-LCD-4.3 Schematic`_ for details.

Waveshare sells the same board as ESP32-P4-WIFI6-Touch-LCD-4.3 and as
ESP32-P4-WIFI6-Touch-LCD-4.3-C. The two share this PCB, including the MIPI CSI connector;
the ``-C`` part number only means that an OV5647 camera module is supplied with it.

This board definition provides both high-performance (HP) core and low-power (LP) core
targets. The Zephyr console is routed to UART0 (GPIO37/38), which is the port wired to the
Type-C USB-to-UART bridge.

The LP core console is on the LP UART, on GPIO5 (TX) and GPIO4 (RX) of the 40-pin header.
The LP UART and its pins are set up by the driver on the HP core only, so the HP core image
must enable it for the LP core to print:

.. code-block:: devicetree

   &lp_uart {
           status = "okay";
   };

Hardware
********

The board includes the following peripherals:

- ESP32-P4NRW32 SoC (silicon revision v3.x) with 32 MB stacked PSRAM and 32 MB on-board
  NOR flash
- Type-C USB-to-UART port (CH343P) for power, flashing and serial console
- Type-C USB 2.0 OTG HS port on the SoC high-speed PHY
- 4.3 inch 480x800 IPS panel on a 2-lane MIPI DSI connector, driven by a Sitronix ST7701
  controller, with a GT911 5-point capacitive touch controller on the same FPC
- Backlight boost converter enabled by GPIO33, with GPIO26 available for PWM dimming
- 15-pin 2-lane MIPI CSI camera connector with the Raspberry Pi pinout
- ESP32-C6-MINI-1 Wi-Fi 6 and Bluetooth LE co-processor on SDIO (clk=18, cmd=19, d0=14,
  d1=15, d2=16, d3=17), enabled by GPIO54
- MicroSD card slot (4-bit SDHC at 40 MHz: clk=43, cmd=44, d0=39, d1=40, d2=41, d3=42),
  powered through a GPIO45 load switch
- ES8311 audio codec with an NS4150B speaker amplifier enabled by GPIO53, and an ES7210
  ADC for the dual microphone array, all on I2S0 (mclk=13, bclk=12, ws=10, dout=9, din=11)
- I2C0 bus (SDA=GPIO7, SCL=GPIO8, 400 kHz), shared by the touch controller, the audio
  codec and the camera connector
- 40-pin GPIO expansion header carrying GPIO2-5, GPIO7, GPIO8, GPIO21, GPIO22, GPIO28-32,
  GPIO34, GPIO35, GPIO37, GPIO38, GPIO46-52 and both USB PHYs
- Boot (GPIO35) and reset buttons

The internal LDO regulators ``ldo1`` and ``ldo4`` are always on at 3.3 V, and ``ldo3`` is
always on at 2.5 V for the MIPI D-PHY. ``ldo2`` supplies the PSRAM at 1.8 V and is only
enabled when the PSRAM is used.

The touch controller's interrupt line is not routed to the SoC (R35 is unpopulated), so
the GT911 driver polls it and picks the I2C address the panel straps. The camera
connector and the audio subsystem are not enabled. Zephyr has no driver for the OV5647
camera sensor or for the ES7210.

The ESP32-P4 has no radio of its own. Wi-Fi and Bluetooth LE come from the on-board
ESP32-C6, reached over SDIO slot 1 while the microSD socket uses slot 0 of the same
controller. The ESP32-C6 must run an `ESP-Hosted-MCU`_ firmware build whose major version
matches the one the host driver expects (see
:kconfig:option-regex:`CONFIG_ESP_HOSTED_MCU_FW_VERSION_.*`).

.. include:: ../../../espressif/common/soc-esp32p4-features.rst
   :start-after: espressif-soc-esp32p4-features

Supported Features
==================

.. zephyr:board-supported-hw::

Programming and Debugging
*************************

.. zephyr:board-supported-runners::

.. include:: ../../../espressif/common/building-flashing.rst
   :start-after: espressif-building-flashing

References
**********

.. target-notes::

.. _`ESP32-P4-WIFI6-Touch-LCD-4.3 Wiki`: https://docs.waveshare.com/ESP32-P4-WIFI6-Touch-LCD-4.3
.. _`ESP32-P4-WIFI6-Touch-LCD-4.3 Schematic`: https://files.waveshare.com/wiki/ESP32-P4-WIFI6-Touch-LCD-4.3/ESP32-P4-WIFI6-Touch-LCD-4.3-schematic.pdf
.. _`ESP-Hosted-MCU`: https://github.com/espressif/esp-hosted-mcu
