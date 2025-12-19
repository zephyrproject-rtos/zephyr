/*
 * Copyright (c) 2026 Måns Ansgariusson <mansgariusson@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef MEMREF_TESTCASES_H_
#define MEMREF_TESTCASES_H_

#include <zephyr/sys/memref.h>
#include <zephyr/ztest.h>

extern const struct memref_backend mempool_backend;
extern const struct memref_block_backend memslab_backend;

typedef void *(*memref_test_alloc_t)(void);

void memref_test_independent_allocs(memref_test_alloc_t alloc);
void memref_test_stress_allocs(memref_test_alloc_t alloc);

void memref_test_varied_sizes(const struct memref_backend *be, size_t align);

void memref_test_payload_rw(memref_test_alloc_t alloc);
void memref_test_exhaustion(memref_test_alloc_t alloc, size_t capacity);
void memref_test_full_reuse(memref_test_alloc_t alloc, size_t capacity, size_t align);

#define MEMREF_TESTCASES(suite, alloc)						\
	ZTEST(suite, test_independent_allocs)					\
	{									\
		memref_test_independent_allocs(alloc);				\
	}									\
	ZTEST(suite, test_stress_allocs)					\
	{									\
		memref_test_stress_allocs(alloc);				\
	}

#define MEMREF_VARLEN_TESTCASES(suite, be, alloc, align)			\
	MEMREF_TESTCASES(suite, alloc)						\
	ZTEST(suite, test_varied_sizes)						\
	{									\
		memref_test_varied_sizes(be, align);				\
	}

#define MEMREF_BLOCK_TESTCASES(suite, alloc, capacity, align)			\
	MEMREF_TESTCASES(suite, alloc)						\
	ZTEST(suite, test_payload_rw)						\
	{									\
		memref_test_payload_rw(alloc);					\
	}									\
	ZTEST(suite, test_exhaustion)						\
	{									\
		memref_test_exhaustion(alloc, capacity);			\
	}									\
	ZTEST(suite, test_full_reuse)						\
	{									\
		memref_test_full_reuse(alloc, capacity, align);			\
	}

#endif /* MEMREF_TESTCASES_H_ */
