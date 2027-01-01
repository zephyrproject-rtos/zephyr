/**
 * Copyright (c) 2026 Intel Corporation
 * SPDX-License-Identifier: Apache-2.0
 */


#ifndef ZEPHYR_INCLUDE_KERNEL_TIMESLICING_H
#define ZEPHYR_INCLUDE_KERNEL_TIMESLICING_H

void z_time_slice(void);
void z_time_slice_reset(struct k_thread *curr);

/* True if a slice is running on this CPU, or has expired and is still to be handled. */
bool z_time_slice_armed(void);

#endif /* ZEPHYR_INCLUDE_KERNEL_TIMESLICING_H */
