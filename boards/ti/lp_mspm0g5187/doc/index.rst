.. zephyr:board:: lp_mspm0g5187

Overview
********

The MSPM0G5187 microcontroller (MCU) is part of the MSP highly integrated, ultra-low-power 32-bit
MCU family based on the enhanced Arm® Cortex®-M0+ 32-bit core platform operating at up to 80-MHz
frequency. This MCU offers high-performance analog peripheral integration, supports extended
temperature ranges from -40 °C to 125 °C, and operates with supply voltages ranging from 1.62 V to
3.6 V.

Hardware
********

The MSPM0G5187 provides 128KB of embedded flash program memory with built-in error correction
code (ECC) and 32KB of SRAM with a hardware parity option. This MCU also incorporates a
memory protection unit, 12-channel DMA, and a variety of peripherals including:

* Analog.

  * One 12-bit ADC with up to 26 external channels.

  * Two configurable internal voltage references.

  * One high-speed comparator with built-in reference DAC.

* Digital.

  * One TinyEngine NPU.

  * Four timers.

    * Two 16-bit general-purpose timers.

    * One 16-bit general-purpose timer with low-power operation in STANDBY mode.

    * One 16-bit advanced timer with deadband support and up to 8 PWM channels.

  * One basic software timer including four independent configurable 16-bit counters.

  * Two windowed-watchdog timers and one independent watchdog timer.

  * One RTC with alarm and calendar modes.

* Data Integrity and Encryption.

  * One AES HW accelerator.

  * One Cyclic Redundancy Check (CRC) accelerator.

* Communication.

  * Four configurable serial interfaces (UNICOMM) supporting UART, I2C, and SPI.

  * One digital audio interface (I2S) supporting controller and target modes.

  * One USB 2.0 full-speed interface supporting device and host modes.

.. image:: img/lp_mspm0g5187.webp
     :align: center
     :alt: MSPM0G5187 LaunchPad development board

Zephyr uses the ``lp_mspm0g5187`` board for building LP_MSPM0G5187.

Features
********

- Onboard XDS110 debug probe
- EnergyTrace technology available for ultra-low-power debugging
- 2 buttons, 1 LED, and 1 RGB LED for user interaction
- One USB Type-C connector for the MCU USB interface
- One microSD slot
- One microphone and one audio ADC
- Onboard 40-MHz (HFXT) and 32-kHz (LFXT) crystals

Details on the MSPM0G5187 LaunchPad can be found on the `TI LP_MSPM0G5187 Product Page`_.

Supported Features
==================

.. zephyr:board-supported-hw::

Building and Flashing
*********************

Building
========

Follow the :ref:`getting_started` instructions for Zephyr application development.

For example, to build the hello_world application for the MSPM0G5187 LaunchPad:

.. zephyr-app-commands::
   :zephyr-app: samples/hello_world
   :board: lp_mspm0g5187
   :goals: build

The resulting ``zephyr.bin`` binary in the build directory can be flashed onto
MSPM0G5187 LaunchPad using the steps mentioned below.

Flashing
========

OpenOCD can be used to program the flash memory on the devices.

.. code-block:: console

   $ west flash --openocd <path to cloned dir>/src/openocd --openocd-search <path to cloned dir>/tcl

Flashing can also be done using JLINK.

.. code-block:: console

   $ west flash --runner jlink

Debugging
=========

You can debug an application in the usual way. Here is an example for the
:zephyr:code-sample:`hello_world` application.

.. zephyr-app-commands::
   :zephyr-app: samples/hello_world
   :board: lp_mspm0g5187
   :goals: debug

References
**********

- `TI MSPM0 MCU Page`_
- `MSPM0G5187 TRM`_

.. _TI MSPM0 MCU Page:
   https://www.ti.com/microcontrollers-mcus-processors/arm-based-microcontrollers/arm-cortex-m0-mcus/overview.html

.. _MSPM0G5187 TRM:
   https://www.ti.com/lit/slau846

.. _TI LP_MSPM0G5187 Product Page:
   https://www.ti.com/tool/LP-MSPM0G5187
