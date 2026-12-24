/*
 * Copyright (c) 2021 Nordic Semiconductor ASA
 * Copyright (c) 2021 Yonatan Schachter
 * Copyright (c) 2024 Andrew Featherstone
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief System/hardware module for Raspberry Pi RP2xxx family of processors
 *
 * This module provides routines to initialize and support board-level hardware
 * for the Raspberry Pi RP2xxx family of processors (RP2040, RP235x).
 */

#include <stdio.h>

#include <soc.h>
#include <zephyr/devicetree.h>
#include <zephyr/fatal.h>
#include <zephyr/init.h>
#include <zephyr/logging/log.h>

#if defined(CONFIG_SOC_SERIES_RP2040) && defined(CONFIG_CLOCK_CONTROL_RPI_PICO) && \
	DT_PROP(DT_NODELABEL(clk_sys), clock_frequency) > RP2040_VREG_BOOST_THRESHOLD_HZ
BUILD_ASSERT(IS_ENABLED(CONFIG_REGULATOR_RPI_PICO),
	     "RP2040 clocks above 133 MHz require the core regulator driver");
#ifdef CONFIG_REGULATOR_RPI_PICO
BUILD_ASSERT(CONFIG_REGULATOR_RPI_PICO_INIT_PRIORITY < CONFIG_CLOCK_CONTROL_INIT_PRIORITY,
	     "The core regulator must initialize before clock control");
#endif
#endif

LOG_MODULE_REGISTER(soc, CONFIG_SOC_LOG_LEVEL);

#ifdef CONFIG_PICOSDK_USE_ROM_MATH
void __aeabi_float_init(void);
void __aeabi_double_init(void);

static int rp2040_rom_math_init(void)
{
	__aeabi_float_init();
	__aeabi_double_init();
	return 0;
}

SYS_INIT(rp2040_rom_math_init, EARLY, 0);
#endif

/*
 * Some pico-sdk drivers call panic on fatal error.
 * This alternative implementation of panic handles the panic
 * through Zephyr.
 */
void __attribute__((noreturn)) panic(const char *fmt, ...)
{
	va_list args;

	va_start(args, fmt);
	vprintf(fmt, args);
	k_fatal_halt(K_ERR_CPU_EXCEPTION);
}
