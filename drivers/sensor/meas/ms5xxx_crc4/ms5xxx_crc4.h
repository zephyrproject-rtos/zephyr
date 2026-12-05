/*
 * Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef __SENSOR_MS5XXX_CRC4_H__
#define __SENSOR_MS5XXX_CRC4_H__

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

/**
 * Validate PROM contents using CRC-4 (MS56xx application note AN520).
 */
bool ms5xxx_prom_crc4_valid(const uint16_t *prom, size_t word_count, size_t crc_word_idx,
			    size_t crc_offset);

#endif /* __SENSOR_MS5XXX_CRC4_H__ */
