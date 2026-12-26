/*
 * Copyright (c) 2024-2026 MASSDRIVER EI (massdriver.space)
 * Copyright (c) 2018-2023 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/init.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/timer/system_timer.h>
#include <zephyr/sys/clock.h>
#include <zephyr/irq.h>
#include <zephyr/arch/riscv/csr.h>
#include <zephyr/arch/riscv/mmode_access.h>

#define DT_DRV_COMPAT riscv_machine_timer

/* If mtime is absent (T-Head C906), use TIME CSR to fetch mtime */
#if DT_INST_REG_HAS_NAME(0, mtime)
#define MTIME_REG DT_INST_REG_ADDR_BY_NAME(0, mtime)
#endif
#define MTIMECMP_REG DT_INST_REG_ADDR_BY_NAME(0, mtimecmp)
#define TIMER_IRQN   DT_INST_IRQN(0)

#if defined(CONFIG_TEST)
const int32_t z_sys_timer_irq_for_test = TIMER_IRQN;
#endif

#if defined(CONFIG_TIMER_SINGLE_OWNER)
static uint32_t boot_hart_id;
#endif

static uintptr_t get_hart_mtimecmp(uint32_t hart_id)
{
	return (uintptr_t)MTIMECMP_REG + ((uintptr_t)hart_id * sizeof(uint64_t));
}

static void set_hart_mtimecmp(uint32_t hart_id, uint64_t cycles)
{
	/* mtimecmp may ignore writes made with less than M-mode privilege */
	unsigned long key = z_riscv_mmode_access_begin();

#if defined(CONFIG_64BIT) && !DT_INST_PROP(0, 32bit_mmio_mtimecmp)
	*(volatile uint64_t *)get_hart_mtimecmp(hart_id) = cycles;
#else
	volatile uint32_t *r = (uint32_t *)get_hart_mtimecmp(hart_id);

	/* Per spec, the RISC-V MTIME/MTIMECMP registers are 64 bit,
	 * but are NOT internally latched for multiword transfers.  So
	 * we have to be careful about sequencing to avoid triggering
	 * spurious interrupts: always set the high word to a max
	 * value first.
	 */
	r[1] = 0xffffffff;
	r[0] = (uint32_t)cycles;
	r[1] = (uint32_t)(cycles >> 32);
#endif

	z_riscv_mmode_access_end(key);
}

static void set_mtimecmp(uint64_t cycles)
{
#if defined(CONFIG_TIMER_SINGLE_OWNER)
	/*
	 * Spinlocks only order main memory (aq/rl and fence rw,rw do not
	 * constrain the I/O domain). Order lock acquisition before the MMIO
	 * write(s) and the MMIO write(s) before lock release so cross-hart
	 * writes to the boot hart's comparator cannot reorder or interleave.
	 */
	__asm__ volatile("fence rw, o" ::: "memory");
	set_hart_mtimecmp(boot_hart_id, cycles);
	__asm__ volatile("fence o, rw" ::: "memory");
#else
	set_hart_mtimecmp(arch_proc_id(), cycles);
#endif
}

#ifdef CONFIG_64BIT
static uint64_t mtime(void)
{
#ifdef MTIME_REG
	/* mtime may not be readable with less than M-mode privilege */
	unsigned long key = z_riscv_mmode_access_begin();
	uint64_t val = *(volatile uint64_t *)MTIME_REG;

	z_riscv_mmode_access_end(key);

	return val;
#else
	return csr_read(time);
#endif
}
#else
/*
 * mtime may not be readable with less than M-mode privilege either. The TIME CSR
 * is not affected.
 */
static ALWAYS_INLINE unsigned long mtime_access_begin(void)
{
#ifdef MTIME_REG
	return z_riscv_mmode_access_begin();
#else
	return 0;
#endif
}

static ALWAYS_INLINE void mtime_access_end(unsigned long key)
{
#ifdef MTIME_REG
	z_riscv_mmode_access_end(key);
#else
	ARG_UNUSED(key);
#endif
}

/* Call mtime_low() and mtime_high() between mtime_access_begin() and mtime_access_end() */
static uint32_t mtime_low(void)
{
#ifdef MTIME_REG
	return *(volatile uint32_t *)MTIME_REG;
#else
	return csr_read(time);
#endif
}

static uint32_t mtime_high(void)
{
#ifdef MTIME_REG
	return *(volatile uint32_t *)(MTIME_REG + 4);
#else
	return csr_read(timeh);
#endif
}

static uint64_t mtime(void)
{
	unsigned long key = mtime_access_begin();
	uint32_t lo, hi;

	/* Likewise, must guard against rollover when reading */
	do {
		hi = mtime_high();
		lo = mtime_low();
	} while (mtime_high() != hi);

	mtime_access_end(key);

	return ((uint64_t)hi << 32U) | lo;
}
#endif

/*
 * Free-running mtime counter plus an absolute mtimecmp compare: a COMPARE
 * backend. mtime is 64 bits wide. The generic core owns the tick accounting;
 * this driver only reads the counter and arms the comparator. The public
 * cycle counter returns raw mtime through the core's default getters, except
 * on 32-bit CPUs where sys_clock_cycle_get_32() reads only the low word.
 */
#define TIMER_CORE_BACKEND_COMPARE_ORDERED
#define TIMER_CORE_COUNTER_WIDTH 64

#ifndef CONFIG_64BIT
#define TIMER_CORE_HAVE_CYCLE_GET_32

uint32_t sys_clock_cycle_get_32(void)
{
	unsigned long key = mtime_access_begin();
	uint32_t val = mtime_low();

	mtime_access_end(key);

	return val;
}
#endif

static inline uint64_t timer_driver_cycle_get(void)
{
	return mtime();
}

static inline void timer_driver_set_compare(uint64_t cycles)
{
	set_mtimecmp(cycles);
}

#include "system_timer_generic.h"

static void timer_isr(const void *arg)
{
	ARG_UNUSED(arg);

	/* Disarm the IRQ. MTIP is level sensitive: it stays asserted while
	 * mtime is past mtimecmp, and writing mtimecmp is the only way to
	 * clear it. Push the compare out of reach so this interrupt fires
	 * once for the deadline it was armed with, whether or not another
	 * one is programmed afterwards. Disarm under the system clock lock
	 * so it cannot race with a concurrent set_timeout() (or interleave
	 * 32-bit multi-word writes on RV32) under CONFIG_TIMER_SINGLE_OWNER.
	 */
	k_spinlock_key_t key = sys_clock_lock();

	set_mtimecmp(UINT64_MAX);

#ifdef CONFIG_RISCV_NESTED_INTERRUPTS
	sys_clock_unlock(key);
	/*
	 * Setting mtimecmp to UINT64_MAX above deasserts MTIP, so enable
	 * interrupts to let the announce below be preempted.
	 */
	arch_irq_unlock(RV_STATUS_IE);

	timer_core_announce();

	(void)arch_irq_lock();
#else
	timer_core_announce_from(key);
#endif /* CONFIG_RISCV_NESTED_INTERRUPTS */
}

static int sys_clock_driver_init(void)
{
#if defined(CONFIG_TIMER_SINGLE_OWNER)
	boot_hart_id = arch_proc_id();
#endif
	IRQ_CONNECT(TIMER_IRQN, 0, timer_isr, NULL, 0);
	timer_core_init();
	irq_enable(TIMER_IRQN);
	return 0;
}

#ifdef CONFIG_SMP
void smp_timer_init(void)
{
#if defined(CONFIG_TIMER_SINGLE_OWNER)
	/* Secondary harts do not participate in system timer handling;
	 * explicitly disable their timer IRQ before disarming their local
	 * comparator, and rely on IPIs for scheduling.
	 */
	irq_disable(TIMER_IRQN);
	set_hart_mtimecmp(arch_proc_id(), UINT64_MAX);
#else
	timer_core_smp_prime();
	irq_enable(TIMER_IRQN);
#endif
}
#endif

SYS_INIT(sys_clock_driver_init, PRE_KERNEL_2, CONFIG_SYSTEM_CLOCK_INIT_PRIORITY);
