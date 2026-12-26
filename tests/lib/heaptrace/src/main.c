/*
 * Copyright (c) 2026 Picoheart Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/ztest.h>
#include <zephyr/sys/heaptrace.h>
#include <zephyr/linker/linker-defs.h>
#include <string.h>

#define TEST_HEAP_ID 0xDEAD

ZTEST(lib_heaptrace, test_heaptrace_alloc_free)
{
	heaptrace_reset();
	heaptrace_clear_filter();

	heaptrace_alloc((void *)0x1000, 64, TEST_HEAP_ID);
	heaptrace_alloc((void *)0x2000, 128, TEST_HEAP_ID);

	zassert_equal(heaptrace_outstanding_blocks(), 2U, "");
	zassert_equal(heaptrace_outstanding_bytes(), 192U, "");

	heaptrace_free((void *)0x1000, 64, TEST_HEAP_ID);
	zassert_equal(heaptrace_outstanding_blocks(), 1U, "");
	zassert_equal(heaptrace_outstanding_bytes(), 128U, "");

	heaptrace_free((void *)0x2000, 128, TEST_HEAP_ID);
	zassert_equal(heaptrace_outstanding_blocks(), 0U, "");
	zassert_equal(heaptrace_outstanding_bytes(), 0U, "");
}

ZTEST(lib_heaptrace, test_heaptrace_filter)
{
	heaptrace_reset();
	heaptrace_clear_filter();

	zassert_equal(heaptrace_get_filter_type(), HEAPTRACE_FILTER_NONE, "");

	heaptrace_set_filter_name("nonexistent");
	heaptrace_alloc((void *)0x1000, 64, TEST_HEAP_ID);
	zassert_equal(heaptrace_outstanding_blocks(), 0U, "filtered alloc should be dropped");

	heaptrace_clear_filter();
	heaptrace_alloc((void *)0x2000, 64, TEST_HEAP_ID);
	zassert_equal(heaptrace_outstanding_blocks(), 1U, "unfiltered alloc should be recorded");
}

/* Free must not be gated by the acquisition filter: a block allocated by a
 * filtered thread may be freed by another thread, and dropping such frees
 * would leave phantom leaks in the record table.
 */
ZTEST(lib_heaptrace, test_heaptrace_free_not_gated_by_filter)
{
	heaptrace_reset();
	heaptrace_clear_filter();

	/* Allocate while no filter is set, then set a filter that does not
	 * match the current thread. The subsequent free must still remove
	 * the record.
	 */
	heaptrace_alloc((void *)0x3000, 64, TEST_HEAP_ID);
	zassert_equal(heaptrace_outstanding_blocks(), 1U, "");

	heaptrace_set_filter_name("nonexistent_thread");
	heaptrace_free((void *)0x3000, 64, TEST_HEAP_ID);
	zassert_equal(heaptrace_outstanding_blocks(), 0U,
		      "free must remove the record even when filter does not match");
	heaptrace_clear_filter();
}

/* sys_heap_realloc() notifies an in-place resize as alloc(new_size)
 * immediately followed by free(old_size) for the same pointer. The pair
 * must be recognized as a resize: the record of the still-live block is
 * kept with the refreshed size instead of being dropped, and the eventual
 * real free still clears it.
 */
ZTEST(lib_heaptrace, test_heaptrace_inplace_realloc)
{
	heaptrace_reset();
	heaptrace_clear_filter();

	heaptrace_alloc((void *)0x1000, 128, TEST_HEAP_ID);
	zassert_equal(heaptrace_outstanding_blocks(), 1U, "");
	zassert_equal(heaptrace_outstanding_bytes(), 128U, "");

	/* Shrink in place: alloc(new) followed by free(old) */
	heaptrace_alloc((void *)0x1000, 64, TEST_HEAP_ID);
	heaptrace_free((void *)0x1000, 128, TEST_HEAP_ID);
	zassert_equal(heaptrace_outstanding_blocks(), 1U,
		      "resize must keep the record of the still-live block");
	zassert_equal(heaptrace_outstanding_bytes(), 64U, "resize must refresh the recorded size");

	/* Expand in place: alloc(new) followed by free(old) */
	heaptrace_alloc((void *)0x1000, 256, TEST_HEAP_ID);
	heaptrace_free((void *)0x1000, 64, TEST_HEAP_ID);
	zassert_equal(heaptrace_outstanding_blocks(), 1U, "");
	zassert_equal(heaptrace_outstanding_bytes(), 256U, "");

	/* The block is still tracked: its real free must clear the record */
	heaptrace_free((void *)0x1000, 256, TEST_HEAP_ID);
	zassert_equal(heaptrace_outstanding_blocks(), 0U, "");
	zassert_equal(heaptrace_outstanding_bytes(), 0U, "");
}

/* The companion free is not gated by the acquisition filter, so the resize
 * must not be gated either: dropping the alloc half would make the free
 * half clear the record of a live block allocated by another thread.
 */
ZTEST(lib_heaptrace, test_heaptrace_resize_not_gated_by_filter)
{
	heaptrace_reset();
	heaptrace_clear_filter();

	heaptrace_alloc((void *)0x1000, 128, TEST_HEAP_ID);
	zassert_equal(heaptrace_outstanding_blocks(), 1U, "");

	heaptrace_set_filter_name("nonexistent_thread");
	heaptrace_alloc((void *)0x1000, 64, TEST_HEAP_ID);
	heaptrace_free((void *)0x1000, 128, TEST_HEAP_ID);
	heaptrace_clear_filter();

	zassert_equal(heaptrace_outstanding_blocks(), 1U,
		      "resize in a filtered-out thread must still refresh the record");
	zassert_equal(heaptrace_outstanding_bytes(), 64U, "");

	heaptrace_free((void *)0x1000, 64, TEST_HEAP_ID);
	zassert_equal(heaptrace_outstanding_blocks(), 0U, "");
}

/* When the acquisition filter is active, allocations from non-matching
 * threads are never recorded.  Their frees reach the "unknown ptr" path
 * and must not produce warning-level log traffic on the allocator hot
 * path -- the missing record has a benign explanation.
 */
ZTEST(lib_heaptrace, test_heaptrace_free_untracked_filtered)
{
	heaptrace_reset();
	heaptrace_clear_filter();

	/* Filter out the current thread so the alloc is dropped. */
	heaptrace_set_filter_name("nonexistent_thread");
	heaptrace_alloc((void *)0x5000, 64, TEST_HEAP_ID);
	zassert_equal(heaptrace_outstanding_blocks(), 0U, "filtered alloc must not be recorded");

	/* Freeing the untracked ptr must not crash or corrupt state. */
	heaptrace_free((void *)0x5000, 64, TEST_HEAP_ID);
	zassert_equal(heaptrace_outstanding_blocks(), 0U, "");

	heaptrace_clear_filter();

	/* After clearing the filter, normal alloc/free works. */
	heaptrace_alloc((void *)0x6000, 128, TEST_HEAP_ID);
	zassert_equal(heaptrace_outstanding_blocks(), 1U, "");
	heaptrace_free((void *)0x6000, 128, TEST_HEAP_ID);
	zassert_equal(heaptrace_outstanding_blocks(), 0U, "");
}

/* When the record table is full, additional allocations are dropped.
 * Their frees also reach the "unknown ptr" path and must not warn.
 */
ZTEST(lib_heaptrace, test_heaptrace_free_untracked_table_full)
{
	heaptrace_reset();
	heaptrace_clear_filter();

	/* Fill every record slot. */
	for (int i = 0; i < CONFIG_HEAPTRACE_MAX_RECORDS; i++) {
		heaptrace_alloc((void *)(uintptr_t)(0x10000 + i * 0x100), 64, TEST_HEAP_ID);
	}
	zassert_equal(heaptrace_outstanding_blocks(), (unsigned int)CONFIG_HEAPTRACE_MAX_RECORDS,
		      "");

	/* This alloc is dropped because the table is full. */
	heaptrace_alloc((void *)0xFFFFF000U, 64, TEST_HEAP_ID);
	zassert_equal(heaptrace_outstanding_blocks(), (unsigned int)CONFIG_HEAPTRACE_MAX_RECORDS,
		      "table-full alloc must not be recorded");

	/* Freeing the untracked ptr must not crash or corrupt state. */
	heaptrace_free((void *)0xFFFFF000U, 64, TEST_HEAP_ID);
	zassert_equal(heaptrace_outstanding_blocks(), (unsigned int)CONFIG_HEAPTRACE_MAX_RECORDS,
		      "");

	/* Freeing a tracked ptr still works while the table is full. */
	heaptrace_free((void *)0x10000, 64, TEST_HEAP_ID);
	zassert_equal(heaptrace_outstanding_blocks(),
		      (unsigned int)CONFIG_HEAPTRACE_MAX_RECORDS - 1, "");
}

/* End-to-end: k_malloc/k_free must reach heaptrace through the system
 * heap listeners registered by heaptrace_init().  This catches a broken
 * registration guard: with CONFIG_HEAP_MEM_POOL_SIZE=0 and the heap size
 * coming only from CONFIG_HEAP_MEM_POOL_ADD_SIZE_* contributors, the
 * system heap still exists and must still be tracked.
 */
#if K_HEAP_MEM_POOL_SIZE > 0
ZTEST(lib_heaptrace, test_heaptrace_sys_heap_end_to_end)
{
	void *p;
	size_t baseline;

	heaptrace_reset();
	heaptrace_clear_filter();

	baseline = heaptrace_outstanding_blocks();

	p = k_malloc(64);
	zassert_not_null(p, "k_malloc failed");
	zassert_equal(heaptrace_outstanding_blocks(), baseline + 1,
		      "k_malloc must be recorded by the system heap listener");

	k_free(p);
	zassert_equal(heaptrace_outstanding_blocks(), baseline, "k_free must clear the record");
}

/* End-to-end in-place realloc: sys_heap_realloc() notifies the resize as
 * alloc(ptr, new_usable) immediately followed by free(ptr, old_usable) for
 * the same pointer.  This verifies the actual notification ordering emitted
 * by lib/heap/heap.c, not a simulated pair: k_malloc(256) then k_realloc(p,
 * 32) shrinks in place, the block count must stay unchanged and the
 * recorded byte total must decrease.  The eventual k_free(p) must still
 * clear the record.
 */
ZTEST(lib_heaptrace, test_heaptrace_sys_heap_realloc_end_to_end)
{
	void *p;
	size_t baseline, bytes_after_alloc, bytes_after_realloc;

	heaptrace_reset();
	heaptrace_clear_filter();

	baseline = heaptrace_outstanding_blocks();

	p = k_malloc(256);
	zassert_not_null(p, "k_malloc failed");
	zassert_equal(heaptrace_outstanding_blocks(), baseline + 1,
		      "k_malloc must be recorded by the system heap listener");
	bytes_after_alloc = heaptrace_outstanding_bytes();

	/* Shrink in place: sys_heap_realloc emits alloc(ptr, new) + free(ptr,
	 * old) for the same pointer.  The block must still be tracked with
	 * the reduced size.
	 */
	p = k_realloc(p, 32);
	zassert_not_null(p, "k_realloc failed");
	zassert_equal(heaptrace_outstanding_blocks(), baseline + 1,
		      "in-place shrink must keep the record of the still-live block");
	bytes_after_realloc = heaptrace_outstanding_bytes();
	zassert_true(bytes_after_realloc < bytes_after_alloc,
		     "recorded bytes must decrease after shrink (was %zu, now %zu)",
		     bytes_after_alloc, bytes_after_realloc);

	/* The block is still tracked: its real free must clear the record. */
	k_free(p);
	zassert_equal(heaptrace_outstanding_blocks(), baseline,
		      "k_free must clear the record after in-place realloc");
}
#else
/* Without a system heap k_malloc/k_free do not exist; the point of the
 * no_sys_heap twister variant is that heaptrace.c itself must still
 * compile and link with CONFIG_SYS_HEAP_LISTENER=y.
 */
#endif

/* --- Resize history and heap boundary tests --- */

#define TEST_HEAP_ID_LIBC 0x1000
#define TEST_HEAP_ID_SYS  0x2000

static struct heaptrace_resize_info resize_last_info;

static bool test_resize_cb(const struct heaptrace_resize_info *info, void *user_data)
{
	int *count = (int *)user_data;

	(*count)++;
	resize_last_info = *info;
	return true;
}

ZTEST(lib_heaptrace, test_heaptrace_resize_history)
{
	int count = 0;

	heaptrace_reset();

	heaptrace_resize(TEST_HEAP_ID_LIBC, (void *)0x1000, (void *)0x2000);
	heaptrace_resize(TEST_HEAP_ID_LIBC, (void *)0x2000, (void *)0x3500);
	heaptrace_resize(TEST_HEAP_ID_SYS, (void *)0x4000, (void *)0x4800);

	heaptrace_foreach_resize(test_resize_cb, &count);

	zassert_equal(count, 3, "must have 3 resize events");
	zassert_equal(resize_last_info.heap_id, TEST_HEAP_ID_SYS, "last event must be SYS heap");
	zassert_equal_ptr(resize_last_info.old_end, (void *)0x4000, "last event old_end mismatch");
	zassert_equal_ptr(resize_last_info.new_end, (void *)0x4800, "last event new_end mismatch");
}

/* Ring buffer wraparound: fill the buffer and verify oldest entries
 * are overwritten while new ones remain accessible.
 */
ZTEST(lib_heaptrace, test_heaptrace_resize_wraparound)
{
	int count = 0;

	heaptrace_reset();

	for (int i = 0; i < CONFIG_HEAPTRACE_MAX_RESIZE_RECORDS; i++) {
		heaptrace_resize(TEST_HEAP_ID_LIBC, (void *)(uintptr_t)(0x1000 + i * 0x100),
				 (void *)(uintptr_t)(0x1000 + (i + 1) * 0x100));
	}

	heaptrace_foreach_resize(test_resize_cb, &count);
	zassert_equal(count, CONFIG_HEAPTRACE_MAX_RESIZE_RECORDS,
		      "buffer full must report all %d entries",
		      CONFIG_HEAPTRACE_MAX_RESIZE_RECORDS);

	/* Add one more: oldest entry overwritten, count stays at max. */
	count = 0;
	heaptrace_resize(TEST_HEAP_ID_LIBC, (void *)0xFFFF, (void *)0xFFFF);
	heaptrace_foreach_resize(test_resize_cb, &count);
	zassert_equal(count, CONFIG_HEAPTRACE_MAX_RESIZE_RECORDS,
		      "wraparound must not grow beyond max");
}

#define TEST_MAX_HEAPS 4

static struct heaptrace_heap_info heap_infos[TEST_MAX_HEAPS];

static bool test_heap_cb(const struct heaptrace_heap_info *info, void *user_data)
{
	int *count = (int *)user_data;

	if (info->valid) {
		if (*count < TEST_MAX_HEAPS) {
			heap_infos[*count] = *info;
		}
		(*count)++;
	}
	return true;
}

ZTEST(lib_heaptrace, test_heaptrace_heap_boundaries)
{
	int count = 0;

	heaptrace_reset();

	heaptrace_resize(TEST_HEAP_ID_LIBC, (void *)0x1000, (void *)0x2000);
	heaptrace_resize(TEST_HEAP_ID_LIBC, (void *)0x2000, (void *)0x3500);
	heaptrace_resize(TEST_HEAP_ID_SYS, (void *)0x4000, (void *)0x4800);

	heaptrace_foreach_heap(test_heap_cb, &count);

	zassert_equal(count, 2, "must have 2 heaps");

	/* After two grows on LIBC: start=0x1000, end=0x3500 */
	zassert_equal(heap_infos[0].heap_id, TEST_HEAP_ID_LIBC, "first heap must be LIBC");
	zassert_equal_ptr(heap_infos[0].heap_start, (void *)0x1000, "LIBC heap_start mismatch");
	zassert_equal_ptr(heap_infos[0].heap_end, (void *)0x3500, "LIBC heap_end mismatch");

	zassert_equal(heap_infos[1].heap_id, TEST_HEAP_ID_SYS, "second heap must be SYS");
	zassert_equal_ptr(heap_infos[1].heap_start, (void *)0x4000, "SYS heap_start mismatch");
	zassert_equal_ptr(heap_infos[1].heap_end, (void *)0x4800, "SYS heap_end mismatch");
}

/* Backtrace capture: when CONFIG_HEAPTRACE_BACKTRACE is enabled,
 * the recorded backtrace must reproduce the real call chain.
 */
#ifdef CONFIG_HEAPTRACE_BACKTRACE
static uintptr_t bt_caller_ret;

/*
 * Non-leaf on purpose: the compiler keeps a frame for it, so the return
 * address captured here is one that a correctly unwound frame chain must
 * contain. With HEAPTRACE_BACKTRACE_SKIP=0 no infrastructure frame is
 * dropped, so the address is guaranteed to be inside the captured window.
 */
static void __noinline backtrace_alloc(void)
{
	bt_caller_ret = (uintptr_t)__builtin_return_address(0);
	heaptrace_alloc((void *)0x7000, 64, TEST_HEAP_ID);
}
#endif

static bool test_backtrace_cb(const struct heaptrace_record_info *info, void *user_data)
{
	bool *f = (bool *)user_data;

	if (info->ptr != (void *)0x7000) {
		return true;
	}

#ifdef CONFIG_HEAPTRACE_BACKTRACE
	bool found_caller = false;

	/* The backtrace variant enables frame pointers and sets
	 * HEAPTRACE_BACKTRACE_SKIP=0, so the stack walk must capture at
	 * least one frame.
	 */
	zassert_true(info->bt_depth > 0, "backtrace must capture at least one frame");
	zassert_not_null(info->bt_buf, "backtrace buffer must not be NULL");

	for (int i = 0; i < info->bt_depth; i++) {
		uintptr_t addr = info->bt_buf[i];

		/* Every frame must be a real code address, no stack garbage. */
		zassert_true(addr >= (uintptr_t)__text_region_start &&
				     addr < (uintptr_t)__text_region_end,
			     "frame %d (0x%lx) is outside the text region", i,
			     (unsigned long)addr);

		if (addr == bt_caller_ret) {
			found_caller = true;
		}
	}

	/* Cross-check against the compiler's own frame pointer: the address
	 * the callee would return to must show up in the walked chain.
	 */
	zassert_true(found_caller, "backtrace must contain the caller return address 0x%lx",
		     (unsigned long)bt_caller_ret);
#else
	zassert_equal(info->bt_depth, 0, "bt_depth must be 0 when backtrace is disabled");
#endif
	*f = true;
	return true;
}

ZTEST(lib_heaptrace, test_heaptrace_backtrace)
{
	bool found = false;

	heaptrace_reset();

#ifdef CONFIG_HEAPTRACE_BACKTRACE
	backtrace_alloc();
#else
	heaptrace_alloc((void *)0x7000, 64, TEST_HEAP_ID);
#endif

	heaptrace_foreach_record(test_backtrace_cb, &found);

	zassert_true(found, "record for 0x7000 must be found");
}

/* Filter accessors must return consistent values after set. */
ZTEST(lib_heaptrace, test_heaptrace_filter_accessors)
{
	k_tid_t tid = (k_tid_t)0xAABB;

	heaptrace_reset();

	heaptrace_set_filter_tid(tid);
	zassert_equal(heaptrace_get_filter_type(), HEAPTRACE_FILTER_TID, "");
	zassert_equal(heaptrace_get_filter_tid(), tid, "");

	heaptrace_set_filter_cpu(2);
	zassert_equal(heaptrace_get_filter_type(), HEAPTRACE_FILTER_CPU, "");
	zassert_equal(heaptrace_get_filter_cpu(), 2U, "");

	heaptrace_set_filter_name("test_thread");
	zassert_equal(heaptrace_get_filter_type(), HEAPTRACE_FILTER_NAME, "");
	zassert_true(strlen(heaptrace_get_filter_name()) > 0, "");

	heaptrace_clear_filter();
	zassert_equal(heaptrace_get_filter_type(), HEAPTRACE_FILTER_NONE, "");
}

/* --- ISR and pre-kernel attribution tests --- */

struct attr_check {
	void *ptr;
	bool found;
	k_tid_t tid;
	int bt_depth;
	char name[HEAPTRACE_THREAD_NAME_LEN];
};

static bool attr_check_cb(const struct heaptrace_record_info *info, void *user_data)
{
	struct attr_check *check = user_data;

	if (info->ptr != check->ptr) {
		return true;
	}

	check->found = true;
	check->tid = info->alloc_tid;
	check->bt_depth = info->bt_depth;
	strncpy(check->name, info->alloc_thread_name, sizeof(check->name) - 1);
	check->name[sizeof(check->name) - 1] = '\0';
	return false;
}

/* k_timer expiry handlers run in the system clock ISR, so the allocation
 * below is recorded from interrupt context without a dedicated IRQ line.
 */
static K_SEM_DEFINE(isr_alloc_done, 0, 1);

static void isr_alloc_expiry_fn(struct k_timer *timer)
{
	ARG_UNUSED(timer);

	heaptrace_alloc((void *)0x8000, 64, TEST_HEAP_ID);
	k_sem_give(&isr_alloc_done);
}

static K_TIMER_DEFINE(isr_alloc_timer, isr_alloc_expiry_fn, NULL);

ZTEST(lib_heaptrace, test_heaptrace_isr_attribution)
{
	struct attr_check check = {.ptr = (void *)0x8000};

	heaptrace_reset();
	heaptrace_clear_filter();

	k_timer_start(&isr_alloc_timer, K_NO_WAIT, K_NO_WAIT);
	zassert_equal(k_sem_take(&isr_alloc_done, K_MSEC(500)), 0,
		      "ISR allocation did not run");

	heaptrace_foreach_record(attr_check_cb, &check);
	zassert_true(check.found, "ISR allocation must be recorded");
	zassert_is_null(check.tid, "ISR allocation must have a NULL tid");
	zassert_str_equal(check.name, "<isr>", "ISR allocation must be named <isr>");
	zassert_equal(check.bt_depth, 0, "ISR allocation must not capture a backtrace");
}

/* Probe at PRE_KERNEL_1, while k_is_pre_kernel() is still true, and snapshot
 * the record immediately: later tests all reset the record table.
 */
#define PRE_KERNEL_PTR ((void *)0x9000)
static struct attr_check pre_kernel_check;

static int pre_kernel_alloc_probe(void)
{
	struct attr_check check = {.ptr = PRE_KERNEL_PTR};

	heaptrace_alloc(PRE_KERNEL_PTR, 64, TEST_HEAP_ID);
	heaptrace_foreach_record(attr_check_cb, &check);
	pre_kernel_check = check;
	return 0;
}
SYS_INIT(pre_kernel_alloc_probe, PRE_KERNEL_1, 1);

ZTEST(lib_heaptrace, test_heaptrace_pre_kernel_attribution)
{
	zassert_true(pre_kernel_check.found, "pre-kernel allocation must be recorded");
	zassert_is_null(pre_kernel_check.tid, "pre-kernel allocation must have a NULL tid");
	zassert_str_equal(pre_kernel_check.name, "<boot>",
			  "pre-kernel allocation must be named <boot>");
	zassert_equal(pre_kernel_check.bt_depth, 0,
		      "pre-kernel allocation must not capture a backtrace");
}

ZTEST_SUITE(lib_heaptrace, NULL, NULL, NULL, NULL, NULL);
