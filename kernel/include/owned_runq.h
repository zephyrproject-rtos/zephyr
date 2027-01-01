/*
 * SPDX-FileCopyrightText: Copyright Felipe Neves <ryukokki.felipe@gmail.com>
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_KERNEL_INCLUDE_OWNED_RUNQ_H_
#define ZEPHYR_KERNEL_INCLUDE_OWNED_RUNQ_H_

#include <zephyr/kernel.h>

/* Shared transitions acquire the scheduler lock first, then the CPU guards. */
void z_owned_freeze(void);
void z_owned_thaw(void);
void z_owned_pend_lock(void);
unsigned int z_owned_guard_waiter(struct k_thread *thread);
void z_owned_release_waiter(unsigned int guard);

/* IRQs masked. A dispatch retains only its own CPU guard until switch-out. */
void z_owned_dispatch_begin(bool sched_locked);
void z_owned_dispatch_end(void);
void z_owned_check_dispatch(void);
void z_owned_init(void);
void z_owned_boot_secondary(unsigned int id);
void z_owned_add(struct k_thread *thread);
void z_owned_remove(struct k_thread *thread);
void z_owned_requeue(struct k_thread *thread);
struct _cpu *z_owned_halt_target(struct k_thread *thread);
void z_owned_service_halts(void);
void z_owned_notify(void);
bool z_owned_displace(struct k_thread *next);
bool z_owned_idle_wake(struct k_thread *thread);

#ifdef CONFIG_SMP_CPU_OWNED_RUNQ_TEST
struct z_owned_counters {
	atomic_t dispatches;
	atomic_t balances;
	atomic_t local_waits;
	atomic_t pinned_wakes;
	atomic_t idle_wakes;
	atomic_t alternate_wakes;
	atomic_t contended;
	atomic_t ipis;
	atomic_t messages;
	atomic_t accepted;
	atomic_t canceled;
	atomic_t refused;
};

extern struct z_owned_counters z_owned_stats[CONFIG_MP_MAX_NUM_CPUS];
#endif

#endif /* ZEPHYR_KERNEL_INCLUDE_OWNED_RUNQ_H_ */
