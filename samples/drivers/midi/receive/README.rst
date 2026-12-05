.. zephyr:code-sample:: midi-receive
   :name: MIDI receive
   :relevant-api: midi_interface

   Receive MIDI messages and log them to the console.

Overview
********

This sample registers a receive callback on a ``midi0`` devicetree node using
``midi_set_ops()``, drains incoming bytes with ``midi_process()``, and logs each
received Universal MIDI Packet via the Zephyr logging subsystem.

Building and Running
********************

Provide a board overlay defining a ``midi0`` node (see
:zephyr_file:`samples/drivers/midi/receive/boards/qemu_cortex_m3.overlay` for an
example), then build as follows:

.. zephyr-app-commands::
   :zephyr-app: samples/drivers/midi/receive
   :board: qemu_cortex_m3
   :goals: build
   :compact:
