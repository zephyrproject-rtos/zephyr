.. zephyr:board:: xg24_dk2606a

Overview
********

The `EFR32xG24 Channel Sounding Dev Kit`_ is a small development and evaluation platform for
Bluetooth Channel Sounding, built around an EFR32MG24 Wireless SoC with the 40 MHz crystal that
the radio needs for Channel Sounding. The board has two printed antennas behind an RF switch and
an on-board SEGGER J-Link debugger.

.. _EFR32xG24 Channel Sounding Dev Kit:
   https://www.silabs.com/development-tools/wireless/efr32xg24-channel-sounding-dev-kit

Hardware
********

- EFR32MG24B210F1536IM48 Mighty Gecko SoC
- CPU core: ARM Cortex®-M33 with FPU
- Flash memory: 1536 kB
- RAM: 256 kB
- Transmit power: up to +10 dBm
- Operation frequency: 2.4 GHz
- Crystals for LFXO (32.768 kHz) and HFXO (40 MHz).
- Two printed inverted-F antennas (ANT1 and ANT2), selected with an RF switch
- On-board devices:

  - TDK InvenSense ICM-40627 6-axis inertial measurement sensor
  - MX25R8035F 8 Mbit SPI data flash

- Qwiic connector
- On-board SEGGER J-Link debugger with a virtual COM port

For more information about the EFR32MG24 SoC and the BRD2606A board, refer to these documents:

- `EFR32MG24 Website`_
- `EFR32MG24 Datasheet`_
- `EFR32xG24 Reference Manual`_
- `EFR32xG24 Channel Sounding Dev Kit User's Guide`_

.. _EFR32MG24 Website:
   https://www.silabs.com/wireless/zigbee/efr32mg24-series-2-socs
.. _EFR32MG24 Datasheet:
   https://www.silabs.com/documents/public/data-sheets/efr32mg24-datasheet.pdf
.. _EFR32xG24 Reference Manual:
   https://www.silabs.com/documents/public/reference-manuals/efr32xg24-rm.pdf
.. _EFR32xG24 Channel Sounding Dev Kit User's Guide:
   https://www.silabs.com/documents/public/user-guides/ug615-efr32xg24_channel%20_sounding_dev_kit.pdf

Supported Features
==================

.. zephyr:board-supported-hw::

Connections and IOs
===================

In the following table, the column **Name** contains pin names. For example, PA5 means pin
number 5 on port A.

+------+----------------+---------------------------------+
| Name | Function       | Usage                           |
+======+================+=================================+
| PD4  | GPIO           | LED0                            |
+------+----------------+---------------------------------+
| PC8  | GPIO           | LED1                            |
+------+----------------+---------------------------------+
| PB4  | GPIO           | Push Button 0                   |
+------+----------------+---------------------------------+
| PB5  | GPIO           | Push Button 1                   |
+------+----------------+---------------------------------+
| PA0  | GPIO           | RF switch control               |
+------+----------------+---------------------------------+
| PA5  | USART0_TX      | UART Console VCOM_TX            |
+------+----------------+---------------------------------+
| PA6  | USART0_RX      | UART Console VCOM_RX            |
+------+----------------+---------------------------------+
| PC0  | GPIO           | SPI flash chip select           |
+------+----------------+---------------------------------+
| PC1  | EUSART1_SCLK   | SPI flash clock                 |
+------+----------------+---------------------------------+
| PC2  | EUSART1_RX     | SPI flash MISO                  |
+------+----------------+---------------------------------+
| PC3  | EUSART1_TX     | SPI flash MOSI                  |
+------+----------------+---------------------------------+
| PC4  | I2C1_SCL       | Qwiic connector SCL             |
+------+----------------+---------------------------------+
| PC5  | I2C1_SDA       | Qwiic connector SDA             |
+------+----------------+---------------------------------+

Antennas
========

PA0 controls the RF switch: a high level selects ANT1, a low level selects ANT2. The board
definition drives it high.

System Clock
============

The EFR32MG24 SoC is configured to use the HFRCODPLL oscillator at 80 MHz as the system clock,
locked to the 40 MHz external crystal oscillator on the board.

Serial Port
===========

The EFR32MG24 SoC has one USART and two EUSARTs.
USART0 is connected to the board controller and is used for the console.

Programming and Debugging
*************************

.. zephyr:board-supported-runners::

Flashing
========

Connect the board to your host computer using the USB port.

Here is an example for the :zephyr:code-sample:`hello_world` application.

.. zephyr-app-commands::
   :zephyr-app: samples/hello_world
   :board: xg24_dk2606a
   :goals: flash

Open a serial terminal (minicom, putty, etc.) with the following settings:

- Speed: 115200
- Data: 8 bits
- Parity: None
- Stop bits: 1

Reset the board and you should see the following message in the terminal:

.. code-block:: console

   Hello World! xg24_dk2606a

Bluetooth
=========

To use Bluetooth functionality, run the command below to retrieve necessary binary
blobs from the Silicon Labs HAL repository.

.. code-block:: console

   west blobs fetch hal_silabs

Then build the Zephyr kernel and a Bluetooth sample with the following
command. The :zephyr:code-sample:`bluetooth_observer` sample application is used in
this example.

.. zephyr-app-commands::
   :zephyr-app: samples/bluetooth/observer
   :board: xg24_dk2606a
   :goals: build
