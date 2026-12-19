/*
 * Copyright 2026 Jan-Willem Smaal <usenet@gispen.org>
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file midi1_ump.c
 * @brief MIDI 1.0 UMP serial byte-stream translation implementation.
 *
 * @author Jan-Willem Smaal <usenet@gispen.org>
 * @date 2026-12-05
 */

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/audio/midi1_ump.h>
#include <zephyr/sys/util.h>

/** @cond INTERNAL_HIDDEN */

#define MIDI1_STATUS_BIT     BIT(7)
#define MIDI1_DATA_MASK      GENMASK(6, 0)
#define MIDI1_CHANNEL_MASK   GENMASK(3, 0)
#define MIDI1_COMMAND_MASK   GENMASK(7, 4)
#define MIDI1_SYS_COMMON_MIN 0xF0U

#define UMP_MT_MASK            GENMASK(31, 28)
#define UMP_GROUP_MASK         GENMASK(27, 24)
#define UMP_GROUP_VALUE_MASK   GENMASK(3, 0)
#define UMP_SYSEX7_STATUS_MASK GENMASK(23, 20)
#define UMP_SYSEX7_COUNT_MASK  GENMASK(19, 16)
#define UMP_SYSEX7_BYTE0_MASK  GENMASK(14, 8)
#define UMP_SYSEX7_BYTE1_MASK  GENMASK(6, 0)
#define UMP_SYSEX7_BYTE2_MASK  GENMASK(30, 24)
#define UMP_SYSEX7_BYTE3_MASK  GENMASK(22, 16)
#define UMP_SYSEX7_BYTE4_MASK  GENMASK(14, 8)
#define UMP_SYSEX7_BYTE5_MASK  GENMASK(6, 0)

static const struct midi1_ump_rx_config default_rx_cfg = {
	.ump_group = 0U,
};

static const struct midi1_ump_tx_config default_tx_cfg = {
	.use_running_status = false,
	.running_status_repeat = 0U,
	.running_status_timeout_ms = 0U,
};

static bool is_valid_realtime_status(uint8_t status)
{
	if (status == UMP_SYS_TIMING_CLOCK || status == UMP_SYS_START ||
	    status == UMP_SYS_CONTINUE || status == UMP_SYS_STOP ||
	    status == UMP_SYS_ACTIVE_SENSING || status == UMP_SYS_RESET) {
		return true;
	}

	return false;
}

static bool is_valid_sysex7_status(uint8_t status)
{
	if (status == UMP_SYSEX7_COMPLETE || status == UMP_SYSEX7_START ||
	    status == UMP_SYSEX7_CONTINUE || status == UMP_SYSEX7_END) {
		return true;
	}

	return false;
}

static uint8_t channel_voice_data_len(uint8_t cmd)
{
	if (cmd == UMP_MIDI_PROGRAM_CHANGE || cmd == UMP_MIDI_CHAN_AFTERTOUCH) {
		return 1U;
	}

	return 2U;
}

static bool is_valid_channel_voice_cmd(uint8_t cmd)
{
	if (cmd >= UMP_MIDI_NOTE_OFF && cmd <= UMP_MIDI_PITCH_BEND) {
		return true;
	}

	return false;
}

static void clear_sysex_rx_state(struct midi1_ump_rx *rx)
{
	rx->in_sysex = false;
	rx->sysex_started = false;
	rx->sysex_count = 0U;
}

struct midi_ump midi1_ump_sysex7_pack(uint8_t group, uint8_t status, uint8_t count,
				      const uint8_t *payload)
{
	struct midi_ump ump;

	memset(&ump, 0, sizeof(ump));

	if (count > UMP_SYSEX7_MAX_BYTES) {
		count = UMP_SYSEX7_MAX_BYTES;
	}

	if (payload == NULL) {
		count = 0U;
	}

	ump.data[0] = (uint32_t)(FIELD_PREP(UMP_MT_MASK, UMP_MT_DATA_64) |
				 FIELD_PREP(UMP_GROUP_MASK, group) |
				 FIELD_PREP(UMP_SYSEX7_STATUS_MASK, status) |
				 FIELD_PREP(UMP_SYSEX7_COUNT_MASK, count));

	if (count >= 1U) {
		ump.data[0] |= (uint32_t)FIELD_PREP(UMP_SYSEX7_BYTE0_MASK, payload[0]);
	}
	if (count >= 2U) {
		ump.data[0] |= (uint32_t)FIELD_PREP(UMP_SYSEX7_BYTE1_MASK, payload[1]);
	}
	if (count >= 3U) {
		ump.data[1] |= (uint32_t)FIELD_PREP(UMP_SYSEX7_BYTE2_MASK, payload[2]);
	}
	if (count >= 4U) {
		ump.data[1] |= (uint32_t)FIELD_PREP(UMP_SYSEX7_BYTE3_MASK, payload[3]);
	}
	if (count >= 5U) {
		ump.data[1] |= (uint32_t)FIELD_PREP(UMP_SYSEX7_BYTE4_MASK, payload[4]);
	}
	if (count >= 6U) {
		ump.data[1] |= (uint32_t)FIELD_PREP(UMP_SYSEX7_BYTE5_MASK, payload[5]);
	}

	return ump;
}

int midi1_ump_sysex7_unpack(const struct midi_ump ump, uint8_t buf[UMP_SYSEX7_MAX_BYTES])
{
	uint8_t status;
	uint8_t count;

	if (UMP_MT(ump) != UMP_MT_DATA_64) {
		return -EINVAL;
	}

	status = (uint8_t)UMP_SYSEX7_STATUS(ump);
	if (!is_valid_sysex7_status(status)) {
		return -EINVAL;
	}

	count = (uint8_t)UMP_SYSEX7_NUM_BYTES(ump);
	if (count > UMP_SYSEX7_MAX_BYTES) {
		return -EINVAL;
	}

	if (count == 0U) {
		return 0;
	}

	if (buf == NULL) {
		return -EINVAL;
	}

	if (count >= 1U) {
		buf[0] = (uint8_t)FIELD_GET(UMP_SYSEX7_BYTE0_MASK, ump.data[0]);
	}
	if (count >= 2U) {
		buf[1] = (uint8_t)FIELD_GET(UMP_SYSEX7_BYTE1_MASK, ump.data[0]);
	}
	if (count >= 3U) {
		buf[2] = (uint8_t)FIELD_GET(UMP_SYSEX7_BYTE2_MASK, ump.data[1]);
	}
	if (count >= 4U) {
		buf[3] = (uint8_t)FIELD_GET(UMP_SYSEX7_BYTE3_MASK, ump.data[1]);
	}
	if (count >= 5U) {
		buf[4] = (uint8_t)FIELD_GET(UMP_SYSEX7_BYTE4_MASK, ump.data[1]);
	}
	if (count >= 6U) {
		buf[5] = (uint8_t)FIELD_GET(UMP_SYSEX7_BYTE5_MASK, ump.data[1]);
	}

	return (int)count;
}

int midi1_ump_rx_init(struct midi1_ump_rx *rx, const struct midi1_ump_rx_config *cfg)
{
	if (rx == NULL) {
		return -EINVAL;
	}

	if (cfg != NULL && cfg->ump_group > UMP_GROUP_VALUE_MASK) {
		return -EINVAL;
	}

	memset(rx, 0, sizeof(*rx));

	if (cfg != NULL) {
		rx->cfg = cfg;
	} else {
		rx->cfg = &default_rx_cfg;
	}

	return 0;
}

void midi1_ump_rx_reset(struct midi1_ump_rx *rx)
{
	if (rx == NULL) {
		return;
	}

	rx->running_status = 0U;
	rx->data_bytes[0] = 0U;
	rx->data_bytes[1] = 0U;
	rx->data_len = 0U;
	rx->expected_len = 0U;
	clear_sysex_rx_state(rx);
}

static int handle_rx_status_byte(struct midi1_ump_rx *rx, uint8_t byte,
				 struct midi_ump out[MIDI1_UMP_RX_MAX_PACKETS])
{
	int count = 0;

	if (byte >= MIDI1_REALTIME_MIN) {
		if (!is_valid_realtime_status(byte)) {
			return 0;
		}
		if (byte == UMP_SYS_RESET) {
			if (rx->in_sysex && rx->sysex_started) {
				out[count] = midi1_ump_sysex7_pack(rx->cfg->ump_group,
								   UMP_SYSEX7_END,
								   rx->sysex_count,
								   rx->sysex_buf);
				count++;
			}
			midi1_ump_rx_reset(rx);
		}
		out[count] = UMP_SYS_RT_COMMON(rx->cfg->ump_group, byte, 0U, 0U);
		count++;
		return count;
	}

	/*
	 * Per MIDI 1.0, EOX (0xF7) or any other non-real-time status byte
	 * terminates an active SysEx and emits the buffered payload as END
	 * (or COMPLETE if no START packet was emitted yet).
	 */
	if (rx->in_sysex) {
		uint8_t sysex_status;

		if (rx->sysex_started) {
			sysex_status = UMP_SYSEX7_END;
		} else {
			sysex_status = UMP_SYSEX7_COMPLETE;
		}
		out[count] = midi1_ump_sysex7_pack(rx->cfg->ump_group, sysex_status,
						   rx->sysex_count, rx->sysex_buf);
		count++;
		clear_sysex_rx_state(rx);
	}

	rx->data_len = 0U;
	rx->expected_len = 0U;

	if (byte == MIDI1_SYSEX_END) {
		rx->running_status = 0U;
		return count;
	}

	if (byte < MIDI1_SYS_COMMON_MIN) {
		uint8_t cmd = (uint8_t)FIELD_GET(MIDI1_COMMAND_MASK, byte);

		rx->running_status = byte;
		rx->expected_len = channel_voice_data_len(cmd);
		return count;
	}

	/* System Common cancels any active channel running status. */
	rx->running_status = 0U;

	if (byte == MIDI1_SYSEX_START) {
		rx->in_sysex = true;
		rx->sysex_started = false;
		rx->sysex_count = 0U;
		return count;
	}

	if (byte == UMP_SYS_TUNE_REQUEST) {
		out[count] = UMP_SYS_RT_COMMON(rx->cfg->ump_group, UMP_SYS_TUNE_REQUEST, 0U, 0U);
		count++;
		return count;
	}

	if (byte == UMP_SYS_MIDI_TIME_CODE || byte == UMP_SYS_SONG_SELECT) {
		rx->running_status = byte;
		rx->expected_len = 1U;
		return count;
	}

	if (byte == UMP_SYS_SONG_POSITION) {
		rx->running_status = byte;
		rx->expected_len = 2U;
		return count;
	}

	/* Undefined System Common bytes (0xF4, 0xF5) are ignored. */
	return count;
}

static int handle_rx_sysex_data(struct midi1_ump_rx *rx, uint8_t byte, struct midi_ump *out)
{
	int emitted = 0;

	/*
	 * Defer flushing a full 6-byte chunk until a 7th byte arrives so that
	 * a 6-byte SysEx emits a single COMPLETE packet on 0xF7 rather than a
	 * START followed by an empty END packet.
	 */
	if (rx->sysex_count == UMP_SYSEX7_MAX_BYTES) {
		uint8_t sysex_status;

		if (rx->sysex_started) {
			sysex_status = UMP_SYSEX7_CONTINUE;
		} else {
			sysex_status = UMP_SYSEX7_START;
		}

		*out = midi1_ump_sysex7_pack(rx->cfg->ump_group, sysex_status, rx->sysex_count,
					     rx->sysex_buf);
		rx->sysex_started = true;
		rx->sysex_count = 0U;
		emitted = 1;
	}

	rx->sysex_buf[rx->sysex_count] = (uint8_t)FIELD_GET(MIDI1_DATA_MASK, byte);
	rx->sysex_count++;

	return emitted;
}

int midi1_ump_rx_byte(struct midi1_ump_rx *rx, uint8_t byte,
		      struct midi_ump out[MIDI1_UMP_RX_MAX_PACKETS])
{
	if (rx == NULL || rx->cfg == NULL || out == NULL) {
		return -EINVAL;
	}

	if ((byte & MIDI1_STATUS_BIT) != 0U) {
		return handle_rx_status_byte(rx, byte, out);
	}

	if (rx->in_sysex) {
		return handle_rx_sysex_data(rx, byte, &out[0]);
	}

	if (rx->running_status == 0U || rx->expected_len == 0U) {
		return 0;
	}

	rx->data_bytes[rx->data_len] = (uint8_t)FIELD_GET(MIDI1_DATA_MASK, byte);
	rx->data_len++;

	if (rx->data_len < rx->expected_len) {
		return 0;
	}

	rx->data_len = 0U;

	if (rx->running_status >= MIDI1_SYS_COMMON_MIN) {
		uint8_t status = rx->running_status;
		uint8_t p1 = rx->data_bytes[0];
		uint8_t p2 = 0U;

		if (rx->expected_len == 2U) {
			p2 = rx->data_bytes[1];
		}

		rx->running_status = 0U;
		rx->expected_len = 0U;
		out[0] = UMP_SYS_RT_COMMON(rx->cfg->ump_group, status, p1, p2);
		return 1;
	}

	uint8_t cmd = (uint8_t)FIELD_GET(MIDI1_COMMAND_MASK, rx->running_status);
	uint8_t channel = (uint8_t)FIELD_GET(MIDI1_CHANNEL_MASK, rx->running_status);
	uint8_t p1 = rx->data_bytes[0];
	uint8_t p2 = 0U;

	if (rx->expected_len == 2U) {
		p2 = rx->data_bytes[1];
	}

	out[0] = UMP_MIDI1_CHANNEL_VOICE(rx->cfg->ump_group, cmd, channel, p1, p2);
	return 1;
}

int midi1_ump_tx_init(struct midi1_ump_tx *tx, const struct midi1_ump_tx_config *cfg)
{
	if (tx == NULL) {
		return -EINVAL;
	}

	memset(tx, 0, sizeof(*tx));

	if (cfg != NULL) {
		tx->cfg = cfg;
	} else {
		tx->cfg = &default_tx_cfg;
	}

	return 0;
}

void midi1_ump_tx_reset(struct midi1_ump_tx *tx)
{
	if (tx == NULL) {
		return;
	}

	tx->running_status = 0U;
	tx->running_status_count = 0U;
	tx->last_status_ms = 0U;
	tx->in_sysex = false;
}

static bool tx_needs_status_byte(const struct midi1_ump_tx *tx, uint8_t status, uint32_t now_ms)
{
	if (!tx->cfg->use_running_status) {
		return true;
	}

	if (tx->in_sysex || tx->running_status != status) {
		return true;
	}

	if (tx->cfg->running_status_repeat > 0U &&
	    tx->running_status_count >= tx->cfg->running_status_repeat) {
		return true;
	}

	if (tx->cfg->running_status_timeout_ms > 0U &&
	    (now_ms - tx->last_status_ms) >= tx->cfg->running_status_timeout_ms) {
		return true;
	}

	return false;
}

static int encode_sys_rt_common(struct midi1_ump_tx *tx, const struct midi_ump ump, uint8_t *buf,
				size_t buf_size, bool *is_realtime)
{
	uint8_t status = (uint8_t)UMP_MIDI_STATUS(ump);
	size_t len = 0U;

	if (status >= MIDI1_REALTIME_MIN) {
		if (!is_valid_realtime_status(status)) {
			return -EINVAL;
		}
		if (buf_size < 1U) {
			return -ENOBUFS;
		}
		buf[0] = status;
		if (status == UMP_SYS_RESET) {
			midi1_ump_tx_reset(tx);
		}
		if (is_realtime != NULL) {
			*is_realtime = true;
		}
		return 1;
	}

	if (is_realtime != NULL) {
		*is_realtime = false;
	}

	switch (status) {
	case UMP_SYS_TUNE_REQUEST:
		len = 1U;
		break;
	case UMP_SYS_MIDI_TIME_CODE:
	case UMP_SYS_SONG_SELECT:
		len = 2U;
		break;
	case UMP_SYS_SONG_POSITION:
		len = 3U;
		break;
	default:
		return -EINVAL;
	}

	if (buf_size < len) {
		return -ENOBUFS;
	}

	buf[0] = status;
	if (len >= 2U) {
		buf[1] = (uint8_t)UMP_MIDI1_P1(ump);
	}
	if (len >= 3U) {
		buf[2] = (uint8_t)UMP_MIDI1_P2(ump);
	}

	tx->running_status = 0U;
	tx->running_status_count = 0U;
	tx->in_sysex = false;

	return (int)len;
}

static int encode_channel_voice(struct midi1_ump_tx *tx, const struct midi_ump ump, uint32_t now_ms,
				uint8_t *buf, size_t buf_size, bool *is_realtime)
{
	uint8_t status = (uint8_t)UMP_MIDI_STATUS(ump);
	uint8_t cmd = (uint8_t)UMP_MIDI_COMMAND(ump);
	uint8_t data_len;
	bool need_status;
	size_t total_len;
	size_t idx = 0U;

	if (is_realtime != NULL) {
		*is_realtime = false;
	}

	if (!is_valid_channel_voice_cmd(cmd)) {
		return -EINVAL;
	}

	data_len = channel_voice_data_len(cmd);
	need_status = tx_needs_status_byte(tx, status, now_ms);

	if (need_status) {
		total_len = (size_t)data_len + 1U;
	} else {
		total_len = (size_t)data_len;
	}

	if (buf_size < total_len) {
		return -ENOBUFS;
	}

	if (need_status) {
		buf[idx] = status;
		idx++;
	}

	buf[idx] = (uint8_t)UMP_MIDI1_P1(ump);
	idx++;

	if (data_len == 2U) {
		buf[idx] = (uint8_t)UMP_MIDI1_P2(ump);
		idx++;
	}

	tx->in_sysex = false;

	if (need_status) {
		tx->running_status = status;
		tx->running_status_count = 1U;
		tx->last_status_ms = now_ms;
	} else {
		tx->running_status_count++;
	}

	return (int)idx;
}

static int encode_sysex7(struct midi1_ump_tx *tx, const struct midi_ump ump, uint8_t *buf,
			 size_t buf_size, bool *is_realtime)
{
	uint8_t sysex_status = (uint8_t)UMP_SYSEX7_STATUS(ump);
	uint8_t payload[UMP_SYSEX7_MAX_BYTES];
	int count;
	size_t total_len;
	size_t idx = 0U;
	bool emit_start = false;
	bool emit_end = false;

	if (is_realtime != NULL) {
		*is_realtime = false;
	}

	count = midi1_ump_sysex7_unpack(ump, payload);
	if (count < 0) {
		return count;
	}

	switch (sysex_status) {
	case UMP_SYSEX7_COMPLETE:
		/* A new 0xF0 implicitly aborts any unfinished SysEx on the wire. */
		emit_start = true;
		emit_end = true;
		break;
	case UMP_SYSEX7_START:
		emit_start = true;
		break;
	case UMP_SYSEX7_CONTINUE:
		if (!tx->in_sysex) {
			return -EINVAL;
		}
		break;
	case UMP_SYSEX7_END:
		if (!tx->in_sysex) {
			return -EINVAL;
		}
		emit_end = true;
		break;
	default:
		return -EINVAL;
	}

	total_len = (size_t)count;
	if (emit_start) {
		total_len++;
	}
	if (emit_end) {
		total_len++;
	}

	if (buf_size < total_len) {
		return -ENOBUFS;
	}

	if (emit_start) {
		buf[idx] = MIDI1_SYSEX_START;
		idx++;
	}

	if (count > 0) {
		memcpy(&buf[idx], payload, (size_t)count);
		idx += (size_t)count;
	}

	if (emit_end) {
		buf[idx] = MIDI1_SYSEX_END;
		idx++;
	}

	tx->running_status = 0U;
	tx->running_status_count = 0U;

	if (sysex_status == UMP_SYSEX7_START) {
		tx->in_sysex = true;
	} else if (sysex_status == UMP_SYSEX7_END || sysex_status == UMP_SYSEX7_COMPLETE) {
		tx->in_sysex = false;
	}

	return (int)idx;
}

int midi1_ump_tx_encode(struct midi1_ump_tx *tx, const struct midi_ump ump, uint32_t now_ms,
			uint8_t *buf, size_t buf_size, bool *is_realtime)
{
	uint8_t mt;

	if (tx == NULL || tx->cfg == NULL || buf == NULL) {
		return -EINVAL;
	}

	mt = (uint8_t)UMP_MT(ump);

	switch (mt) {
	case UMP_MT_SYS_RT_COMMON:
		return encode_sys_rt_common(tx, ump, buf, buf_size, is_realtime);
	case UMP_MT_MIDI1_CHANNEL_VOICE:
		return encode_channel_voice(tx, ump, now_ms, buf, buf_size, is_realtime);
	case UMP_MT_DATA_64:
		return encode_sysex7(tx, ump, buf, buf_size, is_realtime);
	default:
		return -ENOTSUP;
	}
}

/** @endcond */
