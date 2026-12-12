/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Espressif Systems (Shanghai) Co., Ltd.
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef TEST_SYSCALLS_H_
#define TEST_SYSCALLS_H_

#include <stdint.h>

__syscall uint32_t test_hwlp_body(uint32_t count);
__syscall uint32_t test_caller_hwlp_state(void);
__syscall void test_pie_body(void);

#include <zephyr/syscalls/test_syscalls.h>

#endif /* TEST_SYSCALLS_H_ */
