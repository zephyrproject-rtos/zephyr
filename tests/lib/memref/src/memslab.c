/*
 * Copyright (c) 2026, Måns Ansgariusson <mansgariusson@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <zephyr/kernel.h>

#include "memref_testcases.h"

MEMREF_K_MEM_SLAB_DEFINE(memslab_backend, 128, 10, 8);

static void *memslab_alloc(void)
{
	return memref_block_alloc(&memslab_backend);
}

ZTEST_SUITE(memref_memslab, NULL, NULL, NULL, NULL, NULL);
MEMREF_BLOCK_TESTCASES(memref_memslab, memslab_alloc, 10, 8);

MEMREF_K_MEM_SLAB_DEFINE(memslab_wide_backend, 100, 4, 64);

static void *memslab_wide_alloc(void)
{
	return memref_block_alloc(&memslab_wide_backend);
}

ZTEST_SUITE(memref_memslab_wide, NULL, NULL, NULL, NULL, NULL);
MEMREF_BLOCK_TESTCASES(memref_memslab_wide, memslab_wide_alloc, 4, 64);
