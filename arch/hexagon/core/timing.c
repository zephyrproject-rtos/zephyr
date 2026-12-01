/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Timing functions on UTIMER, the SoC QTimer counter readable from guest
 * and user mode without a trap. It is shared by all hardware threads, so
 * readings are comparable across CPUs. PCYCLE is not used: HVM leaves
 * SSR.CE clear, so UPCYCLE reads as zero in the guest.
 */

#include <zephyr/kernel.h>
#include <zephyr/sys/clock.h>
#include <zephyr/timing/timing.h>
#include <hexagon_vm.h>

#define UTIMER_HZ ((uint64_t)CONFIG_HEXAGON_UTIMER_HZ)

void arch_timing_init(void)
{
	__maybe_unused uint64_t res = hexagon_vm_timerop(hvmt_getres, 0, 0);

	/* HVM time is UTIMER counts times hvmt_getres nanoseconds */
	__ASSERT(res == 0U || hexagon_vm_timerop(hvmt_getfreq, 0, 0) / res == UTIMER_HZ,
		 "CONFIG_HEXAGON_UTIMER_HZ does not match HVM");
}

void arch_timing_start(void)
{
}

void arch_timing_stop(void)
{
}

timing_t arch_timing_counter_get(void)
{
	uint64_t count;

	__asm__ volatile("%0 = utimer" : "=r"(count));

	return count;
}

uint64_t arch_timing_cycles_get(volatile timing_t *const start, volatile timing_t *const end)
{
	return *end - *start;
}

uint64_t arch_timing_freq_get(void)
{
	return UTIMER_HZ;
}

uint64_t arch_timing_cycles_to_ns(uint64_t cycles)
{
	/* Split to avoid overflowing cycles * NSEC_PER_SEC */
	return (cycles / UTIMER_HZ) * NSEC_PER_SEC +
	       ((cycles % UTIMER_HZ) * NSEC_PER_SEC) / UTIMER_HZ;
}

uint64_t arch_timing_cycles_to_ns_avg(uint64_t cycles, uint32_t count)
{
	return arch_timing_cycles_to_ns(cycles) / count;
}

uint32_t arch_timing_freq_get_mhz(void)
{
	return (uint32_t)(UTIMER_HZ / MHZ(1));
}
