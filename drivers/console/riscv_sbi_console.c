/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/arch/riscv/sbi.h>
#include <zephyr/init.h>
#include <zephyr/sys/libc-hooks.h>
#include <zephyr/sys/printk-hooks.h>

static int sbi_dbcn_out(int c)
{
	unsigned char ch = (unsigned char)c;

	return (sbi_debug_console_write_byte(ch).error == SBI_SUCCESS) ? (int)ch : EOF;
}

static int sbi_legacy_out(int c)
{
	unsigned char ch = (unsigned char)c;

	return (sbi_legacy_console_putchar(ch) == SBI_SUCCESS) ? (int)ch : EOF;
}

static bool sbi_console_available(unsigned long eid)
{
	struct sbiret probe = sbi_probe_extension(eid);

	return (probe.error == SBI_SUCCESS) && (probe.value != 0);
}

static int sbi_console_init(void)
{
	printk_hook_fn_t out;

	if (IS_ENABLED(CONFIG_RISCV_SBI_DBCN_CONSOLE) && sbi_console_available(SBI_EXT_DBCN)) {
		out = sbi_dbcn_out;
	} else if (IS_ENABLED(CONFIG_RISCV_SBI_LEGACY_CONSOLE) &&
		   sbi_console_available(SBI_EXT_0_1_CONSOLE_PUTCHAR)) {
		out = sbi_legacy_out;
	} else {
		return -ENOTSUP;
	}

	if (IS_ENABLED(CONFIG_PRINTK)) {
		__printk_hook_install(out);
	}
	if (IS_ENABLED(CONFIG_STDOUT_CONSOLE)) {
		__stdout_hook_install(out);
	}

	return 0;
}

SYS_INIT(sbi_console_init, EARLY, CONFIG_CONSOLE_INIT_PRIORITY);
