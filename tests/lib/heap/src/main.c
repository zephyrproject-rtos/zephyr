/*
 * Copyright (c) 2019 Intel Corporation
 * Copyright (c) 2026 Qualcomm Technologies, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <zephyr/kernel.h>
#include <zephyr/ztest.h>
#include <zephyr/ztest_error_hook.h>
#include <zephyr/sys/sys_heap.h>
#include <zephyr/sys/heap_listener.h>
#include <inttypes.h>

/**
 * @defgroup lib_heap_tests Sys Heap Allocator Tests
 * @ingroup all_tests
 * @{
 * @}
 */

/* Guess at a value for heap size based on available memory on the
 * platform, with workarounds.
 */

#if defined(CONFIG_SOC_AN521) && defined(CONFIG_QEMU_TARGET)
/* mps2/an521 blows up if allowed to link into large area, even though
 * the link is successful and it claims the memory is there.  We get
 * hard faults on boot in qemu before entry to cstart() once MEMSZ is
 * allowed to get near 256kb.
 */
# define MEMSZ (192 * 1024)
#elif defined(CONFIG_ARCH_POSIX)
/* POSIX arch based targets don't support DT_CHOSEN_SRAM_SIZE at all (because
 * they can link anything big enough to fit on the host), so just use a
 * reasonable value.
 */
# define MEMSZ (2 * 1024 * 1024)
#elif defined(CONFIG_SOC_ARC_EMSDP) || defined(CONFIG_SOC_EMSK)
/* Various ARC platforms set CONFIG_SRAM_SIZE to 16-128M, but have a
 * much lower limit of (32-64k) in their linker scripts.  Pick a
 * conservative fallback.
 */
# define MEMSZ (16 * 1024)
#else
# define MEMSZ DT_CHOSEN_SRAM_SIZE
#endif

#define BIG_HEAP_SZ MIN(256 * 1024, MEMSZ / 3)
#define SMALL_HEAP_SZ MIN(BIG_HEAP_SZ, 2048)

#define SCRATCH_SZ (sizeof(heapmem) / 2)

/* The test memory.  Make them pointer arrays for robust alignment
 * behavior
 */
void *heapmem[BIG_HEAP_SZ / sizeof(void *)];
void *scratchmem[SCRATCH_SZ / sizeof(void *)];
/* Chunk aligned memory buffer for predictable behaviour */
static uint8_t alignedmem[4096] __aligned(8);

/* How many alloc/free operations are tested on each heap.  Two per
 * byte of heap sounds about right to get exhaustive coverage without
 * blowing too many cycles
 */
#define ITERATION_COUNT (2 * SMALL_HEAP_SZ)

/* Simple dumb hash function of the size and address */
static size_t fill_token(void *p, size_t sz)
{
	size_t pi = (size_t) p;

	return (pi * sz) ^ ((sz ^ 0xea6d) * ((pi << 11) | (pi >> 21)));
}

/* Puts markers at the start and end of a block to ensure that nothing
 * scribbled on it while it was allocated.  The first word is the
 * block size.  The second and last (if they fits) are a hashed "fill
 * token"
 */
static void fill_block(void *p, size_t sz)
{
	if (p == NULL) {
		return;
	}

	size_t tok = fill_token(p, sz);

	((size_t *)p)[0] = sz;

	if (sz >= 2 * sizeof(size_t)) {
		((size_t *)p)[1] = tok;
	}

	if (sz > 3*sizeof(size_t)) {
		((size_t *)p)[sz / sizeof(size_t) - 1] = tok;
	}
}

/* Checks markers just before freeing a block */
static void check_fill(void *p)
{
	size_t sz = ((size_t *)p)[0];
	size_t tok = fill_token(p, sz);

	zassert_true(sz > 0, "");

	if (sz >= 2 * sizeof(size_t)) {
		zassert_true(((size_t *)p)[1] == tok, "");
	}

	if (sz > 3 * sizeof(size_t)) {
		zassert_true(((size_t *)p)[sz / sizeof(size_t) - 1] == tok, "");
	}
}

void *testalloc(void *arg, size_t bytes)
{
	void *ret = sys_heap_alloc(arg, bytes);

	if (ret != NULL) {
		/* White box: the heap internals will allocate memory
		 * in 8 chunk units, no more than needed, but with a
		 * header prepended that is 4 or 8 bytes.  Use this to
		 * validate the block_size predicate.
		 */
		size_t blksz = sys_heap_usable_size(arg, ret);
		size_t addr = (size_t) ret;
		size_t chunk = ROUND_DOWN(addr - 1, 8);
		size_t hdr = addr - chunk;
		size_t expect = ROUND_UP(bytes + hdr, 8) - hdr;

		zassert_equal(blksz, expect,
			      "wrong size block returned bytes = %zu ret = %zu",
			      bytes, blksz);
	}

	fill_block(ret, bytes);
	sys_heap_validate(arg);
	return ret;
}

void testfree(void *arg, void *p)
{
	check_fill(p);
	sys_heap_free(arg, p);
	sys_heap_validate(arg);
}

static void log_result(size_t sz, struct z_heap_stress_result *r)
{
	uint32_t tot = r->total_allocs + r->total_frees;
	uint32_t avg = (uint32_t)((r->accumulated_in_use_bytes + tot/2) / tot);
	uint32_t avg_pct = (uint32_t)((100ULL * avg + sz / 2) / sz);
	uint32_t succ_pct = ((100ULL * r->successful_allocs + r->total_allocs / 2)
			  / r->total_allocs);

	TC_PRINT("successful allocs: %d/%d (%d%%), frees: %d,"
		 "  avg usage: %d/%d (%d%%)\n",
		 r->successful_allocs, r->total_allocs, succ_pct,
		 r->total_frees, avg, (int) sz, avg_pct);
}

/**
 * @brief Stress a small heap with many allocate and free operations.
 *
 * @details
 * Runs the stress harness over a small heap at a 50% fill target. Every
 * allocation checks sys_heap_usable_size() against the block size the
 * allocator must have produced, and the heap is validated after each
 * operation.
 *
 * @ingroup lib_heap_tests
 * @see sys_heap_usable_size()
 * @verifies ZEP-SRS-9-22
 * @verifies ZEP-SRS-9-50
 */
ZTEST(lib_heap, test_small_heap)
{
	struct sys_heap heap;
	struct z_heap_stress_result result;

	TC_PRINT("Testing small (%d byte) heap\n", (int) SMALL_HEAP_SZ);

	sys_heap_init(&heap, heapmem, SMALL_HEAP_SZ);
	zassert_true(sys_heap_validate(&heap), "");
	sys_heap_stress(testalloc, testfree, &heap,
			SMALL_HEAP_SZ, ITERATION_COUNT,
			scratchmem, sizeof(scratchmem),
			50, &result);

	log_result(SMALL_HEAP_SZ, &result);
}

/* Very similar, but tests a fragmentation runaway scenario where we
 * target 100% fill and end up breaking memory up into maximally
 * fragmented blocks (i.e. small allocations always grab and split the
 * bigger chunks).  Obviously success rates in alloc will be very low,
 * but consistency should still be maintained.  Paradoxically, fill
 * level is not much better than the 50% target due to all the
 * fragmentation overhead (also the way we do accounting: we are
 * counting bytes requested, so if you ask for a 3 byte block and
 * receive a 8 byte minimal chunk, we still count that as 5 bytes of
 * waste).
 */
ZTEST(lib_heap, test_fragmentation)
{
	struct sys_heap heap;
	struct z_heap_stress_result result;

	TC_PRINT("Testing maximally fragmented (%d byte) heap\n",
		 (int) SMALL_HEAP_SZ);

	sys_heap_init(&heap, heapmem, SMALL_HEAP_SZ);
	zassert_true(sys_heap_validate(&heap), "");
	sys_heap_stress(testalloc, testfree, &heap,
			SMALL_HEAP_SZ, ITERATION_COUNT,
			scratchmem, sizeof(scratchmem),
			100, &result);

	log_result(SMALL_HEAP_SZ, &result);
}

/**
 * @brief Stress a heap large enough to use the big-heap block format.
 *
 * @details
 * The heap block format changes for heaps with more than 2^15 chunks, so
 * run the same stress harness, including the sys_heap_usable_size() check
 * on every allocation, over a heap in that range.
 *
 * @ingroup lib_heap_tests
 * @see sys_heap_usable_size()
 * @verifies ZEP-SRS-9-22
 * @verifies ZEP-SRS-9-50
 */
ZTEST(lib_heap, test_big_heap)
{
	struct sys_heap heap;
	struct z_heap_stress_result result;

	if (IS_ENABLED(CONFIG_SYS_HEAP_SMALL_ONLY)) {
		TC_PRINT("big heap support is disabled\n");
		ztest_test_skip();
	}

	TC_PRINT("Testing big (%d byte) heap\n", (int) BIG_HEAP_SZ);

	sys_heap_init(&heap, heapmem, BIG_HEAP_SZ);
	zassert_true(sys_heap_validate(&heap), "");
	sys_heap_stress(testalloc, testfree, &heap,
			BIG_HEAP_SZ, ITERATION_COUNT,
			scratchmem, sizeof(scratchmem),
			100, &result);

	log_result(BIG_HEAP_SZ, &result);
}

/* Simple clobber detection */
void realloc_fill_block(uint8_t *p, size_t sz)
{
	uint8_t val = (uint8_t)((uintptr_t)p >> 3);

	for (int i = 0; i < sz; i++) {
		p[i] = (uint8_t)(val + i);
	}
}

bool realloc_check_block(uint8_t *data, uint8_t *orig, size_t sz)
{
	uint8_t val = (uint8_t)((uintptr_t)orig >> 3);

	for (int i = 0; i < sz; i++) {
		if (data[i] != (uint8_t)(val + i)) {
			return false;
		}
	}
	return true;
}

ZTEST(lib_heap, test_realloc)
{
	struct sys_heap heap;
	void *p1, *p2, *p3;

	/* Note whitebox assumption: allocation goes from low address
	 * to high in an empty heap.
	 */

	sys_heap_init(&heap, heapmem, SMALL_HEAP_SZ);

	/* Allocate from an empty heap, then expand, validate that it
	 * happens in place.
	 */
	p1 = sys_heap_alloc(&heap, 64);
	realloc_fill_block(p1, 64);
	p2 = sys_heap_realloc(&heap, p1, 128);

	zassert_true(sys_heap_validate(&heap), "invalid heap");
	zassert_true(p1 == p2,
		     "Realloc should have expanded in place %p -> %p",
		     p1, p2);
	zassert_true(realloc_check_block(p2, p1, 64), "data changed");

	/* Allocate two blocks, then expand the first, validate that
	 * it moves.
	 */
	p1 = sys_heap_alloc(&heap, 64);
	realloc_fill_block(p1, 64);
	p2 = sys_heap_alloc(&heap, 64);
	realloc_fill_block(p2, 64);
	p3 = sys_heap_realloc(&heap, p1, 128);

	zassert_true(sys_heap_validate(&heap), "invalid heap");
	zassert_true(p1 != p2,
		     "Realloc should have moved %p", p1);
	zassert_true(realloc_check_block(p2, p2, 64), "data changed");
	zassert_true(realloc_check_block(p3, p1, 64), "data changed");

	/* Allocate, then shrink.  Validate that it does not move. */
	p1 = sys_heap_alloc(&heap, 128);
	realloc_fill_block(p1, 128);
	p2 = sys_heap_realloc(&heap, p1, 64);

	zassert_true(sys_heap_validate(&heap), "invalid heap");
	zassert_true(p1 == p2,
		     "Realloc should have shrunk in place %p -> %p",
		     p1, p2);
	zassert_true(realloc_check_block(p2, p1, 64), "data changed");

	/* Allocate two blocks, then expand the first within a chunk.
	 * validate that it doesn't move. We assume CHUNK_UNIT == 8.
	 */
	p1 = sys_heap_alloc(&heap, 61);
	realloc_fill_block(p1, 61);
	p2 = sys_heap_alloc(&heap, 80);
	realloc_fill_block(p2, 80);
	p3 = sys_heap_realloc(&heap, p1, 64);

	zassert_true(sys_heap_validate(&heap), "invalid heap");
	zassert_true(p1 == p3,
		     "Realloc should have expanded in place %p -> %p",
		     p1, p3);
	zassert_true(realloc_check_block(p3, p1, 61), "data changed");

	/* Corner case with sys_heap_aligned_realloc() on 32-bit targets
	 * where actual memory doesn't match with given pointer
	 * (align_gap != 0).
	 */
	p1 = sys_heap_aligned_alloc(&heap, 8, 32);
	realloc_fill_block(p1, 32);
	p2 = sys_heap_alloc(&heap, 32);
	realloc_fill_block(p2, 32);
	p3 = sys_heap_aligned_realloc(&heap, p1, 8, 36);

	zassert_true(sys_heap_validate(&heap), "invalid heap");
	zassert_true(realloc_check_block(p3, p1, 32), "data changed");
	zassert_true(realloc_check_block(p2, p2, 32), "data changed");
	realloc_fill_block(p3, 36);
	zassert_true(sys_heap_validate(&heap), "invalid heap");
	zassert_true(p1 != p3,
		     "Realloc should have moved %p", p1);

	/* Test realloc with increasing alignment */
	p1 = sys_heap_aligned_alloc(&heap, 32, 32);
	p2 = sys_heap_aligned_alloc(&heap, 8, 32);
	p3 = sys_heap_aligned_realloc(&heap, p2, 8, 16);
	zassert_true(sys_heap_validate(&heap), "invalid heap");
	zassert_true(p2 == p3,
		     "Realloc should have expanded in place %p -> %p",
		     p2, p3);
	p3 = sys_heap_aligned_alloc(&heap, 32, 8);
	zassert_true(sys_heap_validate(&heap), "invalid heap");
	zassert_true(p2 != p3,
		     "Realloc should have moved %p", p2);
}

#ifdef CONFIG_SYS_HEAP_LISTENER
static struct sys_heap listener_heap;
static uintptr_t listener_heap_id;
static void *listener_mem;

static void heap_alloc_cb(uintptr_t heap_id, void *mem, size_t bytes)
{
	listener_heap_id = heap_id;
	listener_mem = mem;

	TC_PRINT("Heap 0x%" PRIxPTR ", alloc %p, size %u\n",
		 heap_id, mem, (uint32_t)bytes);
}

static void heap_free_cb(uintptr_t heap_id, void *mem, size_t bytes)
{
	listener_heap_id = heap_id;
	listener_mem = mem;

	TC_PRINT("Heap 0x%" PRIxPTR ", free %p, size %u\n",
		 heap_id, mem, (uint32_t)bytes);
}
#endif /* CONFIG_SYS_HEAP_LISTENER */

/**
 * @brief Verify heap event listener registration and notification.
 *
 * @details
 * Registers allocation and free listeners for one heap, checks each
 * allocation and release reports the heap identifier and the affected
 * block to the registered callback, then checks an unregistered listener
 * is no longer notified.
 *
 * @ingroup lib_heap_tests
 * @see heap_listener_register()
 * @see heap_listener_unregister()
 * @verifies ZEP-SRS-9-23
 * @verifies ZEP-SRS-9-24
 * @verifies ZEP-SRS-9-25
 */
ZTEST(lib_heap, test_heap_listeners)
{
#ifdef CONFIG_SYS_HEAP_LISTENER
	void *mem;

	HEAP_LISTENER_ALLOC_DEFINE(heap_event_alloc,
				   HEAP_ID_FROM_POINTER(&listener_heap),
				   heap_alloc_cb);

	HEAP_LISTENER_FREE_DEFINE(heap_event_free,
				  HEAP_ID_FROM_POINTER(&listener_heap),
				  heap_free_cb);

	sys_heap_init(&listener_heap, heapmem, SMALL_HEAP_SZ);

	/* Register listeners */
	heap_listener_register(&heap_event_alloc);
	heap_listener_register(&heap_event_free);

	/*
	 * Note that sys_heap may allocate a bigger size than requested
	 * due to how sys_heap works. So checking whether the allocated
	 * size equals to the requested size does not work.
	 */

	/* Alloc/free operations without explicit alignment */
	mem = sys_heap_alloc(&listener_heap, 32U);

	zassert_equal(listener_heap_id,
		      HEAP_ID_FROM_POINTER(&listener_heap),
		      "Heap ID mismatched: %p != %p", (void *)listener_heap_id,
		      &listener_heap);
	zassert_equal(listener_mem, mem,
		      "Heap allocated pointer mismatched: %p != %p",
		      listener_mem, mem);

	sys_heap_free(&listener_heap, mem);
	zassert_equal(listener_heap_id,
		      HEAP_ID_FROM_POINTER(&listener_heap),
		      "Heap ID mismatched: %p != %p", (void *)listener_heap_id,
		      &listener_heap);
	zassert_equal(listener_mem, mem,
		      "Heap allocated pointer mismatched: %p != %p",
		      listener_mem, mem);

	/* Alloc/free operations with explicit alignment */
	mem = sys_heap_aligned_alloc(&listener_heap, 128U, 32U);

	zassert_equal(listener_heap_id,
		      HEAP_ID_FROM_POINTER(&listener_heap),
		      "Heap ID mismatched: %p != %p", (void *)listener_heap_id,
		      &listener_heap);
	zassert_equal(listener_mem, mem,
		      "Heap allocated pointer mismatched: %p != %p",
		      listener_mem, mem);

	sys_heap_free(&listener_heap, mem);
	zassert_equal(listener_heap_id,
		      HEAP_ID_FROM_POINTER(&listener_heap),
		      "Heap ID mismatched: %p != %p", (void *)listener_heap_id,
		      &listener_heap);
	zassert_equal(listener_mem, mem,
		      "Heap allocated pointer mismatched: %p != %p",
		      listener_mem, mem);

	/* Unregistered listeners are no longer notified */
	heap_listener_unregister(&heap_event_alloc);
	heap_listener_unregister(&heap_event_free);

	listener_mem = NULL;
	mem = sys_heap_alloc(&listener_heap, 32U);
	zassert_not_null(mem, "allocation failed");
	zassert_is_null(listener_mem,
			"unregistered alloc listener was notified");

	sys_heap_free(&listener_heap, mem);
	zassert_is_null(listener_mem,
			"unregistered free listener was notified");

#else /* CONFIG_SYS_HEAP_LISTENER */
	ztest_test_skip();
#endif /* CONFIG_SYS_HEAP_LISTENER */
}

static int find_maximum_single_allocation(struct sys_heap *heap, int base_size)
{
	void *mem;

	for (int i = base_size + 16; i > 0; i--) {
		mem = sys_heap_alloc(heap, i);
		if (mem) {
			sys_heap_free(heap, mem);
			return i;
		}
	}
	return 0;
}

ZTEST(lib_heap, test_heap_overhead)
{
	int16_t base_heap_sizes[] = {64, 128, 256, 512, 1024, 2048};
	struct sys_heap heap;
	int base;
	int no_overhead;
	int min_overhead;
	int min_size_for;

	TC_PRINT("Base |  Raw | Z_HEAP_MIN_SIZE | Z_HEAP_MIN_SIZE_FOR\n");

	for (int i = 0; i < ARRAY_SIZE(base_heap_sizes); i++) {
		base = base_heap_sizes[i];

		if (base < Z_HEAP_MIN_SIZE) {
			/* Avoid assertions */
			no_overhead = 0;
		} else {
			sys_heap_init(&heap, alignedmem, base);
			no_overhead = find_maximum_single_allocation(&heap, base);
		}
		sys_heap_init(&heap, alignedmem, base + Z_HEAP_MIN_SIZE);
		min_overhead = find_maximum_single_allocation(&heap, base);
		sys_heap_init(&heap, alignedmem, Z_HEAP_MIN_SIZE_FOR(base));
		min_size_for = find_maximum_single_allocation(&heap, base);

		TC_PRINT("%4u | %4u | %15u | %19u\n", base, no_overhead, min_overhead,
			 min_size_for);

		zassert_true(min_size_for >= base,
			"Z_HEAP_MIN_SIZE_FOR(%d) could not allocate %d", base, base);
	}
}

/**
 * @brief Verify the largest allocatable block query tracks heap usage.
 *
 * @details
 * Checks sys_heap_get_largest_free_block() rejects null arguments, reports
 * a non-zero size on a fresh heap, a smaller size while a block is
 * allocated, and at least the original size after the block is freed.
 *
 * @ingroup lib_heap_tests
 * @see sys_heap_get_largest_free_block()
 * @verifies ZEP-SRS-9-21
 */
ZTEST(lib_heap, test_largest_free_block)
{
#ifdef CONFIG_SYS_HEAP_RUNTIME_STATS
	struct sys_heap heap;
	size_t before;
	size_t after;
	void *ptr;

	sys_heap_init(&heap, alignedmem, sizeof(alignedmem));

	/* Invalid arguments */
	zassert_equal(sys_heap_get_largest_free_block(NULL, &before),
		      -EINVAL, "");

	zassert_equal(sys_heap_get_largest_free_block(&heap, NULL),
		      -EINVAL, "");

	/* Initial heap state */
	zassert_equal(sys_heap_get_largest_free_block(&heap, &before),
		      0, "");

	zassert_true(before > 0,
		     "largest free block should be non-zero");

	/* Allocate some memory */
	ptr = sys_heap_alloc(&heap, 64);
	zassert_not_null(ptr, "");

	zassert_equal(sys_heap_get_largest_free_block(&heap, &after),
		      0, "");

	zassert_true(after < before,
		     "largest free block should decrease");

	/* Free memory */
	sys_heap_free(&heap, ptr);

	zassert_equal(sys_heap_get_largest_free_block(&heap, &after),
		      0, "");

	zassert_true(after >= before,
		     "largest free block should recover");
#else
	ztest_test_skip();
#endif
}

/**
 * @brief Verify the heap runtime statistics and the maximum reset.
 *
 * @details
 * On a fresh heap nothing is allocated and the whole arena is free. After
 * two allocations the allocated byte count grows and the maximum tracks
 * it; after freeing one block the maximum stays at the peak until
 * sys_heap_runtime_stats_reset_max() lowers it to the current allocation.
 *
 * @ingroup lib_heap_tests
 * @see sys_heap_runtime_stats_get()
 * @see sys_heap_runtime_stats_reset_max()
 * @verifies ZEP-SRS-9-19
 * @verifies ZEP-SRS-9-20
 */
ZTEST(lib_heap, test_runtime_stats)
{
#ifdef CONFIG_SYS_HEAP_RUNTIME_STATS
	struct sys_memory_stats stats;
	struct sys_heap heap;
	size_t peak;
	void *p1, *p2;

	sys_heap_init(&heap, alignedmem, sizeof(alignedmem));

	zassert_equal(sys_heap_runtime_stats_get(NULL, &stats), -EINVAL);
	zassert_equal(sys_heap_runtime_stats_get(&heap, NULL), -EINVAL);
	zassert_equal(sys_heap_runtime_stats_reset_max(NULL), -EINVAL);

	zassert_ok(sys_heap_runtime_stats_get(&heap, &stats));
	zassert_equal(stats.allocated_bytes, 0, "fresh heap has allocations");
	zassert_equal(stats.max_allocated_bytes, 0,
		      "fresh heap has an allocation maximum");
	zassert_true(stats.free_bytes > 0, "fresh heap reports no free memory");

	p1 = sys_heap_alloc(&heap, 64);
	p2 = sys_heap_alloc(&heap, 128);
	zassert_not_null(p1, "allocation failed");
	zassert_not_null(p2, "allocation failed");

	zassert_ok(sys_heap_runtime_stats_get(&heap, &stats));
	zassert_true(stats.allocated_bytes >= 64 + 128,
		     "allocated bytes below the outstanding allocations");
	zassert_equal(stats.max_allocated_bytes, stats.allocated_bytes,
		      "maximum does not track the only allocations");
	peak = stats.max_allocated_bytes;

	sys_heap_free(&heap, p2);

	zassert_ok(sys_heap_runtime_stats_get(&heap, &stats));
	zassert_true(stats.allocated_bytes < peak,
		     "free did not lower the allocated byte count");
	zassert_equal(stats.max_allocated_bytes, peak,
		      "maximum dropped without a reset");

	zassert_ok(sys_heap_runtime_stats_reset_max(&heap));

	zassert_ok(sys_heap_runtime_stats_get(&heap, &stats));
	zassert_equal(stats.max_allocated_bytes, stats.allocated_bytes,
		      "reset did not lower the maximum to the current usage");

	sys_heap_free(&heap, p1);
#else
	ztest_test_skip();
#endif
}

#if defined(CONFIG_SYS_HEAP_HARDENING_LEVEL) && (CONFIG_SYS_HEAP_HARDENING_LEVEL >= 1)
/* Heap deliberately corrupted by the detection tests, never reused. */
static uint8_t corrupt_heap_mem[512] __aligned(8);
#endif

/**
 * @brief Verify heap metadata corruption is detected on free.
 *
 * @details
 * With heap hardening enabled, a write past the end of an allocated
 * block destroys the following chunk header (or, with canaries, the
 * block's trailer canary). Releasing the block must detect the damage
 * and panic instead of acting on the corrupted metadata.
 *
 * Test steps:
 * - Allocate a block from a dedicated heap and overwrite the bytes
 *   directly after its usable size.
 * - Free the block with the fault expected.
 *
 * Expected result:
 * - The free panics; reaching the end of the test is a failure.
 *
 * @ingroup lib_heap_tests
 * @see sys_heap_free()
 * @verifies ZEP-SRS-9-27
 */
ZTEST(lib_heap, test_heap_corrupt_metadata)
{
#if defined(CONFIG_SYS_HEAP_HARDENING_LEVEL) && (CONFIG_SYS_HEAP_HARDENING_LEVEL >= 1)
	struct sys_heap h;
	char *p;

	sys_heap_init(&h, corrupt_heap_mem, sizeof(corrupt_heap_mem));
	p = sys_heap_alloc(&h, 64);
	zassert_not_null(p, "sys_heap_alloc failed");

	/* Scribble over the metadata that follows the usable bytes. */
	memset(p + sys_heap_usable_size(&h, p), 0xff, 8);

	ztest_set_fault_valid(true);
	sys_heap_free(&h, p);

	ztest_test_fail();
#else
	ztest_test_skip();
#endif
}

/**
 * @brief Verify a write beyond an allocated block trips the canary.
 *
 * @details
 * With heap canaries enabled, every allocation carries a trailer canary
 * directly after its usable bytes. A single-byte write past the end of
 * the block must be detected when the block is released.
 *
 * Test steps:
 * - Allocate a block from a dedicated heap and write one byte past its
 *   usable size.
 * - Free the block with the fault expected.
 *
 * Expected result:
 * - The free panics on the canary check; reaching the end of the test
 *   is a failure.
 *
 * @ingroup lib_heap_tests
 * @see sys_heap_free()
 * @verifies ZEP-SRS-9-28
 */
ZTEST(lib_heap, test_heap_overflow_canary)
{
#ifdef CONFIG_SYS_HEAP_CANARIES
	struct sys_heap h;
	char *p;

	sys_heap_init(&h, corrupt_heap_mem, sizeof(corrupt_heap_mem));
	p = sys_heap_alloc(&h, 64);
	zassert_not_null(p, "sys_heap_alloc failed");

	/* One byte past the usable bytes lands on the trailer canary.
	 * Invert it rather than writing a constant: with random canaries a
	 * fixed value could coincide with the canary and go undetected.
	 */
	p[sys_heap_usable_size(&h, p)] ^= 0xff;

	ztest_set_fault_valid(true);
	sys_heap_free(&h, p);

	ztest_test_fail();
#else
	ztest_test_skip();
#endif
}

ZTEST_SUITE(lib_heap, NULL, NULL, NULL, NULL, NULL);
