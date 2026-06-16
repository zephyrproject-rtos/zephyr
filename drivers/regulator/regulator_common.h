/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_DRIVERS_REGULATOR_REGULATOR_COMMON_H_
#define ZEPHYR_DRIVERS_REGULATOR_REGULATOR_COMMON_H_

#include <zephyr/drivers/regulator.h>

void regulator_lock(struct regulator_common_data *reg_data);

void regulator_unlock(struct regulator_common_data *reg_data);

#endif /* ZEPHYR_DRIVERS_REGULATOR_REGULATOR_COMMON_H_ */
