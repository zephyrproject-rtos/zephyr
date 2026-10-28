.. zephyr:board:: nrf93m1dk_lm20b

Overview
********

.. note::
   You can find more information about the nRF93M1 module on the `nRF93M1 website`_.

The nRF93M1 Development Kit (DK) version 0.6 is a single-board development kit for evaluation
and development of LTE Cat 1 bis IoT applications using the nRF93M1 cellular module.
The board integrates the Nordic Semiconductor nRF54LM20B as the host MCU and the
nRF93M1 as the LTE Cat 1 bis modem module, connected over UART.

.. figure:: img/nrf93m1dk_lm20b.webp
     :align: center
     :alt: nRF93M1 DK v0.6

     nRF93M1 DK v0.6 (Credit: Nordic Semiconductor)

Board name change
=================

Version 0.6 of the nRF93M1 DK uses the nRF54LM20B SoC as the host MCU, while versions up to
0.4 use the nRF54L15.
Because the host MCU is different, this version is a separate board in Zephyr and uses
the new name ``nrf93m1dk_lm20b``, instead of ``nrf93m1dk``, which is used for the older versions.
Use the ``nrf93m1dk`` board name for DK versions 0.4 and older.

Hardware
********

The nRF93M1 DK includes the following hardware components:

* nRF54LM20B host MCU (ARM Cortex-M33 application core + RISC-V FLPR core)
* nRF93M1 LTE Cat 1 bis modem module
* nPM1300 PMIC with battery charger
* USB-C connector for programming, debugging and power

Supported Features
==================

.. zephyr:board-supported-hw::

Connections and IOs
===================

LED
---

* LED1 (blue) = P1.9
* LED2 (red) = P1.10
* LED3 (green) = P1.8

Push buttons
------------

* BUTTON1 = P0.5
* BUTTON2 = P0.6
* BUTTON3 = P0.7

nRF93M1 Modem
=============

The nRF93M1 modem module is connected to the nRF54LM20B host MCU over UART with
hardware flow control (``uart00``). The following control signals are available:

* Power key = P1.13
* Reset = P1.12
* DTR = P1.19
* RING = P1.30
* STATUS = P1.29
* UART switch = P2.6

Programming and Debugging
*************************

.. zephyr:board-supported-runners::

Applications for the ``nrf93m1dk_lm20b/nrf54lm20b/cpuapp`` and
``nrf93m1dk_lm20b/nrf54lm20b/cpuapp/ns`` board targets (application core) and for the
``nrf93m1dk_lm20b/nrf54lm20b/cpuflpr`` board target (FLPR core) can be
built, flashed, and debugged in the usual way. See
:ref:`build_an_application` and :ref:`application_run` for more details on
building and running.

Flashing
========

As an example, this section shows how to build and flash the :zephyr:code-sample:`hello_world`
application.

Follow the instructions in the :ref:`nordic_segger` page to install
and configure all the necessary software. Further information can be
found in :ref:`nordic_segger_flashing`.

To build and program the sample to the nRF93M1 DK, complete the following steps:

First, connect the nRF93M1 DK to your computer using the USB1 port on the DK.
Next, build the sample by running the following command:

.. zephyr-app-commands::
   :zephyr-app: samples/hello_world
   :board: nrf93m1dk_lm20b/nrf54lm20b/cpuapp
   :goals: build flash

Debugging
=========

Refer to the :ref:`nordic_segger` page to learn about debugging Nordic boards with a
Segger IC.

References
**********

.. target-notes::

.. _nRF93M1 website: https://www.nordicsemi.com/Products/nRF93M1
