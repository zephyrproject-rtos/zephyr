/*
 * Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_DRIVERS_SENSOR_MEAS_MS5XXX_CRC4_MS5XXX_CRC4_H_
#define ZEPHYR_DRIVERS_SENSOR_MEAS_MS5XXX_CRC4_MS5XXX_CRC4_H_

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

/**
 * Validate PROM contents using CRC-4 (MS56xx application note AN520).
 */
bool ms5xxx_prom_crc4_valid(const uint16_t *prom, size_t word_count, size_t crc_word_idx,
			    size_t crc_offset);

#endif /* ZEPHYR_DRIVERS_SENSOR_MEAS_MS5XXX_CRC4_MS5XXX_CRC4_H_ */
