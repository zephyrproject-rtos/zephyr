/*
 * Copyright 2026 Jan-Willem Smaal <usenet@gispen.org>
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file main.c
 * @brief Unit tests for MIDI 1.0 UMP translation and SysEx7 / 14-bit helpers.
 *
 * @author Jan-Willem Smaal <usenet@gispen.org>
 * @date 2026-12-05
 */

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/audio/midi.h>
#include <zephyr/audio/midi1_ump.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#define TEST_UMP_GROUP             3U
#define TEST_UMP_MT_MASK           GENMASK(31, 28)
#define TEST_SYSEX7_STATUS_MASK    GENMASK(23, 20)
#define TEST_SYSEX7_COUNT_MASK     GENMASK(19, 16)
#define TEST_SYSEX7_INVALID_LEN    (UMP_SYSEX7_MAX_BYTES + 1U)
#define TEST_SYSEX7_INVALID_STATUS 5U
#define TEST_NOTE_MIDDLE_C         60U
#define TEST_NOTE_D4               62U
#define TEST_VELOCITY_DEFAULT      100U
#define TEST_PITCH_CUSTOM          0x3123U
#define TEST_SONG_POS              0x1234U

static inline void midi1_ump_rx_buf(struct midi1_ump_rx *rx,
				    struct midi_ump out[MIDI1_UMP_RX_MAX_PACKETS],
				    const uint8_t *midi1, size_t len)
{
	for (size_t i = 0U; i < len; i++) {
		int expected = 0;

		if (i == (len - 1U)) {
			expected = 1;
		}
		zassert_equal(midi1_ump_rx_byte(rx, midi1[i], out), expected);
	}
}

ZTEST(midi1_ump, test_14bit_and_sysex7_helpers)
{
	const uint8_t payload[UMP_SYSEX7_MAX_BYTES] = {0x7EU, 0x7FU, 0x06U, 0x01U, 0x02U, 0x03U};
	uint8_t out[UMP_SYSEX7_MAX_BYTES];
	struct midi_ump ump;

	/* 14-bit Pitch Bend encode / decode round-trip. */
	ump = ump_midi1_pitch_bend(TEST_UMP_GROUP, 5U, UMP_MIDI1_PITCH_BEND_CENTER);
	zassert_equal(UMP_MT(ump), UMP_MT_MIDI1_CHANNEL_VOICE);
	zassert_equal(UMP_GROUP(ump), TEST_UMP_GROUP);
	zassert_equal(UMP_MIDI_COMMAND(ump), UMP_MIDI_PITCH_BEND);
	zassert_equal(UMP_MIDI_CHANNEL(ump), 5U);
	zassert_equal(UMP_MIDI1_P1(ump), 0x00U);
	zassert_equal(UMP_MIDI1_P2(ump), 0x40U);
	zassert_equal(ump_midi1_14bit_value(ump), UMP_MIDI1_PITCH_BEND_CENTER);

	ump = ump_midi1_pitch_bend(TEST_UMP_GROUP, 2U, TEST_PITCH_CUSTOM);
	zassert_equal(ump_midi1_14bit_value(ump), TEST_PITCH_CUSTOM);

	/* 14-bit Song Position Pointer encode / decode round-trip. */
	ump = ump_sys_song_position(TEST_UMP_GROUP, TEST_SONG_POS);
	zassert_equal(UMP_MT(ump), UMP_MT_SYS_RT_COMMON);
	zassert_equal(UMP_MIDI_STATUS(ump), UMP_SYS_SONG_POSITION);
	zassert_equal(ump_midi1_14bit_value(ump), TEST_SONG_POS);

	/* SysEx7 pack with NULL payload produces 0-byte packet and zeroed trailing words. */
	ump = midi1_ump_sysex7_pack(TEST_UMP_GROUP, UMP_SYSEX7_COMPLETE, 4U, NULL);
	zassert_equal(UMP_MT(ump), UMP_MT_DATA_64);
	zassert_equal(UMP_GROUP(ump), TEST_UMP_GROUP);
	zassert_equal(UMP_SYSEX7_STATUS(ump), UMP_SYSEX7_COMPLETE);
	zassert_equal(UMP_SYSEX7_NUM_BYTES(ump), 0U);
	zassert_equal(ump.data[1], 0U);
	zassert_equal(ump.data[2], 0U);
	zassert_equal(ump.data[3], 0U);
	zassert_equal(midi1_ump_sysex7_unpack(ump, NULL), 0);

	/* Count above 6 is clamped to 6. */
	ump = midi1_ump_sysex7_pack(TEST_UMP_GROUP, UMP_SYSEX7_COMPLETE, 9U, payload);
	zassert_equal(UMP_SYSEX7_NUM_BYTES(ump), UMP_SYSEX7_MAX_BYTES);
	zassert_equal(midi1_ump_sysex7_unpack(ump, out), 6);
	zassert_mem_equal(out, payload, sizeof(payload));

	/* Unpack error paths. */
	zassert_equal(midi1_ump_sysex7_unpack(ump, NULL), -EINVAL);
	{
		struct midi_ump note = UMP_MIDI1_CHANNEL_VOICE(0U, UMP_MIDI_NOTE_ON, 0U, 60U, 100U);
		struct midi_ump bad_len = {
			.data = {(uint32_t)(FIELD_PREP(TEST_UMP_MT_MASK, UMP_MT_DATA_64) |
					    FIELD_PREP(TEST_SYSEX7_COUNT_MASK,
						       TEST_SYSEX7_INVALID_LEN)),
				 0U, 0U, 0U},
		};
		struct midi_ump bad_status = {
			.data = {(uint32_t)(FIELD_PREP(TEST_UMP_MT_MASK, UMP_MT_DATA_64) |
					    FIELD_PREP(TEST_SYSEX7_STATUS_MASK,
						       TEST_SYSEX7_INVALID_STATUS)),
				 0U, 0U, 0U},
		};

		zassert_equal(midi1_ump_sysex7_unpack(note, out), -EINVAL);
		zassert_equal(midi1_ump_sysex7_unpack(bad_len, out), -EINVAL);
		zassert_equal(midi1_ump_sysex7_unpack(bad_status, out), -EINVAL);
	}
}

ZTEST(midi1_ump, test_rx_channel_voice_and_vel0)
{
	const struct midi1_ump_rx_config cfg = {
		.ump_group = TEST_UMP_GROUP,
	};
	const struct midi1_ump_rx_config bad_cfg = {
		.ump_group = 16U,
	};
	const uint8_t note_on_msg[] = {0x92U, TEST_NOTE_MIDDLE_C, TEST_VELOCITY_DEFAULT};
	const uint8_t running_vel0_msg[] = {TEST_NOTE_MIDDLE_C, 0x00U};
	const uint8_t default_grp_msg[] = {0x90U, TEST_NOTE_MIDDLE_C, 0x00U};
	struct midi1_ump_rx rx;
	struct midi_ump ump[MIDI1_UMP_RX_MAX_PACKETS];

	zassert_equal(midi1_ump_rx_init(NULL, &cfg), -EINVAL);
	zassert_equal(midi1_ump_rx_init(&rx, &bad_cfg), -EINVAL);
	zassert_equal(midi1_ump_rx_init(&rx, &cfg), 0);
	zassert_equal(midi1_ump_rx_byte(NULL, 0x90U, ump), -EINVAL);
	zassert_equal(midi1_ump_rx_byte(&rx, 0x90U, NULL), -EINVAL);

	/* Note On ch 2, key 60, vel 100. */
	midi1_ump_rx_buf(&rx, ump, note_on_msg, sizeof(note_on_msg));

	zassert_equal(UMP_MT(ump[0]), UMP_MT_MIDI1_CHANNEL_VOICE);
	zassert_equal(UMP_GROUP(ump[0]), TEST_UMP_GROUP);
	zassert_equal(UMP_MIDI_COMMAND(ump[0]), UMP_MIDI_NOTE_ON);
	zassert_equal(UMP_MIDI_CHANNEL(ump[0]), 2U);
	zassert_equal(UMP_MIDI1_P1(ump[0]), TEST_NOTE_MIDDLE_C);
	zassert_equal(UMP_MIDI1_P2(ump[0]), TEST_VELOCITY_DEFAULT);

	/* Running status Note On with velocity 0 remains Note On in MT=2. */
	midi1_ump_rx_buf(&rx, ump, running_vel0_msg, sizeof(running_vel0_msg));
	zassert_equal(UMP_MIDI_COMMAND(ump[0]), UMP_MIDI_NOTE_ON);
	zassert_equal(UMP_MIDI_CHANNEL(ump[0]), 2U);
	zassert_equal(UMP_MIDI1_P1(ump[0]), TEST_NOTE_MIDDLE_C);
	zassert_equal(UMP_MIDI1_P2(ump[0]), 0U);

	/* NULL config defaults to UMP group 0. */
	zassert_equal(midi1_ump_rx_init(&rx, NULL), 0);
	midi1_ump_rx_buf(&rx, ump, default_grp_msg, sizeof(default_grp_msg));
	zassert_equal(UMP_GROUP(ump[0]), 0U);
	zassert_equal(UMP_MIDI_COMMAND(ump[0]), UMP_MIDI_NOTE_ON);
	zassert_equal(UMP_MIDI1_P2(ump[0]), 0U);

	/* Reset accepts NULL and clears active running status. */
	midi1_ump_rx_reset(NULL);
	midi1_ump_rx_reset(&rx);
	zassert_equal(midi1_ump_rx_byte(&rx, TEST_NOTE_MIDDLE_C, ump), 0);
	zassert_equal(midi1_ump_rx_byte(&rx, TEST_VELOCITY_DEFAULT, ump), 0);
}

ZTEST(midi1_ump, test_rx_one_byte_channel_voice_running_status)
{
	const uint8_t pgm_chg_msg[] = {0xC1U, 0x05U};
	const uint8_t ch_at_msg[] = {0xD4U, 0x33U};
	struct midi1_ump_rx rx;
	struct midi_ump ump[MIDI1_UMP_RX_MAX_PACKETS];

	zassert_equal(midi1_ump_rx_init(&rx, NULL), 0);

	/* Program Change ch 1 + running status. */
	midi1_ump_rx_buf(&rx, ump, pgm_chg_msg, sizeof(pgm_chg_msg));
	zassert_equal(UMP_MIDI_COMMAND(ump[0]), UMP_MIDI_PROGRAM_CHANGE);
	zassert_equal(UMP_MIDI_CHANNEL(ump[0]), 1U);
	zassert_equal(UMP_MIDI1_P1(ump[0]), 0x05U);

	zassert_equal(midi1_ump_rx_byte(&rx, 0x07U, ump), 1);
	zassert_equal(UMP_MIDI_COMMAND(ump[0]), UMP_MIDI_PROGRAM_CHANGE);
	zassert_equal(UMP_MIDI1_P1(ump[0]), 0x07U);

	/* Channel Aftertouch ch 4. */
	midi1_ump_rx_buf(&rx, ump, ch_at_msg, sizeof(ch_at_msg));
	zassert_equal(UMP_MIDI_COMMAND(ump[0]), UMP_MIDI_CHAN_AFTERTOUCH);
	zassert_equal(UMP_MIDI_CHANNEL(ump[0]), 4U);
	zassert_equal(UMP_MIDI1_P1(ump[0]), 0x33U);
}

ZTEST(midi1_ump, test_rx_system_common_cancels_running_status)
{
	const struct midi1_ump_rx_config cfg = {
		.ump_group = 1U,
	};
	const uint8_t note_on_msg[] = {0x90U, TEST_NOTE_MIDDLE_C, 0x40U};
	const uint8_t spp_msg[] = {UMP_SYS_SONG_POSITION, 0x34U, 0x24U};
	const uint8_t mtc_msg[] = {UMP_SYS_MIDI_TIME_CODE, 0x12U};
	const uint8_t song_sel_msg[] = {UMP_SYS_SONG_SELECT, 0x09U};
	struct midi1_ump_rx rx;
	struct midi_ump ump[MIDI1_UMP_RX_MAX_PACKETS];

	zassert_equal(midi1_ump_rx_init(&rx, &cfg), 0);

	/* Establish running status 0x90. */
	midi1_ump_rx_buf(&rx, ump, note_on_msg, sizeof(note_on_msg));

	/* Song Position Pointer (F2 LSB MSB) cancels running status. */
	midi1_ump_rx_buf(&rx, ump, spp_msg, sizeof(spp_msg));
	zassert_equal(UMP_MT(ump[0]), UMP_MT_SYS_RT_COMMON);
	zassert_equal(UMP_MIDI_STATUS(ump[0]), UMP_SYS_SONG_POSITION);
	zassert_equal(ump_midi1_14bit_value(ump[0]), TEST_SONG_POS);

	/* Following orphan data bytes must be ignored. */
	zassert_equal(midi1_ump_rx_byte(&rx, TEST_NOTE_D4, ump), 0);
	zassert_equal(midi1_ump_rx_byte(&rx, 0x7FU, ump), 0);

	/* Tune Request is 1-byte immediate. */
	zassert_equal(midi1_ump_rx_byte(&rx, UMP_SYS_TUNE_REQUEST, ump), 1);
	zassert_equal(UMP_MIDI_STATUS(ump[0]), UMP_SYS_TUNE_REQUEST);

	/* MTC Quarter Frame and Song Select. */
	midi1_ump_rx_buf(&rx, ump, mtc_msg, sizeof(mtc_msg));
	zassert_equal(UMP_MIDI_STATUS(ump[0]), UMP_SYS_MIDI_TIME_CODE);
	zassert_equal(UMP_MIDI1_P1(ump[0]), 0x12U);

	midi1_ump_rx_buf(&rx, ump, song_sel_msg, sizeof(song_sel_msg));
	zassert_equal(UMP_MIDI_STATUS(ump[0]), UMP_SYS_SONG_SELECT);
	zassert_equal(UMP_MIDI1_P1(ump[0]), 0x09U);
}

ZTEST(midi1_ump, test_rx_realtime_storm_preserves_state)
{
	struct midi1_ump_rx rx;
	struct midi_ump ump[MIDI1_UMP_RX_MAX_PACKETS];

	zassert_equal(midi1_ump_rx_init(&rx, NULL), 0);

	/* Interleave real-time bytes between every byte of Note On. */
	zassert_equal(midi1_ump_rx_byte(&rx, 0x90U, ump), 0);
	zassert_equal(midi1_ump_rx_byte(&rx, UMP_SYS_TIMING_CLOCK, ump), 1);
	zassert_equal(UMP_MIDI_STATUS(ump[0]), UMP_SYS_TIMING_CLOCK);

	zassert_equal(midi1_ump_rx_byte(&rx, TEST_NOTE_MIDDLE_C, ump), 0);
	zassert_equal(midi1_ump_rx_byte(&rx, UMP_SYS_ACTIVE_SENSING, ump), 1);
	zassert_equal(UMP_MIDI_STATUS(ump[0]), UMP_SYS_ACTIVE_SENSING);

	/* Undefined real-time 0xF9 is ignored without disturbing state. */
	zassert_equal(midi1_ump_rx_byte(&rx, 0xF9U, ump), 0);

	zassert_equal(midi1_ump_rx_byte(&rx, 0x55U, ump), 1);
	zassert_equal(UMP_MT(ump[0]), UMP_MT_MIDI1_CHANNEL_VOICE);
	zassert_equal(UMP_MIDI_COMMAND(ump[0]), UMP_MIDI_NOTE_ON);
	zassert_equal(UMP_MIDI1_P1(ump[0]), TEST_NOTE_MIDDLE_C);
	zassert_equal(UMP_MIDI1_P2(ump[0]), 0x55U);

	/* System Reset clears running status. */
	zassert_equal(midi1_ump_rx_byte(&rx, UMP_SYS_RESET, ump), 1);
	zassert_equal(UMP_MIDI_STATUS(ump[0]), UMP_SYS_RESET);
	zassert_equal(midi1_ump_rx_byte(&rx, TEST_NOTE_D4, ump), 0);
	zassert_equal(midi1_ump_rx_byte(&rx, 0x40U, ump), 0);
}

ZTEST(midi1_ump, test_rx_sysex7_framing_and_termination)
{
	const struct midi1_ump_rx_config cfg = {
		.ump_group = 2U,
	};
	const uint8_t empty_sysex[] = {MIDI1_SYSEX_START, MIDI1_SYSEX_END};
	const uint8_t six_byte_sysex[] = {MIDI1_SYSEX_START, 1U, 2U, 3U, 4U, 5U, 6U,
					  MIDI1_SYSEX_END};
	const uint8_t short_term_sysex[] = {MIDI1_SYSEX_START, 0x7EU, 0x7FU, 0x06U, 0x90U};
	const uint8_t note_on_data[] = {TEST_NOTE_MIDDLE_C, 0x40U};
	const uint8_t new_sox_sysex[] = {MIDI1_SYSEX_START, 0x01U, 0x02U, MIDI1_SYSEX_START};
	struct midi1_ump_rx rx;
	struct midi_ump ump[MIDI1_UMP_RX_MAX_PACKETS];
	uint8_t payload[UMP_SYSEX7_MAX_BYTES];

	zassert_equal(midi1_ump_rx_init(&rx, &cfg), 0);

	/* Stray 0xF7 outside SysEx emits nothing. */
	zassert_equal(midi1_ump_rx_byte(&rx, MIDI1_SYSEX_END, ump), 0);

	/* Empty SysEx (F0 F7) -> COMPLETE(0). */
	midi1_ump_rx_buf(&rx, ump, empty_sysex, sizeof(empty_sysex));
	zassert_equal(UMP_MT(ump[0]), UMP_MT_DATA_64);
	zassert_equal(UMP_GROUP(ump[0]), 2U);
	zassert_equal(UMP_SYSEX7_STATUS(ump[0]), UMP_SYSEX7_COMPLETE);
	zassert_equal(UMP_SYSEX7_NUM_BYTES(ump[0]), 0U);

	/* Exactly 6-byte SysEx -> single COMPLETE(6), no empty END packet. */
	midi1_ump_rx_buf(&rx, ump, six_byte_sysex, sizeof(six_byte_sysex));
	zassert_equal(UMP_SYSEX7_STATUS(ump[0]), UMP_SYSEX7_COMPLETE);
	zassert_equal(midi1_ump_sysex7_unpack(ump[0], payload), 6);
	zassert_equal(payload[0], 1U);
	zassert_equal(payload[5], 6U);

	/* 13-byte SysEx with interleaved RT -> START(6), CONTINUE(6), END(1). */
	zassert_equal(midi1_ump_rx_byte(&rx, MIDI1_SYSEX_START, ump), 0);
	for (uint8_t i = 1U; i <= 6U; i++) {
		zassert_equal(midi1_ump_rx_byte(&rx, i, ump), 0);
	}
	zassert_equal(midi1_ump_rx_byte(&rx, UMP_SYS_TIMING_CLOCK, ump), 1);
	zassert_equal(UMP_MIDI_STATUS(ump[0]), UMP_SYS_TIMING_CLOCK);

	/* 7th byte flushes START(6). */
	zassert_equal(midi1_ump_rx_byte(&rx, 7U, ump), 1);
	zassert_equal(UMP_SYSEX7_STATUS(ump[0]), UMP_SYSEX7_START);
	zassert_equal(midi1_ump_sysex7_unpack(ump[0], payload), 6);
	zassert_equal(payload[0], 1U);
	zassert_equal(payload[5], 6U);

	for (uint8_t i = 8U; i <= 12U; i++) {
		zassert_equal(midi1_ump_rx_byte(&rx, i, ump), 0);
	}
	/* 13th byte flushes CONTINUE(6). */
	zassert_equal(midi1_ump_rx_byte(&rx, 13U, ump), 1);
	zassert_equal(UMP_SYSEX7_STATUS(ump[0]), UMP_SYSEX7_CONTINUE);
	zassert_equal(midi1_ump_sysex7_unpack(ump[0], payload), 6);
	zassert_equal(payload[0], 7U);
	zassert_equal(payload[5], 12U);

	/* EOX flushes END(1). */
	zassert_equal(midi1_ump_rx_byte(&rx, MIDI1_SYSEX_END, ump), 1);
	zassert_equal(UMP_SYSEX7_STATUS(ump[0]), UMP_SYSEX7_END);
	zassert_equal(midi1_ump_sysex7_unpack(ump[0], payload), 1);
	zassert_equal(payload[0], 13U);

	/* Short SysEx terminated by Note On emits COMPLETE(3), then Note On. */
	midi1_ump_rx_buf(&rx, ump, short_term_sysex, sizeof(short_term_sysex));
	zassert_equal(UMP_MT(ump[0]), UMP_MT_DATA_64);
	zassert_equal(UMP_SYSEX7_STATUS(ump[0]), UMP_SYSEX7_COMPLETE);
	zassert_equal(midi1_ump_sysex7_unpack(ump[0], payload), 3);
	zassert_equal(payload[0], 0x7EU);
	zassert_equal(payload[1], 0x7FU);
	zassert_equal(payload[2], 0x06U);

	midi1_ump_rx_buf(&rx, ump, note_on_data, sizeof(note_on_data));
	zassert_equal(UMP_MT(ump[0]), UMP_MT_MIDI1_CHANNEL_VOICE);
	zassert_equal(UMP_MIDI_COMMAND(ump[0]), UMP_MIDI_NOTE_ON);
	zassert_equal(UMP_MIDI1_P1(ump[0]), TEST_NOTE_MIDDLE_C);
	zassert_equal(UMP_MIDI1_P2(ump[0]), 0x40U);

	/* 8-byte SysEx terminated by Note On emits START(6), END(2), then Note On. */
	zassert_equal(midi1_ump_rx_byte(&rx, MIDI1_SYSEX_START, ump), 0);
	for (uint8_t i = 1U; i <= 6U; i++) {
		zassert_equal(midi1_ump_rx_byte(&rx, i, ump), 0);
	}
	zassert_equal(midi1_ump_rx_byte(&rx, 7U, ump), 1);
	zassert_equal(UMP_SYSEX7_STATUS(ump[0]), UMP_SYSEX7_START);
	zassert_equal(midi1_ump_rx_byte(&rx, 8U, ump), 0);

	zassert_equal(midi1_ump_rx_byte(&rx, 0x90U, ump), 1);
	zassert_equal(UMP_SYSEX7_STATUS(ump[0]), UMP_SYSEX7_END);
	zassert_equal(midi1_ump_sysex7_unpack(ump[0], payload), 2);
	zassert_equal(payload[0], 7U);
	zassert_equal(payload[1], 8U);

	midi1_ump_rx_buf(&rx, ump, note_on_data, sizeof(note_on_data));
	zassert_equal(UMP_MT(ump[0]), UMP_MT_MIDI1_CHANNEL_VOICE);
	zassert_equal(UMP_MIDI_COMMAND(ump[0]), UMP_MIDI_NOTE_ON);

	/* SysEx terminated by Tune Request (0xF6) emits COMPLETE and Tune Request. */
	zassert_equal(midi1_ump_rx_byte(&rx, MIDI1_SYSEX_START, ump), 0);
	zassert_equal(midi1_ump_rx_byte(&rx, 0x7EU, ump), 0);
	zassert_equal(midi1_ump_rx_byte(&rx, 0x7FU, ump), 0);
	zassert_equal(midi1_ump_rx_byte(&rx, 0x06U, ump), 0);
	zassert_equal(midi1_ump_rx_byte(&rx, UMP_SYS_TUNE_REQUEST, ump), 2);
	zassert_equal(UMP_MT(ump[0]), UMP_MT_DATA_64);
	zassert_equal(UMP_SYSEX7_STATUS(ump[0]), UMP_SYSEX7_COMPLETE);
	zassert_equal(midi1_ump_sysex7_unpack(ump[0], payload), 3);
	zassert_equal(payload[0], 0x7EU);
	zassert_equal(payload[2], 0x06U);
	zassert_equal(UMP_MT(ump[1]), UMP_MT_SYS_RT_COMMON);
	zassert_equal(UMP_MIDI_STATUS(ump[1]), UMP_SYS_TUNE_REQUEST);

	/* SysEx terminated by a new SOX (0xF0) closes the first and starts a second. */
	midi1_ump_rx_buf(&rx, ump, new_sox_sysex, sizeof(new_sox_sysex));
	zassert_equal(UMP_SYSEX7_STATUS(ump[0]), UMP_SYSEX7_COMPLETE);
	zassert_equal(midi1_ump_sysex7_unpack(ump[0], payload), 2);
	zassert_equal(payload[0], 0x01U);
	zassert_equal(payload[1], 0x02U);

	zassert_equal(midi1_ump_rx_byte(&rx, 0x03U, ump), 0);
	zassert_equal(midi1_ump_rx_byte(&rx, MIDI1_SYSEX_END, ump), 1);
	zassert_equal(UMP_SYSEX7_STATUS(ump[0]), UMP_SYSEX7_COMPLETE);
	zassert_equal(midi1_ump_sysex7_unpack(ump[0], payload), 1);
	zassert_equal(payload[0], 0x03U);

	/*
	 * 8-byte SysEx interrupted by System Reset (0xFF) after START was
	 * emitted flushes END(2) before the System Reset.
	 */
	zassert_equal(midi1_ump_rx_byte(&rx, MIDI1_SYSEX_START, ump), 0);
	for (uint8_t i = 1U; i <= 6U; i++) {
		zassert_equal(midi1_ump_rx_byte(&rx, i, ump), 0);
	}
	zassert_equal(midi1_ump_rx_byte(&rx, 7U, ump), 1);
	zassert_equal(UMP_SYSEX7_STATUS(ump[0]), UMP_SYSEX7_START);
	zassert_equal(midi1_ump_rx_byte(&rx, 8U, ump), 0);

	zassert_equal(midi1_ump_rx_byte(&rx, UMP_SYS_RESET, ump), 2);
	zassert_equal(UMP_MT(ump[0]), UMP_MT_DATA_64);
	zassert_equal(UMP_GROUP(ump[0]), 2U);
	zassert_equal(UMP_SYSEX7_STATUS(ump[0]), UMP_SYSEX7_END);
	zassert_equal(midi1_ump_sysex7_unpack(ump[0], payload), 2);
	zassert_equal(payload[0], 7U);
	zassert_equal(payload[1], 8U);
	zassert_equal(UMP_MT(ump[1]), UMP_MT_SYS_RT_COMMON);
	zassert_equal(UMP_GROUP(ump[1]), 2U);
	zassert_equal(UMP_MIDI_STATUS(ump[1]), UMP_SYS_RESET);

	/* Short SysEx (no START yet) interrupted by 0xFF resets without END. */
	zassert_equal(midi1_ump_rx_byte(&rx, MIDI1_SYSEX_START, ump), 0);
	zassert_equal(midi1_ump_rx_byte(&rx, 0x01U, ump), 0);
	zassert_equal(midi1_ump_rx_byte(&rx, 0x02U, ump), 0);
	zassert_equal(midi1_ump_rx_byte(&rx, UMP_SYS_RESET, ump), 1);
	zassert_equal(UMP_MT(ump[0]), UMP_MT_SYS_RT_COMMON);
	zassert_equal(UMP_MIDI_STATUS(ump[0]), UMP_SYS_RESET);
	zassert_equal(midi1_ump_rx_byte(&rx, MIDI1_SYSEX_END, ump), 0);
}

ZTEST(midi1_ump, test_tx_running_status_repeat_and_timeout)
{
	struct midi1_ump_tx tx;
	struct midi1_ump_tx_config cfg = {
		.use_running_status = true,
		.running_status_repeat = 15U,
		.running_status_timeout_ms = 300U,
	};
	uint8_t wire[64];
	size_t total = 0U;
	bool is_rt = true;

	struct midi_ump note_c = UMP_MIDI1_CHANNEL_VOICE(0U, UMP_MIDI_NOTE_ON, 0U,
							 TEST_NOTE_MIDDLE_C, TEST_VELOCITY_DEFAULT);

	zassert_equal(midi1_ump_tx_init(NULL, &cfg), -EINVAL);
	zassert_equal(midi1_ump_tx_init(&tx, &cfg), 0);
	zassert_equal(midi1_ump_tx_encode(NULL, note_c, 0U, wire, sizeof(wire), &is_rt), -EINVAL);
	zassert_equal(midi1_ump_tx_encode(&tx, note_c, 0U, NULL, sizeof(wire), &is_rt), -EINVAL);

	/* 16 identical Note Ons: 1st = 3B, 2..15 = 28B, 16th = 3B -> 34B. */
	for (uint32_t i = 0U; i < 16U; i++) {
		int n = midi1_ump_tx_encode(&tx, note_c, 100U, &wire[total], sizeof(wire) - total,
					    &is_rt);

		zassert_true(n > 0);
		zassert_false(is_rt);
		total += (size_t)n;
	}

	zassert_equal(total, 34U);
	zassert_equal(wire[0], 0x90U);
	zassert_equal(wire[31], 0x90U);

	/* Just before timeout (299 ms < 300 ms), running status is still used. */
	struct midi_ump ump = UMP_MIDI1_CHANNEL_VOICE(0U, UMP_MIDI_NOTE_ON, 0U, TEST_NOTE_D4,
						      TEST_VELOCITY_DEFAULT);
	uint8_t out[MIDI1_UMP_TX_MAX_BYTES];
	int n = midi1_ump_tx_encode(&tx, ump, 399U, out, sizeof(out), &is_rt);

	zassert_equal(n, 2);
	zassert_equal(out[0], TEST_NOTE_D4);
	zassert_equal(out[1], TEST_VELOCITY_DEFAULT);

	/* At timeout (300 ms >= 300 ms), status must be re-inserted. */
	n = midi1_ump_tx_encode(&tx, ump, 400U, out, sizeof(out), &is_rt);
	zassert_equal(n, 3);
	zassert_equal(out[0], 0x90U);
	zassert_equal(out[1], TEST_NOTE_D4);

	/* Reset clears running status; NULL cfg disables running status. */
	midi1_ump_tx_reset(NULL);
	midi1_ump_tx_reset(&tx);
	zassert_equal(midi1_ump_tx_init(&tx, NULL), 0);
	zassert_equal(midi1_ump_tx_encode(&tx, note_c, 0U, out, sizeof(out), NULL), 3);
	zassert_equal(midi1_ump_tx_encode(&tx, note_c, 0U, out, sizeof(out), NULL), 3);
}

ZTEST(midi1_ump, test_tx_sysex7_common_rt_and_errors)
{
	struct midi1_ump_tx tx;
	struct midi1_ump_tx_config cfg = {
		.use_running_status = true,
		.running_status_repeat = 16U,
		.running_status_timeout_ms = 300U,
	};
	uint8_t out[MIDI1_UMP_TX_MAX_BYTES];
	uint8_t payload[6] = {0x7EU, 0x7FU, 0x06U, 0x01U, 0x02U, 0x03U};
	bool is_rt = false;
	struct midi_ump pkt;
	int n;

	zassert_equal(midi1_ump_tx_init(&tx, &cfg), 0);

	/* Complete 6-byte SysEx7 -> 8 wire bytes (F0 + 6 bytes + F7). */
	pkt = midi1_ump_sysex7_pack(0U, UMP_SYSEX7_COMPLETE, 6U, payload);
	n = midi1_ump_tx_encode(&tx, pkt, 0U, out, sizeof(out), &is_rt);
	zassert_equal(n, 8);
	zassert_false(is_rt);
	zassert_equal(out[0], MIDI1_SYSEX_START);
	zassert_equal(out[1], 0x7EU);
	zassert_equal(out[6], 0x03U);
	zassert_equal(out[7], MIDI1_SYSEX_END);

	/* Multi-packet START -> CONTINUE -> END with interleaved RT clock. */
	pkt = midi1_ump_sysex7_pack(0U, UMP_SYSEX7_START, 2U, payload);
	n = midi1_ump_tx_encode(&tx, pkt, 0U, out, sizeof(out), &is_rt);
	zassert_equal(n, 3);
	zassert_equal(out[0], MIDI1_SYSEX_START);

	pkt = UMP_SYS_RT_COMMON(0U, UMP_SYS_TIMING_CLOCK, 0U, 0U);
	n = midi1_ump_tx_encode(&tx, pkt, 0U, out, sizeof(out), &is_rt);
	zassert_equal(n, 1);
	zassert_true(is_rt);
	zassert_equal(out[0], UMP_SYS_TIMING_CLOCK);

	pkt = midi1_ump_sysex7_pack(0U, UMP_SYSEX7_CONTINUE, 2U, &payload[2]);
	n = midi1_ump_tx_encode(&tx, pkt, 0U, out, sizeof(out), &is_rt);
	zassert_equal(n, 2);
	zassert_equal(out[0], 0x06U);
	zassert_equal(out[1], 0x01U);

	pkt = midi1_ump_sysex7_pack(0U, UMP_SYSEX7_END, 1U, &payload[4]);
	n = midi1_ump_tx_encode(&tx, pkt, 0U, out, sizeof(out), &is_rt);
	zassert_equal(n, 2);
	zassert_equal(out[0], 0x02U);
	zassert_equal(out[1], MIDI1_SYSEX_END);

	/* CONTINUE or END outside an active SysEx must fail with -EINVAL. */
	pkt = midi1_ump_sysex7_pack(0U, UMP_SYSEX7_END, 0U, NULL);
	n = midi1_ump_tx_encode(&tx, pkt, 0U, out, sizeof(out), &is_rt);
	zassert_equal(n, -EINVAL);

	/* Pitch bend & Song Position builders encode LSB then MSB. */
	pkt = ump_midi1_pitch_bend(0U, 1U, UMP_MIDI1_PITCH_BEND_CENTER);
	n = midi1_ump_tx_encode(&tx, pkt, 0U, out, sizeof(out), &is_rt);
	zassert_equal(n, 3);
	zassert_equal(out[0], 0xE1U);
	zassert_equal(out[1], 0x00U);
	zassert_equal(out[2], 0x40U);

	pkt = ump_sys_song_position(0U, TEST_SONG_POS);
	n = midi1_ump_tx_encode(&tx, pkt, 0U, out, sizeof(out), &is_rt);
	zassert_equal(n, 3);
	zassert_equal(out[0], UMP_SYS_SONG_POSITION);
	zassert_equal(out[1], 0x34U);
	zassert_equal(out[2], 0x24U);

	/* Buffer too small -> -ENOBUFS. */
	pkt = UMP_MIDI1_CHANNEL_VOICE(0U, UMP_MIDI_NOTE_ON, 0U, TEST_NOTE_MIDDLE_C, 100U);
	n = midi1_ump_tx_encode(&tx, pkt, 0U, out, 2U, &is_rt);
	zassert_equal(n, -ENOBUFS);

	/* Unsupported UMP message type (MT=4 MIDI 2.0) -> -ENOTSUP. */
	struct midi_ump midi2_ump = {
		.data = {(uint32_t)FIELD_PREP(TEST_UMP_MT_MASK, UMP_MT_MIDI2_CHANNEL_VOICE), 0U, 0U,
			 0U},
	};

	n = midi1_ump_tx_encode(&tx, midi2_ump, 0U, out, sizeof(out), &is_rt);
	zassert_equal(n, -ENOTSUP);
}

ZTEST_SUITE(midi1_ump, NULL, NULL, NULL, NULL, NULL);
