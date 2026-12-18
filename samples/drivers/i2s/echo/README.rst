.. zephyr:code-sample:: i2s-echo
   :name: I2S echo
   :relevant-api: i2s_interface

   Process an audio stream to add an echo effect.

Overview
********

This sample demonstrates how to use an I2S driver in a simple processing of
an audio stream. It configures and starts both the RX and TX streams and then
mixes the original signal with its delayed form that is buffered, providing
a simple echo effect.

Requirements
************

The sample uses the WM8731 audio CODEC that can be found, for example,
on the Audio Codec Shield, but it can be easily adapted to use other
CODECs. The I2S device to be used by the sample is specified by defining
a devicetree node label named ``i2s_rxtx0`` or separate node labels ``i2s_rx0``
and ``i2s_tx0`` if separate I2S devices are to be used for the RX and TX
streams.

This sample has been tested on :zephyr:board:`nrf52840dk` (nrf52840dk/nrf52840)
and :zephyr:board:`nrf5340dk` (nrf5340dk/nrf5340/cpuapp), using the Audio Codec
Shield, and provides overlay files for both of these boards. A configuration is
also provided for :zephyr:board:`max32690evkit` (max32690evkit/max32690/m4),
using its onboard MAX9867 audio CODEC.

More information about the used shield and the CODEC itself can be found here:

- `Audio Codec Shield`_
- `WM8731`_

Building and Running
********************

The code can be found in :zephyr_file:`samples/drivers/i2s/echo`.

To build and flash the application:

.. zephyr-app-commands::
   :zephyr-app: samples/drivers/i2s/echo
   :board: nrf52840dk/nrf52840
   :goals: build flash
   :compact:

On the Nordic boards, press Button 1 to toggle the echo effect and Button 2 to
stop the streams.

MAX32690EVKIT
=============

Set jumpers JP9 and JP10 to positions 2-3. Connect the audio source to the
``LINE_IN`` jack and headphones to the ``HD_PHONE`` jack.

.. zephyr-app-commands::
   :zephyr-app: samples/drivers/i2s/echo
   :board: max32690evkit/max32690/m4
   :goals: build flash
   :compact:

Press SW2 to toggle the echo effect. Stream stop/restart control is not
available on this board.

.. _Audio Codec Shield: http://wiki.openmusiclabs.com/wiki/AudioCodecShield
.. _WM8731: https://www.cirrus.com/products/wm8731/
