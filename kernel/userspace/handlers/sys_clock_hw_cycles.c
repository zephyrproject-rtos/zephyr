/*
 * Copyright (c) 2018 Intel Corporation
 * Copyright 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * System call verifiers for kernel/sys_clock_hw_cycles.c, compiled only with CONFIG_USERSPACE.
 */

#include <zephyr/kernel.h>
#include <zephyr/internal/syscall_handler.h>
#include <zephyr/drivers/timer/system_timer.h>
#include <zephyr/sys/div64.h>

#if defined(CONFIG_TIMER_READS_ITS_FREQUENCY_AT_RUNTIME) || \
	defined(CONFIG_SYSTEM_CLOCK_HW_CYCLES_PER_SEC_RUNTIME_UPDATE)
static inline unsigned int z_vrfy_sys_clock_hw_cycles_per_sec_runtime_get(void)
{
	return z_impl_sys_clock_hw_cycles_per_sec_runtime_get();
}
#include <zephyr/syscalls/sys_clock_hw_cycles_per_sec_runtime_get_mrsh.c>
#endif /* CONFIG_TIMER_READS_ITS_FREQUENCY_AT_RUNTIME */

static inline const struct sys_div64_recip *
z_vrfy_z_sys_clock_cyc_recip_get(struct sys_div64_recip *buf)
{
	struct sys_div64_recip r;

	(void)z_impl_z_sys_clock_cyc_recip_get(&r);
	K_OOPS(k_usermode_to_copy(buf, &r, sizeof(r)));

	return buf;
}
#include <zephyr/syscalls/z_sys_clock_cyc_recip_get_mrsh.c>
