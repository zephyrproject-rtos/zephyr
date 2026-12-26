.. zephyr:board:: samrh707f18_tfbga_ek

Overview
********

The SAMRH707F18-TFBGA-EK evaluation kit (EV66S56A) is a hardware platform for evaluating the
Microchip SAMRH707, a radiation-hardened Arm® Cortex®-M7 microcontroller with analog features. It
uses the plastic TFBGA-484 version of the chip.

.. note::
   This is not the SAMRH707F18-EK, which uses the ceramic version of the chip. The two kits have
   mostly the same peripherals, but different connectors and pin assignments. This kit has three
   user push buttons, while the SAMRH707F18-EK has four.

Hardware
********

- SAMRH707F18 microcontroller in a TFBGA-484 package

  - Arm Cortex-M7 at up to 50 MHz
  - 128 KB of embedded flash
  - 128 KB of FlexRAM, 128 KB of DTCM and 64 KB of ITCM

- External memories

  - 512 KB parallel flash
  - 512 KB parallel SRAM
  - 64 Mbit SPI flash

- 10 MHz main oscillator and 32.768 kHz slow clock oscillator
- Six user LEDs
- Three user push buttons and one reset button
- DIP switch for the boot configuration
- CAN port with an ATA6571 transceiver
- Two SpaceWire ports on a header
- Potentiometer, thermistor and buzzer
- Three 20-pin extension headers in the Xplained Pro format
- Four headers with access to the microcontroller pins
- Micro-B USB port for the on-board debugger (PKoB4) and a virtual COM port
- 10-pin SWD header for an external debug probe
- 5 V power through a USB-C port

Supported Features
==================

.. zephyr:board-supported-hw::

Connections and IOs
===================

The `SAMRH707F18-TFBGA-EK User Guide`_ has detailed information about board connections.

LEDs
----

The LEDs are on when the pin is high.

+------+------+------------------+
| Name | Pin  | Devicetree alias |
+======+======+==================+
| LED0 | PB11 | ``led0``         |
+------+------+------------------+
| LED1 | PB12 | ``led1``         |
+------+------+------------------+
| LED2 | PB13 | ``led2``         |
+------+------+------------------+
| LED3 | PB14 | ``led3``         |
+------+------+------------------+
| LED4 | PA17 | ``led4``         |
+------+------+------------------+
| LED5 | PA18 | ``led5``         |
+------+------+------------------+

Push buttons
------------

The pins are low while the button is pressed. The board has external pull-up resistors. The buttons
are labeled PB0 to PB2 on the board, which does not match the names of the pins they connect to.

+-------------+------+------------------+
| Board label | Pin  | Devicetree alias |
+=============+======+==================+
| PB0         | PA31 | ``sw0``          |
+-------------+------+------------------+
| PB1         | PB0  | ``sw1``          |
+-------------+------+------------------+
| PB2         | PB1  | ``sw2``          |
+-------------+------+------------------+

Serial console
--------------

The console uses FLEXCOM1 as a UART, connected to the virtual COM port on the debug USB port (J15).

+--------+-----+
| Signal | Pin |
+========+=====+
| TX     | PB4 |
+--------+-----+
| RX     | PB5 |
+--------+-----+

The settings are 115200 baud, 8 data bits, no parity and 1 stop bit.

System clock
------------

The 10 MHz oscillator drives the main clock input (XIN). By default, PLLA multiplies it to 100 MHz,
and the CPU and the peripherals run at 50 MHz.

Boot configuration
------------------

Zephyr runs from the embedded flash. To boot from it, set SW4-1 and SW4-2 to 0. The positions of
SW4-3 and SW4-4 do not matter in this mode.

Programming and Debugging
*************************

.. zephyr:board-supported-runners::

There are two ways to program and debug the board:

- The ``west`` commands, which use pyOCD and an external CMSIS-DAP debug probe. This has been tested
  with an Atmel-ICE.
- The on-board debugger (PKoB4) with Microchip's MPLAB extension for Visual Studio Code. See
  `Using the on-board debugger`_.

Setting up pyOCD
================

1. Install the device pack for the SAMRH707:

   .. code-block:: console

      pyocd pack install atsamrh707f18a

   The pack only lists revision A of the chip. It also works with revision B.

2. Check that pyOCD recognizes the target:

   .. code-block:: console

      pyocd list --targets

   The list should have an entry similar to this one:

   .. code-block:: text

      atsamrh707f18a   Microchip   ATSAMRH707F18A   SAMRH707   pack

Connecting the board
====================

1. If you use an external debug probe, connect it to the 10-pin SWD header (J25). On an Atmel-ICE,
   use the SAM port.
2. Connect the debug USB port (J15) to the host computer. It provides the serial console and the
   on-board debugger.
3. Connect the USB-C port to a 5 V supply that can deliver at least 1 A. It powers the board.

Flashing
========

1. Open a serial terminal on the virtual COM port with the settings listed in `Serial console`_.

2. Build and flash the :zephyr:code-sample:`hello_world` sample:

   .. zephyr-app-commands::
      :zephyr-app: samples/hello_world
      :board: samrh707f18_tfbga_ek
      :goals: build flash

   The terminal should show this line after the Zephyr boot banner:

   .. code-block:: text

      Hello World! samrh707f18_tfbga_ek/samrh707f18b

To test an LED, use the :zephyr:code-sample:`blinky` sample, which blinks LED0.

Debugging
=========

Build an application, flash it, and stop at ``main()``:

.. zephyr-app-commands::
   :zephyr-app: samples/hello_world
   :board: samrh707f18_tfbga_ek
   :goals: debug

To connect to an application that is already running, without flashing or resetting it, use
``west attach``.

.. warning::
   Halt the CPU before reading or writing ITCM or DTCM with the debugger. The CPU sleeps when Zephyr
   is idle, and an access to these memories during sleep hangs the debug port. pyOCD then reports a
   ``WAIT ACK`` error.

   To recover, connect while the chip is held in reset:

   .. code-block:: console

      pyocd commander --target atsamrh707f18a --connect pre-reset -c "status"

Debugging in Visual Studio Code with Cortex-Debug
=================================================

The Cortex-Debug extension can use pyOCD and the same external debug probe. To show the peripheral
registers by name, it needs the SVD file from the device pack.

1. Extract the pack that pyOCD installed. ``pyocd pack show`` lists its version.

   On Linux:

   .. code-block:: console

      python -m zipfile -e ~/.local/share/cmsis-pack-manager/Microchip/SAMRH707_DFP/<version>.pack samrh707_dfp

   On Windows, in PowerShell:

   .. code-block:: console

      python -m zipfile -e "$env:LOCALAPPDATA\cmsis-pack-manager\cmsis-pack-manager\Microchip\SAMRH707_DFP\<version>.pack" samrh707_dfp

   The SVD file is then ``samrh707_dfp/svd/ATSAMRH707F18A.svd``.

2. In your Cortex-Debug configuration, set ``servertype`` to ``pyocd``, ``targetId`` to
   ``atsamrh707f18a``, and ``svdFile`` to the path of the SVD file.

Using the on-board debugger
===========================

The on-board debugger works with the MPLAB extension for Visual Studio Code, without an external
debug probe. To set up the extension, see :ref:`microchip-mplab-vscode-debugging`.

Build the application first. Then use the **MPLAB** tab, or select **MPLAB Debugger...** in the **Run
and Debug** view. If asked for a device, choose ``ATSAMRH707F18A``.

References
**********

SAMRH707 Product Page:
    https://www.microchip.com/en-us/product/samrh707

SAMRH707F18-TFBGA-EK Evaluation Kit Page:
    https://www.microchip.com/en-us/development-tool/samrh707f18-tfbga-ek

SAMRH707 Datasheet:
    https://ww1.microchip.com/downloads/aemDocuments/documents/AERO/ProductDocuments/DataSheets/SAMRH707_Datasheet_DS60001634.pdf

.. _SAMRH707F18-TFBGA-EK User Guide:
    https://ww1.microchip.com/downloads/aemDocuments/documents/AERO/ProductDocuments/UserGuides/SAMRH707F18-TFBGA-EK_Evaluation_Kit_User_Guide_DS50003865.pdf
