/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_INCLUDE_USBD_MIDI1_H_
#define ZEPHYR_INCLUDE_USBD_MIDI1_H_

#include <stdint.h>
#include <zephyr/audio/midi.h>

/* Size of a USB-MIDI 1.0 event packet, see midi10 4 */
#define USBD_MIDI1_EVENT_SIZE	4
/* Maximum number of event packets that result from one UMP */
#define USBD_MIDI1_MAX_EVENTS	3

/* Cable Number of a USB-MIDI 1.0 event packet */
#define USBD_MIDI1_EVENT_CN(event)	((event)[0] >> 4)

/* SysEx bytes of one cable that wait for the next UMP, because an event packet
 * that does not end a SysEx always carries three bytes.
 */
struct usbd_midi1_sysex {
	uint8_t len;
	uint8_t bytes[2];
};

/*
 * Convert a USB-MIDI 1.0 event packet to a UMP of the given group.
 *
 * Returns 0 on success, or -EINVAL if the event packet is not valid.
 */
int usbd_midi1_event_to_ump(const uint8_t event[USBD_MIDI1_EVENT_SIZE],
			    const uint8_t group, struct midi_ump *const ump);

/*
 * Convert a UMP to USB-MIDI 1.0 event packets with the given cable number.
 * sysex is the SysEx state of this cable, and is only updated on success.
 *
 * Returns the number of event packets, which is 0 if all bytes wait for the
 * next UMP, -ENOTSUP if USB-MIDI 1.0 cannot represent this UMP message type,
 * or -EINVAL if the UMP is not valid.
 */
int usbd_midi1_ump_to_events(const struct midi_ump *const ump, const uint8_t cable,
			     struct usbd_midi1_sysex *const sysex,
			     uint8_t events[USBD_MIDI1_MAX_EVENTS * USBD_MIDI1_EVENT_SIZE]);

#endif /* ZEPHYR_INCLUDE_USBD_MIDI1_H_ */
