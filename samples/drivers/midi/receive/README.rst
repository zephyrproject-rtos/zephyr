.. zephyr:code-sample:: midi-receive
   :name: MIDI receive
   :relevant-api: midi_interface

   Receive MIDI messages and log the converted UMP packets to the console.

Overview
********

This sample registers a receive callback on a ``midi0`` devicetree node using
:c:func:`midi_set_ops` and drains incoming serial bytes with
:c:func:`midi_process`. The MIDI UART driver converts the incoming 31250 bps
MIDI 1.0 serial byte-stream into Universal MIDI Packets (:c:struct:`midi_ump`),
and the callback logs each converted UMP packet via the Zephyr logging
subsystem.

Requirements
************

* A board with a UART configured at 31250 bps bound to a ``midi0``
  (``zephyr,midi-uart``) devicetree node.
* The default :zephyr_file:`samples/drivers/midi/receive/app.overlay` binds
  ``midi0`` to ``&arduino_serial`` (Arduino R3 header D0/D1) for boards that
  define it. Board-specific overlays are provided under ``boards/`` for
  ``qemu_cortex_m3`` and ``frdm_mcxe31b``.
* When running on physical hardware, connect a MIDI 1.0 5-pin DIN opto-isolated
  RX circuit between the transmitting MIDI instrument and the UART RX pin. For
  3.3 V boards, use a 3.3 V-compatible optocoupler circuit compliant with the
  MIDI Association CA-033 (*MIDI 1.0 Electrical Specification Update*).
* This sample has been tested on ``nrf5340dk/nrf5340/cpuapp`` (using
  ``app.overlay``), ``frdm_mcxe31b`` (using ``boards/frdm_mcxe31b.overlay``),
  and ``qemu_cortex_m3``.

Building and Running
********************

Build for a board with ``arduino_serial`` (using the default ``app.overlay``)
or a board with an overlay in ``boards/``, for example:

.. zephyr-app-commands::
   :zephyr-app: samples/drivers/midi/receive
   :board: nrf5340dk/nrf5340/cpuapp
   :goals: build flash
   :compact:

Or build and run in QEMU:

.. zephyr-app-commands::
   :zephyr-app: samples/drivers/midi/receive
   :board: qemu_cortex_m3
   :goals: build run
   :compact:

Sample Output
*************

.. code-block:: console

   [00:00:00.000,000] <inf> midi_receive: MIDI receive sample started
   [00:00:10.779,000] <inf> midi_receive: Note On  ch=1 note=60 vel=85
   [00:00:11.661,000] <inf> midi_receive: Note On  ch=1 note=60 vel=0
   [00:00:16.014,000] <inf> midi_receive: Control Change ch=1 cc=1 val=127
   [00:00:18.572,000] <inf> midi_receive: Pitch Bend ch=1 val=-266
   [00:00:18.611,000] <inf> midi_receive: Pitch Bend ch=1 val=-1323
