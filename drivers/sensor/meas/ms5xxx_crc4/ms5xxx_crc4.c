/*
 * Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "ms5xxx_crc4.h"

#define MS5XXX_CRC4_POLY         0x3000U
#define MS5XXX_CRC4_NIBBLE_SHIFT 12U
#define MS5XXX_CRC4_NIBBLE_MASK  0x000FU

/**
 * Validate PROM contents using CRC-4 (MS56xx application note AN520).
 *
 * The CRC nibble is stored in bits specified by `crc_word_idx` and `crc_offset`.
 * The algorithm processes all PROM words with the CRC byte zeroed out.
 */
bool ms5xxx_prom_crc4_valid(const uint16_t *prom, size_t word_count, size_t crc_word_idx,
			    size_t crc_offset)
{
	const uint8_t expected_crc =
		(uint8_t)((prom[crc_word_idx] >> crc_offset) & MS5XXX_CRC4_NIBBLE_MASK);
	const size_t crc_byte_idx = (crc_word_idx * 2) + ((crc_offset >= 8) ? 0 : 1);
	uint16_t n_rem = 0U;

	for (uint8_t cnt = 0U; cnt < (word_count * 2U); cnt++) {
		if (cnt == crc_byte_idx) {
			/* The byte with the CRC4 code is zeroed out */
			n_rem ^= 0;
		} else if ((cnt % 2U) == 1U) {
			n_rem ^= (uint16_t)(prom[cnt >> 1] & 0x00FFU);
		} else {
			n_rem ^= (uint16_t)(prom[cnt >> 1] >> 8);
		}

		for (uint8_t n_bit = 8U; n_bit > 0U; n_bit--) {
			if ((n_rem & 0x8000U) != 0U) {
				n_rem = (n_rem << 1) ^ MS5XXX_CRC4_POLY;
			} else {
				n_rem = n_rem << 1;
			}
		}
	}

	n_rem = (n_rem >> MS5XXX_CRC4_NIBBLE_SHIFT) & MS5XXX_CRC4_NIBBLE_MASK;

	return n_rem == expected_crc;
}
