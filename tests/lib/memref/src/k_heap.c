/*
 * Copyright (c) 2026, Måns Ansgariusson <mansgariusson@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <zephyr/kernel.h>

#include "memref_testcases.h"

#define HEAP_ALIGN 64

MEMREF_K_HEAP_DEFINE(k_heap_backend, 4096, HEAP_ALIGN);

static void *k_heap_backend_alloc(void)
{
	return memref_alloc(&k_heap_backend, 64);
}

ZTEST_SUITE(memref_k_heap, NULL, NULL, NULL, NULL, NULL);
MEMREF_VARLEN_TESTCASES(memref_k_heap, &k_heap_backend, k_heap_backend_alloc, HEAP_ALIGN);
