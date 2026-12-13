/*
 * Copyright (c) 2024, Texas Instruments Incorporated
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_MODULES_HAL_TI_SIMPLELINK_LPF3_DPL_DPL_H_
#define ZEPHYR_MODULES_HAL_TI_SIMPLELINK_LPF3_DPL_DPL_H_

#include <errno.h>

#include <zephyr/sys/clock.h>

#define MEM_ALIGN (sizeof(uint32_t))

/* ClockP tick period in microseconds */
#define ClockP_TICK_PERIOD (USEC_PER_SEC / CONFIG_SYS_CLOCK_TICKS_PER_SEC)

#endif /* ZEPHYR_MODULES_HAL_TI_SIMPLELINK_LPF3_DPL_DPL_H_ */
