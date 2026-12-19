.. zephyr:board:: nrf54ls05dk

Overview
********

.. note::
   You can find more information about the nRF54LS05B SoC on the `nRF54LS05B website`_.
   For the nRF54LS05B technical documentation and other resources (such as
   SoC Datasheet), see the `nRF54L documentation`_ page.

The nRF54LS05 Development Kit hardware provides support for the Nordic Semiconductor
nRF54LS05B Arm Cortex-M33 CPU.

Hardware
********

nRF54LS05 DK has two crystal oscillators:

* High-frequency 32 MHz crystal oscillator (HFXO)
* Low-frequency 32.768 kHz crystal oscillator (LFXO)

The crystal oscillators can be configured to use either
internal or external capacitors.

Supported Features
==================

.. zephyr:board-supported-hw::

Programming and Debugging
*************************

.. zephyr:board-supported-runners::

Applications for the ``nrf54ls05dk/nrf54ls05b/cpuapp`` board target can be
built, flashed, and debugged in the usual way. See
:ref:`build_an_application` and :ref:`application_run` for more details on
building and running.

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

To build and program the sample to the nRF54LS05 DK, complete the following steps:

First, connect the nRF54LS05 DK to your computer using the DEBUGGER USB port on the DK.
Next, build the sample by running the following command:

.. zephyr-app-commands::
   :zephyr-app: samples/hello_world
   :board: nrf54ls05dk/nrf54ls05b/cpuapp
   :goals: build flash

Testing the LEDs and buttons on the nRF54LS05 DK
************************************************

Test the nRF54LS05 DK with :zephyr:code-sample:`blinky` or :zephyr:code-sample:`button` samples.


.. _nrf54ls05dk_nrf54ls05a:

nRF54LS05A emulation on nRF54LS05 DK
************************************

The ``nrf54ls05dk/nrf54ls05a`` board is a modified version of the :zephyr:board:`nrf54ls05dk`
that enforces the limitations imposed by the nRF54LS05A IC, which is the variant of the original
nRF54LS05B IC with smaller RAM. Since Nordic does not offer a development kit for the nRF54LS05A,
you can use this board to develop for this IC while using the nRF54LS05 Development Kit (PCA10214).

See `nRF54LS05A website`_ for the official reference on the IC itself.


References
**********

.. target-notes::

.. _nRF54LS05B website: https://www.nordicsemi.com/Products/nRF54LS05B
.. _nRF54L documentation: https://docs.nordicsemi.com/bundle/ncs-latest/page/nrf/app_dev/device_guides/nrf54l/index.html
.. _nRF54LS05A website: https://www.nordicsemi.com/Products/nRF54LS05A
