/*
 * Copyright 2026 Jan-Willem Smaal <usenet@gispen.org>
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file main.c
 * @brief Minimal MIDI receive sample.
 *
 * @author Jan-Willem Smaal <usenet@gispen.org>
 * @date 2026-12-05
 */

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>

#include <zephyr/audio/midi.h>
#include <zephyr/audio/midi1_ump.h>
#include <zephyr/device.h>
#include <zephyr/drivers/midi.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

LOG_MODULE_REGISTER(midi_receive, LOG_LEVEL_INF);

static void on_midi_rx(const struct device *dev, const struct midi_ump ump, void *user_data)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(user_data);

	switch (UMP_MT(ump)) {
	case UMP_MT_MIDI1_CHANNEL_VOICE:
		LOG_INF("Voice cmd=0x%X ch=%u p1=%u p2=%u", (unsigned int)UMP_MIDI_COMMAND(ump),
			(unsigned int)UMP_MIDI_CHANNEL(ump) + 1U, (unsigned int)UMP_MIDI1_P1(ump),
			(unsigned int)UMP_MIDI1_P2(ump));
		break;
	case UMP_MT_SYS_RT_COMMON:
		LOG_INF("System status=0x%02X p1=%u p2=%u", (unsigned int)UMP_MIDI_STATUS(ump),
			(unsigned int)UMP_MIDI1_P1(ump), (unsigned int)UMP_MIDI1_P2(ump));
		break;
	case UMP_MT_DATA_64: {
		uint8_t buf[UMP_SYSEX7_MAX_BYTES];
		int n = midi1_ump_sysex7_unpack(ump, buf);

		if (n >= 0) {
			LOG_HEXDUMP_INF(buf, (size_t)n, "SysEx7");
		}
		break;
	}
	default:
		LOG_INF("UMP MT=0x%X w0=0x%08X", (unsigned int)UMP_MT(ump),
			(unsigned int)ump.data[0]);
		break;
	}
}

static const struct midi_ops rx_ops = {
	.rx_packet_cb = on_midi_rx,
};

int main(void)
{
	const struct device *midi = DEVICE_DT_GET(DT_NODELABEL(midi0));
	int ret;

	if (!device_is_ready(midi)) {
		LOG_ERR("MIDI device not ready");
		return -ENODEV;
	}

	ret = midi_set_ops(midi, &rx_ops, NULL);
	if (ret < 0) {
		LOG_ERR("midi_set_ops failed: %d", ret);
		return ret;
	}

	while (true) {
		(void)midi_process(midi, K_FOREVER);
	}

	return 0;
}
