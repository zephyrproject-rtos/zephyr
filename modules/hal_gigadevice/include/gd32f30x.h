/*
 * Copyright (c) 2026 Zhanfei Wang <hkdwzfy@gmail.com>
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_MODULES_HAL_GIGADEVICE_GD32F30X_H_
#define ZEPHYR_MODULES_HAL_GIGADEVICE_GD32F30X_H_

/*
 * The GD32F30x HAL public headers require a device density macro. Map the
 * Zephyr SoC selection here, before the real HAL header is included. This
 * wrapper is added ahead of the HAL include directories, so #include_next
 * resolves to the gd32f30x.h shipped by hal_gigadevice.
 */
#if !defined(GD32F30X_HD) && !defined(GD32F30X_XD) && !defined(GD32F30X_CL)
#if defined(CONFIG_SOC_GD32F303_HD)
#define GD32F30X_HD
#elif defined(CONFIG_SOC_GD32F303_XD)
#define GD32F30X_XD
#elif defined(CONFIG_SOC_GD32F303_CL)
#define GD32F30X_CL
#endif
#endif

#include_next <gd32f30x.h>

#endif /* ZEPHYR_MODULES_HAL_GIGADEVICE_GD32F30X_H_ */
