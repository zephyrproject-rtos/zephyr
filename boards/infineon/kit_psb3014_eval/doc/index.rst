.. zephyr:board:: kit_psb3014_eval

PSOC™ Connect Bluetooth® PSB3014 Evaluation Kit
###############################################

Overview
********

The Infineon PSOC™ Connect Bluetooth® PSB3014 Evaluation Kit (KIT_PSB3014_EVAL) enables evaluation,
prototyping, and development of a wide array of IoT applications using the low power and high
performance Bluetooth® MCU. The PSB3014 is a highly integrated device from Infineon's Connect family
with an Arm® Cortex®-M33 core dedicated to customer applications, Bluetooth® connectivity compliant
to core spec 6.1, and an integrated power amplifier with 13 dBm of transmit output power.

Hardware
********

- PSB3014 (BGA-87) microcontroller
- Arm® Cortex®-M33 core at 96 MHz (DPLL LP)
- 1 MB RRAM
- 256 KB SRAM
- TrustZone-M security (Zephyr runs in the secure domain)
- Onboard KitProg3 programmer/debugger with USB-UART bridge

Kit contents:

- PSB3014 Evaluation Kit (PSB3BASE1 base board + MOD-PSB3014-M2_BGA-87 M.2 card)
- USB Type-A to USB Type-C cable
- Quick start guide (printed on kit package)

Board Pin Assignments
=====================

The M.2 card routes the base board signals to the following PSB3014 pins:

+-------------------------------+-------------------------+
| Function                      | PSB3014 pin             |
+===============================+=========================+
| USB-UART bridge TX / RX       | ``P2.7`` / ``P2.6``     |
| (SCB2 UART)                   |                         |
+-------------------------------+-------------------------+
| User LED 1 / User LED 2       | ``P4.0`` / ``P5.6``     |
+-------------------------------+-------------------------+
| User button 1 / User button 2 | ``P0.2`` / ``P3.1``     |
+-------------------------------+-------------------------+

Supported Features
******************

.. zephyr:board-supported-hw::

Programming and Debugging
*************************

Use ``west flash`` and ``west debug`` with Infineon OpenOCD through the onboard KitProg3.

Infineon OpenOCD Installation
=============================

Use an Infineon OpenOCD release that supports the PSB3xxx series. A standalone installation
can be done by downloading the `Infineon OpenOCD`_ release for your system and extracting the
files to a location of your choice.

Flashing
========

Build and flash the application:

.. code-block:: shell

   west build -b kit_psb3014_eval -p always samples/hello_world
   west flash --openocd <path/to/openocd>

Debugging
=========

Start a debug session:

.. code-block:: shell

   west debug --openocd <path/to/openocd>

Once the GDB console starts, you can set breakpoints and perform other standard GDB debugging
on the CM33 core.

.. _Infineon OpenOCD:
    https://github.com/Infineon/openocd/releases/latest
