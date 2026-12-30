/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Espressif Systems (Shanghai) Co., Ltd.
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/linker/linker-defs.h>
#include <zephyr/ztest.h>

#include "reloc_region.h"

#define HEAP_SIZE       1024U
#define SLAB_BLOCK_SIZE 64U

static __noinit uint8_t var_file6_noinit[64];
K_HEAP_DEFINE_STATIC(file6_heap, HEAP_SIZE);
K_MEM_SLAB_DEFINE_STATIC(file6_slab, SLAB_BLOCK_SIZE, 4, 4);

static void check_noinit_buffer(uint8_t *buf, size_t size)
{
	static uint8_t expected[HEAP_SIZE / 2U];

	zassert_between_inclusive((uintptr_t)buf, (uintptr_t)&NOINIT_RELOC_START,
				  (uintptr_t)&NOINIT_RELOC_END - size, "%p not in noinit region",
				  (void *)buf);
	if (IS_ENABLED(CONFIG_TEST_RELOCATE_NOINIT_TO_EXTMEM)) {
		zassert_false(IN_RANGE((uintptr_t)buf, (uintptr_t)_image_ram_start,
				       (uintptr_t)_image_ram_end - 1U),
			      "%p is in internal RAM", (void *)buf);
	}

	memset(expected, 0xa5, sizeof(expected));
	memcpy(buf, expected, size);
	zassert_mem_equal(buf, expected, size);
}

ZTEST(code_relocation, test_noinit_variable)
{
	check_noinit_buffer(var_file6_noinit, sizeof(var_file6_noinit));
}

ZTEST(code_relocation, test_noinit_kernel_objects)
{
	void *mem;

	mem = k_heap_alloc(&file6_heap, HEAP_SIZE / 2U, K_NO_WAIT);
	zassert_not_null(mem);
	check_noinit_buffer(mem, HEAP_SIZE / 2U);
	k_heap_free(&file6_heap, mem);

	zassert_ok(k_mem_slab_alloc(&file6_slab, &mem, K_NO_WAIT));
	check_noinit_buffer(mem, SLAB_BLOCK_SIZE);
	k_mem_slab_free(&file6_slab, mem);
}
