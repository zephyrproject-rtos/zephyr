/*
 * Copyright 2026 Jan-Willem Smaal <usenet@gispen.org>
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file main.c
 * @brief Minimal MIDI transmit sample.
 *
 * @author Jan-Willem Smaal <usenet@gispen.org>
 * @date 2026-12-05
 */

#include <errno.h>
#include <stdbool.h>

#include <zephyr/audio/midi.h>
#include <zephyr/device.h>
#include <zephyr/drivers/midi.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

LOG_MODULE_REGISTER(midi_send, LOG_LEVEL_INF);

#define GROUP    0U
#define CHANNEL  0U
#define NOTE_C4  60U
#define VEL_ON   100U
#define VEL_OFF  0U
#define DELAY_MS 500

int main(void)
{
	const struct device *midi = DEVICE_DT_GET(DT_NODELABEL(midi0));
	const struct midi_ump note_on =
		UMP_MIDI1_CHANNEL_VOICE(GROUP, UMP_MIDI_NOTE_ON, CHANNEL, NOTE_C4, VEL_ON);
	const struct midi_ump note_off =
		UMP_MIDI1_CHANNEL_VOICE(GROUP, UMP_MIDI_NOTE_OFF, CHANNEL, NOTE_C4, VEL_OFF);
	int ret;

	if (!device_is_ready(midi)) {
		LOG_ERR("MIDI device not ready");
		return -ENODEV;
	}

	while (true) {
		ret = midi_send(midi, note_on);
		if (ret < 0) {
			LOG_WRN("midi_send(Note On) failed: %d", ret);
		}
		k_msleep(DELAY_MS);

		ret = midi_send(midi, note_off);
		if (ret < 0) {
			LOG_WRN("midi_send(Note Off) failed: %d", ret);
		}
		k_msleep(DELAY_MS);
	}

	return 0;
}
