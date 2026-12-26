/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The Wi-Fi Host Driver includes the CMSIS header of this name, but only for
 * the macro below. CMSIS is for Arm, so other architectures use this file.
 */

#ifndef ZEPHYR_MODULES_HAL_INFINEON_WHD_EXPANSION_COMPAT_CMSIS_COMPILER_H_
#define ZEPHYR_MODULES_HAL_INFINEON_WHD_EXPANSION_COMPAT_CMSIS_COMPILER_H_

#include <zephyr/toolchain.h>

#define __ALIGNED(x) __aligned(x)

#endif /* ZEPHYR_MODULES_HAL_INFINEON_WHD_EXPANSION_COMPAT_CMSIS_COMPILER_H_ */
