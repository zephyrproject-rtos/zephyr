/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ADXL345_EMUL_H_
#define ADXL345_EMUL_H_

#include <stdbool.h>

#include <zephyr/drivers/emul.h>

/* Return every register to its power-on value, which leaves the sensor in standby */
void adxl345_emul_power_on_reset(const struct emul *target);

/* Make reads of the status register (INT_SOURCE) fail with -EIO */
void adxl345_emul_set_status_error(const struct emul *target, bool error);

#endif /* ADXL345_EMUL_H_ */
