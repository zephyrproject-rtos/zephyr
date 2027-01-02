/*
 * Copyright (c) 2024 Andrew Featherstone
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief System/hardware module for Raspberry Pi RP235xx MCUs
 *
 * This module provides routines to initialize and support board-level hardware
 * for the Raspberry Pi RP235xx (RP2350A, RP2350B, RP2354A, RP2354B).
 */

#if defined(CONFIG_RISCV) && defined(CONFIG_REBOOT)
#include <hardware/structs/psm.h>
#include <hardware/structs/watchdog.h>
#include <zephyr/toolchain.h>

/* RISC-V has no standard way to reset the system. Use the watchdog, as the pico-sdk does. */
void sys_arch_reboot(int type)
{
	ARG_UNUSED(type);

	hw_clear_bits(&watchdog_hw->ctrl, WATCHDOG_CTRL_ENABLE_BITS);
	/* Reset everything apart from the oscillators. */
	hw_set_bits(&psm_hw->wdsel, PSM_WDSEL_BITS & ~(PSM_WDSEL_ROSC_BITS | PSM_WDSEL_XOSC_BITS));
	hw_set_bits(&watchdog_hw->ctrl, WATCHDOG_CTRL_TRIGGER_BITS);

	for (;;) {
		/* Wait for the reset. */
	}
}
#endif /* CONFIG_RISCV && CONFIG_REBOOT */

#if CONFIG_SOC_RESET_HOOK
#include <pico/runtime_init.h>
#if CONFIG_RISCV
#include <hardware/riscv_platform_timer.h>
#endif

void soc_reset_hook(void)
{
#if CONFIG_RISCV
	/* The kernel requires the mtimer to tick at the CPU frequency. */
	riscv_timer_set_fullspeed(true);
#else
	runtime_init_per_core_enable_coprocessors();
#endif
}

#endif /* CONFIG_SOC_RESET_HOOK */

#if defined(CONFIG_ARM_MPU) && defined(CONFIG_XIP) && defined(CONFIG_PICOSDK_USE_FLASH)
#include <hardware/flash.h>
#include <zephyr/init.h>

/* Populate the XIP setup routine before the MPU makes .ramfunc read-only. */
static int rp2350_copy_boot2_to_ram(void)
{
	flash_copy_boot2_to_ram();
	return 0;
}

SYS_INIT(rp2350_copy_boot2_to_ram, EARLY, 0);
#endif
