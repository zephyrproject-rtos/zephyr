/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_DRIVERS_REGULATOR_REGULATOR_COMMON_H_
#define ZEPHYR_DRIVERS_REGULATOR_REGULATOR_COMMON_H_

#include <zephyr/drivers/regulator.h>

#define IS_REGULATOR_OP_SUPPORTED(api, op) ((api)->op != NULL)

void regulator_lock(struct regulator_common_data *reg_data);

void regulator_unlock(struct regulator_common_data *reg_data);

void regulator_delay(uint32_t delay_us);

int regulator_check_voltage_constraint(const struct device *dev, int32_t min_uv, int32_t max_uv);

int regulator_check_mode_constraint(const struct device *dev, regulator_mode_t mode);

int regulator_check_current_limit_constraint(const struct device *dev, int32_t min_ua,
					     int32_t max_ua);

bool regulator_is_enabled_dev(const struct device *dev);

bool regulator_is_supported_voltage_dev(const struct device *dev, int32_t min_uv, int32_t max_uv);

#endif /* ZEPHYR_DRIVERS_REGULATOR_REGULATOR_COMMON_H_ */
