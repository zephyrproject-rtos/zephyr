/*
 * Copyright (c) 2026 GigaDevice Semiconductor Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_MODULES_HAL_GIGADEVICE_GD32_HAL_DEVICE_H_
#define ZEPHYR_MODULES_HAL_GIGADEVICE_GD32_HAL_DEVICE_H_

/*
 * Map Zephyr SoC Kconfig symbols to the device selection macros
 * expected by GigaDevice firmware library headers.
 */

#ifdef CONFIG_SOC_GD32H759
#ifndef GD32H73X_75X
#define GD32H73X_75X 1
#endif
#endif

#ifdef CONFIG_SOC_GD32H75E
#ifndef GD32H75E
#define GD32H75E 1
#endif
#endif

#ifdef CONFIG_SOC_GD32F303_HD
#ifndef GD32F30X_HD
#define GD32F30X_HD 1
#endif
#endif

#ifdef CONFIG_SOC_GD32F303_XD
#ifndef GD32F30X_XD
#define GD32F30X_XD 1
#endif
#endif

#endif /* ZEPHYR_MODULES_HAL_GIGADEVICE_GD32_HAL_DEVICE_H_ */
