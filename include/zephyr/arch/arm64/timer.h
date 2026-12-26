/*
 * Copyright (c) 2019 Carlo Caione <ccaione@baylibre.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_INCLUDE_ARCH_ARM64_TIMER_H_
#define ZEPHYR_INCLUDE_ARCH_ARM64_TIMER_H_

#ifndef _ASMLANGUAGE

#include <limits.h>

#include <zephyr/drivers/timer/arm_arch_timer.h>
#include <zephyr/types.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifdef CONFIG_ARM64_KERNEL_EL2
#define ARM_ARCH_TIMER_IRQ   ARM_TIMER_HYP_IRQ
#define ARM_ARCH_TIMER_PRIO  ARM_TIMER_HYP_PRIO
#define ARM_ARCH_TIMER_FLAGS ARM_TIMER_HYP_FLAGS
#else
#define ARM_ARCH_TIMER_IRQ	ARM_TIMER_VIRTUAL_IRQ
#define ARM_ARCH_TIMER_PRIO	ARM_TIMER_VIRTUAL_PRIO
#define ARM_ARCH_TIMER_FLAGS	ARM_TIMER_VIRTUAL_FLAGS
#endif

static ALWAYS_INLINE void arm_arch_timer_init(void)
{
#ifdef CONFIG_TIMER_READS_ITS_FREQUENCY_AT_RUNTIME
	extern void z_sys_clock_hw_cycles_per_sec_set(uint32_t hz);
	uint64_t cntfrq_el0 = read_cntfrq_el0();

	__ASSERT(cntfrq_el0 < UINT_MAX, "cntfrq_el0 cannot fit in system 'unsigned int'");
	z_sys_clock_hw_cycles_per_sec_set((uint32_t)cntfrq_el0);
#endif
}

static ALWAYS_INLINE void arm_arch_timer_set_compare(uint64_t val)
{
#ifdef CONFIG_ARM64_KERNEL_EL2
	write_cnthp_cval_el2(val);
#else
	write_cntv_cval_el0(val);
#endif
}

static ALWAYS_INLINE void arm_arch_timer_enable(unsigned char enable)
{
	uint64_t cnt_ctl;

#ifdef CONFIG_ARM64_KERNEL_EL2
	cnt_ctl = read_cnthp_ctl_el2();
#else
	cnt_ctl = read_cntv_ctl_el0();
#endif

	if (enable) {
		cnt_ctl |= CNTV_CTL_ENABLE_BIT;
	} else {
		cnt_ctl &= ~CNTV_CTL_ENABLE_BIT;
	}

#ifdef CONFIG_ARM64_KERNEL_EL2
	write_cnthp_ctl_el2(cnt_ctl);
#else
	write_cntv_ctl_el0(cnt_ctl);
#endif
}

static ALWAYS_INLINE void arm_arch_timer_set_irq_mask(bool mask)
{
	uint64_t cnt_ctl;

#ifdef CONFIG_ARM64_KERNEL_EL2
	cnt_ctl = read_cnthp_ctl_el2();
#else
	cnt_ctl = read_cntv_ctl_el0();
#endif

	if (mask) {
		cnt_ctl |= CNTV_CTL_IMASK_BIT;
	} else {
		cnt_ctl &= ~CNTV_CTL_IMASK_BIT;
	}

#ifdef CONFIG_ARM64_KERNEL_EL2
	write_cnthp_ctl_el2(cnt_ctl);
#else
	write_cntv_ctl_el0(cnt_ctl);
#endif
}

static ALWAYS_INLINE uint64_t arm_arch_timer_count(void)
{
#ifdef CONFIG_ARM64_KERNEL_EL2
	return read_cntpct_el0();
#else
	return read_cntvct_el0();
#endif
}

#ifdef __cplusplus
}
#endif

#endif /* _ASMLANGUAGE */

#endif /* ZEPHYR_INCLUDE_ARCH_ARM64_TIMER_H_ */
