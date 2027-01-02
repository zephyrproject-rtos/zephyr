/*
 * Copyright (c) 2017 RnDity Sp. z o.o.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file SoC definitions for Puya PY32F0 processors.
 */

#ifndef ZEPHYR_SOC_PUYA_PY32F0X_SOC_H_
#define ZEPHYR_SOC_PUYA_PY32F0X_SOC_H_

#ifndef _ASMLANGUAGE

#if defined(CONFIG_SOC_PY32F003X6)
#define PY32F003x6
#elif defined(CONFIG_SOC_PY32F030X4)
#define PY32F030x4
#elif defined(CONFIG_SOC_PY32F030X6)
#define PY32F030x6
#elif defined(CONFIG_SOC_PY32F030X8)
#define PY32F030x8
#endif

#include <py32f0xx.h>

#endif /* !_ASMLANGUAGE */

#endif /* ZEPHYR_SOC_PUYA_PY32F0X_SOC_H_ */
