.. zephyr:board:: usbcanfd_lin

Overview
********

The USBCANFD LIN is a USB adapter with one CAN FD channel and one LIN channel,
based on the :zephyr:board:`usbcanfd_solo`. More information can be found on the
`can-module.com website`_.

Hardware
********

The USBCANFD LIN board is equipped with an STM32G431CB microcontroller and features
galvanic isolation of the CAN and LIN channels, a software-switchable CAN termination,
a TJA1021 LIN transceiver with a software-switchable commander pull-up and status LEDs
for both channels.

Default Zephyr Peripheral Mapping
=================================

.. rst-class:: rst-columns

- CAN_RX/BOOT0 : PB8
- CAN_TX : PB9
- CAN_TERM : PB5
- LIN_TX : PB6
- LIN_RX : PB7
- LIN_COMMANDER : PB4
- ledRX : PA6
- ledTX : PA5
- ledLIN_RX : PA3
- ledLIN_TX : PA4
- USB_DN : PA11
- USB_DP : PA12
- SWDIO : PA13
- SWCLK : PA14
- NRST : PG10

Supported Features
==================

.. zephyr:board-supported-hw::

System Clock
============

The system clock is 160 MHz from the PLL driven by a 16 MHz crystal. The FDCAN1
peripheral is driven by PLLQ, which has a frequency of 80 MHz.

LIN
===

USART1 is used as LIN controller through the ``lin1`` node
(:dtcompatible:`st,stm32-lin`). The TJA1021 transceiver is always in normal
mode. PB4 switches the 1 kOhm commander pull-up on the LIN bus and is driven
by the application according to the LIN mode.

Programming and Debugging
*************************

.. zephyr:board-supported-runners::

Build and flash applications as usual (see :ref:`build_an_application` and :ref:`application_run`
for more details).

Flashing
========

Flashing via USB DFU requires access to the built-in ROM bootloader. Entry into DFU mode is
managed via option bytes: use an external debugger (such as ST-LINK) to change the
``nswBoot0`` bit to ``1`` to enter DFU mode. After flashing the firmware via USB DFU, change
the ``nswBoot0`` bit back to ``0`` to boot from Flash memory.

Alternatively, you can flash the board directly using an ST-LINK debugger.

Here is an example for the :zephyr:code-sample:`blinky` application.

.. zephyr-app-commands::
   :zephyr-app: samples/basic/blinky
   :board: usbcanfd_lin
   :goals: flash

References
**********

.. _can-module.com website:
   https://can-module.com

.. _STM32G431CB on www.st.com:
   https://www.st.com/en/microcontrollers-microprocessors/stm32g431cb.html
