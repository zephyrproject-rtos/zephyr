/*
 * Copyright (c) 2020 Intel Corporation.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>

#define STACKSIZE 512

static int test(void)
{
	int a;
	int b;

	a = 10;
	b = a * 2;

	return a + b;
}

int main(void)
{
	int ret;

	printk("%s():enter\n", __func__);
	ret = test();
	printk("ret=%d\n", ret);
	return 0;
}

/**
 * @defgroup debug_gdbstub_tests GDB Stub
 * @ingroup all_tests
 *
 * Runs this firmware under the GDB stub while a pytest harness drives a
 * real GDB session against it: reading and writing registers, setting
 * and hitting breakpoints, and single-stepping (see pytest/ and the
 * .gdbinit command files in the suite).
 *
 * @verifies ZEP-SRS-19-12
 * @verifies ZEP-SRS-19-23
 * @verifies ZEP-SRS-19-24
 *
 * @{
 * @}
 */
