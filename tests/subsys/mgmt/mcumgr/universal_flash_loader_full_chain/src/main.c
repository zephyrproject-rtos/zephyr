/*
 * Copyright (c) 2026 MASSDRIVER EI (massdriver.space)
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/sys/printk.h>

int main(void)
{
	printk("UFL chain payload booted on %s\n", CONFIG_BOARD_TARGET);
	return 0;
}
