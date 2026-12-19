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

Sample Output
*************

.. code-block:: console

   [00:00:05.120,000] <inf> midi_receive: Voice cmd=0x9 ch=1 p1=60 p2=100
   [00:00:05.620,000] <inf> midi_receive: Voice cmd=0x8 ch=1 p1=60 p2=0
   [00:00:05.640,000] <inf> midi_receive: System status=0xF8 p1=0 p2=0
