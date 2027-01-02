.. _usbd_midi2:

MIDI 2.0 Class device API
#########################

USB MIDI 2.0 device specific API defined in :zephyr_file:`include/zephyr/usb/class/usbd_midi2.h`.

Overview
********

The class driver implements a USB MIDIStreaming interface with two alternate
settings. Hosts that support USB-MIDI 2.0 select alternate setting 1, and other
hosts use USB-MIDI 1.0 on alternate setting 0.

The application always exchanges Universal MIDI Packets (UMP), as defined in
:zephyr_file:`include/zephyr/audio/midi.h`. With USB-MIDI 1.0, the driver
converts them to and from USB-MIDI 1.0 event packets. This is possible for
MIDI 1.0 channel voice messages, system messages and 7-bit SysEx (Data 64).
:c:func:`usbd_midi_send` returns ``-ENOTSUP`` for other message types, for
example MIDI 2.0 channel voice messages.

The application can use :c:member:`usbd_midi_ops.status_changed_cb` or
:c:func:`usbd_midi_get_status` to find out if the interface is enabled, and
which alternate setting the host selected.

Configuration
*************

Enable the class with :kconfig:option:`CONFIG_USBD_MIDI2_CLASS`, and describe the
Group Terminal Blocks in a devicetree node with the
:dtcompatible:`zephyr,midi2-device` compatible.

Only the blocks that have the ``usb-midi1-compat`` property are available with
USB-MIDI 1.0. Each of them must have exactly one group, and gets one cable in
each direction of its ``terminal-type``. The cable numbers are assigned in the
order of the nodes, separately for each direction.

.. code-block:: devicetree

   usb_midi: usb_midi {
           compatible = "zephyr,midi2-device";
           #address-cells = <1>;
           #size-cells = <1>;
           status = "okay";

           /* Available with USB-MIDI 1.0 and 2.0 */
           midi_in_out@0 {
                   reg = <0 1>;
                   protocol = "midi1-up-to-128b";
                   usb-midi1-compat;
           };

           /* Two groups, only available with USB-MIDI 2.0 */
           synth@1 {
                   reg = <1 2>;
                   protocol = "midi2";
           };
   };

API Reference
*************

.. doxygengroup:: usbd_midi2
.. doxygengroup:: midi_ump
