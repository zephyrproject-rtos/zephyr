/*
 * Copyright 2026 Jan-Willem Smaal <usenet@gispen.org>
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file main.c
 * @brief Minimal MIDI receive sample.
 */

#include <errno.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>

#include <zephyr/audio/midi.h>
#include <zephyr/audio/midi1_ump.h>
#include <zephyr/device.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/midi/midi.h>

LOG_MODULE_REGISTER(midi_receive, LOG_LEVEL_INF);

/* Small helper that prints out just the first 32-bit of a UMP */
static void print_raw_ump32(const struct midi_ump ump)
{
	LOG_DBG("UMP32 MT=0x%" PRIX32 " w0=0x%08" PRIX32, UMP_MT(ump), ump.data[0]);
}

static void handle_midi1_channel_voice(const struct midi_ump ump)
{
	uint32_t cmd = UMP_MIDI_COMMAND(ump);
	/* MIDI channels are 0-indexed in UMP; add 1 to display 1-16. */
	uint32_t ch = UMP_MIDI_CHANNEL(ump) + 1U;
	uint32_t p1 = UMP_MIDI1_P1(ump);
	uint32_t p2 = UMP_MIDI1_P2(ump);

	switch (cmd) {
	case UMP_MIDI_NOTE_OFF:
		LOG_INF("Note Off ch=%" PRIu32 " note=%" PRIu32 " vel=%" PRIu32, ch, p1, p2);
		break;
	case UMP_MIDI_NOTE_ON:
		LOG_INF("Note On  ch=%" PRIu32 " note=%" PRIu32 " vel=%" PRIu32, ch, p1, p2);
		break;
	case UMP_MIDI_AFTERTOUCH:
		LOG_INF("Poly Aftertouch ch=%" PRIu32 " note=%" PRIu32 " pressure=%" PRIu32, ch, p1,
			p2);
		break;
	case UMP_MIDI_CONTROL_CHANGE:
		LOG_INF("Control Change ch=%" PRIu32 " cc=%" PRIu32 " val=%" PRIu32, ch, p1, p2);
		break;
	case UMP_MIDI_PROGRAM_CHANGE:
		LOG_INF("Program Change ch=%" PRIu32 " program=%" PRIu32, ch, p1);
		break;
	case UMP_MIDI_CHAN_AFTERTOUCH:
		LOG_INF("Channel Aftertouch ch=%" PRIu32 " pressure=%" PRIu32, ch, p1);
		break;
	case UMP_MIDI_PITCH_BEND:
		LOG_INF("Pitch Bend ch=%" PRIu32 " val=%" PRId32, ch,
			(int32_t)ump_midi1_14bit_value(ump) - (int32_t)UMP_MIDI1_PITCH_BEND_CENTER);
		break;
	default:
		LOG_INF("Voice cmd=0x%" PRIX32 " ch=%" PRIu32 " p1=%" PRIu32 " p2=%" PRIu32, cmd,
			ch, p1, p2);
		break;
	}

	print_raw_ump32(ump);
}

static void handle_midi1_sys_rt_common(const struct midi_ump ump)
{
	uint32_t status = UMP_MIDI_STATUS(ump);
	uint32_t p1 = UMP_MIDI1_P1(ump);
	uint32_t p2 = UMP_MIDI1_P2(ump);

	switch (status) {
	case UMP_SYS_TIMING_CLOCK:
		/* Only shown in DBG level */
		LOG_DBG("Timing Clock");
		break;
	case UMP_SYS_START:
		LOG_INF("Start");
		break;
	case UMP_SYS_CONTINUE:
		LOG_INF("Continue");
		break;
	case UMP_SYS_STOP:
		LOG_INF("Stop");
		break;
	case UMP_SYS_ACTIVE_SENSING:
		/* Only shown in DBG level */
		LOG_DBG("Active Sensing");
		break;
	case UMP_SYS_RESET:
		LOG_INF("System Reset");
		break;
	default:
		LOG_INF("System status=0x%02" PRIX32 " p1=%" PRIu32 " p2=%" PRIu32, status, p1, p2);
		break;
	}
	print_raw_ump32(ump);
}

/*
 * The MIDI UART transport converts the incoming MIDI 1.0 serial byte-stream
 * (including Running Status and interleaved System Real-Time bytes) into
 * Universal MIDI Packets (struct midi_ump) before calling this handler.
 */
static void on_midi_rx(const struct device *dev, const struct midi_ump ump, void *user_data)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(user_data);

	switch (UMP_MT(ump)) {
	case UMP_MT_MIDI1_CHANNEL_VOICE:
		handle_midi1_channel_voice(ump);
		break;
	case UMP_MT_SYS_RT_COMMON:
		handle_midi1_sys_rt_common(ump);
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
		print_raw_ump32(ump);
		break;
	}
}

/*
 * The `midi_ops` struct is used to register the callback function
 * `on_midi_rx()`.
 */
static const struct midi_ops rx_ops = {
	.rx_packet_cb = on_midi_rx,
};

int main(void)
{
	/*
	 * If you have multiple MIDI ports you will need to define a MIDI
	 * device in devicetree for each UART port. Each device instance runs
	 * its own MIDI parser instance.
	 */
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

	LOG_INF("MIDI receive sample started");

	/*
	 * Incoming bytes can optionally be drained by a dedicated RX
	 * thread by enabling CONFIG_MIDI_UART_RX_THREAD. All that thread does
	 * is wait for incoming bytes, parse them into UMP packets, and invoke
	 * your callback. For real-time processing (like MIDI clock) this is
	 * recommended.
	 *
	 * If you have not enabled CONFIG_MIDI_UART_RX_THREAD call
	 * midi_process() in a loop like below.
	 */
	if (!IS_ENABLED(CONFIG_MIDI_UART_RX_THREAD)) {
		while (true) {
			ret = midi_process(midi, K_FOREVER);
			if (ret < 0) {
				LOG_ERR("midi_process error: %d", ret);
				/*
				 * NOTE:
				 * Do not return on parsing errors.  The
				 * parser will recover on the next run.
				 */
			}
		}
	}
	/*
	 * When using the UART_RX_THREAD it's ok to return from main(); the
	 * transport's RX thread will keep processing MIDI 1.0.
	 */
	return 0;
}
