.. SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
.. SPDX-FileCopyrightText: Copyright 2026 u-blox AG
.. SPDX-License-Identifier: Apache-2.0

.. zephyr:board:: ubx_evkalmab2

Overview
********

The u-blox ALMA-B2 EVK provides support for the u-blox ALMA-B2 module containing
the Nordic Semiconductor nRF54LM20 SoC.

Hardware
********

u-blox ALMA-B2 EVK has one high-frequency and one low-frequency crystal
oscillator:

* High-frequency 32 MHz crystal oscillator (HFXO)
* Low-frequency 32.768 kHz crystal oscillator (LFXO)

The high-frequency 32 MHz crystal oscillator (HFXO) is internal to the module
and does not require external capacitors.

The low-frequency 32.768 kHz crystal oscillator (LFXO) can be configured to use
either internal or external capacitors.

The board has an RGB LED with the following GPIO connections:

* Red: P1.22
* Green: P1.25
* Blue: P1.27

The board has 4 buttons with the following GPIO connections:

* Button 1: P1.26
* Button 2: P1.09
* Button 3: P1.08
* Button 4: P0.05

Supported Features
==================

.. zephyr:board-supported-hw::

Programming and Debugging
*************************

.. zephyr:board-supported-runners::

Build the :zephyr:code-sample:`hello_world` sample for the application core with:

.. code-block:: console

   west build -b ubx_evkalmab2/nrf54lm20a/cpuapp samples/hello_world

Flashing
========

As an example, this section shows how to build and flash the :zephyr:code-sample:`hello_world`
application.

.. warning::

   When programming the device, you might get an error similar to the following message::

    ERROR: The operation attempted is unavailable due to readback protection in
    ERROR: your device. Please use --recover to unlock the device.

   This error occurs when readback protection is enabled.
   To disable the readback protection, you must *recover* your device.

   Enter the following command to recover the core::

    west flash --recover

   The ``--recover`` command erases the flash memory and then writes a small binary into
   the recovered flash memory.
   This binary prevents the readback protection from enabling itself again after a pin
   reset or power cycle.

Follow the instructions in the :ref:`nordic_segger` page to install
and configure all the necessary software. Further information can be
found in :ref:`nordic_segger_flashing`.

To build and program the sample to the ALMA-B2 EVK, complete the following steps:

First, connect the ALMA-B2 EVK to you computer using the IMCU USB port on the DK.
Next, build the sample by running the following command:

.. zephyr-app-commands::
   :zephyr-app: samples/hello_world
   :board: ubx_evkalmab2/nrf54lm20a/cpuapp
   :goals: build flash

Testing the LEDs and buttons on the ALMA-B2 EVK
************************************************

Test the ALMA-B2 EVK with :zephyr:code-sample:`blinky` or :zephyr:code-sample:`button` samples.


.. _ubx_evkalmab2_nrf54lm20a:

nRF54LM20A emulation on ALMA-B2 EVK
************************************

The ``ubx_evkalmab2/nrf54lm20a`` board is a modified version of the :zephyr:board:`ubx_evkalmab2`
that enforces the limitations imposed by the NPU-less SoC nRF54LM20A IC, present in the ALMA-B20x
module variants. You can develop for these modules while using the ALMA-B2 EVK.

See `ALMA-B2 website`_ for the official reference on the module itself.


References
**********

.. target-notes::

.. _ALMA-B2 EVK: https://www.u-blox.com/en/product/evk-alma-b2
.. _ALMA-B2 website: https://www.u-blox.com/en/product/alma-b2-series
