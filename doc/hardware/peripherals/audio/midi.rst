.. _midi_api:

MIDI 1.0 Serial Driver
######################

Overview
********

The MIDI driver API (:zephyr_file:`include/zephyr/drivers/midi.h`) provides a
transport-independent interface for sending and receiving MIDI 1.0 messages
over hardware peripherals such as serial UART ports.

The driver accepts and delivers Universal MIDI Packets (:c:struct:`midi_ump`)
exclusively; applications do not read or write raw MIDI 1.0 wire bytes. Using
:c:struct:`midi_ump` allows serial MIDI 1.0 ports to share the same packet
format used by USB MIDI 2.0 (:ref:`usbd_midi2`) and Network MIDI 2.0.

Byte-stream framing and UMP translation are handled by the ``midi1_ump``
library (:zephyr_file:`include/zephyr/audio/midi1_ump.h`), which is selected
automatically by :kconfig:option:`CONFIG_MIDI_UART`.

Receiving Messages
******************

To receive incoming UMPs, the application registers a :c:struct:`midi_ops`
structure with an ``rx_packet_cb`` callback using :c:func:`midi_set_ops`. Any
UMPs received before a callback is registered are discarded.

Each complete UMP is delivered to ``rx_packet_cb`` in thread context (either
from the thread calling :c:func:`midi_process` or from the driver's RX thread).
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
           uint8_t note = UMP_MIDI1_P1(ump);
           uint8_t velocity = UMP_MIDI1_P2(ump);

           if (cmd == UMP_MIDI_NOTE_ON && velocity > 0U) {
                   synth_note_on(channel, note, velocity);
           } else if (cmd == UMP_MIDI_NOTE_OFF ||
                      (cmd == UMP_MIDI_NOTE_ON && velocity == 0U)) {
                   synth_note_off(channel, note);
           }
   }

   static const struct midi_ops rx_ops = {
           .rx_packet_cb = on_midi_rx,
   };

Applications choose one of two receive processing models:

* **Application-driven (default, :kconfig:option:`CONFIG_MIDI_UART_RX_THREAD`
  disabled):** Register ``rx_ops`` with :c:func:`midi_set_ops` and call
  :c:func:`midi_process` from an application thread to drain incoming bytes and
  invoke ``rx_packet_cb`` for each parsed UMP.
* **Driver-managed thread (:kconfig:option:`CONFIG_MIDI_UART_RX_THREAD`
  enabled):** Each driver instance runs its own RX thread to drain incoming
  bytes and invoke ``rx_packet_cb``. When this option is enabled, applications
  must **not** call :c:func:`midi_process` (calling it returns ``-ENOSYS``).

Transmitting Messages
*********************

All outgoing messages — including System Real-Time messages (``0xF8`` to
``0xFF``) — are transmitted as :c:struct:`midi_ump` packets using
:c:func:`midi_send`. System Real-Time packets use a separate priority queue so
they can be interleaved ahead of queued multi-byte or SysEx messages and sent
from ISR context.

Running Status
**************

MIDI 1.0 Running Status is handled asymmetrically between receive and transmit:

* **Receive (mandatory):** The RX parser always accepts Running Status for
  Channel Voice messages (``0x80`` to ``0xEF``). System Common messages cancel
  active Running Status, while System Real-Time messages (``0xF8`` to ``0xFF``)
  are processed immediately without disturbing it.
* **Transmit (optional):** Running Status omission on transmit is optional in
  ``midi1_ump`` and controlled in the UART driver by
  :kconfig:option:`CONFIG_MIDI_UART_TX_RUNNING_STATUS`. When enabled, repeated
  Channel Voice status bytes are omitted up to the limits configured by
  :kconfig:option:`CONFIG_MIDI_UART_TX_RUNNING_STATUS_REPEAT` and
  :kconfig:option:`CONFIG_MIDI_UART_TX_RUNNING_STATUS_TIMEOUT_MS`, after which
  the status byte is re-inserted.

What Is Not Handled by the Driver
*********************************

The MIDI driver and ``midi1_ump`` library cover MIDI 1.0 transport framing and
UMP translation only. Higher-level protocol and synthesizer policies belong in
the application layer:

* **MIDI 1.0 to MIDI 2.0 protocol translation and scaling:** The driver and
  ``midi1_ump`` only handle MIDI 1.0 UMP message types (``MT=1`` System Common
  and Real-Time, ``MT=2`` MIDI 1.0 Channel Voice, and ``MT=3`` 64-bit SysEx7).
  They do not translate or scale values between MIDI 1.0 Channel Voice
  (``MT=2``) and MIDI 2.0 Channel Voice (``MT=4``) packets, as that alters the
  UMP itself and belongs in the application layer.
* **MIDI-CI and Property Exchange (PE):** Capability Inquiry, Property
  Exchange, Profiles, and MIDI 2.0 protocol negotiation are not implemented by
  the driver. SysEx7 packets are delivered to the application for higher-level
  handling.
* **Active Sensing (``0xFE``):** Incoming ``UMP_SYS_ACTIVE_SENSING`` packets
  are passed to the application callback, and applications may transmit them
  with :c:func:`midi_send`, but the driver does not generate periodic
  keep-alives or enforce the 300 ms link-loss timeout and All Notes Off
  recovery.
* **Note On with velocity 0:** Preserved verbatim as ``UMP_MIDI_NOTE_ON`` with
  velocity ``0`` per UMP 1.1.2; treating it as a Note Off is left to the
  application.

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
