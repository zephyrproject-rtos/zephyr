/**
 * Copyright (c) 2026 Intel Corporation
 * SPDX-License-Identifier: Apache-2.0
 */


#ifndef ZEPHYR_INCLUDE_KERNEL_TIMESLICING_H
#define ZEPHYR_INCLUDE_KERNEL_TIMESLICING_H

void z_time_slice(void);
void z_time_slice_reset(struct k_thread *curr);

/* True if z_time_slice() left the rearm of this CPU's slice to a context
 * switch that has not happened yet and _current is still sliced.
 * Scheduler spinlock held.
 */
bool z_time_slice_rearm_is_pending(void);

#endif /* ZEPHYR_INCLUDE_KERNEL_TIMESLICING_H */
