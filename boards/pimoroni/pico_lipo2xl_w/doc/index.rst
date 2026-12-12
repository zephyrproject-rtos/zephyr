.. zephyr:board:: pico_lipo2xl_w

Overview
********

The `Pimoroni Pico LiPo 2 XL W`_ is a board featuring the Raspberry Pi RP2350B SoC and
the Raspberry Pi Radio Module 2. It includes USB Type-C, built-in LiPo/LiIon charging,
Qwiic/STEMMA QT and SP/CE connectors, a debug connector, a power button,
and a BOOT button. It is longer than a standard Pico to make room for the extra GPIO
and the wireless module.

Hardware
********

- Dual Cortex-M33 or Hazard3 processors at up to 150MHz
- 520KB of SRAM, 8MB of PSRAM, 16MB of on-board QSPI flash
- Raspberry Pi Radio Module 2 for 2.4GHz wireless and Bluetooth
- USB 1.1 with device and host support, USB-C connector
- Low-power sleep and dormant modes
- Drag-and-drop programming using mass storage over USB
- 40 exposed GPIO pins across two 30-pin headers
- 2-pin JST-PH battery connector with MCP73831 charger (215mA charge current)
  and XB6096I2S battery protector
- Battery voltage sensing on GP43
- A Qwiic/STEMMA QT (Qw/ST) connector and a SP/CE connector
- 3-pin debug connector, which can be used with `Raspberry Pi Debug Probe`_.
- Power button and BOOT button (BOOT button also usable as a user switch)

Supported Features
==================

.. zephyr:board-supported-hw::

You can use peripherals that are made by using the PIO.
See :ref:`rpi_pico_pio_based_features`

Programming and Debugging
*************************

.. zephyr:board-supported-runners::

The overall explanation regarding flashing and debugging is the same as for :zephyr:board:`rpi_pico`.
See :ref:`rpi_pico_programming_and_debugging` in :zephyr:board:`rpi_pico` documentation. N.b. OpenOCD support requires using Raspberry Pi's forked version of OpenOCD.

Below is an example of building and flashing the :zephyr:code-sample:`hello_world` application.

.. zephyr-app-commands::
   :zephyr-app: samples/hello_world
   :board: pico_lipo2xl_w/rp2350b/m33_0
   :goals: build flash
   :flash-args: --openocd /usr/local/bin/openocd

Wi-Fi Firmware Setup
====================

Before building applications that use Wi-Fi, you must fetch the required Wi-Fi firmware blobs.
The Infineon CYW43439 chip requires proprietary firmware and CLM (Country Localization Module) files.

Run the following command to download these blobs:

.. code-block:: console

   west blobs fetch hal_infineon

This command downloads the necessary firmware files from Infineon's repositories, including:

- ``43439A0.bin`` - Wi-Fi firmware for CYW43439
- ``43439A0.clm_blob`` - Country localization data

You only need to run this command once per workspace. Without these blobs, the build will fail with
CMake errors about missing firmware files.

Building Wi-Fi Applications
============================

After fetching the blobs, you can build Wi-Fi applications:

.. zephyr-app-commands::
   :zephyr-app: samples/net/wifi/shell
   :board: pico_lipo2xl_w/rp2350b/m33_0
   :goals: build flash
   :flash-args: --openocd /usr/local/bin/openocd

References
**********

.. target-notes::

.. _Pimoroni Pico LiPo 2 XL W:
  https://shop.pimoroni.com/products/pimoroni-pico-lipo-2-xl-w

.. _Raspberry Pi Debug Probe:
   https://www.raspberrypi.com/documentation/microcontrollers/debug-probe.html
