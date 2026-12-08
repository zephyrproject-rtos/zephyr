/*
 * Copyright (c) 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef TESTS_BLUETOOTH_RAS_MOCKS_KERNEL_MOCKS_H_
#define TESTS_BLUETOOTH_RAS_MOCKS_KERNEL_MOCKS_H_

#include <stdint.h>

/* Forget all scheduled work items and reset the clock */
void mock_kernel_reset(void);

/* Advance the clock and run the work items that become due, earliest first */
void mock_kernel_advance_ms(uint32_t ms);

#endif /* TESTS_BLUETOOTH_RAS_MOCKS_KERNEL_MOCKS_H_ */
