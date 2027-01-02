/*
 * Copyright (c) 2016 Intel Corporation
 * Copyright 2024 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <NRF_GPIO.h>

#include "test_gpio.h"

/*
 * The nRF BabbleSim boards short-circuit SoC pins programmatically: connect
 * the pair in the GPIO HW model before the first suite runs.
 */
void gpio_basic_wiring_setup(void)
{
	static bool done;

	if (done) {
		return;
	}
	done = true;

	if (IS_ENABLED(CONFIG_BOARD_NRF5340BSIM_NRF5340_CPUAPP)) {
		/* The 5340/cpuapp GPIO 1 is the HW models GPIO port 3 */
		nrf_gpio_backend_register_short(3, PIN_OUT, 3, PIN_IN);
	} else {
		nrf_gpio_backend_register_short(1, PIN_OUT, 1, PIN_IN);
	}
}
