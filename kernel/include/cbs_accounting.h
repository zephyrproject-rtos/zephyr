/*
 * Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_KERNEL_INCLUDE_CBS_ACCOUNTING_H_
#define ZEPHYR_KERNEL_INCLUDE_CBS_ACCOUNTING_H_

#include <stdbool.h>
#include <stdint.h>

#include <zephyr/kernel/cbs.h>

#ifdef CONFIG_SCHED_CBS
struct k_thread;

/* Configure once, after creation with K_FOREVER and before start. */
int z_cbs_configure(struct k_thread *thread, uint32_t budget, uint32_t period);
#endif

bool z_cbs_init(struct z_cbs_account *s, uint32_t budget, uint32_t period);
bool z_cbs_activate(struct z_cbs_account *s, uint64_t now);
bool z_cbs_dispatch(struct z_cbs_account *s, uint64_t now);
bool z_cbs_account_until(struct z_cbs_account *s, uint64_t now);
bool z_cbs_preempt(struct z_cbs_account *s, uint64_t now);
bool z_cbs_block(struct z_cbs_account *s, uint64_t now);

#endif /* ZEPHYR_KERNEL_INCLUDE_CBS_ACCOUNTING_H_ */
