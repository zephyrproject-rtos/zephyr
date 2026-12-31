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
void z_owned_add(struct k_thread *thread);
void z_owned_remove(struct k_thread *thread);
void z_owned_requeue(struct k_thread *thread);
struct _cpu *z_owned_halt_target(struct k_thread *thread);
void z_owned_service_halts(void);
void z_owned_notify(void);

#endif /* ZEPHYR_KERNEL_INCLUDE_OWNED_RUNQ_H_ */
