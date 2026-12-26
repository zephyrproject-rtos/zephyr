.. zephyr:board:: lp_em_cc2340r53_wcsp

Overview
********

The LP-EM-CC2340R53 WCSP LaunchPad is a development kit featuring the CC2340R53 in the wafer-level
chip scale package (WCSP), mounted on an LP-EM-CC2340R53 base board.

Hardware
********

- CC2340R53 wireless MCU in the YBG WCSP package

  - 48 MHz Arm Cortex-M0+
  - 512 KiB flash
  - 64 KiB SRAM
  - 2.4 GHz radio supporting Bluetooth LE and IEEE 802.15.4

- Two LEDs and two push buttons
- BoosterPack connectors, with the I/O signals reduced to those the package provides
- No on-board debugger, an external probe is required

Supported Features
==================

.. zephyr:board-supported-hw::

Connections and IOs
===================

All I/O signals are accessible from the BoosterPack connectors. Pin function
aligns with the LaunchPad standard.

+-------+-----------+---------------------+
| Pin   | Function  | Usage               |
+=======+===========+=====================+
| DIO6  | UART0_TX  | UART TX             |
+-------+-----------+---------------------+
| DIO8  | GPIO      | Green LED / I2C SDA |
+-------+-----------+---------------------+
| DIO11 | SPI_CSN   | SPI CS              |
+-------+-----------+---------------------+
| DIO12 | SPI_PICO  | SPI PICO            |
+-------+-----------+---------------------+
| DIO18 | SPI_CLK   | SPI CLK / Button 1  |
+-------+-----------+---------------------+
| DIO20 | UART0_RX  | UART RX             |
+-------+-----------+---------------------+
| DIO21 | SPI_POCI  | SPI POCI / Red LED  |
+-------+-----------+---------------------+
| DIO24 | GPIO      | I2C SCL / Button 2  |
+-------+-----------+---------------------+

Shared pin configuration
========================

Due to the limited pin count of the package, several peripheral functions
share pins with LEDs and buttons. By default, SPI and I2C are disabled in the
devicetree to allow the LEDs and buttons to function.

The following pins have multiple functions that conflict:

+-------+------------------+------------------------+
| Pin   | Function         | Jumper required        |
+=======+==================+========================+
| DIO8  | Green LED        | P2 pins 5-6            |
+-------+------------------+------------------------+
| DIO8  | I2C SDA          | P2 pins 3-5            |
+-------+------------------+------------------------+
| DIO18 | SPI SCLK         | P6 pins 3-5            |
+-------+------------------+------------------------+
| DIO18 | Button 1         | P6 pins 5-6            |
+-------+------------------+------------------------+
| DIO21 | Red LED          | P2 pins 2-1            |
+-------+------------------+------------------------+
| DIO21 | SPI POCI         | P2 pins 2-4            |
+-------+------------------+------------------------+
| DIO24 | Button 2         | P6 pins 2-1            |
+-------+------------------+------------------------+
| DIO24 | I2C SCL          | P6 pins 2-4            |
+-------+------------------+------------------------+

SPI and I2C use different pins, so they can be enabled independently or together. Enabling a
bus costs the LED or button that shares its pins:

+------------+----------------------------+---------------------+
| Peripheral | Shared pins                | Disables            |
+============+============================+=====================+
| SPI        | DIO18 (SCLK), DIO21 (POCI) | Button 1, Red LED   |
+------------+----------------------------+---------------------+
| I2C        | DIO24 (SCL), DIO8 (SDA)    | Button 2, Green LED |
+------------+----------------------------+---------------------+

To use a bus:

1. Install the jumpers listed in the table above for the pins of that bus.
2. Enable the bus in a devicetree overlay. For SPI together with the on-board flash:

   .. code-block:: devicetree

      &spi0 {
              status = "okay";
      };

      &mx25r80 {
              status = "okay";
      };

   For I2C:

   .. code-block:: devicetree

      &i2c0 {
              status = "okay";
      };

3. Pass the overlay to the build, for example
   ``west build -b lp_em_cc2340r53_wcsp -- -DEXTRA_DTC_OVERLAY_FILE=my.overlay``.

Programming and Debugging
*************************

.. zephyr:board-supported-runners::

The LP-EM-CC2340R53 WCSP LaunchPad has no on-board debugger. Use an external debug probe such as the
LP-XDS110 or LP-XDS110ET, or a J-Link connected to the J4 header together with a 3.3 V supply on
the pin header. Flashing and debugging have only been tested with a J-Link on the J4 header.

Flashing
========

Here is an example for the :zephyr:code-sample:`hello_world` application.

.. zephyr-app-commands::
   :zephyr-app: samples/hello_world
   :board: lp_em_cc2340r53_wcsp
   :goals: flash

To get a console, connect an external USB to UART converter to these pins:

+----+-------+
| TX | DIO20 |
+----+-------+
| RX | DIO6  |
+----+-------+

Open a serial terminal (minicom, putty, etc.) with the following settings:

- Speed: 115200
- Data: 8 bits
- Parity: None
- Stop bits: 1

Reset the board and you should see the following message in the terminal:

.. code-block:: console

   Hello World! lp_em_cc2340r53_wcsp

Debugging
=========

Here is an example for the :zephyr:code-sample:`hello_world` application.

.. zephyr-app-commands::
   :zephyr-app: samples/hello_world
   :board: lp_em_cc2340r53_wcsp
   :goals: debug

References
**********

- `LP-EM-CC2340R53 LaunchPad Product Page`_
- `CC2340R5 Product Page`_

.. _LP-EM-CC2340R53 LaunchPad Product Page:
   https://www.ti.com/tool/LP-EM-CC2340R53
.. _CC2340R5 Product Page:
   https://www.ti.com/product/CC2340R5
