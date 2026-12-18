/*
 * Copyright (c) 2025 Texas Instruments
 * Copyright (c) 2025 Linumiz GmbH
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef _MSPM0_SOC_H
#define _MSPM0_SOC_H

#ifdef CONFIG_HAS_MSPM0_SDK
#include <ti/devices/msp/msp.h>
#include <ti/driverlib/m0p/dl_core.h>
#endif

#include <cmsis_core_m_defaults.h>

#include "soc_peripheral_delay.h"

#if defined(CONFIG_SOC_SERIES_MSPM33C)
#include "ti_gsc/soc_gsc.h"
#endif

#endif /* _MSPM0_SOC_H */
