/*
 * SPDX-FileCopyrightText: 2026 Texas Instruments Incorporated
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_INCLUDE_DT_BINDINGS_CLOCK_MONITOR_MSPM0_FCC_H_
#define ZEPHYR_INCLUDE_DT_BINDINGS_CLOCK_MONITOR_MSPM0_FCC_H_

/**
 * @file
 * @brief Source cookies for the TI MSPM0 Frequency Clock Counter (FCC).
 *
 * Target cookies equal the SYSCTL.GENCLKCFG.FCCSELCLK field value. Which
 * targets exist depends on the device.
 */

/** clock_monitor_set_source() sentinel: leave that axis unchanged. */
#define MSPM0_FCC_SOURCE_UNCHANGED 0xFFFFFFFFU

/** Reference (trigger window) clock: LFCLK. */
#define MSPM0_FCC_REF_LFCLK 0

#define MSPM0_FCC_TARGET_MCLK        0 /**< Target: MCLK (MSPM0) */
#define MSPM0_FCC_TARGET_MCLK_DIV4   0 /**< Target: MCLK/4 (MSPM33 and AM13). */
#define MSPM0_FCC_TARGET_SYSOSC      1 /**< Target: SYSOSC. */
#define MSPM0_FCC_TARGET_HFCLK       2 /**< Target: HFCLK. */
#define MSPM0_FCC_TARGET_CLK_OUT     3 /**< Target: CLK_OUT selection. */
#define MSPM0_FCC_TARGET_SYSPLLCLK0  4 /**< Target: SYSPLLCLK0. */
#define MSPM0_FCC_TARGET_SYSPLLCLK1  5 /**< Target: SYSPLLCLK1. */
#define MSPM0_FCC_TARGET_SYSPLLCLK2X 6 /**< Target: SYSPLLCLK2X. */
#define MSPM0_FCC_TARGET_FCC_IN      7 /**< Target: FCC_IN external pin. */

#endif /* ZEPHYR_INCLUDE_DT_BINDINGS_CLOCK_MONITOR_MSPM0_FCC_H_ */
