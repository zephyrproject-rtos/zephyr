/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <string.h>

#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

#include "usbd_midi1.h"

/* midi10 Table 4-1 Code Index Number Classifications. The Code Index Number of
 * a channel voice message is equal to its command.
 */
#define MIDI_CIN_SYS_COMMON_2BYTE	0x2
#define MIDI_CIN_SYS_COMMON_3BYTE	0x3
#define MIDI_CIN_SYSEX_START		0x4
#define MIDI_CIN_SYSEX_END_1BYTE	0x5
#define MIDI_CIN_SYSEX_END_2BYTE	0x6
#define MIDI_CIN_SYSEX_END_3BYTE	0x7
#define MIDI_CIN_SINGLE_BYTE		0xF

/* System Exclusive framing, which is not part of the UMP payload */
#define MIDI_SYSEX_START		0xF0
#define MIDI_SYSEX_END			0xF7

/* Number of payload bytes in a Data 64 UMP */
#define DATA64_MAX_LEN			6

/* Get the length and the Code Index Number of a MIDI 1.0 message from its
 * status byte. System Exclusive messages are not supported.
 */
static int midi1_msg_len(const uint8_t status, uint8_t *const cin)
{
	if (status < MIDI_SYSEX_START) {
		*cin = status >> 4;

		switch (*cin) {
		case UMP_MIDI_NOTE_OFF:
		case UMP_MIDI_NOTE_ON:
		case UMP_MIDI_AFTERTOUCH:
		case UMP_MIDI_CONTROL_CHANGE:
		case UMP_MIDI_PITCH_BEND:
			return 3;
		case UMP_MIDI_PROGRAM_CHANGE:
		case UMP_MIDI_CHAN_AFTERTOUCH:
			return 2;
		default:
			return -EINVAL;
		}
	}

	switch (status) {
	case MIDI_SYSEX_START:
	case MIDI_SYSEX_END:
		return -EINVAL;
	case UMP_SYS_MIDI_TIME_CODE:
	case UMP_SYS_SONG_SELECT:
		*cin = MIDI_CIN_SYS_COMMON_2BYTE;
		return 2;
	case UMP_SYS_SONG_POSITION:
		*cin = MIDI_CIN_SYS_COMMON_3BYTE;
		return 3;
	case UMP_SYS_TUNE_REQUEST:
		*cin = MIDI_CIN_SYSEX_END_1BYTE;
		return 1;
	default:
		*cin = MIDI_CIN_SINGLE_BYTE;
		return 1;
	}
}

static void midi1_sysex_to_ump(const uint8_t event[USBD_MIDI1_EVENT_SIZE],
			       const uint8_t group, struct midi_ump *const ump)
{
	const uint8_t cin = event[0] & 0xF;
	const bool end = cin != MIDI_CIN_SYSEX_START;
	const bool start = event[1] == MIDI_SYSEX_START;
	const uint8_t *data = &event[1];
	uint8_t len = end ? cin - MIDI_CIN_SYSEX_END_1BYTE + 1 : 3;
	uint8_t payload[DATA64_MAX_LEN] = {0};
	uint8_t status;

	if (start) {
		data++;
		len--;
	}

	if (end && len > 0 && data[len - 1] == MIDI_SYSEX_END) {
		len--;
	}

	if (start) {
		status = end ? UMP_DATA64_STATUS_COMPLETE : UMP_DATA64_STATUS_START;
	} else {
		status = end ? UMP_DATA64_STATUS_END : UMP_DATA64_STATUS_CONTINUE;
	}

	memcpy(payload, data, len);
	ump->data[0] = (UMP_MT_DATA_64 << 28) | (group << 24) | (status << 20) | (len << 16) |
		       sys_get_be16(payload);
	ump->data[1] = sys_get_be32(&payload[2]);
}

int usbd_midi1_event_to_ump(const uint8_t event[USBD_MIDI1_EVENT_SIZE],
			    const uint8_t group, struct midi_ump *const ump)
{
	const uint8_t cin = event[0] & 0xF;
	const uint8_t status = event[1];
	const bool single_byte = cin == MIDI_CIN_SYSEX_END_1BYTE &&
				 (status == UMP_SYS_TUNE_REQUEST || status >= UMP_SYS_TIMING_CLOCK);
	uint8_t expected_cin;
	uint8_t p1;
	uint8_t p2;
	int len;

	if (IN_RANGE(cin, MIDI_CIN_SYSEX_START, MIDI_CIN_SYSEX_END_3BYTE) && !single_byte) {
		midi1_sysex_to_ump(event, group, ump);
		return 0;
	}

	len = midi1_msg_len(status, &expected_cin);
	if (len < 0) {
		return len;
	}

	if (cin != expected_cin && !single_byte) {
		return -EINVAL;
	}

	/* Unused bytes are padding in the event and reserved in the UMP */
	p1 = len > 1 ? event[2] : 0;
	p2 = len > 2 ? event[3] : 0;

	if (status < MIDI_SYSEX_START) {
		*ump = UMP_MIDI1_CHANNEL_VOICE(group, status >> 4, status & 0xF, p1, p2);
	} else {
		*ump = UMP_SYS_RT_COMMON(group, status, p1, p2);
	}

	return 0;
}

static int midi1_ump_to_sysex(const struct midi_ump *const ump, const uint8_t cable,
			      struct usbd_midi1_sysex *const sysex, uint8_t *const events)
{
	const uint8_t status = UMP_DATA64_STATUS(*ump);
	const uint8_t len = UMP_DATA64_LEN(*ump);
	const bool start = status == UMP_DATA64_STATUS_START ||
			   status == UMP_DATA64_STATUS_COMPLETE;
	const bool end = status == UMP_DATA64_STATUS_END ||
			 status == UMP_DATA64_STATUS_COMPLETE;
	/* Up to two waiting bytes, the payload, and the end of SysEx */
	uint8_t bytes[sizeof(sysex->bytes) + DATA64_MAX_LEN + 1];
	uint8_t payload[DATA64_MAX_LEN];
	size_t total = 0;
	size_t pos = 0;
	int n_events = 0;

	if (status > UMP_DATA64_STATUS_END || len > DATA64_MAX_LEN) {
		return -EINVAL;
	}

	sys_put_be16(ump->data[0] & 0xFFFF, payload);
	sys_put_be32(ump->data[1], &payload[2]);

	for (size_t i = 0; i < len; i++) {
		if (payload[i] > 0x7F) {
			return -EINVAL;
		}
	}

	if (start) {
		/* This drops the waiting bytes of an unfinished SysEx */
		bytes[total++] = MIDI_SYSEX_START;
	} else {
		memcpy(bytes, sysex->bytes, sysex->len);
		total = sysex->len;
	}

	memcpy(&bytes[total], payload, len);
	total += len;

	if (end) {
		bytes[total++] = MIDI_SYSEX_END;
	}

	while (total - pos >= 3 || (end && pos < total)) {
		uint8_t *const event = &events[n_events * USBD_MIDI1_EVENT_SIZE];
		const size_t event_len = MIN(total - pos, 3);
		uint8_t cin = MIDI_CIN_SYSEX_START;

		if (end && pos + event_len == total) {
			cin = MIDI_CIN_SYSEX_END_1BYTE + event_len - 1;
		}

		memset(event, 0, USBD_MIDI1_EVENT_SIZE);
		event[0] = (cable << 4) | cin;
		memcpy(&event[1], &bytes[pos], event_len);

		pos += event_len;
		n_events++;
	}

	sysex->len = total - pos;
	memcpy(sysex->bytes, &bytes[pos], sysex->len);

	return n_events;
}

int usbd_midi1_ump_to_events(const struct midi_ump *const ump, const uint8_t cable,
			     struct usbd_midi1_sysex *const sysex,
			     uint8_t events[USBD_MIDI1_MAX_EVENTS * USBD_MIDI1_EVENT_SIZE])
{
	const uint8_t status = UMP_MIDI_STATUS(*ump);
	uint8_t cin;
	int len;

	switch (UMP_MT(*ump)) {
	case UMP_MT_DATA_64:
		return midi1_ump_to_sysex(ump, cable, sysex, events);
	case UMP_MT_MIDI1_CHANNEL_VOICE:
		if (status >= MIDI_SYSEX_START) {
			return -EINVAL;
		}
		break;
	case UMP_MT_SYS_RT_COMMON:
		if (status < MIDI_SYSEX_START) {
			return -EINVAL;
		}
		break;
	default:
		return -ENOTSUP;
	}

	len = midi1_msg_len(status, &cin);
	if (len < 0) {
		return len;
	}

	events[0] = (cable << 4) | cin;
	events[1] = status;
	events[2] = len > 1 ? UMP_MIDI1_P1(*ump) : 0;
	events[3] = len > 2 ? UMP_MIDI1_P2(*ump) : 0;

	return 1;
}
