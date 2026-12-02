/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/arch/riscv/sbi.h>
#include <zephyr/init.h>
#include <zephyr/sys/libc-hooks.h>
#include <zephyr/sys/printk-hooks.h>

static int sbi_console_out(int c)
{
	unsigned char ch = (unsigned char)c;

	return sbi_legacy_console_putchar(ch) == SBI_SUCCESS ? ch : EOF;
}

static int sbi_console_init(void)
{
	if (IS_ENABLED(CONFIG_PRINTK)) {
		__printk_hook_install(sbi_console_out);
	}
	if (IS_ENABLED(CONFIG_STDOUT_CONSOLE)) {
		__stdout_hook_install(sbi_console_out);
	}

	return 0;
}

SYS_INIT(sbi_console_init, EARLY, CONFIG_CONSOLE_INIT_PRIORITY);
