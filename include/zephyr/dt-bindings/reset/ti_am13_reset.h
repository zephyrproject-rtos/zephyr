/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Texas Instruments Incorporated
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Reset IDs of the TI AM13E SYSCTL reset controller
 * @ingroup reset_controller_ti_am13
 */

#ifndef ZEPHYR_INCLUDE_DT_BINDINGS_RESET_TI_AM13_RESET_H_
#define ZEPHYR_INCLUDE_DT_BINDINGS_RESET_TI_AM13_RESET_H_

/**
 * @defgroup reset_controller_ti_am13 TI AM13E SYSCTL reset controller helpers
 * @ingroup reset_controller_interface
 *
 * @brief Macros for encoding @dtcompatible{ti,am13-sysctl-reset} reset cells.
 *
 * A reset cell selects a RESETASSERT bit in one of the SYSCTL RSTCTL_ASSERT_MCPERIPH or
 * RSTCTL_ASSERT_SYSPERIPH registers. Writing the bit resets the peripheral and sets its
 * sticky bit in the matching STAT_MCPERIPH or STAT_SYSPERIPH register.
 * @{
 */

/** Number of reset IDs per RSTCTL_ASSERT register */
#define AM13_RESET_BANK_SIZE 32

/** First reset ID of RSTCTL_ASSERT_MCPERIPH (EQEP, ECAP, PWM, CMPSS, XBAR) */
#define AM13_RESET_MCPERIPH  (0 * AM13_RESET_BANK_SIZE)
/** First reset ID of RSTCTL_ASSERT_SYSPERIPH (TINIE, PGA, EPI) */
#define AM13_RESET_SYSPERIPH (1 * AM13_RESET_BANK_SIZE)

/**
 * @brief Encode a reset cell value for the @dtcompatible{ti,am13-sysctl-reset} binding.
 *
 * @param bank First reset ID of the register, @c AM13_RESET_MCPERIPH or
 *             @c AM13_RESET_SYSPERIPH.
 * @param bit Position of the peripheral's RESETASSERT bit in that register.
 */
#define AM13_RESET(bank, bit) ((bank) + (bit))

/** @} */

#endif /* ZEPHYR_INCLUDE_DT_BINDINGS_RESET_TI_AM13_RESET_H_ */
