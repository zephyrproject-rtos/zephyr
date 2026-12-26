/*
 * Copyright (c) 2026 Dhruv Menon <dhruvmenon1104@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/llext/symbol.h>
#include <zephyr/sys/printk.h>

void printer(void)
{
	printk("hello from an extension\n");
}
EXPORT_SYMBOL(printer);
