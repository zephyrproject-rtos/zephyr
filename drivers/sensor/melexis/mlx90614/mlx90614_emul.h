/*
 * Copyright (c) 2026 Florian Schuele
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_DRIVERS_SENSOR_MELEXIS_MLX90614_MLX90614_EMUL_H_
#define ZEPHYR_DRIVERS_SENSOR_MELEXIS_MLX90614_MLX90614_EMUL_H_

#include <stdbool.h>
#include <stdint.h>

#include <zephyr/drivers/emul.h>

/* Set the content of a RAM cell (0x00..0x1f) */
void mlx90614_emul_set_ram(const struct emul *target, uint8_t addr, uint16_t val);

/* Make the emulator answer with a wrong PEC */
void mlx90614_emul_corrupt_pec(const struct emul *target, bool corrupt);

/* Bitwise CRC-8 (poly 0x07), independent of the one the driver uses */
uint8_t mlx90614_emul_pec(const uint8_t *buf, size_t len);

#endif /* ZEPHYR_DRIVERS_SENSOR_MELEXIS_MLX90614_MLX90614_EMUL_H_ */
