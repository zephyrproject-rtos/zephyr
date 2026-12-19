.. zephyr:board:: kallisto_sy021

.. _kallisto_sy021:

Overview
********

The Kallisto® SY021-PCB is a standalone sensor platform module based on the
Nordic Semiconductor nRF52840 SoC. It combines sensors, Bluetooth LE,
flash memory and battery power management. The module can
operate independently or be integrated into a carrier board using its bottom
LGA pads. A separate extension connector provides access to shared sensor
interfaces and additional I/O signals.

Hardware
********

* nRF52840 SoC with a 64 MHz Arm Cortex-M4F, 1 MB flash and 256 KB RAM
* Bluetooth LE radio with an on-board 2.4 GHz antenna
* BMI270 inertial sensor and LIS2MDL magnetometer
* BME680 environmental sensor, OPT3002 optical sensor and PDM microphone
* 1 Gbit SPI NOR flash
* User LED, reset button and four low-side switching outputs
* USB-C, battery and 10-pin extension connectors, and bottom LGA pads
* nPM1100 power management, LiPo charging and Qi receiver circuitry

Logic signals are nominally 1.8 V. Check interface voltage compatibility before
connecting external equipment. See the `SY021-PCB datasheet`_ for connector
pinouts and electrical requirements.

SWD debug interface
===================

Connect the probe to the LGA debug pads:

+----------+----------+---------------------------------------------+
| LGA pad  | Signal   | Notes                                       |
+==========+==========+=============================================+
| 11       | SWDCLK   | SWD clock                                   |
+----------+----------+---------------------------------------------+
| 12       | SWDIO    | SWD data                                    |
+----------+----------+---------------------------------------------+
| 13       | SWO      | Optional trace output                       |
+----------+----------+---------------------------------------------+
| 14       | nRES     | Active-low; shared with reset button        |
+----------+----------+---------------------------------------------+
| 10, 30,  | GND      | Ground                                      |
| 34, 39   |          |                                             |
+----------+----------+---------------------------------------------+
| 9, 20    | +1V8     | Module 1.8 V output; probe reference        |
+----------+----------+---------------------------------------------+

Do not power the module from the probe; use USB-C or the battery connector.
The +1V8 pads are module outputs.

Supported Features
==================

.. zephyr:board-supported-hw::

For more details, refer to the official `Kallisto documentation`_.

MCUboot
========

The board Devicetree describes the following internal flash partitions for
MCUboot:

================  ==========  ==========
Partition         Offset      Size
================  ==========  ==========
MCUboot           0x00000     0x0c000
Image slot 0      0x0c000     0x67000
Image slot 1      0x73000     0x67000
Scratch           0xda000     0x1e000
Storage           0xf8000     0x08000
================  ==========  ==========

MCUboot is disabled by default, and the application links at ``0x0``.

Programming and Debugging
*************************

.. zephyr:board-supported-runners::

The board has no on-board debug probe. Connect an external SWD probe to the
bottom LGA debug pads. The SWD signals use 1.8 V logic.

Building
========

Build :zephyr:code-sample:`hello_world` with:

.. zephyr-app-commands::
   :zephyr-app: samples/hello_world
   :board: kallisto_sy021/nrf52840
   :goals: build
   :compact:

Console output
==============

The default console is UART0 at 9600 baud, with TX on P0.21 and RX on P0.20.

Flashing
========

Build and flash, for example with a J-Link:

.. code-block:: console

   $ west build -b kallisto_sy021/nrf52840 -d build/hello_world zephyr/samples/hello_world
   $ west flash -d build/hello_world -r jlink

Use ``west flash --context`` from the build directory to list the available
runners.

Debugging
=========

Use the same SWD connection. For example, with a J-Link:

.. code-block:: console

   $ west debug -d build/hello_world -r jlink

This starts a GDB server and connects GDB to the target. SWO is available on
LGA pad 13. See :ref:`nordic_segger` for J-Link setup.

Testing
*******

Testing the LED
===============

Build and flash :zephyr:code-sample:`blinky`:

.. zephyr-app-commands::
   :zephyr-app: samples/basic/blinky
   :board: kallisto_sy021/nrf52840
   :goals: build flash
   :compact:

The sample blinks the active-high user LED on P1.13.

Testing sensors
===============

Build and flash :zephyr:code-sample:`sensor_shell`:

.. zephyr-app-commands::
   :zephyr-app: samples/sensor/sensor_shell
   :board: kallisto_sy021/nrf52840
   :goals: build flash
   :compact:

Use the console to list sensors with ``sensor info``.

For example, configure and read the BMI270 accelerometer in the console:

.. code-block:: console

   sensor attr_set bosch_bmi270@1 accel_xyz sampling_frequency 100
   sensor get bosch_bmi270@1 accel_xyz

Testing Bluetooth
=================

Build and flash :zephyr:code-sample:`bluetooth_beacon`:

.. zephyr-app-commands::
   :zephyr-app: samples/bluetooth/beacon
   :board: kallisto_sy021/nrf52840
   :goals: build flash
   :compact:

:zephyr:code-sample:`ble_peripheral_hr` advertises a Heart Rate service as
``Zephyr Heartrate Sensor``.

References
**********

.. target-notes::

.. _SY021-PCB datasheet: https://docs.sensry.net/datasheets/sy021-pcb/
.. _Kallisto documentation: https://docs.sensry.net/kallisto/
