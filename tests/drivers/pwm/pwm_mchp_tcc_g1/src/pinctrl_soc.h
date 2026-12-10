/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_TESTS_DRIVERS_PWM_PWM_MCHP_TCC_G1_SRC_PINCTRL_SOC_H_
#define ZEPHYR_TESTS_DRIVERS_PWM_PWM_MCHP_TCC_G1_SRC_PINCTRL_SOC_H_

#include <zephyr/types.h>

typedef uint32_t pinctrl_soc_pin_t;

#define Z_PINCTRL_STATE_PIN_INIT(node_id, prop, idx) 0,
#define Z_PINCTRL_STATE_PINS_INIT(node_id, prop)     {0}

#endif /* ZEPHYR_TESTS_DRIVERS_PWM_PWM_MCHP_TCC_G1_SRC_PINCTRL_SOC_H_ */
