.. zephyr:board:: frdm_rw610fml

Overview
********

The RW610 is a highly integrated, low-power tri-radio wireless MCU with an
integrated 260 MHz ARM Cortex-M33 MCU and Wi-Fi 6 + Bluetooth Low Energy (LE) 5.3
radios designed for a broad array of applications, including connected smart
home devices, gaming controllers, enterprise and industrial automation, smart
accessories and smart energy.

The RW610 MCU subsystem includes 1.2 MB of on-chip SRAM and a high-bandwidth
Quad SPI interface with an on-the-fly decryption engine for securely accessing
off-chip XIP flash.

The advanced design of the RW610 delivers tight integration, low power and
highly secure operation in a space- and cost-efficient wireless MCU requiring
only a single 3.3 V power supply.

Hardware
********

- 260 MHz ARM Cortex-M33, tri-radio cores for Wi-Fi 6 + BLE 5.3
- 1.2 MB on-chip SRAM
- External Quad SPI NOR flash (64 MB) over FlexSPI
- USB Type-C connector (J15) for power, UART console, and debug
- 10/100 Mbps Ethernet
- Integrated Wi-Fi 6 (802.11ax) radio
- Integrated Bluetooth Low Energy 5.3 radio
- Arduino Uno R3 compatible headers
- mikroBUS header
- On-board MCU-Link debugger (CMSIS-DAP / J-Link)
- Single 3.3 V power supply

For more information about the RW610 SoC and FRDM-RW610FML board, see:

- `RW610 SoC Website`_
- `RW610 Datasheet`_
- `RW610 Reference Manual`_

Supported Features
==================

.. zephyr:board-supported-hw::

.. note::

   Power modes 1, 2 and 3 are supported when using System Power Management.

Shields for Supported Features
==============================

Some features in the table above are tested with Zephyr shields.  These shields
are tested on this board:

- :ref:`lcd_par_s035` - supports the Display interface.  This board uses the
  SPI interface of the shield, connected to the LCDIC on-chip peripheral.

Programming and Debugging
*************************

.. zephyr:board-supported-runners::

Build and flash applications as usual (see :ref:`build_an_application` and
:ref:`application_run` for more details).

Configuring a Debug Probe
=========================

A debug probe is used for both flashing and debugging the board. This board is
configured by default to use the JLink Firmware.

Configuring a Console
=====================

Connect a USB cable from your PC to J15, and use the serial terminal of your
choice (minicom, putty, etc.) with the following settings:

- Speed: 115200
- Data: 8 bits
- Parity: None
- Stop bits: 1

Flashing
========

Here is an example for the :zephyr:code-sample:`hello_world` application. This
example uses the :ref:`jlink-debug-host-tools` as default.

.. zephyr-app-commands::
   :zephyr-app: samples/hello_world
   :board: frdm_rw610fml
   :goals: flash

Open a serial terminal, reset the board (press the RESET button), and you should
see the following message in the terminal:

.. code-block:: console

   ***** Booting Zephyr OS v3.6.0 *****
   Hello World! frdm_rw610fml

Debugging
=========

Here is an example for the :zephyr:code-sample:`hello_world` application. This
example uses the :ref:`jlink-debug-host-tools` as default.

.. zephyr-app-commands::
   :zephyr-app: samples/hello_world
   :board: frdm_rw610fml
   :goals: debug

Open a serial terminal, step through the application in your debugger, and you
should see the following message in the terminal:

.. code-block:: console

   ***** Booting Zephyr OS zephyr-v3.6.0 *****
   Hello World! frdm_rw610fml

SRAM Bus Access Partitioning
****************************

RW610 supports shared access of the SRAM from both the code bus and data bus.
The bus used to access the SRAM is determined using two separate memory mapped address spaces.
The application can configure the partitioning of the SRAM access regions by a devicetree overlay.
For example, below is part of an overlay to change the whole SRAM to be used for data.

.. code-block:: devicetree

   &sram_data {
        reg = <0x0 DT_SIZE_K(1216)>;
   };

Wireless Connectivity Support
*****************************

Fetch Binary Blobs
==================

To support Bluetooth or Wi-Fi, frdm_rw610fml requires fetching binary blobs,
which can be achieved by running the following command:

.. code-block:: console

   west blobs fetch hal_nxp

Bluetooth
=========

BLE functionality requires to fetch binary blobs, so make sure to follow
the ``Fetch Binary Blobs`` section first.

frdm_rw610fml platform supports the monolithic feature. The required binary
blob ``<zephyr workspace>/modules/hal/nxp/zephyr/blobs/rw61x_sb_ble_a2.bin`` will
be linked with the application image directly, forming one single monolithic
image.

Wi-Fi
=====

Wi-Fi functionality requires to fetch binary blobs, so make sure to follow
the ``Fetch Binary Blobs`` section first.

frdm_rw610fml platform supports the monolithic feature. The required binary
blob ``<zephyr workspace>/modules/hal/nxp/zephyr/blobs/rw61x_sb_wifi_a2.bin`` will
be linked with the application image directly, forming one single monolithic
image.

.. include:: ../../common/board-footer.rst.inc

.. _RW610 SoC Website:
   https://www.nxp.com/products/wireless-connectivity/wi-fi-plus-bluetooth-plus-802-15-4/
   wireless-mcu-with-integrated-tri-radiobr1x1-wi-fi-6-plus-bluetooth-low-energy-5-3-802-15-4:RW610

.. _RW610 Datasheet:
   https://www.nxp.com/docs/en/data-sheet/RW610.pdf

.. _RW610 Reference Manual:
   https://www.nxp.com/webapp/Download?colCode=RM00278
