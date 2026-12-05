/*
 * Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* Radio HAL interface of the nRF5 implementation, without the SoC specific
 * register level definitions. Radio functions are not called by the test
 * cases.
 */
#include "hal/nrf5/radio/radio.h"

#define RADIO_TXP_DEFAULT            0
#define HAL_RADIO_TMR_START_DELAY_US 0U
