/*
 * Copyright 2026 Arm Limited and/or its affiliates <open-source-office@arm.com>
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <zephyr/arch/cpu.h>
#include <zephyr/arch/cpuid.h>
#include <zephyr/shell/shell.h>
#include <zephyr/shell/shell_string_conv.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/printk.h>
#include <zephyr/sys/util.h>

#define HEX64_SIZE (2U * sizeof(uint64_t) + 1U)

static void format_hex64(uint64_t value, char hex[HEX64_SIZE])
{
	uint8_t bytes[sizeof(value)];

	sys_put_be64(value, bytes);
	(void)bin2hex(bytes, sizeof(bytes), hex, HEX64_SIZE);
}

static int cmd_list(const struct shell *sh, size_t argc, char **argv)
{
	struct arch_cpuid_info info;
	int err;

	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	shell_print(sh, "CPU  Profile         Model");
	for (uint32_t cpu = 0U; cpu < arch_num_cpus(); cpu++) {
		err = arch_cpuid_info_get(cpu, &info);
		if (err == -EAGAIN) {
			shell_print(sh, "%-4u %-15s %s", cpu, "-", "not captured");
			continue;
		}
		if (err != 0) {
			shell_error(sh, "CPU %u identity query failed: %d", cpu, err);
			return err;
		}
		shell_print(sh, "%-4u %-15s %s", cpu,
			    info.profile_name != NULL ? info.profile_name : "unknown",
			    info.core_name != NULL ? info.core_name : "unknown");
	}
	return 0;
}

static int get_cpu_info(const struct shell *sh, size_t argc, char **argv,
			struct arch_cpuid_info *info)
{
	uint32_t cpu_index = ARCH_CPUID_CPU_CURRENT;
	int err = 0;

	if (argc > 1U) {
		unsigned long cpu = shell_strtoul(argv[1], 10, &err);

		if (err == 0 && cpu >= arch_num_cpus()) {
			err = -EINVAL;
		}
		if (err != 0) {
			shell_error(sh, "CPU selection failed: %d", err);
			return err;
		}
		cpu_index = (uint32_t)cpu;
	}

	err = arch_cpuid_info_get(cpu_index, info);
	if (err != 0) {
		shell_error(sh, "CPU identity query failed (%d)", err);
	}
	return err;
}

static int cmd_show(const struct shell *sh, size_t argc, char **argv)
{
	struct arch_cpuid_info info;
	char hex[HEX64_SIZE];
	int err = get_cpu_info(sh, argc, argv, &info);

	if (err != 0) {
		return err;
	}

	shell_print(sh, "CPU index        : %u", info.cpu_index);
	format_hex64(info.hardware_id, hex);
	shell_print(sh, "Hardware ID      : 0x%s", hex);
	format_hex64(info.model_id, hex);
	shell_print(sh, "Model ID         : 0x%s", hex);
	shell_print(sh, "Vendor           : %s",
		    info.vendor_name != NULL ? info.vendor_name : "unknown");
	shell_print(sh, "Core             : %s",
		    info.core_name != NULL ? info.core_name : "unknown");
	shell_print(sh, "Profile          : %s",
		    info.profile_name != NULL ? info.profile_name : "unknown");
#if defined(CONFIG_ARM64)
	shell_print(sh, "Variant          : %u", info.arch.variant);
	shell_print(sh, "Revision         : %u", info.arch.revision);
#endif
	if (info.pa_bits != 0U) {
		shell_print(sh, "Physical address : %u bits", info.pa_bits);
	} else {
		shell_print(sh, "Physical address : unknown");
	}
	return 0;
}

static int cmd_show_raw(const struct shell *sh, size_t argc, char **argv)
{
	struct arch_cpuid_info info;
	char hex[HEX64_SIZE];
	size_t i;
	int err = get_cpu_info(sh, argc, argv, &info);

	if (err != 0) {
		return err;
	}

	shell_print(sh, "Register             Raw value");
	for (i = 0U; i < ARCH_CPUID_RAW_MAX_COUNT; i++) {
		struct arch_cpuid_raw entry;

		err = arch_cpuid_raw_get(info.cpu_index, i, &entry);
		if (err == -ENOENT) {
			break;
		}
		if (err != 0) {
			shell_error(sh, "Raw register query failed (%d)", err);
			return err;
		}
		format_hex64(entry.value, hex);
		shell_print(sh, "%-20s 0x%s", entry.name, hex);
	}
	shell_print(sh, "Raw registers: %u", (uint32_t)i);
	return 0;
}

SHELL_STATIC_SUBCMD_SET_CREATE(show_commands,
			       SHELL_CMD_ARG(raw, NULL, "Show raw ID registers: raw [cpu]",
					     cmd_show_raw, 1, 1),
			       SHELL_SUBCMD_SET_END);

SHELL_STATIC_SUBCMD_SET_CREATE(cpuid_commands,
			       SHELL_CMD_ARG(list, NULL, "List configured CPUs and stored identity",
					     cmd_list, 1, 0),
			       SHELL_CMD_ARG(show, &show_commands, "Show CPU identity: show [cpu]",
					     cmd_show, 1, 1),
			       SHELL_SUBCMD_SET_END);
SHELL_CMD_REGISTER(cpuid, &cpuid_commands, "Architectural CPU identification", NULL);

int main(void)
{
	printk("CPU identification shell ready. Use 'cpuid list' or 'cpuid show [raw] [cpu]'.\n");
	return 0;
}
