.. _midi_api:

MIDI 1.0 Serial Transport
#########################

Overview
********

The MIDI subsystem API (:zephyr_file:`include/zephyr/midi/midi.h`) provides a
transport-independent interface for sending and receiving MIDI 1.0 messages
over hardware peripherals such as serial UART ports.

The subsystem accepts and delivers Universal MIDI Packets (:c:struct:`midi_ump`)
exclusively; applications do not read or write raw MIDI 1.0 wire bytes. Using
:c:struct:`midi_ump` allows serial MIDI 1.0 ports to share the same packet
format used by USB MIDI 2.0 (:ref:`usbd_midi2`) and Network MIDI 2.0.

Byte-stream framing and UMP translation are handled by the ``midi1_ump``
library (:zephyr_file:`include/zephyr/audio/midi1_ump.h`), which is selected
automatically by :kconfig:option:`CONFIG_MIDI_UART`.

.. mermaid::
   :caption: MIDI 1.0 UART transport receive and transmit data paths
   :alt: Flowchart with two horizontal subgraphs stacked vertically. The
         receive path moves incoming 31.25 kbaud MIDI bytes from the UART RX
         ISR through an RX k_msgq and the midi1_ump_rx parser (running in
         either the transport RX thread or midi_process) to the application
         rx_packet_cb callback. The transmit path encodes UMP packets from
         midi_send in midi1_ump_tx, routing System Real-Time bytes (0xF8-0xFF)
         to a priority TX RT ring_buf and all other messages to a normal TX
         ring_buf; the UART TX ISR drains the real-time buffer first, feeding
         one byte per interrupt.

   flowchart TB
       subgraph RX["Receive Path (MIDI 1.0 wire to UMP)"]
           direction LR
           UART_RX["MIDI IN / UART RX ISR\n(31.25 kbaud)"]
           RX_Q["RX k_msgq\n(byte + error)"]
           RX_PARSE["midi1_ump_rx\n(RX thread or\nmidi_process)"]
           RX_CB["Application\nrx_packet_cb(ump)"]

           UART_RX --> RX_Q --> RX_PARSE --> RX_CB
       end

       subgraph TX["Transmit Path (UMP to MIDI 1.0 wire)"]
           direction LR
           TX_APP["Application / Timer ISR\nmidi_send(ump)"]
           TX_ENC["midi1_ump_tx\n(Running Status)"]
           TX_RT["TX RT ring_buf\n(priority)"]
           TX_NORM["TX ring_buf\n(atomic enqueue)"]
           UART_TX["UART TX ISR / MIDI OUT\n(1 byte per IRQ)"]

           TX_APP --> TX_ENC
           TX_ENC -->|"Real-Time\n(0xF8-0xFF)"| TX_RT
           TX_ENC -->|"Channel, Common,\nSysEx"| TX_NORM
           TX_RT -->|"drained first"| UART_TX
           TX_NORM --> UART_TX
       end

Quick-Start Setup
*****************

Devicetree
==========

Attach a :dtcompatible:`zephyr,midi-uart` child node to any board UART
configured at the standard MIDI 1.0 baud rate of 31250 bps (8N1). Multiple
independent MIDI ports can be created by adding a ``zephyr,midi-uart`` child
node to each UART controller:

.. code-block:: dts

   &uart1 {
           current-speed = <31250>;
           status = "okay";

           midi0: midi {
                   compatible = "zephyr,midi-uart";
                   ump-group = <0>;
                   status = "okay";
           };
   };

Kconfig
=======

Enable the MIDI subsystem in ``prj.conf`` (:kconfig:option:`CONFIG_MIDI_UART`
is enabled automatically when a ``zephyr,midi-uart`` node is present in
devicetree):

.. code-block:: kconfig

   CONFIG_SERIAL=y
   CONFIG_MIDI=y

   # Optional: let the transport run its own RX thread instead of calling
   # midi_process() in an application loop.
   CONFIG_MIDI_UART_RX_THREAD=y

.. note::

   MIDI 1.0 uses a 5 mA current loop over 5-pin DIN or TRS connectors. On
   3.3 V microcontrollers, use a buffered 3.3 V MIDI OUT circuit compliant with
   the MIDI Association CA-033 specification (33 ohm and 10 ohm series
   resistors) and a 3.3 V-compatible optocoupler on MIDI IN. Legacy 5 V MIDI
   OUT circuits with 220 ohm series resistors cannot drive 5 mA at 3.3 V.

Receiving Messages
******************

To receive incoming UMPs, the application registers a :c:struct:`midi_ops`
structure with an ``rx_packet_cb`` callback using :c:func:`midi_set_ops`. Any
UMPs received before a callback is registered are discarded.

Each complete UMP is delivered to ``rx_packet_cb`` in thread context (either
from the thread calling :c:func:`midi_process` or from the transport's RX thread).
The application inspects the UMP message type and fields using the macros in
:zephyr_file:`include/zephyr/audio/midi.h`. For example, a synthesizer
handling Note On and Note Off:

.. code-block:: c

   static void on_midi_rx(const struct device *dev, const struct midi_ump ump,
                          void *user_data)
   {
           ARG_UNUSED(dev);
           ARG_UNUSED(user_data);

           if (UMP_MT(ump) != UMP_MT_MIDI1_CHANNEL_VOICE) {
                   return;
           }

           uint8_t cmd = UMP_MIDI_COMMAND(ump);
           uint8_t channel = UMP_MIDI_CHANNEL(ump);

           switch (cmd) {
           case UMP_MIDI_NOTE_ON: {
                   uint8_t note = UMP_MIDI1_P1(ump);
                   uint8_t velocity = UMP_MIDI1_P2(ump);

                   if (velocity > 0U) {
                           synth_note_on(channel, note, velocity);
                   } else {
                           synth_note_off(channel, note, 0U);
                   }
                   break;
           }
           case UMP_MIDI_NOTE_OFF: {
                   uint8_t note = UMP_MIDI1_P1(ump);
                   uint8_t velocity = UMP_MIDI1_P2(ump);

                   synth_note_off(channel, note, velocity);
                   break;
           }
           default:
                   break;
           }
   }

   static const struct midi_ops rx_ops = {
           .rx_packet_cb = on_midi_rx,
   };

.. note::

   UMP channel numbers are 0-indexed (``0`` to ``15``), corresponding to MIDI
   channels ``1`` to ``16`` on hardware synthesizers and DAWs. Many MIDI 1.0
   keyboards also send ``UMP_MIDI_NOTE_ON`` with velocity ``0`` instead of
   ``UMP_MIDI_NOTE_OFF`` so that Running Status remains active.

Applications choose one of two receive processing models:

* **Application-driven (default, :kconfig:option:`CONFIG_MIDI_UART_RX_THREAD`
  disabled):** Register ``rx_ops`` with :c:func:`midi_set_ops` and call
  :c:func:`midi_process` from an application thread to drain incoming bytes and
  invoke ``rx_packet_cb`` for each parsed UMP.
* **Subsystem-managed thread (:kconfig:option:`CONFIG_MIDI_UART_RX_THREAD`
  enabled):** Each instance runs its own RX thread to drain incoming
  bytes and invoke ``rx_packet_cb``. When this option is enabled, applications
  must **not** call :c:func:`midi_process` (calling it returns ``-ENOSYS``).

Transmitting Messages
*********************

All outgoing messages — including System Real-Time messages (``0xF8`` to
``0xFF``) — are transmitted as :c:struct:`midi_ump` packets using
:c:func:`midi_send`:

.. code-block:: c

   const struct device *midi = DEVICE_DT_GET(DT_NODELABEL(midi0));

   /* Middle C (note 60) Note On, channel 1 (0-indexed: 0), velocity 100. */
   struct midi_ump note_on = UMP_MIDI1_CHANNEL_VOICE(0, UMP_MIDI_NOTE_ON, 0, 60, 100);
   int ret = midi_send(midi, note_on);

   /* System Real-Time Timing Clock (0xF8); safe to call from a timer ISR. */
   struct midi_ump clock_tick = UMP_SYS_RT_COMMON(0, UMP_SYS_TIMING_CLOCK, 0, 0);
   ret = midi_send(midi, clock_tick);

``midi_uart`` treats MIDI System Real-Time messages (``0xF8`` to ``0xFF``, such
as Timing Clock and Start/Stop) as priority traffic:

* **ISR-safe transmit:** System Real-Time messages can be sent directly from
  hardware timer ISRs without blocking on regular MIDI traffic.
* **Priority preemption:** A dedicated real-time transmit queue is drained
  ahead of regular Channel Voice, System Common, and SysEx messages, without
  disturbing Running Status or in-progress SysEx streams.
* **Preserved timing:** ``midi_uart`` feeds the UART one byte at a time so
  Real-Time bytes preempt at the next byte boundary on the wire rather than
  waiting behind a pre-filled hardware TX FIFO.

Running Status
**************

MIDI 1.0 Running Status is handled asymmetrically between receive and transmit:

* **Receive (mandatory):** The RX parser always accepts Running Status for
  Channel Voice messages (``0x80`` to ``0xEF``). System Common messages cancel
  active Running Status, while System Real-Time messages (``0xF8`` to ``0xFF``)
  are processed immediately without disturbing it.
* **Transmit (optional):** Running Status omission on transmit is optional in
  ``midi1_ump`` and controlled in the UART transport by
  :kconfig:option:`CONFIG_MIDI_UART_TX_RUNNING_STATUS`. When enabled, repeated
  Channel Voice status bytes are omitted up to the limits configured by
  :kconfig:option:`CONFIG_MIDI_UART_TX_RUNNING_STATUS_REPEAT` and
  :kconfig:option:`CONFIG_MIDI_UART_TX_RUNNING_STATUS_TIMEOUT_MS`, after which
  the status byte is re-inserted.

What Is Not Handled by the Subsystem
************************************

The MIDI subsystem and ``midi1_ump`` library cover MIDI 1.0 transport framing
and UMP translation only. Higher-level protocol and synthesizer policies belong
in the application layer:

* **MIDI 1.0 to MIDI 2.0 protocol translation and scaling:** The subsystem and
  ``midi1_ump`` only handle MIDI 1.0 UMP message types (``MT=1`` System Common
  and Real-Time, ``MT=2`` MIDI 1.0 Channel Voice, and ``MT=3`` 64-bit SysEx7).
  They do not translate or scale values between MIDI 1.0 Channel Voice
  (``MT=2``) and MIDI 2.0 Channel Voice (``MT=4``) packets, as that alters the
  UMP itself and belongs in the application layer.
* **MIDI-CI and Property Exchange (PE):** Capability Inquiry, Property
  Exchange, Profiles, and MIDI 2.0 protocol negotiation are not implemented by
  the subsystem. SysEx7 packets are delivered to the application for
  higher-level handling.
* **Active Sensing (``0xFE``):** Incoming ``UMP_SYS_ACTIVE_SENSING`` packets
  are passed to the application callback, and applications may transmit them
  with :c:func:`midi_send`, but the subsystem does not generate periodic
  keep-alives or enforce the 300 ms link-loss timeout and All Notes Off
  recovery.
* **Note On with velocity 0:** Preserved verbatim as ``UMP_MIDI_NOTE_ON`` with
  velocity ``0`` per UMP 1.1.2; treating it as a Note Off is left to the
  application.

Samples
*******

Complete buildable applications demonstrating the MIDI subsystem API are
provided in:

* :zephyr:code-sample:`midi-receive`
* :zephyr:code-sample:`midi-send`

Configuration Options
*********************

Related configuration options:

* :kconfig:option:`CONFIG_MIDI`
* :kconfig:option:`CONFIG_MIDI_UART`
* :kconfig:option:`CONFIG_MIDI_UART_RX_THREAD`
* :kconfig:option:`CONFIG_MIDI_UART_TX_RUNNING_STATUS`
* :kconfig:option:`CONFIG_MIDI_UART_TX_RUNNING_STATUS_REPEAT`
* :kconfig:option:`CONFIG_MIDI_UART_TX_RUNNING_STATUS_TIMEOUT_MS`

API Reference
*************

.. doxygengroup:: midi_interface
