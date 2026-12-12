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
 * @p clock_id is the identifier passed as @p sys; @p parent_id is the source
 * to select, one of the parents of that clock.
 */
struct rk3588_cru_clk_sel {
	/** Clock whose source changes. */
	uint32_t clock_id;
	/** Source to select. */
	uint32_t parent_id;
};

/** @} */

#endif /* ZEPHYR_INCLUDE_DRIVERS_CLOCK_CONTROL_ROCKCHIP_RK3588_H_ */
