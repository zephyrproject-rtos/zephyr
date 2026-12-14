/*
 * Copyright 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Zephyr implementation of the connectivity framework low power timestamp
 * services (fwk_platform_lowpower_timer.h API), used by PLATFORM_IsNbuStuck()
 * for the NBU stall detection.
 *
 * Called from the idle path with IRQs locked: must not block.
 */

#include <stdint.h>
#include <zephyr/kernel.h>

uint64_t PLATFORM_GetLowPowerTimestampUs(void)
{
	/*
	 * k_uptime_ticks() is a 64-bit monotonic counter: unlike a hardware
	 * low power timer it does not wrap in practice (more than 500000
	 * years at 1 MHz).
	 */
	return k_ticks_to_us_floor64((uint64_t)k_uptime_ticks());
}

uint64_t PLATFORM_GetLowPowerDurationUs(uint64_t timestamp1, uint64_t timestamp2)
{
	/*
	 * Unsigned modulo 2^64 subtraction: the result is still correct if
	 * the timestamp wrapped between timestamp1 and timestamp2.
	 */
	return timestamp2 - timestamp1;
}
