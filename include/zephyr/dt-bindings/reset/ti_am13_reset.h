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
 * @brief Reset IDs for the @dtcompatible{ti,am13-sysctl-reset} specifier cell.
 * @ingroup reset_controller_interface
 *
 * IDs 0..31 are the bits of the *_MCPERIPH registers, IDs 32..63 the bits of the
 * *_SYSPERIPH registers.
 * @{
 */

/** First ID of the SYSPERIPH bank */
#define AM13_RESET_SYSPERIPH_BASE 32

/** @name MCPERIPH peripheral resets */
/** @{ */
/** EQEP0 reset */
#define AM13_RESET_EQEP0  0
/** EQEP1 reset */
#define AM13_RESET_EQEP1  1
/** EQEP2 reset */
#define AM13_RESET_EQEP2  2
/** ECAP0 reset */
#define AM13_RESET_ECAP0  3
/** ECAP1 reset */
#define AM13_RESET_ECAP1  4
/** PWM0 reset */
#define AM13_RESET_PWM0   5
/** PWM1 reset */
#define AM13_RESET_PWM1   6
/** PWM2 reset */
#define AM13_RESET_PWM2   7
/** PWM3 reset */
#define AM13_RESET_PWM3   8
/** PWM4 reset */
#define AM13_RESET_PWM4   9
/** CMPSS0 reset */
#define AM13_RESET_CMPSS0 10
/** CMPSS1 reset */
#define AM13_RESET_CMPSS1 11
/** CMPSS2 reset */
#define AM13_RESET_CMPSS2 12
/** CMPSS3 reset */
#define AM13_RESET_CMPSS3 13
/** XBAR reset */
#define AM13_RESET_XBAR   14
/** @} */

/** @name SYSPERIPH peripheral resets */
/** @{ */
/** TINIE reset */
#define AM13_RESET_TINIE (AM13_RESET_SYSPERIPH_BASE + 0)
/** PGA0 reset */
#define AM13_RESET_PGA0  (AM13_RESET_SYSPERIPH_BASE + 1)
/** PGA1 reset */
#define AM13_RESET_PGA1  (AM13_RESET_SYSPERIPH_BASE + 2)
/** PGA2 reset */
#define AM13_RESET_PGA2  (AM13_RESET_SYSPERIPH_BASE + 3)
/** EPI reset */
#define AM13_RESET_EPI   (AM13_RESET_SYSPERIPH_BASE + 4)
/** @} */

/** @} */

#endif /* ZEPHYR_INCLUDE_DT_BINDINGS_RESET_TI_AM13_RESET_H_ */
