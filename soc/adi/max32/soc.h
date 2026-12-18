/*
 * Copyright (c) 2023-2024 Analog Devices, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file SoC configuration macros for the MAX32xxx family processors.
 *
 */

#ifndef _MAX32_SOC_H_
#define _MAX32_SOC_H_

#include <wrap_max32xxx.h>

#ifndef _ASMLANGUAGE

/**
 * @brief Apply the SoC boot-time configuration.
 *
 * Runs the HAL system initialization, then disables the instruction cache
 * when CONFIG_ICACHE is not set.
 */
void max32_soc_system_init(void);

#endif /* !_ASMLANGUAGE */

#endif /* _MAX32_SOC_H_ */
