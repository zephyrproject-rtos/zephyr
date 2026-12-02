.. zephyr:board:: lp_em_cc2340r5moda

Overview
********

The LP-EM-CC2340R5MODA is a LaunchPad development kit for the CC2340R5MODA, a certified wireless
module with an integrated antenna built around the CC2340R53 wireless MCU.

Hardware
********

- CC2340R5MODA 7 mm x 10 mm wireless module with integrated antenna

  - CC2340R53 wireless MCU with a 48 MHz Arm Cortex-M0+
  - 512 KiB flash
  - 64 KiB SRAM
  - 2.4 GHz radio supporting Bluetooth LE

- Two LEDs and two push buttons
- BoosterPack connectors, with the I/O signals reduced to those the module provides
- No on-board debugger, an external probe is required

Supported Features
==================

.. zephyr:board-supported-hw::

Connections and IOs
===================

Pin assignments differ from the standard CC2340R5 LaunchPad due to the module
package. Many BoosterPack header pins are not connected.

+-------+-----------+---------------------+
| Pin   | Function  | Usage               |
+=======+===========+=====================+
| DIO3  | GPIO      |                     |
+-------+-----------+---------------------+
| DIO4  | GPIO      |                     |
+-------+-----------+---------------------+
| DIO6  | UART0_TX  | UART TX             |
+-------+-----------+---------------------+
| DIO8  | GPIO/I2C  | Green LED / I2C SDA |
+-------+-----------+---------------------+
| DIO11 | SPI_CSN   | SPI CS / Flash CS   |
+-------+-----------+---------------------+
| DIO12 | SPI_PICO  | SPI PICO            |
+-------+-----------+---------------------+
| DIO18 | GPIO/SPI  | Button 1 / SPI CLK  |
+-------+-----------+---------------------+
| DIO20 | UART0_RX  | UART RX             |
+-------+-----------+---------------------+
| DIO21 | GPIO/SPI  | Red LED / SPI POCI  |
+-------+-----------+---------------------+
| DIO24 | GPIO/I2C  | Button 2 / I2C SCL  |
+-------+-----------+---------------------+

Shared pin configuration
========================

Due to the limited pin count of the module package, several peripheral functions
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
   ``west build -b lp_em_cc2340r5moda -- -DEXTRA_DTC_OVERLAY_FILE=my.overlay``.

Programming and Debugging
*************************

.. zephyr:board-supported-runners::

The LP-EM-CC2340R5MODA has no on-board debugger. Use an external debug probe such as the
LP-XDS110 or LP-XDS110ET, or a J-Link connected to the J4 header together with a 3.3 V supply on
the pin header. Flashing and debugging have only been tested with a J-Link on the J4 header.

Flashing
========

Here is an example for the :zephyr:code-sample:`hello_world` application.

.. zephyr-app-commands::
   :zephyr-app: samples/hello_world
   :board: lp_em_cc2340r5moda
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

   Hello World! lp_em_cc2340r5moda

Debugging
=========

Here is an example for the :zephyr:code-sample:`hello_world` application.

.. zephyr-app-commands::
   :zephyr-app: samples/hello_world
   :board: lp_em_cc2340r5moda
   :goals: debug

References
**********

- `CC2340R5MODA Product Page`_
- `LP-EM-CC2340R53 LaunchPad Product Page`_

.. _CC2340R5MODA Product Page:
   https://www.ti.com/product/CC2340R5MODA
.. _LP-EM-CC2340R53 LaunchPad Product Page:
   https://www.ti.com/tool/LP-EM-CC2340R53
