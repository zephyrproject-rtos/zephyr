.. SPDX-FileCopyrightText: Copyright (c) 2027 Free SAS
.. SPDX-License-Identifier: Apache-2.0
..
.. Author: Vincent Jardin <vjardin@free.fr>

.. zephyr:board:: ra_eco_ra4m2

Overview
********

The RA-Eco-RA4M2-100PIN is a low cost board from the RA Eco Studio for the Renesas RA4M2, an Arm
Cortex®-M33 microcontroller. It has a USB to UART converter for the console and for flashing, two
touch pads, two Pmod connectors and an Arduino UNO R3 footprint. Almost all MCU pins are available
on the pin headers and the Pmod connectors.

Hardware
********

- R7FA4M2AD3CFP: Cortex-M33 at up to 100 MHz, 512 KB of code flash, 8 KB of data flash, 128 KB of
  SRAM, 100-pin LQFP package
- 12 MHz or 24 MHz main crystal (see `Main Crystal`_) and 32.768 kHz sub-clock crystal
- Two USB-C connectors: ``POWER/USART`` with a CH340G USB to UART converter, and ``USB`` for the USB
  2.0 Full-Speed controller of the MCU
- Three user LEDs, two user buttons and a reset button
- Two capacitive touch pads
- Two 12-pin Pmod connectors, an I2C connector and an Arduino UNO R3 footprint
- ``DEBUG`` header for an external SWD probe

This port follows the schematic of version 1.0 of the board, which is in the
`RA-Eco-RA4M2-100PIN repository`_ (in Chinese).

Supported Features
==================

.. zephyr:board-supported-hw::

Connections and IOs
===================

LEDs, Buttons and Touch Pads
----------------------------

+------+-------------+-------------------------------------------+
| Name | Pin         | Function in Zephyr                        |
+======+=============+===========================================+
| LED1 | P405        | ``led0``, or ``pwm-led0`` (GTIOC1A)       |
+------+-------------+-------------------------------------------+
| LED2 | P404        | ``led1``, or ``pwm-led1`` (GTIOC3B)       |
+------+-------------+-------------------------------------------+
| LED3 | P002        | ``led2``                                  |
+------+-------------+-------------------------------------------+
| SW1  | P005        | ``sw0``, input event ``INPUT_KEY_0``      |
+------+-------------+-------------------------------------------+
| SW2  | P006        | ``sw1``, input event ``INPUT_KEY_1``      |
+------+-------------+-------------------------------------------+
| TS1  | P415 (TS11) | Touch pad, input event ``INPUT_KEY_2``    |
+------+-------------+-------------------------------------------+
| TS2  | P708 (TS12) | Touch pad, input event ``INPUT_KEY_3``    |
+------+-------------+-------------------------------------------+

Serial Ports, I2C, SPI and Analog
---------------------------------

+-----------+-------------------------------+------------------------------------------------+
| Node      | Pins                          | Connected to                                   |
+===========+===============================+================================================+
| ``uart9`` | P109 (TX), P110 (RX)          | CH340G, console at 115200 baud                 |
+-----------+-------------------------------+------------------------------------------------+
| ``i2c2``  | P113 (SCL), P112 (SDA)        | Arduino ``SCL`` and ``SDA``, 1.5 kOhm pull-ups |
+-----------+-------------------------------+------------------------------------------------+
| ``i2c3``  | P408 (SCL), P409 (SDA)        | ``I2C`` connector, 1.5 kOhm pull-ups           |
+-----------+-------------------------------+------------------------------------------------+
| ``sci0``  | P412 (SCK), P411 (MOSI),      | ``PMOD2`` (SPI)                                |
|           | P410 (MISO), P413 (CS)        |                                                |
+-----------+-------------------------------+------------------------------------------------+
| ``adc0``  | P000, P001, P003, P007, P014, | Arduino ``A0`` to ``A5``                       |
|           | P015                          |                                                |
+-----------+-------------------------------+------------------------------------------------+
| ``dac0``, | P014, P015                    | Arduino ``A4`` and ``A5``                      |
| ``dac1``  |                               |                                                |
+-----------+-------------------------------+------------------------------------------------+
| ``usbfs`` | USB_DP, USB_DM, P407 (VBUS)   | ``USB`` connector                              |
+-----------+-------------------------------+------------------------------------------------+

Some functions share pins or a serial channel:

- The SPI pins of the Arduino footprint (D11 to D13) belong to SCI9, which is the console. They are
  available as GPIOs only.
- The UART pins of the Arduino footprint (D0 and D1) belong to SCI0, which is the SPI bus of
  ``PMOD2``. Only one of the two can be used.
- ``i2c2`` and ``i2c3`` are I2C controllers only. For an I2C target, use ``iic0`` or ``iic1`` on
  ``PMOD1``.

Pmod Connectors
---------------

+-----+--------------------------+-------------+
| Pin | ``PMOD1``                | ``PMOD2``   |
+=====+==========================+=============+
| 1   | P401 (SS4, SDA0)         | P413 (CS)   |
+-----+--------------------------+-------------+
| 2   | P205 (MOSI4, TXD4, SCL1) | P411 (MOSI) |
+-----+--------------------------+-------------+
| 3   | P206 (MISO4, RXD4, SDA1) | P410 (MISO) |
+-----+--------------------------+-------------+
| 4   | P400 (SCK4, SCL0)        | P412 (SCK)  |
+-----+--------------------------+-------------+
| 5   | GND                      | GND         |
+-----+--------------------------+-------------+
| 6   | 3.3 V                    | 3.3 V       |
+-----+--------------------------+-------------+
| 7   | P008                     | P414        |
+-----+--------------------------+-------------+
| 8   | P403                     | P608        |
+-----+--------------------------+-------------+
| 9   | P402                     | P609        |
+-----+--------------------------+-------------+
| 10  | P406                     | P610        |
+-----+--------------------------+-------------+
| 11  | GND                      | GND         |
+-----+--------------------------+-------------+
| 12  | 3.3 V                    | 3.3 V       |
+-----+--------------------------+-------------+

``PMOD1`` is a GPIO connector by default. Its pins 1 to 4 can also be an SPI bus or a UART
(``sci4``), or two I2C buses (``iic0`` on SCL0 and SDA0, ``iic1`` on SCL1 and SDA1). These pins have
no pull-up resistors.

Solder bridges SB12 and SB13 connect pins 3 and 4 of ``PMOD1`` to P206 and P400. To have the signals
of the ``I2C`` connector there instead, open these two bridges and close SB14 (pin 3, SCL) and SB15
(pin 4, SDA).

Main Crystal
============

The crystal ``X2`` is 12 MHz on some boards and 24 MHz on others. Read its marking before flashing
the board. ``X3``, the crystal next to the CH340G, is always 12 MHz and does not matter here.

The default configuration is for 12 MHz. The CPU then runs at 99 MHz, the highest frequency that the
PLL can make from 12 MHz without exceeding 100 MHz.

.. warning::

   With the default configuration, a 24 MHz crystal runs the PLL at 396 MHz, far above its maximum
   of 200 MHz.

For a board with a 24 MHz crystal, add this devicetree overlay to the application. The CPU then runs
at 100 MHz:

.. code-block:: devicetree

   &xtal {
           clock-frequency = <DT_FREQ_M(24)>;
   };

   &pll {
           div = <3>;
           mul = <25 0>;
   };

   &pll2 {
           div = <2>;
   };

   &iclk {
           clock-frequency = <DT_FREQ_M(100)>;
   };

Programming and Debugging
*************************

.. zephyr:board-supported-runners::

Applications for the ``ra_eco_ra4m2`` board can be built, flashed and debugged in the usual way. See
:ref:`build_an_application` and :ref:`application_run` for more details.

The ``POWER/USART`` connector powers the board and carries both the console and the flashing
protocol. It has no CC resistors, so a USB-C to USB-C cable does not power the board. Use a USB-A to
USB-C cable.

Its 5V also reach the ``USB`` connector. To use both connectors, connect ``USB`` first.

Flashing
========

The boot firmware in the ROM of the MCU can program the flash through the CH340G. This needs no
debug probe, only the command-line tool of :ref:`Renesas Flash Programmer <runner_rfp>`.

#. Connect ``POWER/USART`` to the computer.

#. Fit the ``MODE`` jumper on the two bottom pins, as printed on the board next to ``SCI/USB BOOT``,
   and press the reset button.

#. Build and flash the application, for example :zephyr:code-sample:`hello_world`:

   .. zephyr-app-commands::
      :zephyr-app: samples/hello_world
      :board: ra_eco_ra4m2
      :goals: build

   .. code-block:: console

      west flash -r rfp --port /dev/ttyUSB0

   Replace ``/dev/ttyUSB0`` with the serial port of the board.

#. Move the ``MODE`` jumper to the two left pins, as printed next to ``INTERNAL FLASH``. Without a
   jumper, the MCU also starts from the internal flash.

#. Open the serial port at 115200 baud and press the reset button. The console shows:

   .. code-block:: console

      *** Booting Zephyr OS build v4.5.0 ***
      Hello World! ra_eco_ra4m2/r7fa4m2ad3cfp

Debugging
=========

The board has no debug probe. Connect an external one, such as a SEGGER J-Link or a CMSIS-DAP probe,
to the ``DEBUG`` header, and fit the ``MODE`` jumper in the ``INTERNAL FLASH`` position.

+--------+--------------+
| Signal | MCU pin      |
+========+==============+
| VCC    | 3.3 V        |
+--------+--------------+
| GND    | GND          |
+--------+--------------+
| SWDIO  | P108         |
+--------+--------------+
| SWCLK  | P300         |
+--------+--------------+

With such a probe, ``west flash`` and ``west debug`` should work with the ``jlink`` and ``pyocd``:

.. zephyr-app-commands::
   :zephyr-app: samples/hello_world
   :board: ra_eco_ra4m2
   :goals: debug
   :flash-args: -r jlink
   :debug-args: -r jlink

References
**********

.. target-notes::

.. _RA-Eco-RA4M2-100PIN repository:
   https://gitee.com/ramcu/ra-eco-ra4-m2-100-pin-v1.0

.. _RA4M2 product page:
   https://www.renesas.com/ra4m2

.. _RA4M2 Group User's Manual Hardware:
   https://www.renesas.com/us/en/document/man/ra4m2-group-users-manual-hardware
