/*
 * Copyright (c) 2026 Dhruv Menon <dhruvmenon1104@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdint.h>
#include <zephyr/llext/symbol.h>

/* Turned into an SHN_ABS symbol by abs_sym.py */
extern const char abs_value[];

/* A data word, as a pc-relative reference cannot reach it from the heap */
static const void *const volatile abs_ref = abs_value;

int abs_get(void)
{
	return (int)(uintptr_t)abs_ref;
}
EXPORT_SYMBOL(abs_get);
