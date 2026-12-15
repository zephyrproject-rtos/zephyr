/*
 * Copyright 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_SOC_NXP_MCX_MCXA_FLASH_CLOCK_SETUP_H_
#define ZEPHYR_SOC_NXP_MCX_MCXA_FLASH_CLOCK_SETUP_H_

#include <fsl_clock.h>

void flexspi_select_clock(clock_attach_id_t source);

#endif /* ZEPHYR_SOC_NXP_MCX_MCXA_FLASH_CLOCK_SETUP_H_ */
