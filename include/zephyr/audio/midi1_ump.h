/*
 * Copyright 2026 Jan-Willem Smaal <usenet@gispen.org>
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file midi1_ump.h
 * @brief MIDI 1.0 UMP serial byte-stream translation support.
 * @ingroup midi1_ump
 *
 * Provides a transport-independent stateful parser (MIDI 1.0 wire bytes to
 * ``struct midi_ump``), encoder (``struct midi_ump`` to MIDI 1.0 wire bytes),
 * and SysEx7 (MT=3) packing and unpacking helpers built directly on
 * ``<zephyr/audio/midi.h>``.
 *
 * @author Jan-Willem Smaal <usenet@gispen.org>
 * @date 2026-12-05
 */

#ifndef ZEPHYR_INCLUDE_AUDIO_MIDI1_UMP_H_
#define ZEPHYR_INCLUDE_AUDIO_MIDI1_UMP_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/audio/midi.h>
#include <zephyr/sys/util.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @defgroup midi1_ump MIDI 1.0 UMP translation
 * @ingroup midi_ump
 * @since 4.6
 * @version 0.1.0
 * @{
 */

/** @brief System Exclusive start byte (SOX). */
#define MIDI1_SYSEX_START           0xF0U
/** @brief System Exclusive end byte (EOX). */
#define MIDI1_SYSEX_END             0xF7U
/** @brief Lowest System Real-Time status byte (0xF8). */
#define MIDI1_REALTIME_MIN          0xF8U
/** @brief Bit mask for 14-bit MIDI 1.0 values (Pitch Bend, Song Position). */
#define UMP_MIDI1_14BIT_MASK        0x3FFFU
/** @brief Centre value for 14-bit MIDI 1.0 Pitch Bend. */
#define UMP_MIDI1_PITCH_BEND_CENTER 0x2000U

/**
 * @brief Maximum number of MIDI 1.0 wire bytes produced from a single UMP.
 *
 * A complete 6-byte SysEx7 packet expands to SOX (0xF0), 6 data bytes, and
 * EOX (0xF7), totalling 8 bytes.
 */
#define MIDI1_UMP_TX_MAX_BYTES 8U

/**
 * @brief Maximum number of UMP packets produced from a single RX wire byte.
 *
 * Terminating an active SysEx message with a 1-byte Tune Request (0xF6)
 * produces both the closing SysEx7 packet and the Tune Request packet.
 */
#define MIDI1_UMP_RX_MAX_PACKETS 2U

/**
 * @brief Configuration for the MIDI 1.0 UMP receive parser.
 */
struct midi1_ump_rx_config {
	/** @brief UMP group number (0 to 15) for received MIDI 1.0 messages. */
	uint8_t ump_group;
};

/**
 * @brief Stateful MIDI 1.0 byte-stream receiver (wire bytes to UMP).
 */
struct midi1_ump_rx {
	/** @cond INTERNAL_HIDDEN */
	const struct midi1_ump_rx_config *cfg;
	uint8_t running_status;
	uint8_t data_bytes[2];
	uint8_t data_len;
	uint8_t expected_len;
	bool in_sysex;
	bool sysex_started;
	uint8_t sysex_buf[UMP_SYSEX7_MAX_BYTES];
	uint8_t sysex_count;
	/** @endcond */
};

/**
 * @brief Configuration for the MIDI 1.0 UMP transmit encoder.
 */
struct midi1_ump_tx_config {
	/** @brief Enable MIDI 1.0 transmit running status when true. */
	bool use_running_status;
	/**
	 * @brief Maximum consecutive messages transmitted under one status byte
	 *        before re-inserting status (0 disables count-based refresh).
	 */
	uint8_t running_status_repeat;
	/**
	 * @brief Maximum elapsed time in milliseconds before re-inserting
	 *        running status (0 disables time-based refresh).
	 */
	uint32_t running_status_timeout_ms;
};

/**
 * @brief Stateful MIDI 1.0 byte-stream transmitter (UMP to wire bytes).
 */
struct midi1_ump_tx {
	/** @cond INTERNAL_HIDDEN */
	const struct midi1_ump_tx_config *cfg;
	uint8_t running_status;
	uint8_t running_status_count;
	uint32_t last_status_ms;
	bool in_sysex;
	/** @endcond */
};

/**
 * @brief Decode a 14-bit MIDI 1.0 value from 7-bit LSB and MSB bytes.
 *
 * @param lsb Least significant 7-bit data byte.
 * @param msb Most significant 7-bit data byte.
 * @return Combined 14-bit value (0 to 16383).
 */
static inline uint16_t ump_midi1_14bit_decode(uint8_t lsb, uint8_t msb)
{
	return (uint16_t)(FIELD_PREP(GENMASK(13, 7), msb) | FIELD_PREP(GENMASK(6, 0), lsb));
}

/**
 * @brief Extract the 14-bit value from a Pitch Bend or Song Position UMP.
 *
 * @param ump Universal MIDI Packet containing a 14-bit MIDI 1.0 message.
 * @return Combined 14-bit value (0 to 16383).
 */
static inline uint16_t ump_midi1_14bit_value(const struct midi_ump ump)
{
	return ump_midi1_14bit_decode((uint8_t)UMP_MIDI1_P1(ump), (uint8_t)UMP_MIDI1_P2(ump));
}

/**
 * @brief Build a MIDI 1.0 Pitch Bend UMP (MT=2) from a 14-bit value.
 *
 * @param group   UMP group (0 to 15).
 * @param channel MIDI 1.0 channel number (0 to 15).
 * @param value   14-bit pitch bend value (0 to 16383, centre 8192).
 * @return Encoded Universal MIDI Packet.
 */
static inline struct midi_ump ump_midi1_pitch_bend(uint8_t group, uint8_t channel, uint16_t value)
{
	uint8_t lsb = (uint8_t)FIELD_GET(GENMASK(6, 0), value);
	uint8_t msb = (uint8_t)FIELD_GET(GENMASK(13, 7), value);

	return UMP_MIDI1_CHANNEL_VOICE(group, UMP_MIDI_PITCH_BEND, channel, lsb, msb);
}

/**
 * @brief Build a Song Position Pointer UMP (MT=1) from a 14-bit value.
 *
 * @param group    UMP group (0 to 15).
 * @param position 14-bit MIDI beat position (0 to 16383).
 * @return Encoded Universal MIDI Packet.
 */
static inline struct midi_ump ump_sys_song_position(uint8_t group, uint16_t position)
{
	uint8_t lsb = (uint8_t)FIELD_GET(GENMASK(6, 0), position);
	uint8_t msb = (uint8_t)FIELD_GET(GENMASK(13, 7), position);

	return UMP_SYS_RT_COMMON(group, UMP_SYS_SONG_POSITION, lsb, msb);
}

/**
 * @brief Pack up to 6 SysEx payload bytes into a 64-bit Data UMP (MT=3).
 *
 * Unused words and padding bytes are zero-initialised. Payload bytes are
 * masked to 7 bits.
 *
 * @param group   UMP group (0 to 15).
 * @param status  SysEx7 framing status (``UMP_SYSEX7_*``).
 * @param count   Number of payload bytes to pack (0 to 6; values above 6 are
 *                clamped to 6).
 * @param payload Pointer to payload bytes (may be NULL when ``count == 0``).
 * @return Encoded 64-bit Universal MIDI Packet.
 */
struct midi_ump midi1_ump_sysex7_pack(uint8_t group, uint8_t status, uint8_t count,
				      const uint8_t *payload);

/**
 * @brief Unpack payload bytes from a 64-bit SysEx7 Data UMP (MT=3).
 *
 * @param ump Universal MIDI Packet with ``UMP_MT(ump) == UMP_MT_DATA_64``.
 * @param buf Destination buffer of at least ``UMP_SYSEX7_MAX_BYTES`` bytes
 *            (may be NULL when the packet carries 0 bytes).
 * @return Number of unpacked bytes (0 to 6), or ``-EINVAL`` if ``ump`` is not
 *         a valid SysEx7 packet or ``buf`` is NULL for a non-empty packet.
 */
int midi1_ump_sysex7_unpack(const struct midi_ump ump, uint8_t buf[UMP_SYSEX7_MAX_BYTES]);

/**
 * @brief Initialise a MIDI 1.0 RX-to-UMP parser instance.
 *
 * When ``cfg`` is non-NULL, the referenced configuration structure must remain
 * valid for the lifetime of ``rx``.
 *
 * @param rx  Parser instance to initialise.
 * @param cfg Optional receiver configuration; NULL defaults to UMP group 0.
 * @return 0 on success, or ``-EINVAL`` if ``rx`` is NULL or ``cfg->ump_group``
 *         exceeds 15.
 */
int midi1_ump_rx_init(struct midi1_ump_rx *rx, const struct midi1_ump_rx_config *cfg);

/**
 * @brief Reset parser runtime state whilst preserving configuration.
 *
 * @param rx Parser instance to reset.
 */
void midi1_ump_rx_reset(struct midi1_ump_rx *rx);

/**
 * @brief Feed one MIDI 1.0 wire byte into the RX parser.
 *
 * Handles running status, System Common status cancellation, interleaved
 * System Real-Time messages, and SysEx7 (MT=3) framing. Per MIDI 1.0, any
 * non-real-time status byte terminates an active SysEx by emitting the
 * buffered payload as ``UMP_SYSEX7_END`` (or ``UMP_SYSEX7_COMPLETE`` if no
 * ``UMP_SYSEX7_START`` was emitted) before processing the status byte. Two
 * packets are produced when that status byte is Tune Request (0xF6), or when
 * System Reset (0xFF) arrives after ``UMP_SYSEX7_START`` was emitted.
 *
 * @param rx   Parser instance.
 * @param byte Incoming MIDI 1.0 byte.
 * @param out  Destination array of ``MIDI1_UMP_RX_MAX_PACKETS`` packets; the
 *             first ``N`` entries are written when the return value is ``N``.
 * @return Number of complete UMP packets written to ``out`` (0 to
 *         ``MIDI1_UMP_RX_MAX_PACKETS``), or ``-EINVAL`` on NULL arguments.
 */
int midi1_ump_rx_byte(struct midi1_ump_rx *rx, uint8_t byte,
		      struct midi_ump out[MIDI1_UMP_RX_MAX_PACKETS]);

/**
 * @brief Initialise a MIDI 1.0 UMP-to-TX encoder instance.
 *
 * When ``cfg`` is non-NULL, the referenced configuration structure must remain
 * valid for the lifetime of ``tx``.
 *
 * @param tx  Encoder instance to initialise.
 * @param cfg Optional running status configuration; NULL disables running status.
 * @return 0 on success, or ``-EINVAL`` if ``tx`` is NULL.
 */
int midi1_ump_tx_init(struct midi1_ump_tx *tx, const struct midi1_ump_tx_config *cfg);

/**
 * @brief Reset encoder runtime state whilst preserving configuration.
 *
 * @param tx Encoder instance to reset.
 */
void midi1_ump_tx_reset(struct midi1_ump_tx *tx);

/**
 * @brief Encode one UMP packet into MIDI 1.0 wire bytes.
 *
 * Supports UMP Message Types 1 (System Common / Real-Time), 2 (MIDI 1.0
 * Channel Voice), and 3 (64-bit Data / SysEx7).
 *
 * @param tx          Encoder instance.
 * @param ump         Universal MIDI Packet to encode.
 * @param now_ms      Current monotonic timestamp in milliseconds.
 * @param buf         Destination byte buffer (at least ``MIDI1_UMP_TX_MAX_BYTES``
 *                    for arbitrary packets).
 * @param buf_size    Capacity of ``buf`` in bytes.
 * @param is_realtime Optional output flag set to true for System Real-Time
 *                    bytes (0xF8 to 0xFF) and false otherwise.
 * @return Number of bytes written to ``buf`` (0 to 8) on success, or negative
 *         errno on failure:
 *         ``-EINVAL`` for NULL arguments or malformed UMP fields,
 *         ``-ENOBUFS`` if ``buf_size`` is too small,
 *         ``-ENOTSUP`` for unsupported UMP message types.
 */
int midi1_ump_tx_encode(struct midi1_ump_tx *tx, const struct midi_ump ump, uint32_t now_ms,
			uint8_t *buf, size_t buf_size, bool *is_realtime);

/** @} */

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_INCLUDE_AUDIO_MIDI1_UMP_H_ */
