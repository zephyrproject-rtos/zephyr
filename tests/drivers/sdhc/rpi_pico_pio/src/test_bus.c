/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The bus formats against a bit-level model of the bus. Expected streams and receiver words are
 * built from the levels on the lines, and every CRC is computed one bit at a time.
 */

#include <errno.h>
#include <string.h>

#include <zephyr/sd/sd_spec.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#include "sdhc_rpi_pico_pio_bus.h"

/* Bits on one line for the largest block on one line, with its CRC and framing */
#define LINE_BITS_MAX (8 * SDHC_RPI_PICO_PIO_BLOCK_MAX + 32)

/* Bits of the longest response, start bit included */
#define RSP_BITS_MAX 136

/* Sizes of the stack's blocks and registers, then sizes that split a line's byte */
static const size_t sizes[] = {4, 8, 64, 512, 1, 3, 5, 13};
static const uint8_t widths[] = {1, 4};

static uint8_t data[SDHC_RPI_PICO_PIO_BLOCK_MAX];
static uint8_t back[SDHC_RPI_PICO_PIO_BLOCK_MAX];
static uint8_t stream[SDHC_RPI_PICO_PIO_STREAM_MAX];
static uint8_t lines[4][LINE_BITS_MAX];
static uint8_t rsp_bits[RSP_BITS_MAX];

/* xorshift32: the same data on every run, without an entropy source */
static uint32_t prng(void)
{
	static uint32_t state = 0x2545F491U;
	uint32_t x = state;

	x ^= x << 13;
	x ^= x >> 17;
	x ^= x << 5;
	state = x;

	return x;
}

static void fill_random(uint8_t *buf, size_t len)
{
	for (size_t i = 0; i < len; i++) {
		buf[i] = (uint8_t)prng();
	}
}

/* CRC7 one bit at a time: generator x^7 + x^3 + 1, initial value 0 */
static uint8_t ref_crc7(const uint8_t *bits, size_t n)
{
	uint8_t crc = 0U;

	for (size_t i = 0; i < n; i++) {
		bool feedback = (((crc >> 6) & 1U) ^ bits[i]) != 0U;

		crc = (uint8_t)((crc << 1) & 0x7FU);
		if (feedback) {
			crc ^= 0x09U;
		}
	}

	return crc;
}

/* CRC16 one bit at a time: generator x^16 + x^12 + x^5 + 1, initial value 0 */
static uint16_t ref_crc16(const uint8_t *bits, size_t n)
{
	uint16_t crc = 0U;

	for (size_t i = 0; i < n; i++) {
		bool feedback = (((crc >> 15) & 1U) ^ bits[i]) != 0U;

		crc = (uint16_t)(crc << 1);
		if (feedback) {
			crc ^= 0x1021U;
		}
	}

	return crc;
}

/* Appends the low count bits of a value, most significant first */
static size_t put_bits(uint8_t *bits, size_t n, uint32_t value, unsigned int count)
{
	for (unsigned int i = 0U; i < count; i++) {
		bits[n++] = (uint8_t)((value >> (count - 1U - i)) & 1U);
	}

	return n;
}

/*
 * The bits that a block puts on line k, in the order they cross it. One line carries every bit
 * of every byte; with four lines DATk carries bits 4 + k and k of each byte.
 */
static size_t block_line_bits(uint8_t width, const uint8_t *block, size_t size, unsigned int k,
			      uint8_t *bits)
{
	size_t n = 0U;

	for (size_t i = 0; i < size; i++) {
		if (width == 1U) {
			n = put_bits(bits, n, block[i], 8U);
		} else {
			n = put_bits(bits, n, (uint32_t)block[i] >> (4U + k), 1U);
			n = put_bits(bits, n, (uint32_t)block[i] >> k, 1U);
		}
	}

	return n;
}

/* The level of a line in nibble i of a stream, which holds two nibbles a byte, high first */
static uint8_t stream_level(const uint8_t *s, size_t i, unsigned int line)
{
	uint8_t nibble = (i % 2U == 0U) ? (uint8_t)(s[i / 2U] >> 4) : (uint8_t)(s[i / 2U] & 0x0FU);

	return (nibble >> line) & 1U;
}

/*
 * The response receiver: CMD idles high until the start bit; from the next clock on every level
 * is shifted in, most significant first, 32 to a word.
 */
static void receive(const uint8_t *bits, size_t n, uint32_t *words, size_t count)
{
	const size_t lead = 3U;
	size_t shifted = 0U;
	bool started = false;

	memset(words, 0, count * sizeof(words[0]));

	for (size_t clk = 0U; shifted < 32U * count; clk++) {
		uint8_t level = (clk < lead || clk - lead >= n) ? 1U : bits[clk - lead];

		if (!started) {
			started = level == 0U;
			continue;
		}

		words[shifted / 32U] = (words[shifted / 32U] << 1) | level;
		shifted++;
	}
}

/* A 48-bit response: start, transmission 0, index, content, CRC7 or seven ones, end */
static size_t short_response(uint8_t *bits, uint8_t index, uint32_t content, bool r3)
{
	size_t n = 0U;

	n = put_bits(bits, n, 0U, 1U);
	n = put_bits(bits, n, 0U, 1U);
	n = put_bits(bits, n, index, 6U);
	n = put_bits(bits, n, content, 32U);
	n = put_bits(bits, n, r3 ? 0x7FU : ref_crc7(bits, n), 7U);
	n = put_bits(bits, n, 1U, 1U);

	return n;
}

/* A 136-bit response: start, transmission 0, six ones, the register with its CRC7, end */
static size_t long_response(uint8_t *bits, const uint8_t reg[15])
{
	size_t n = 0U;

	n = put_bits(bits, n, 0U, 1U);
	n = put_bits(bits, n, 0U, 1U);
	n = put_bits(bits, n, 0x3FU, 6U);

	for (size_t i = 0; i < 15U; i++) {
		n = put_bits(bits, n, reg[i], 8U);
	}

	n = put_bits(bits, n, ref_crc7(&bits[8], n - 8U), 7U);
	n = put_bits(bits, n, 1U, 1U);

	return n;
}

/*
 * What the receive loop samples from a card that sends a block: after the start bit, the data
 * and the CRC16 of each line; lines not in use float high. Returns the number of nibbles.
 */
static size_t card_read_stream(uint8_t width, const uint8_t *block, size_t size, uint8_t *s)
{
	size_t n = 0U;

	for (unsigned int k = 0U; k < width; k++) {
		size_t m = block_line_bits(width, block, size, k, lines[k]);

		n = put_bits(lines[k], m, ref_crc16(lines[k], m), 16U);
	}

	memset(s, 0, n / 2U);

	for (size_t i = 0; i < n; i++) {
		uint8_t nibble = 0U;

		for (unsigned int k = 0U; k < 4U; k++) {
			nibble |= (uint8_t)(((k < width) ? lines[k][i] : 1U) << k);
		}

		s[i / 2U] |= (i % 2U == 0U) ? (uint8_t)(nibble << 4) : nibble;
	}

	return n;
}

ZTEST(sdhc_pio_bus, test_crc7)
{
	static const uint8_t cmd0[] = {0x40, 0x00, 0x00, 0x00, 0x00};
	static const uint8_t cmd17[] = {0x51, 0x00, 0x00, 0x00, 0x00};
	static const uint8_t cmd8[] = {0x48, 0x00, 0x00, 0x01, 0xAA};
	/* The response to CMD17 of a card in transfer state, ready for data */
	static const uint8_t r1[] = {0x11, 0x00, 0x00, 0x09, 0x00};

	/* The last byte of each: the CRC7 and the end bit */
	zassert_equal((sdhc_rpi_pico_pio_crc7(cmd0, sizeof(cmd0)) << 1) | 1, 0x95);
	zassert_equal((sdhc_rpi_pico_pio_crc7(cmd17, sizeof(cmd17)) << 1) | 1, 0x55);
	zassert_equal((sdhc_rpi_pico_pio_crc7(cmd8, sizeof(cmd8)) << 1) | 1, 0x87);
	zassert_equal((sdhc_rpi_pico_pio_crc7(r1, sizeof(r1)) << 1) | 1, 0x67);
}

ZTEST(sdhc_pio_bus, test_cmd_stream)
{
	/* One bit per nibble, the first in bits 31 to 28 of the first word */
	static const uint32_t cmd0[] = {
		0x0F000000U, 0x00000000U, 0x00000000U, 0x00000000U, 0x00000000U, 0xF00F0F0FU,
	};
	static const uint32_t cmd8[] = {
		0x0F00F000U, 0x00000000U, 0x00000000U, 0x0000000FU, 0xF0F0F0F0U, 0xF0000FFFU,
	};
	uint32_t words[SDHC_RPI_PICO_PIO_CMD_WORDS];
	uint8_t bits[48];

	sdhc_rpi_pico_pio_cmd_stream(SD_GO_IDLE_STATE, 0U, words);
	zassert_mem_equal(words, cmd0, sizeof(cmd0));
	sdhc_rpi_pico_pio_cmd_stream(SD_SEND_IF_COND, 0x1AAU, words);
	zassert_mem_equal(words, cmd8, sizeof(cmd8));

	/* What reaches CMD, bit 0 of each nibble, against the command's fields */
	for (int i = 0; i < 64; i++) {
		uint8_t opcode = (uint8_t)(prng() & 0x3FU);
		uint32_t arg = prng();
		size_t n = 0U;

		n = put_bits(bits, n, 0U, 1U);
		n = put_bits(bits, n, 1U, 1U);
		n = put_bits(bits, n, opcode, 6U);
		n = put_bits(bits, n, arg, 32U);
		n = put_bits(bits, n, ref_crc7(bits, n), 7U);
		n = put_bits(bits, n, 1U, 1U);

		sdhc_rpi_pico_pio_cmd_stream(opcode, arg, words);

		for (size_t b = 0U; b < n; b++) {
			uint32_t nibble = words[b / 8U] >> (28U - 4U * (b % 8U));

			zassert_equal(nibble & 1U, bits[b], "CMD%u, bit %u", opcode,
				      (unsigned int)b);
		}
	}
}

ZTEST(sdhc_pio_bus, test_rsp_words)
{
	zassert_equal(sdhc_rpi_pico_pio_rsp_words(SD_RSP_TYPE_NONE), 0);
	zassert_equal(sdhc_rpi_pico_pio_rsp_words(SD_RSP_TYPE_R1), 2);
	zassert_equal(sdhc_rpi_pico_pio_rsp_words(SD_RSP_TYPE_R1b), 2);
	zassert_equal(sdhc_rpi_pico_pio_rsp_words(SD_RSP_TYPE_R3), 2);
	zassert_equal(sdhc_rpi_pico_pio_rsp_words(SD_RSP_TYPE_R6), 2);
	zassert_equal(sdhc_rpi_pico_pio_rsp_words(SD_RSP_TYPE_R7), 2);
	zassert_equal(sdhc_rpi_pico_pio_rsp_words(SD_RSP_TYPE_R2), 5);

	/* The stack adds the SPI type in bits 7 to 4 */
	zassert_equal(sdhc_rpi_pico_pio_rsp_words(SD_RSP_TYPE_R1 | SD_SPI_RSP_TYPE_R1), 2);
	zassert_equal(sdhc_rpi_pico_pio_rsp_words(SD_RSP_TYPE_R2 | SD_SPI_RSP_TYPE_R2), 5);

	/* The SDIO responses */
	zassert_equal(sdhc_rpi_pico_pio_rsp_words(SD_RSP_TYPE_R4), -ENOTSUP);
	zassert_equal(sdhc_rpi_pico_pio_rsp_words(SD_RSP_TYPE_R5), -ENOTSUP);
	zassert_equal(sdhc_rpi_pico_pio_rsp_words(SD_RSP_TYPE_R5b), -ENOTSUP);
}

ZTEST(sdhc_pio_bus, test_rsp_example)
{
	/* CMD17's response on CMD, and the words the receiver makes of it */
	static const uint8_t wire[] = {0x11, 0x00, 0x00, 0x09, 0x00, 0x67};
	static const uint32_t rr[] = {0x22000012, 0x00CFFFFF};
	uint8_t fields[48];
	uint32_t words[2];
	uint32_t response[4];
	size_t n = 0U;

	for (size_t i = 0; i < sizeof(wire); i++) {
		n = put_bits(rsp_bits, n, wire[i], 8U);
	}

	/* The model builds the same response from its fields */
	zassert_equal(short_response(fields, SD_READ_SINGLE_BLOCK, 0x900U, false), n);
	zassert_mem_equal(fields, rsp_bits, n);

	receive(rsp_bits, n, words, ARRAY_SIZE(words));
	zassert_mem_equal(words, rr, sizeof(rr));

	zassert_ok(sdhc_rpi_pico_pio_rsp_decode(SD_READ_SINGLE_BLOCK, SD_RSP_TYPE_R1, words,
						response));
	zassert_equal(response[0], 0x00000900U);
	zassert_equal(response[1], 0U);
	zassert_equal(response[2], 0U);
	zassert_equal(response[3], 0U);

	/* No response type: nothing to decode */
	zassert_ok(
		sdhc_rpi_pico_pio_rsp_decode(SD_GO_IDLE_STATE, SD_RSP_TYPE_NONE, words, response));
	zassert_equal(response[0], 0U);
	zassert_equal(sdhc_rpi_pico_pio_rsp_decode(52, SD_RSP_TYPE_R5, words, response), -ENOTSUP);
}

ZTEST(sdhc_pio_bus, test_rsp_short)
{
	static const struct {
		uint32_t type;
		uint8_t index;
	} types[] = {
		{SD_RSP_TYPE_R1, SD_READ_SINGLE_BLOCK},
		{SD_RSP_TYPE_R1b, SD_STOP_TRANSMISSION},
		{SD_RSP_TYPE_R6, SD_SEND_RELATIVE_ADDR},
		{SD_RSP_TYPE_R7, SD_SEND_IF_COND},
	};
	uint32_t words[2];
	uint32_t response[4];

	for (size_t t = 0; t < ARRAY_SIZE(types); t++) {
		uint32_t content = prng();
		size_t n = short_response(rsp_bits, types[t].index, content, false);

		receive(rsp_bits, n, words, ARRAY_SIZE(words));
		zassert_ok(sdhc_rpi_pico_pio_rsp_decode(types[t].index, types[t].type, words,
							response));
		zassert_equal(response[0], content);
		zassert_equal(response[1] | response[2] | response[3], 0U);

		/* A response to another command */
		zassert_equal(sdhc_rpi_pico_pio_rsp_decode(types[t].index ^ 1U, types[t].type,
							   words, response),
			      -EIO);

		/* Every bit after the start bit is checked; a failed response is not written */
		for (size_t b = 1U; b < n; b++) {
			rsp_bits[b] ^= 1U;
			receive(rsp_bits, n, words, ARRAY_SIZE(words));
			memset(response, 0xA5, sizeof(response));

			zassert_equal(sdhc_rpi_pico_pio_rsp_decode(types[t].index, types[t].type,
								   words, response),
				      -EIO, "type %u, bit %u", types[t].type, (unsigned int)b);
			zassert_equal(response[0], 0xA5A5A5A5U);

			rsp_bits[b] ^= 1U;
		}

		/* The idle bits after the end bit are not part of the response */
		receive(rsp_bits, n, words, ARRAY_SIZE(words));
		words[1] &= ~BIT_MASK(17);
		zassert_ok(sdhc_rpi_pico_pio_rsp_decode(types[t].index, types[t].type, words,
							response));
	}
}

ZTEST(sdhc_pio_bus, test_rsp_r3)
{
	/* An OCR: powered up, high capacity, 2.7 V to 3.6 V */
	const uint32_t ocr = 0xC0FF8000U;
	size_t n = short_response(rsp_bits, 0x3FU, ocr, true);
	uint32_t words[2];
	uint32_t response[4];

	receive(rsp_bits, n, words, ARRAY_SIZE(words));
	zassert_ok(
		sdhc_rpi_pico_pio_rsp_decode(SD_APP_SEND_OP_COND, SD_RSP_TYPE_R3, words, response));
	zassert_equal(response[0], ocr);

	/* Only the transmission bit and the end bit are checked */
	for (size_t b = 1U; b < n; b++) {
		int expected = (b == 1U || b == n - 1U) ? -EIO : 0;

		rsp_bits[b] ^= 1U;
		receive(rsp_bits, n, words, ARRAY_SIZE(words));
		zassert_equal(sdhc_rpi_pico_pio_rsp_decode(SD_APP_SEND_OP_COND, SD_RSP_TYPE_R3,
							   words, response),
			      expected, "bit %u", (unsigned int)b);
		rsp_bits[b] ^= 1U;
	}
}

ZTEST(sdhc_pio_bus, test_rsp_r2)
{
	uint8_t reg[15];
	uint32_t words[5];
	uint32_t response[4];

	for (int i = 0; i < 4; i++) {
		size_t n;
		uint8_t last;

		fill_random(reg, sizeof(reg));
		n = long_response(rsp_bits, reg);
		last = (uint8_t)((ref_crc7(&rsp_bits[8], 120U) << 1) | 1U);

		receive(rsp_bits, n, words, ARRAY_SIZE(words));
		zassert_ok(sdhc_rpi_pico_pio_rsp_decode(SD_ALL_SEND_CID, SD_RSP_TYPE_R2, words,
							response));

		/* Register bits 127 to 96 first; the CRC7 and end bit at the bottom of the last */
		zassert_equal(response[3], sys_get_be32(&reg[0]));
		zassert_equal(response[2], sys_get_be32(&reg[4]));
		zassert_equal(response[1], sys_get_be32(&reg[8]));
		zassert_equal(response[0], ((uint32_t)reg[12] << 24) | ((uint32_t)reg[13] << 16) |
						   ((uint32_t)reg[14] << 8) | last);

		for (size_t b = 1U; b < n; b++) {
			rsp_bits[b] ^= 1U;
			receive(rsp_bits, n, words, ARRAY_SIZE(words));
			zassert_equal(sdhc_rpi_pico_pio_rsp_decode(SD_ALL_SEND_CID, SD_RSP_TYPE_R2,
								   words, response),
				      -EIO, "bit %u", (unsigned int)b);
			rsp_bits[b] ^= 1U;
		}
	}
}

ZTEST(sdhc_pio_bus, test_crc16_vectors)
{
	uint16_t crc[4];

	memset(data, 0xFF, SDHC_RPI_PICO_PIO_BLOCK_MAX);

	zassert_ok(sdhc_rpi_pico_pio_crc16(1U, data, SDHC_RPI_PICO_PIO_BLOCK_MAX, crc));
	zassert_equal(crc[0], 0x7FA1U);

	zassert_ok(sdhc_rpi_pico_pio_crc16(4U, data, SDHC_RPI_PICO_PIO_BLOCK_MAX, crc));
	for (int k = 0; k < 4; k++) {
		zassert_equal(crc[k], 0xEDA9U, "line %d", k);
	}
}

ZTEST(sdhc_pio_bus, test_crc16_lines)
{
	static const size_t lengths[] = {1, 2, 3, 4, 5, 7, 8, 13, 64, 100, 511, 512};
	uint16_t crc[4];

	for (size_t w = 0; w < ARRAY_SIZE(widths); w++) {
		for (size_t l = 0; l < ARRAY_SIZE(lengths); l++) {
			fill_random(data, lengths[l]);
			zassert_ok(sdhc_rpi_pico_pio_crc16(widths[w], data, lengths[l], crc));

			for (unsigned int k = 0U; k < widths[w]; k++) {
				size_t n =
					block_line_bits(widths[w], data, lengths[l], k, lines[0]);

				zassert_equal(crc[k], ref_crc16(lines[0], n),
					      "width %u, size %u, line %u", widths[w],
					      (unsigned int)lengths[l], k);
			}
		}
	}
}

ZTEST(sdhc_pio_bus, test_block_limits)
{
	uint16_t crc[4];
	uint32_t x;
	size_t len;

	zassert_equal(sdhc_rpi_pico_pio_crc16(1U, data, 0U, crc), -EINVAL);
	zassert_equal(sdhc_rpi_pico_pio_crc16(2U, data, 8U, crc), -EINVAL);
	zassert_equal(sdhc_rpi_pico_pio_crc16(4U, data, 513U, crc), -ENOTSUP);
	zassert_equal(sdhc_rpi_pico_pio_write_stream(1U, data, 0U, stream, &len, &x), -EINVAL);
	zassert_equal(sdhc_rpi_pico_pio_write_stream(8U, data, 8U, stream, &len, &x), -EINVAL);
	zassert_equal(sdhc_rpi_pico_pio_write_stream(4U, data, 513U, stream, &len, &x), -ENOTSUP);
	zassert_equal(sdhc_rpi_pico_pio_read_stream(0U, 8U, &len, &x), -EINVAL);
	zassert_equal(sdhc_rpi_pico_pio_read_stream(4U, 0U, &len, &x), -EINVAL);
	zassert_equal(sdhc_rpi_pico_pio_read_stream(4U, 513U, &len, &x), -ENOTSUP);
	zassert_equal(sdhc_rpi_pico_pio_read_data(3U, stream, 8U, back), -EINVAL);
	zassert_equal(sdhc_rpi_pico_pio_read_data(1U, stream, 513U, back), -ENOTSUP);
}

ZTEST(sdhc_pio_bus, test_write_stream)
{
	for (size_t w = 0; w < ARRAY_SIZE(widths); w++) {
		for (size_t s = 0; s < ARRAY_SIZE(sizes); s++) {
			uint8_t width = widths[w];
			size_t size = sizes[s];
			uint32_t x;
			size_t len;

			fill_random(data, size);
			zassert_ok(sdhc_rpi_pico_pio_write_stream(width, data, size, stream, &len,
								  &x));

			zassert_equal(len, (width == 4U) ? size + 11U : 4U * size + 11U);
			zassert_equal(x, (width == 4U) ? 2U * size + 20U : 8U * size + 20U);

			/* X + 1 nibbles go out: all of the stream but its last nibble */
			zassert_equal(x + 1U, 2U * len - 1U);

			/* Each line as the card sees it: 3 idle clocks, start, data, CRC16, end */
			for (unsigned int k = 0U; k < width; k++) {
				size_t n = put_bits(lines[k], 0U, 0xEU, 4U);
				size_t m = block_line_bits(width, data, size, k, &lines[k][n]);

				n = put_bits(lines[k], n + m, ref_crc16(&lines[k][n], m), 16U);
				n = put_bits(lines[k], n, 1U, 1U);
				zassert_equal(n, x + 1U);

				for (size_t i = 0; i < n; i++) {
					zassert_equal(stream_level(stream, i, k), lines[k][i],
						      "width %u, size %u, line %u, clock %u", width,
						      (unsigned int)size, k, (unsigned int)i);
				}
			}
		}
	}
}

ZTEST(sdhc_pio_bus, test_read_stream)
{
	for (size_t w = 0; w < ARRAY_SIZE(widths); w++) {
		for (size_t s = 0; s < ARRAY_SIZE(sizes); s++) {
			uint8_t width = widths[w];
			size_t size = sizes[s];
			/* Every bit of a small stream, a sample of a large one */
			size_t step = (size > 64U) ? 7U : 1U;
			uint32_t x;
			size_t len;

			zassert_ok(sdhc_rpi_pico_pio_read_stream(width, size, &len, &x));
			zassert_equal(len, (width == 4U) ? size + 8U : 4U * size + 8U);
			zassert_equal(x, (width == 4U) ? 2U * size + 15U : 8U * size + 15U);

			fill_random(data, size);
			zassert_equal(card_read_stream(width, data, size, stream), x + 1U);

			memset(back, 0, size);
			zassert_ok(sdhc_rpi_pico_pio_read_data(width, stream, size, back));
			zassert_mem_equal(back, data, size);

			/*
			 * One bit changed on a line in use fails the CRC; with one line the
			 * levels of DAT1 to DAT3 do not count.
			 */
			for (size_t b = 0; b < 8U * len; b++) {
				bool crc_bits = b >= 8U * (len - 8U);
				unsigned int line = (unsigned int)(b % 4U);
				int ret;

				if (b % step != 0U && !crc_bits) {
					continue;
				}

				stream[b / 8U] ^= (uint8_t)BIT(b % 8U);
				ret = sdhc_rpi_pico_pio_read_data(width, stream, size, back);
				stream[b / 8U] ^= (uint8_t)BIT(b % 8U);

				zassert_equal(ret, (line < width) ? -EIO : 0,
					      "width %u, size %u, bit %u", width,
					      (unsigned int)size, (unsigned int)b);
			}
		}
	}
}

ZTEST(sdhc_pio_bus, test_crc_token)
{
	for (unsigned int status = 0U; status < 8U; status++) {
		for (unsigned int others = 0U; others <= 1U; others++) {
			uint8_t nibble[4];

			/* DAT0: three status bits and the end bit; DAT1 to DAT3 high or low */
			for (unsigned int i = 0U; i < 3U; i++) {
				nibble[i] = (uint8_t)((status >> (2U - i)) & 1U);
			}
			nibble[3] = 1U;

			for (unsigned int i = 0U; i < 4U; i++) {
				nibble[i] |= (others != 0U) ? 0x0EU : 0x00U;
			}

			uint8_t first = (uint8_t)((nibble[0] << 4) | nibble[1]);
			uint8_t second = (uint8_t)((nibble[2] << 4) | nibble[3]);

			zassert_equal(sdhc_rpi_pico_pio_crc_token(first, second),
				      (status == 0x2U) ? 0 : -EIO, "status %u", status);
		}
	}
}

ZTEST(sdhc_pio_bus, test_status_errors)
{
	/*
	 * The error bits of the card status: AKE_SEQ_ERROR (3), WP_ERASE_SKIP (15),
	 * CSD_OVERWRITE (16), ERROR (19), CC_ERROR (20), CARD_ECC_FAILED (21),
	 * LOCK_UNLOCK_FAILED (24), WP_VIOLATION (26), ERASE_PARAM (27), ERASE_SEQ_ERROR (28),
	 * BLOCK_LEN_ERROR (29), ADDRESS_ERROR (30) and OUT_OF_RANGE (31). ILLEGAL_COMMAND (22) and
	 * COM_CRC_ERROR (23) are left out.
	 */
	const uint32_t errors = 0xFD398008U;

	for (unsigned int b = 0U; b < 32U; b++) {
		zassert_equal(sdhc_rpi_pico_pio_status_errors(BIT(b), false), errors & BIT(b),
			      "bit %u", b);
		zassert_equal(sdhc_rpi_pico_pio_status_errors(BIT(b), true),
			      errors & BIT(b) & ~BIT(31), "bit %u", b);
	}

	zassert_equal(sdhc_rpi_pico_pio_status_errors(UINT32_MAX, false), errors);

	/* A card in transfer state, ready for data, after CMD55 */
	zassert_equal(sdhc_rpi_pico_pio_status_errors(0x00000920U, false), 0U);
}

ZTEST_SUITE(sdhc_pio_bus, NULL, NULL, NULL, NULL, NULL);
