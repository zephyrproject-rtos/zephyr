/*
 * Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

void test_cpu_dmb_hook(void);

#define cpu_dsb()
#define cpu_dmb() test_cpu_dmb_hook()
