.. zephyr:board:: lp_em_cc2340r53

Overview
********

The LP-EM-CC2340R53 is a LaunchPad development kit for the CC2340R53 wireless MCU, a CC2340R5
family device with 64 KiB of SRAM instead of the 36 KiB of the CC2340R5.

Hardware
********

- CC2340R53 wireless MCU

  - 48 MHz Arm Cortex-M0+
  - 512 KiB flash
  - 64 KiB SRAM
  - 2.4 GHz radio supporting Bluetooth LE and IEEE 802.15.4

- Two LEDs and two push buttons
- MX25R8035F 8 Mbit SPI flash
- BoosterPack connectors giving access to all I/O signals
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
| DIO0  | GPIO      |                     |
+-------+-----------+---------------------+
| DIO1  | ANALOG_IO | A4                  |
+-------+-----------+---------------------+
| DIO2  | ANALOG_IO | A3                  |
+-------+-----------+---------------------+
| DIO5  | ANALOG_IO | A5                  |
+-------+-----------+---------------------+
| DIO6  | GPIO      | On-board flash CS   |
+-------+-----------+---------------------+
| DIO7  | ANALOG_IO | A0                  |
+-------+-----------+---------------------+
| DIO8  | GPIO      |                     |
+-------+-----------+---------------------+
| DIO9  | GPIO      | Button 2            |
+-------+-----------+---------------------+
| DIO10 | GPIO      | Button 1            |
+-------+-----------+---------------------+
| DIO11 | GPIO      | BoosterPack SPI CS  |
+-------+-----------+---------------------+
| DIO12 | SPI_POCI  | SPI POCI            |
+-------+-----------+---------------------+
| DIO13 | SPI_PICO  | SPI_PICO            |
+-------+-----------+---------------------+
| DIO14 | GPIO      | Red LED             |
+-------+-----------+---------------------+
| DIO15 | GPIO      | Green LED           |
+-------+-----------+---------------------+
| DIO18 | SPI_CLK   | SPI CLK             |
+-------+-----------+---------------------+
| DIO19 | GPIO      |                     |
+-------+-----------+---------------------+
| DIO20 | UART0_TX  | UART TX             |
+-------+-----------+---------------------+
| DIO21 | GPIO      |                     |
+-------+-----------+---------------------+
| DIO22 | UART0_RX  | UART RX             |
+-------+-----------+---------------------+
| DIO23 | ANALOG_IO | A8                  |
+-------+-----------+---------------------+
| DIO24 | ANALOG_IO | A7                  |
+-------+-----------+---------------------+

Programming and Debugging
*************************

.. zephyr:board-supported-runners::

The LP-EM-CC2340R53 has no on-board debugger. Use an external debug probe such as the
LP-XDS110 or LP-XDS110ET, or a J-Link connected to the J4 header together with a 3.3 V supply on
the pin header. Flashing and debugging have only been tested with a J-Link on the J4 header.

Flashing
========

Here is an example for the :zephyr:code-sample:`hello_world` application.

.. zephyr-app-commands::
   :zephyr-app: samples/hello_world
   :board: lp_em_cc2340r53
   :goals: flash

To get a console, connect an external USB to UART converter to these pins:

+----+-------+
| TX | DIO22 |
+----+-------+
| RX | DIO20 |
+----+-------+

Open a serial terminal (minicom, putty, etc.) with the following settings:

- Speed: 115200
- Data: 8 bits
- Parity: None
- Stop bits: 1

Reset the board and you should see the following message in the terminal:

.. code-block:: console

   Hello World! lp_em_cc2340r53

Debugging
=========

Here is an example for the :zephyr:code-sample:`hello_world` application.

.. zephyr-app-commands::
   :zephyr-app: samples/hello_world
   :board: lp_em_cc2340r53
   :goals: debug

References
**********

- `LP-EM-CC2340R53 LaunchPad Product Page`_
- `CC2340R5 Product Page`_

.. _LP-EM-CC2340R53 LaunchPad Product Page:
   https://www.ti.com/tool/LP-EM-CC2340R53
.. _CC2340R5 Product Page:
   https://www.ti.com/product/CC2340R5
