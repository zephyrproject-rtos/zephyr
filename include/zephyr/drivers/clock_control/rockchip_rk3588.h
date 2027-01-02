/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 KylinSoft Corporation
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Clock control definitions for the Rockchip RK3588 CRU.
 * @ingroup clock_control_rk3588
 */

#ifndef ZEPHYR_INCLUDE_DRIVERS_CLOCK_CONTROL_ROCKCHIP_RK3588_H_
#define ZEPHYR_INCLUDE_DRIVERS_CLOCK_CONTROL_ROCKCHIP_RK3588_H_

#include <stdint.h>

/**
 * @defgroup clock_control_rk3588 Rockchip RK3588 CRU
 * @ingroup clock_control_interface_ext
 * @{
 */

/**
 * @brief Source selection passed to clock_control_configure().
 *
 * The clock whose source changes is the @p sys argument of
 * clock_control_configure(); @p parent_id is the source to select, one of the
 * parents of that clock: a clock identifier or an internal parent clock
 * identifier from <zephyr/dt-bindings/clock/rk3588-cru.h>.
 *
 * Example selecting the fractional divider as the source of UART2:
 * @code
 * const struct rk3588_cru_clk_sel sel = {
 *         .parent_id = CLK_UART2_FRAC,
 * };
 *
 * clock_control_configure(cru, (clock_control_subsys_t)(uintptr_t)CLK_UART2, &sel);
 * @endcode
 */
struct rk3588_cru_clk_sel {
	/** Source to select. */
	uint32_t parent_id;
};

/** @} */

#endif /* ZEPHYR_INCLUDE_DRIVERS_CLOCK_CONTROL_ROCKCHIP_RK3588_H_ */
