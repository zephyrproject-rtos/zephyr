/*
 * Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_KERNEL_INCLUDE_KSPINLOCK_H_
#define ZEPHYR_KERNEL_INCLUDE_KSPINLOCK_H_

#include <zephyr/spinlock.h>
#include <zephyr/sys/__assert.h>
#include <stdbool.h>

extern struct k_spinlock _sched_spinlock;

/**
 * The intent of LOCK_SCHED_SPINLOCK is to lock the scheduler's spinlock for
 * the scope that follows (e.g. LOCK_SCHED_SPINLOCK { ... }). However, on
 * single core systems, the scheduler's spinlock is not needed when the locked
 * region would otherwise be encapsulated by another spinlock (as that spinlock
 * would degenerate into an IRQ lock). For that degenerate case, this macro
 * takes no lock. With CONFIG_SPIN_VALIDATE it asserts that interrupts are
 * already locked. The scope can be left early with K_SPINLOCK_BREAK.
 */
#if (CONFIG_MP_MAX_NUM_CPUS > 1)
#define LOCK_SCHED_SPINLOCK   K_SPINLOCK(&_sched_spinlock)
#else
static ALWAYS_INLINE bool z_sched_spinlock_outer_lock_held(void)
{
	if (IS_ENABLED(CONFIG_SPIN_VALIDATE)) {
		__ASSERT(!arch_cpu_irqs_are_enabled(),
			 "LOCK_SCHED_SPINLOCK used without an outer spinlock");
	}

	return true;
}

#define LOCK_SCHED_SPINLOCK                                                                        \
	for (bool __once = z_sched_spinlock_outer_lock_held(); __once; __once = false)
#endif

/**
 * @brief Always lock the scheduler's spinlock for the scope that follows
 *
 * Unlike LOCK_SCHED_SPINLOCK, this macro will always lock the scheduler's
 * spinlock--even on single core systems.
 */
#define Z_SCHED_SPINLOCK K_SPINLOCK(&_sched_spinlock)


/**
 * @brief Check if a spinlock is the scheduler's spinlock
 *
 * @retval true if is, false otherwise
 */
static ALWAYS_INLINE bool z_is_sched_spinlock(struct k_spinlock *lock)
{
	return (lock == &_sched_spinlock);
}

/**
 * @brief Transfer ownership of the scheduler's spinlock
 */
static ALWAYS_INLINE void z_sched_spinlock_transfer_owner(struct k_thread *thread)
{
#ifdef CONFIG_SPIN_VALIDATE
	z_spin_lock_transfer_owner(&_sched_spinlock, thread);
#else
	ARG_UNUSED(thread);
#endif
}


/**
 * @brief Release the scheduler's spinlock without restoring interrupts
 */
static ALWAYS_INLINE void z_sched_spinlock_release(void)
{
	k_spin_release(&_sched_spinlock);
}

/**
 * @brief Lock the scheduler's spinlock
 */
static ALWAYS_INLINE k_spinlock_key_t z_sched_spinlock_lock(void)
{
	return k_spin_lock(&_sched_spinlock);
}

/**
 * @brief Unlock the scheduler's spinlock
 */
static ALWAYS_INLINE void z_sched_spinlock_unlock(k_spinlock_key_t key)
{
	k_spin_unlock(&_sched_spinlock, key);
}

#endif /* ZEPHYR_KERNEL_INCLUDE_KSPINLOCK_H_ */
