.. zephyr:code-sample:: midi-send
   :name: MIDI send
   :relevant-api: midi_interface

   Periodically transmit MIDI Note On and Note Off messages.

Overview
********

This sample transmits alternating Middle C Note On and Note Off messages on a
``midi0`` devicetree node every 500 ms using ``midi_send()``.

Building and Running
********************

Provide a board overlay defining a ``midi0`` node (see
:zephyr_file:`samples/drivers/midi/send/boards/qemu_cortex_m3.overlay` for an
example), then build as follows:

.. zephyr-app-commands::
   :zephyr-app: samples/drivers/midi/send
   :board: qemu_cortex_m3
   :goals: build
   :compact:
