/*
 * Copyright (c) 2022 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_INCLUDE_LINKER_UTILS_H_
#define ZEPHYR_INCLUDE_LINKER_UTILS_H_

#include <stdbool.h>
#include <stddef.h>
#include <zephyr/toolchain.h>
#include <zephyr/sys/iterable_sections.h>

/**
 * @brief Read-only memory region outside of the default rodata region.
 *
 * Registered with LINKER_RODATA_REGION_DEFINE().
 */
struct linker_rodata_region {
	/** First byte of the region. */
	const char *start;
	/** First byte after the region. */
	const char *end;
};

/**
 * @brief Register a read-only memory region for linker_is_in_rodata().
 *
 * Use it for memory that holds constant data, such as strings, outside of
 * the default rodata region, for example a section placed in external
 * memory-mapped flash. Requires @kconfig{CONFIG_LINKER_RODATA_REGIONS}.
 *
 * The memory must stay readable and unchanged for as long as the program
 * runs: deferred logging keeps pointers to strings in it instead of copies.
 *
 * @param name Name of the registration, unique within the file.
 * @param start_sym Linker symbol at the first byte of the region.
 * @param end_sym Linker symbol at the first byte after the region.
 */
#define LINKER_RODATA_REGION_DEFINE(name, start_sym, end_sym)                                      \
	extern char start_sym[];                                                                   \
	extern char end_sym[];                                                                     \
	static const STRUCT_SECTION_ITERABLE(linker_rodata_region, name) = {                       \
		.start = start_sym,                                                                \
		.end = end_sym,                                                                    \
	}

/**
 * @brief Check if address is in a read only section.
 *
 * Checks the default .rodata region and, with
 * @kconfig{CONFIG_LINKER_RODATA_REGIONS}, the regions registered with
 * LINKER_RODATA_REGION_DEFINE(). Rodata sections relocated by
 * zephyr_code_relocate(LOCATION ..._RODATA) are registered by
 * gen_relocate_app.py, so string literals in them are still recognised
 * as read-only by cbprintf. This prevents the deferred-logging packager
 * from NULLing their pointers and appending copies that downstream IPC
 * log transports may not reconstruct correctly.
 *
 * @param addr Address.
 *
 * @return True if address identified within any read only section.
 */
static inline bool linker_is_in_rodata(const void *addr)
{
#if defined(CONFIG_ARM) || defined(CONFIG_ARC) || defined(CONFIG_X86) || \
	defined(CONFIG_ARM64) || defined(CONFIG_RISCV) || defined(CONFIG_SPARC) || \
	defined(CONFIG_MIPS) || defined(CONFIG_XTENSA) || defined(CONFIG_RX) || \
	defined(CONFIG_OPENRISC)
	extern char __rodata_region_start[];
	extern char __rodata_region_end[];

	if (((const char *)addr >= (const char *)__rodata_region_start) &&
	    ((const char *)addr < (const char *)__rodata_region_end)) {
		return true;
	}
#endif

#ifdef CONFIG_LINKER_RODATA_REGIONS
	STRUCT_SECTION_FOREACH(linker_rodata_region, region) {
		if (((const char *)addr >= region->start) && ((const char *)addr < region->end)) {
			return true;
		}
	}
#endif

	return false;
}

#endif /* ZEPHYR_INCLUDE_LINKER_UTILS_H_ */
