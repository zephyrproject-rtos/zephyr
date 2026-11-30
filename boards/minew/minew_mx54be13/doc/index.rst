.. zephyr:board:: minew_mx54be13

Overview
********

The Minew MX54BE13 development board uses the ME54BS13 module, based on the
Nordic nRF54LM20A SoC.

Hardware
********

The board supports the Arm Cortex-M33 application core and the RISC-V
fast lightweight peripheral processor (FLPR). The application core console
uses USB CDC ACM by default.

Supported Features
==================

.. zephyr:board-supported-hw::

Programming and Debugging
*************************

.. zephyr:board-supported-runners::

Flashing
========

Build and flash the :zephyr:code-sample:`hello_world` application.

.. zephyr-app-commands::
   :zephyr-app: samples/hello_world
   :board: minew_mx54be13/nrf54lm20a/cpuapp
   :goals: build flash

Connect the board's USB port to your host and open the USB CDC ACM serial
port to view the sample's console output.

Applications for the ``minew_mx54be13/nrf54lm20a/cpuflpr`` board target need
to be built using sysbuild to include the ``vpr_launcher`` image for the
application core.

References
**********

* `Minew MX54BE13 development board`_
* `Minew ME54BS13 module`_

.. _Minew MX54BE13 development board:
   https://store.minewsemi.com/product/nrf54lm20a-me54bs13-bluetooth-module-mx54be13-development-board/
.. _Minew ME54BS13 module:
   https://en.minewsemi.com/bluetooth-module/nrf54lm20a-me54bs13
