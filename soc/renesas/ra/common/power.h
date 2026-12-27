/*
 * Copyright (c) 2026 Renesas Electronics Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file Power management helpers for the Renesas RA family MCU
 */

#ifndef ZEPHYR_SOC_RENESAS_RA_COMMON_POWER_H_
#define ZEPHYR_SOC_RENESAS_RA_COMMON_POWER_H_

#if defined(CONFIG_SOC_RA_PM_DEEP_STANDBY_IO_PORT_KEEP)

/**
 * @brief Release the I/O port retention set by DPSBYCR.IOKEEP.
 *
 * After waking from Deep Software Standby with IOKEEP enabled, the pins keep their
 * pre-standby state and IOKEEP stays set across the Deep Software Standby reset
 * (DPSBYCR is not initialized by that reset). Call this only after the application
 * has restored the configuration of every pin it uses, otherwise the pins fall back
 * to their reset state as soon as the retention is released.
 *
 * Only available when CONFIG_SOC_RA_PM_DEEP_STANDBY_IO_PORT_KEEP is enabled.
 *
 * @retval 0 on success.
 * @retval -ENOTSUP if the SoC does not support the feature.
 */
int ra_lpm_io_keep_release(void);

#endif /* CONFIG_SOC_RA_PM_DEEP_STANDBY_IO_PORT_KEEP */

#endif /* ZEPHYR_SOC_RENESAS_RA_COMMON_POWER_H_ */
