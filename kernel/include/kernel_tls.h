/*
 * Copyright (c) 2020 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Kernel Thread Local Storage APIs.
 *
 * Kernel APIs related to thread local storage.
 */

#ifndef ZEPHYR_KERNEL_INCLUDE_KERNEL_TLS_H_
#define ZEPHYR_KERNEL_INCLUDE_KERNEL_TLS_H_

#include <zephyr/linker/linker-defs.h>

/**
 * @brief Return the total size of TLS data/bss areas
 *
 * This returns the total size of thread local storage (TLS)
 * data and bss areas as defined in the linker script.
 * Note that this does not include any architecture specific
 * bits required for proper functionality of TLS.
 *
 * @return Total size of TLS data/bss areas
 */
static inline FUNC_NO_STACK_PROTECTOR size_t z_tls_data_size(void)
{
	const uintptr_t tdata_size = (uintptr_t)__tdata_end - (uintptr_t)__tdata_start;
	const uintptr_t tbss_size = (uintptr_t)__tbss_end - (uintptr_t)__tbss_start;

	size_t size = (size_t)tdata_size + (size_t)tbss_size;

#if defined(CONFIG_STACK_CANARIES_TLS_PREPEND)
	const uintptr_t stack_chk_size = (uintptr_t)__stack_chk_end - (uintptr_t)__stack_chk_start;

	size += (size_t)stack_chk_size;
#endif
	return size;
}

/**
 * @brief Copy the TLS data/bss areas into destination
 *
 * This copies the TLS data into destination and clear the area
 * of TLS bss size after the data section.
 *
 * @param dest Pointer to destination
 */
static inline FUNC_NO_STACK_PROTECTOR void z_tls_copy(char *dest)
{
	const uintptr_t tdata_size = (uintptr_t)__tdata_end - (uintptr_t)__tdata_start;
	const uintptr_t tbss_size = (uintptr_t)__tbss_end - (uintptr_t)__tbss_start;

#if defined(CONFIG_STACK_CANARIES_TLS_PREPEND)
	const uintptr_t stack_chk_size = (uintptr_t)__stack_chk_end - (uintptr_t)__stack_chk_start;

	/* Copy .stack_chk.guard and .tdata separately since the linker may insert
	 * padding between sections.
	 */
	memcpy(dest, __stack_chk_start, (size_t)stack_chk_size);
	dest += (size_t)stack_chk_size;

	memcpy(dest, __tdata_start, (size_t)tdata_size);
	dest += (size_t)tdata_size;
#else
	/* Copy initialized data (tdata) */
	memcpy(dest, __tdata_start, (size_t)tdata_size);
	dest += (size_t)tdata_size;
#endif
	/* Clear BSS data (tbss) */
	memset(dest, 0, (size_t)tbss_size);
}

#endif /* ZEPHYR_KERNEL_INCLUDE_KERNEL_TLS_H_ */
