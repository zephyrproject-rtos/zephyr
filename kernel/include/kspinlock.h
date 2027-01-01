/*
 * Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_KERNEL_INCLUDE_KSPINLOCK_H_
#define ZEPHYR_KERNEL_INCLUDE_KSPINLOCK_H_

#include <zephyr/spinlock.h>
#include <stdbool.h>

#ifdef CONFIG_SMP_CPU_OWNED_RUNQ
#include <owned_runq.h>
#endif

extern struct k_spinlock _sched_spinlock;

/**
 * The intent of LOCK_SCHED_SPINLOCK is to lock the scheduler's spinlock for
 * the scope that follows (e.g. LOCK_SCHED_SPINLOCK { ... }). However, on
 * single core systems, the scheduler's spinlock is not needed when the locked
 * region would otherwise be encapsulated by another spinlock (as that spinlock
 * would degenerate into an IRQ lock). For that degenerate case, this macro
 * will expand to nothing.
 */
#if (CONFIG_MP_MAX_NUM_CPUS == 1)
#define LOCK_SCHED_SPINLOCK
#else
#define LOCK_SCHED_SPINLOCK Z_SCHED_SPINLOCK
#endif

/**
 * @brief Always lock the scheduler's spinlock for the scope that follows
 *
 * Unlike LOCK_SCHED_SPINLOCK, this macro will always lock the scheduler's
 * spinlock--even on single core systems.
 */
#ifdef CONFIG_SMP_CPU_OWNED_RUNQ
#define Z_SCHED_SPINLOCK                                                                           \
	for (k_spinlock_key_t __i K_SPINLOCK_ONEXIT = {}, __key = z_sched_spinlock_lock();         \
	     !__i.key; z_sched_spinlock_unlock(__key), __i.key = 1)
#define Z_DISPATCH_LOCK                                                                            \
	for (bool __once = (z_owned_dispatch_begin(false), true); __once;                          \
	     z_owned_dispatch_end(), __once = false)
/* Select the waiter under the scheduler lock before taking its CPU guard. */
#define Z_WAKE_SPINLOCK K_SPINLOCK(&_sched_spinlock)
#else
#define Z_SCHED_SPINLOCK K_SPINLOCK(&_sched_spinlock)
#define Z_DISPATCH_LOCK  Z_SCHED_SPINLOCK
#define Z_WAKE_SPINLOCK  LOCK_SCHED_SPINLOCK
#endif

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
#if defined(CONFIG_SPIN_VALIDATE) && !defined(CONFIG_SMP_CPU_OWNED_RUNQ)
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
#ifdef CONFIG_SMP_CPU_OWNED_RUNQ
	z_owned_thaw();
#endif
	k_spin_release(&_sched_spinlock);
}

static ALWAYS_INLINE void z_dispatch_release(void)
{
#ifdef CONFIG_SMP_CPU_OWNED_RUNQ
	z_owned_dispatch_end();
#else
	z_sched_spinlock_release();
#endif
}

/**
 * @brief Lock the scheduler's spinlock
 */
static ALWAYS_INLINE k_spinlock_key_t z_sched_spinlock_lock(void)
{
	k_spinlock_key_t key = k_spin_lock(&_sched_spinlock);

#ifdef CONFIG_SMP_CPU_OWNED_RUNQ
	z_owned_freeze();
#endif
	return key;
}

/**
 * @brief Unlock the scheduler's spinlock
 */
static ALWAYS_INLINE void z_sched_spinlock_unlock(k_spinlock_key_t key)
{
#ifdef CONFIG_SMP_CPU_OWNED_RUNQ
	z_owned_thaw();
#endif
	k_spin_unlock(&_sched_spinlock, key);
}

#endif /* ZEPHYR_KERNEL_INCLUDE_KSPINLOCK_H_ */
