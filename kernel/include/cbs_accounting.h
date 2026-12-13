/*
 * Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_KERNEL_INCLUDE_CBS_ACCOUNTING_H_
#define ZEPHYR_KERNEL_INCLUDE_CBS_ACCOUNTING_H_

#include <stdbool.h>
#include <stdint.h>

/* Internal arithmetic only. All callers must serialize access and use a
 * monotonic 64-bit time base, in the same units as budget and period.
 * Running intervals charge elapsed time, including any unreported ISR time.
 */
struct z_cbs_account {
	uint64_t deadline;
	uint64_t started;
	uint64_t last_event;
	uint32_t budget;
	uint32_t period;
	uint32_t remaining;
	bool active;
	bool running;
};

bool z_cbs_init(struct z_cbs_account *s, uint32_t budget, uint32_t period);
bool z_cbs_activate(struct z_cbs_account *s, uint64_t now);
bool z_cbs_dispatch(struct z_cbs_account *s, uint64_t now);
bool z_cbs_account_until(struct z_cbs_account *s, uint64_t now);
bool z_cbs_preempt(struct z_cbs_account *s, uint64_t now);
bool z_cbs_block(struct z_cbs_account *s, uint64_t now);

/* Return a relative deadline only within the current Zephyr EDF horizon.
 * Expired deadlines map to zero; unrepresentable future deadlines fail.
 * Caller must not use this result to erase ordering among overdue servers.
 */
bool z_cbs_deadline_delta(const struct z_cbs_account *s, uint64_t now, uint32_t *delta);

#endif /* ZEPHYR_KERNEL_INCLUDE_CBS_ACCOUNTING_H_ */
