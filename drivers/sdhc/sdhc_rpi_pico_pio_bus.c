/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Anastasios Kaltakis
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <string.h>

#include <zephyr/drivers/sdhc.h>
#include <zephyr/sd/sd_spec.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/crc.h>
#include <zephyr/sys/util.h>

#include "sdhc_rpi_pico_pio_bus.h"

/* Bit 0 of each nibble of a word */
#define NIBBLE_BIT0 0x11111111U

/* Status of a CRC status token for an accepted block */
#define TOKEN_ACCEPTED 0x2U

/* Moves bit 4n of a word to bit n of a byte, n = 0 to 7, the other bits of the word ignored. */
static uint8_t gather_nibble_bits(uint32_t v)
{
	v &= NIBBLE_BIT0;
	v = (v | (v >> 3)) & 0x03030303U;
	v = (v | (v >> 6)) & 0x000F000FU;
	v = (v | (v >> 12)) & 0x000000FFU;

	return (uint8_t)v;
}

/* Moves bit n of a byte to bit 4n of a word: the inverse of gather_nibble_bits(). */
static uint32_t spread_nibble_bits(uint8_t b)
{
	uint32_t v = b;

	v = (v | (v << 12)) & 0x000F000FU;
	v = (v | (v << 6)) & 0x03030303U;
	v = (v | (v << 3)) & NIBBLE_BIT0;

	return v;
}

/* Feeds the top count bits of a byte to the data CRC16, most significant first. */
static uint16_t crc16_bits(uint16_t crc, uint8_t bits, unsigned int count)
{
	for (unsigned int i = 0U; i < count; i++) {
		bool in = (bits & BIT(7U - i)) != 0U;
		bool top = (crc & BIT(15)) != 0U;

		crc = (uint16_t)(crc << 1);
		if (in != top) {
			crc ^= CRC16_CCITT_POLY;
		}
	}

	return crc;
}

static int check_block(uint8_t width, size_t size)
{
	if ((width != 1U && width != 4U) || size == 0U) {
		return -EINVAL;
	}

	if (size > SDHC_RPI_PICO_PIO_BLOCK_MAX) {
		return -ENOTSUP;
	}

	return 0;
}

uint8_t sdhc_rpi_pico_pio_crc7(const uint8_t *buf, size_t len)
{
	/* crc7_be() leaves the CRC in bits 7 to 1 */
	return (uint8_t)(crc7_be(0U, buf, len) >> 1);
}

void sdhc_rpi_pico_pio_cmd_stream(uint8_t opcode, uint32_t arg,
				  uint32_t words[SDHC_RPI_PICO_PIO_CMD_WORDS])
{
	uint8_t cmd[SDHC_RPI_PICO_PIO_CMD_WORDS];

	/* Start bit 0 and transmission bit 1 above the index */
	cmd[0] = (uint8_t)(BIT(6) | (opcode & 0x3FU));
	sys_put_be32(arg, &cmd[1]);
	cmd[5] = (uint8_t)((sdhc_rpi_pico_pio_crc7(cmd, 5U) << 1) | 1U);

	/* One byte of the command per word, one bit per nibble */
	for (size_t i = 0U; i < ARRAY_SIZE(cmd); i++) {
		words[i] = spread_nibble_bits(cmd[i]) * 0xFU;
	}
}

int sdhc_rpi_pico_pio_rsp_words(uint32_t rsp_type)
{
	switch (rsp_type & SDHC_NATIVE_RESPONSE_MASK) {
	case SD_RSP_TYPE_NONE:
		return 0;
	case SD_RSP_TYPE_R1:
	case SD_RSP_TYPE_R1b:
	case SD_RSP_TYPE_R3:
	case SD_RSP_TYPE_R6:
	case SD_RSP_TYPE_R7:
		return SDHC_RPI_PICO_PIO_RSP_WORDS_SHORT;
	case SD_RSP_TYPE_R2:
		return SDHC_RPI_PICO_PIO_RSP_WORDS_LONG;
	default:
		return -ENOTSUP;
	}
}

static int decode_short(uint8_t opcode, bool checked, const uint32_t *words, uint32_t response[4])
{
	/* Word 0 holds the transmission bit in bit 31, then the index */
	uint32_t index = (words[0] >> 25) & 0x3FU;
	uint32_t content = (words[0] << 7) | (words[1] >> 25);
	uint8_t tail = (uint8_t)(words[1] >> 17);
	uint8_t head[5];

	if ((words[0] & BIT(31)) != 0U || (tail & BIT(0)) == 0U) {
		return -EIO;
	}

	if (checked) {
		/* The CRC7 covers the start bit, which is 0, up to the end of the content */
		head[0] = (uint8_t)(words[0] >> 25);
		sys_put_be32(content, &head[1]);

		if (index != opcode || sdhc_rpi_pico_pio_crc7(head, sizeof(head)) != (tail >> 1)) {
			return -EIO;
		}
	}

	response[0] = content;
	response[1] = 0U;
	response[2] = 0U;
	response[3] = 0U;

	return 0;
}

static int decode_long(const uint32_t *words, uint32_t response[4])
{
	uint32_t reg[4];
	uint8_t raw[16];

	/* Transmission bit 0, then six reserved bits that read as ones */
	if ((words[0] >> 25) != 0x3FU) {
		return -EIO;
	}

	/* The register starts at bit 24 of word 0: reg[3] gets register bits 127 to 96 */
	for (size_t j = 0U; j < ARRAY_SIZE(reg); j++) {
		reg[3U - j] = (words[j] << 7) | (words[j + 1U] >> 25);
		sys_put_be32(reg[3U - j], &raw[4U * j]);
	}

	/* The register's CRC7 covers its bits 127 to 8 */
	if ((raw[15] & BIT(0)) == 0U ||
	    sdhc_rpi_pico_pio_crc7(raw, sizeof(raw) - 1U) != (raw[15] >> 1)) {
		return -EIO;
	}

	memcpy(response, reg, sizeof(reg));

	return 0;
}

int sdhc_rpi_pico_pio_rsp_decode(uint8_t opcode, uint32_t rsp_type, const uint32_t *words,
				 uint32_t response[4])
{
	switch (rsp_type & SDHC_NATIVE_RESPONSE_MASK) {
	case SD_RSP_TYPE_NONE:
		response[0] = 0U;
		response[1] = 0U;
		response[2] = 0U;
		response[3] = 0U;
		return 0;
	case SD_RSP_TYPE_R1:
	case SD_RSP_TYPE_R1b:
	case SD_RSP_TYPE_R6:
	case SD_RSP_TYPE_R7:
		return decode_short(opcode, true, words, response);
	case SD_RSP_TYPE_R3:
		/* The index and CRC fields of an R3 are all ones */
		return decode_short(opcode, false, words, response);
	case SD_RSP_TYPE_R2:
		return decode_long(words, response);
	default:
		return -ENOTSUP;
	}
}

int sdhc_rpi_pico_pio_crc16(uint8_t width, const uint8_t *data, size_t size, uint16_t crc[4])
{
	/* Line bytes packed per pass: 16 per line covers 64 data bytes */
	uint8_t lines[4][16];
	size_t groups = size / 4U;
	size_t rest = size % 4U;
	size_t done = 0U;
	int ret;

	ret = check_block(width, size);
	if (ret < 0) {
		return ret;
	}

	if (width == 1U) {
		crc[0] = crc16_itu_t(0U, data, size);
		return 0;
	}

	for (size_t k = 0U; k < 4U; k++) {
		crc[k] = 0U;
	}

	/*
	 * Four data bytes are eight clocks, so they give each line one byte: DATk carries
	 * bit k of every nibble.
	 */
	while (done < groups) {
		size_t n = MIN(groups - done, ARRAY_SIZE(lines[0]));

		for (size_t i = 0U; i < n; i++) {
			uint32_t w = sys_get_be32(&data[4U * (done + i)]);

			for (size_t k = 0U; k < 4U; k++) {
				lines[k][i] = gather_nibble_bits(w >> k);
			}
		}

		for (size_t k = 0U; k < 4U; k++) {
			crc[k] = crc16_itu_t(crc[k], lines[k], n);
		}

		done += n;
	}

	/* A size that is not a multiple of four leaves two bits per byte on each line */
	if (rest != 0U) {
		uint8_t tail[4] = {0};
		uint32_t w;

		memcpy(tail, &data[size - rest], rest);
		w = sys_get_be32(tail);

		for (size_t k = 0U; k < 4U; k++) {
			crc[k] = crc16_bits(crc[k], gather_nibble_bits(w >> k), 2U * rest);
		}
	}

	return 0;
}

int sdhc_rpi_pico_pio_write_stream(uint8_t width, const uint8_t *data, size_t size, uint8_t *stream,
				   size_t *len, uint32_t *x)
{
	uint8_t *p = stream;
	uint16_t crc[4];
	int ret;

	ret = sdhc_rpi_pico_pio_crc16(width, data, size, crc);
	if (ret < 0) {
		return ret;
	}

	/*
	 * Three idle-high clocks: the card needs two after the end of busy, not counting the clock
	 * on which the busy wait sees it; with the start bit they keep the data bytes aligned.
	 */
	*p++ = 0xFFU;
	*p++ = 0xF0U;

	if (width == 4U) {
		uint32_t hi = 0U;
		uint32_t lo = 0U;

		memcpy(p, data, size);
		p += size;

		/* Clock i carries bit 15 - i of each line's CRC */
		for (size_t k = 0U; k < 4U; k++) {
			hi |= spread_nibble_bits((uint8_t)(crc[k] >> 8)) << k;
			lo |= spread_nibble_bits((uint8_t)crc[k]) << k;
		}

		sys_put_be32(hi, p);
		sys_put_be32(lo, p + 4);
		p += 8;
	} else {
		/* One bit per nibble; it fills the nibble, and only bit 0 reaches DAT0 */
		for (size_t i = 0U; i < size; i++) {
			sys_put_be32(spread_nibble_bits(data[i]) * 0xFU, p);
			p += 4;
		}

		sys_put_be32(spread_nibble_bits((uint8_t)(crc[0] >> 8)) * 0xFU, p);
		sys_put_be32(spread_nibble_bits((uint8_t)crc[0]) * 0xFU, p + 4);
		p += 8;
	}

	/* The end bit; the byte's second nibble is never sent */
	*p++ = 0xFFU;

	*len = (size_t)(p - stream);
	*x = (uint32_t)(2U * *len - 2U);

	return 0;
}

int sdhc_rpi_pico_pio_read_stream(uint8_t width, size_t size, size_t *len, uint32_t *x)
{
	int ret;

	ret = check_block(width, size);
	if (ret < 0) {
		return ret;
	}

	/* The data, then 16 CRC clocks of one nibble each */
	*len = ((width == 4U) ? size : 4U * size) + 8U;
	*x = (uint32_t)(2U * *len - 1U);

	return 0;
}

int sdhc_rpi_pico_pio_read_data(uint8_t width, const uint8_t *stream, size_t size, uint8_t *data)
{
	const uint8_t *p;
	uint16_t crc[4];
	int ret;

	ret = check_block(width, size);
	if (ret < 0) {
		return ret;
	}

	if (width == 4U) {
		memcpy(data, stream, size);
		p = stream + size;
	} else {
		/* DAT0 is bit 0 of each nibble; the other lines only float high */
		for (size_t i = 0U; i < size; i++) {
			data[i] = gather_nibble_bits(sys_get_be32(&stream[4U * i]));
		}
		p = stream + 4U * size;
	}

	(void)sdhc_rpi_pico_pio_crc16(width, data, size, crc);

	/* The 16 CRC clocks: line k's CRC is bit k of each nibble, first bit 15 */
	for (size_t k = 0U; k < width; k++) {
		uint16_t rx = (uint16_t)((gather_nibble_bits(sys_get_be32(p) >> k) << 8) |
					 gather_nibble_bits(sys_get_be32(p + 4) >> k));

		if (rx != crc[k]) {
			return -EIO;
		}
	}

	return 0;
}

int sdhc_rpi_pico_pio_crc_token(uint8_t first, uint8_t second)
{
	/* Each byte holds two samples, the first in the high nibble; DAT0 is bit 0 */
	uint32_t status =
		((first & BIT(4)) >> 2) | ((first & BIT(0)) << 1) | ((second & BIT(4)) >> 4);

	return (status == TOKEN_ACCEPTED) ? 0 : -EIO;
}

uint32_t sdhc_rpi_pico_pio_status_errors(uint32_t status, bool ignore_out_of_range)
{
	/* ILLEGAL_COMMAND and COM_CRC_ERROR report the previous command, not this one */
	uint32_t mask = (uint32_t)SD_R1_ERR_FLAGS & ~(uint32_t)(SD_R1_ILLEGAL_CMD | SD_R1_CRC_ERR);

	if (ignore_out_of_range) {
		mask &= ~(uint32_t)SD_R1_OUT_OF_RANGE;
	}

	return status & mask;
}
