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

/*
 * An EL2 kernel uses the hypervisor physical timer, and leaves the virtual
 * timer and its CNTVOFF_EL2 offset to the software running at EL1.
 */
#ifdef CONFIG_ARM64_KERNEL_EL2
#define ARM_ARCH_TIMER_IRQ	ARM_TIMER_HYP_IRQ
#define ARM_ARCH_TIMER_PRIO	ARM_TIMER_HYP_PRIO
#define ARM_ARCH_TIMER_FLAGS	ARM_TIMER_HYP_FLAGS
#define ARM_ARCH_TIMER_CTL	cnthp_ctl_el2
#define ARM_ARCH_TIMER_CVAL	cnthp_cval_el2
#define ARM_ARCH_TIMER_CNT	cntpct_el0
#else
#define ARM_ARCH_TIMER_IRQ	ARM_TIMER_VIRTUAL_IRQ
#define ARM_ARCH_TIMER_PRIO	ARM_TIMER_VIRTUAL_PRIO
#define ARM_ARCH_TIMER_FLAGS	ARM_TIMER_VIRTUAL_FLAGS
#define ARM_ARCH_TIMER_CTL	cntv_ctl_el0
#define ARM_ARCH_TIMER_CVAL	cntv_cval_el0
#define ARM_ARCH_TIMER_CNT	cntvct_el0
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
	write_sysreg(val, ARM_ARCH_TIMER_CVAL);
}

static ALWAYS_INLINE void arm_arch_timer_enable(unsigned char enable)
{
	uint64_t cntv_ctl;

	cntv_ctl = read_sysreg(ARM_ARCH_TIMER_CTL);

	if (enable) {
		cntv_ctl |= CNTV_CTL_ENABLE_BIT;
	} else {
		cntv_ctl &= ~CNTV_CTL_ENABLE_BIT;
	}

	write_sysreg(cntv_ctl, ARM_ARCH_TIMER_CTL);
}

static ALWAYS_INLINE void arm_arch_timer_set_irq_mask(bool mask)
{
	uint64_t cntv_ctl;

	cntv_ctl = read_sysreg(ARM_ARCH_TIMER_CTL);

	if (mask) {
		cntv_ctl |= CNTV_CTL_IMASK_BIT;
	} else {
		cntv_ctl &= ~CNTV_CTL_IMASK_BIT;
	}

	write_sysreg(cntv_ctl, ARM_ARCH_TIMER_CTL);
}

static ALWAYS_INLINE uint64_t arm_arch_timer_count(void)
{
	return read_sysreg(ARM_ARCH_TIMER_CNT);
}

#ifdef __cplusplus
}
#endif

#endif /* _ASMLANGUAGE */

#endif /* ZEPHYR_INCLUDE_ARCH_ARM64_TIMER_H_ */
