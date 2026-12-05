.. SPDX-FileCopyrightText: Copyright (c) 2026 Marcin Niestroj
.. SPDX-License-Identifier: Apache-2.0

.. _seeed_wio_sx1262_xiao:

Seeed Studio Wio-SX1262 for XIAO
################################

Overview
********

The Wio-SX1262 for XIAO is a compact LoRa expansion board based on the
Semtech SX1262 transceiver. It connects to Seeed Studio XIAO boards through the
standard XIAO pin headers.

.. figure:: seeed_wio_sx1262_xiao.webp
   :align: center
   :alt: Wio-SX1262 for XIAO

   Wio-SX1262 for XIAO (Credit: Seeed Studio)

More information is available on the `Wio-SX1262 for XIAO product page`_, in the
`Wio-SX1262 for XIAO schematic`_ and in the `Wio-SX1262 module datasheet`_.

This shield definition supports only the carrier with the XIAO pin headers. The
Wio-SX1262 carrier from the XIAO ESP32S3 kit, which connects through a board-to-board
connector, has different control signals and is not compatible with this overlay.

Hardware
********

The shield uses the following XIAO pins:

.. list-table:: Pin assignment
   :header-rows: 1

   * - Function
     - XIAO pin
   * - SPI SCK
     - D8
   * - SPI MISO
     - D9
   * - SPI MOSI
     - D10
   * - SX1262 NSS
     - D4
   * - SX1262 RESET
     - D2
   * - SX1262 BUSY
     - D3
   * - SX1262 DIO1
     - D1
   * - RF switch receive enable
     - D5
   * - User button
     - D0

The SX1262 DIO2 signal selects transmit while D5 selects receive. DIO3 supplies
the TCXO at 1.8 V, and the radio uses its internal DC-DC regulator.

The XIAO I2C interface (``xiao_i2c``) is disabled, as D4 and D5 are used by the shield.

The user button is available through the ``sw0`` alias and reports ``INPUT_KEY_0``.

.. warning::

   Connect a suitable 862-930 MHz antenna to the LoRa antenna connector before
   transmitting. Operating the SX1262 without an antenna can damage its RF output.

Requirements
************

This shield can be used with a board that provides the XIAO connector, see
:dtcompatible:`seeed,xiao-gpio`, and defines the ``xiao_spi`` and ``xiao_i2c`` node
labels. The board must support GPIO interrupts on D1.

The radio uses chip select 0 of ``xiao_spi``. A device that the board already has
there, such as the SD card slot of the XIAO ESP32S3 Sense, has to be disabled in
an application overlay.

Programming
***********

Set ``--shield seeed_wio_sx1262_xiao`` when you invoke ``west build``. The shield
works with any of the LoRa backends. For example, to build the
:zephyr:code-sample:`lora-send` sample for the :zephyr:board:`xiao_nrf54l15` with
the native LoRa backend (:kconfig:option:`CONFIG_LORA_MODULE_BACKEND_NATIVE`):

.. zephyr-app-commands::
   :zephyr-app: samples/drivers/lora/send
   :board: xiao_nrf54l15/nrf54l15/cpuapp
   :shield: seeed_wio_sx1262_xiao
   :gen-args: -DCONFIG_LORA_MODULE_BACKEND_NATIVE=y
   :goals: build

References
**********

.. target-notes::

.. _Wio-SX1262 for XIAO product page:
   https://www.seeedstudio.com/Wio-SX1262-for-XIAO-p-6379.html
.. _Wio-SX1262 for XIAO schematic:
   https://files.seeedstudio.com/products/SenseCAP/Wio_SX1262/Wio-SX1262%20for%20XIAO%20V1.0_SCH.pdf
.. _Wio-SX1262 module datasheet:
   https://files.seeedstudio.com/products/SenseCAP/Wio_SX1262/Wio-SX1262_Module_Datasheet.pdf
