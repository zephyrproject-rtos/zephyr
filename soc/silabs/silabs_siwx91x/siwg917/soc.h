/*
 * Copyright (c) 2024 Silicon Laboratories Inc.
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef SIWG917_SOC_H
#define SIWG917_SOC_H

/* Device selection required by si91x_device.h. Must match sl_wiseconnect_config.h. */
#define SLI_SI917                       1
#define SLI_SI917B0                     1
#define SLI_SI91X_MCU_COMMON_FLASH_MODE 1

#include <si91x_device.h>

#define SYSRTC_IRQHandler IRQ022_Handler

#endif
