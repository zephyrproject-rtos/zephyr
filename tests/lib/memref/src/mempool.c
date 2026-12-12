/*
 * Copyright (c) 2026, Måns Ansgariusson <mansgariusson@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <zephyr/kernel.h>

#include "memref_testcases.h"

#define MEMPOOL_ALIGN 64

MEMREF_K_HEAP_DEFINE(mempool_backend, 4096, MEMPOOL_ALIGN);

static void *mempool_alloc(void)
{
	return memref_alloc(&mempool_backend, 64);
}

ZTEST_SUITE(memref_mempool, NULL, NULL, NULL, NULL, NULL);
MEMREF_VARLEN_TESTCASES(memref_mempool, &mempool_backend, mempool_alloc, MEMPOOL_ALIGN);
