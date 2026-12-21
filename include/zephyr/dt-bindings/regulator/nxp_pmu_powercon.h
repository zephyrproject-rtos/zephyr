/*
 * SPDX-FileCopyrightText: Copyright 2026 NXP
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @ingroup devicetree-regulator
 * @brief NXP PMU and POWERCON regulator operating modes.
 *
 * Use these values for an output's regulator-initial-mode and regulator-allowed-modes
 * properties or for regulator-mode in a low-power profile.
 */

#ifndef ZEPHYR_INCLUDE_DT_BINDINGS_REGULATOR_NXP_PMU_POWERCON_H_
#define ZEPHYR_INCLUDE_DT_BINDINGS_REGULATOR_NXP_PMU_POWERCON_H_

#define NXP_PMU_POWERCON_DCDC_MODE_PFM 0 /**< Pulse-frequency modulation. */
#define NXP_PMU_POWERCON_DCDC_MODE_PWM 2 /**< Pulse-width modulation. */

#define NXP_PMU_POWERCON_LDO_MODE_HP 1 /**< High-performance mode. */
#define NXP_PMU_POWERCON_LDO_MODE_LP 2 /**< Low-power mode. */

#endif /* ZEPHYR_INCLUDE_DT_BINDINGS_REGULATOR_NXP_PMU_POWERCON_H_ */
