/**
 * Copyright (c) 2026 Intel Corporation
 * SPDX-License-Identifier: Apache-2.0
 */


#ifndef ZEPHYR_INCLUDE_KERNEL_TIMESLICING_H
#define ZEPHYR_INCLUDE_KERNEL_TIMESLICING_H

void z_time_slice(void);
void z_time_slice_reset(struct k_thread *curr);

/* Rearm the slice of @p curr if z_time_slice() left it to a context
 * switch that did not happen. Scheduler spinlock held.
 */
void z_time_slice_rearm_pending(struct k_thread *curr);

#endif /* ZEPHYR_INCLUDE_KERNEL_TIMESLICING_H */
