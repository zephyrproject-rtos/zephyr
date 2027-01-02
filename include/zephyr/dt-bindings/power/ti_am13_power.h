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
 * @defgroup ti_am13_power_domains TI AM13E SYSCTL power domain
 * @ingroup devicetree
 *
 * @brief Macros for encoding the reg property of @dtcompatible{ti,am13-sysctl-power-domain}
 * nodes.
 *
 * A power domain ID selects a power enable bit in one of the SYSCTL PWREN_MCPERIPH or
 * PWREN_SYSPERIPH registers.
 * @{
 */

/** Number of power domain IDs per PWREN register */
#define AM13_PD_BANK_SIZE 32

/** First power domain ID of PWREN_MCPERIPH (EQEP, ECAP, PWM, CMPSS, XBAR) */
#define AM13_PD_MCPERIPH  (0 * AM13_PD_BANK_SIZE)
/** First power domain ID of PWREN_SYSPERIPH (TINIE, PGA, EPI) */
#define AM13_PD_SYSPERIPH (1 * AM13_PD_BANK_SIZE)

/**
 * @brief Encode a power domain ID for the @dtcompatible{ti,am13-sysctl-power-domain} binding.
 *
 * @param bank First power domain ID of the register, @c AM13_PD_MCPERIPH or
 *             @c AM13_PD_SYSPERIPH.
 * @param bit Position of the peripheral's power enable bit in that register.
 */
#define AM13_PD(bank, bit) ((bank) + (bit))

/** @} */

#endif /* ZEPHYR_INCLUDE_DT_BINDINGS_POWER_TI_AM13_POWER_H_ */
