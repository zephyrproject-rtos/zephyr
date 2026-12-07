/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Texas Instruments Incorporated
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Power domain IDs of the TI AM13E SYSCTL
 * @ingroup ti_am13_power_domains
 */

#ifndef ZEPHYR_INCLUDE_DT_BINDINGS_POWER_TI_AM13_POWER_H_
#define ZEPHYR_INCLUDE_DT_BINDINGS_POWER_TI_AM13_POWER_H_

/**
 * @defgroup ti_am13_power_domains TI AM13E SYSCTL Power Domains
 * @brief Power domain IDs for the reg property of @dtcompatible{ti,am13-sysctl-power-domain}
 * nodes.
 * @ingroup devicetree
 *
 * IDs 0..31 are the bits of PWREN_MCPERIPH, IDs 32..63 the bits of PWREN_SYSPERIPH.
 * @{
 */

/** First ID of the PWREN_SYSPERIPH bank */
#define AM13_PD_SYSPERIPH_BASE 32

/** @name PWREN_MCPERIPH power domains */
/** @{ */
/** EQEP0 power domain */
#define AM13_PD_EQEP0  0
/** EQEP1 power domain */
#define AM13_PD_EQEP1  1
/** EQEP2 power domain */
#define AM13_PD_EQEP2  2
/** ECAP0 power domain */
#define AM13_PD_ECAP0  3
/** ECAP1 power domain */
#define AM13_PD_ECAP1  4
/** PWM0 power domain */
#define AM13_PD_PWM0   5
/** PWM1 power domain */
#define AM13_PD_PWM1   6
/** PWM2 power domain */
#define AM13_PD_PWM2   7
/** PWM3 power domain */
#define AM13_PD_PWM3   8
/** PWM4 power domain */
#define AM13_PD_PWM4   9
/** CMPSS0 power domain */
#define AM13_PD_CMPSS0 10
/** CMPSS1 power domain */
#define AM13_PD_CMPSS1 11
/** CMPSS2 power domain */
#define AM13_PD_CMPSS2 12
/** CMPSS3 power domain */
#define AM13_PD_CMPSS3 13
/** XBAR power domain */
#define AM13_PD_XBAR   14
/** @} */

/** @name PWREN_SYSPERIPH power domains */
/** @{ */
/** TINIE power domain */
#define AM13_PD_TINIE (AM13_PD_SYSPERIPH_BASE + 0)
/** PGA0 power domain */
#define AM13_PD_PGA0  (AM13_PD_SYSPERIPH_BASE + 1)
/** PGA1 power domain */
#define AM13_PD_PGA1  (AM13_PD_SYSPERIPH_BASE + 2)
/** PGA2 power domain */
#define AM13_PD_PGA2  (AM13_PD_SYSPERIPH_BASE + 3)
/** EPI power domain */
#define AM13_PD_EPI   (AM13_PD_SYSPERIPH_BASE + 4)
/** @} */

/** @} */

#endif /* ZEPHYR_INCLUDE_DT_BINDINGS_POWER_TI_AM13_POWER_H_ */
