.. zephyr:code-sample:: midi-send
   :name: MIDI send
   :relevant-api: midi_interface

   Periodically transmit MIDI Note On and Note Off messages.

Overview
********

This sample transmits alternating Middle C Note On and Note Off messages on a
``midi0`` devicetree node every 500 ms using :c:func:`midi_send`. Each outgoing
message is constructed as a Universal MIDI Packet (:c:struct:`midi_ump`) and
encoded by the MIDI UART driver into a 31250 bps MIDI 1.0 serial byte-stream.

Requirements
************

* A board with a UART configured at 31250 bps bound to a ``midi0``
  (``zephyr,midi-uart``) devicetree node.
* The default :zephyr_file:`samples/drivers/midi/send/app.overlay` binds
  ``midi0`` to ``&arduino_serial`` (Arduino R3 header D0/D1) for boards that
  define it. Board-specific overlays are provided under ``boards/`` for
  ``qemu_cortex_m3`` and ``frdm_mcxe31b``.
* When running on physical hardware, connect a MIDI 1.0 5-pin DIN current-loop
  TX circuit between the UART TX pin and the receiving MIDI instrument. For
  3.3 V boards, use a buffered 3.3 V MIDI OUT circuit compliant with the MIDI
  Association CA-033 (*MIDI 1.0 Electrical Specification Update*), which uses
  33 ohm and 10 ohm series resistors to maintain the 5 mA current loop
  (legacy 5 V circuits with 220 ohm resistors cannot supply 5 mA at 3.3 V).
* This sample has been tested on ``nrf5340dk/nrf5340/cpuapp`` (using
  ``app.overlay``), ``frdm_mcxe31b`` (using ``boards/frdm_mcxe31b.overlay``),
  and ``qemu_cortex_m3``.

Building and Running
********************

Build for a board with ``arduino_serial`` (using the default ``app.overlay``)
or a board with an overlay in ``boards/``, for example:

.. zephyr-app-commands::
   :zephyr-app: samples/drivers/midi/send
   :board: nrf5340dk/nrf5340/cpuapp
   :goals: build flash
   :compact:

Or build and run in QEMU:

.. zephyr-app-commands::
   :zephyr-app: samples/drivers/midi/send
   :board: qemu_cortex_m3
   :goals: build run
   :compact:

Sample Output
*************

.. code-block:: console

   [00:00:00.000,000] <inf> midi_send: MIDI send sample started
   [00:00:00.000,000] <inf> midi_send: Sent Note On  ch=1 note=60 vel=100
   [00:00:00.500,000] <inf> midi_send: Sent Note Off ch=1 note=60 vel=0
