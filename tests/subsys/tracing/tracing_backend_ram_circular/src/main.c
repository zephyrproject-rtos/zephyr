/*
 * Copyright The Zephyr Project Contributors
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Unit tests for the CIRCULAR RAM tracing backend.
 *
 * Tests inject records directly via tracing_format_raw_data() and then
 * inspect ram_tracing[] and ram_tracing_state to verify correctness.
 * Uses a 512-byte buffer (prj.conf) so wrap conditions are easy to trigger.
 *
 * Tests:
 *   1. single_write        — one record stored correctly
 *   2. fill_exactly        — fill to capacity and wrap head to zero
 *   3. evict_on_full       — oldest record evicted when buffer full
 *   4. oversize_rejected   — record > buffer dropped, state unchanged
 *   5. tail_always_valid   — after many writes, tail points to live record
 *   6. wrapped_flag        — wrapped bit set once head crosses the end
 *   7. magic_constant      — dump contract magic and size are correct
 */

#include <zephyr/kernel.h>
#include <zephyr/ztest.h>
#include <string.h>
#include <zephyr/tracing/tracing_format.h>
#include <tracing_core.h>
#include <tracing_backend.h>

/* Mirrored layout of the backend's exported state. */
struct ram_tracing_state {
	uint32_t magic;
	uint32_t size;
	uint32_t head;
	uint32_t tail;
	uint32_t used;
	uint8_t  wrapped;
};

extern uint8_t                   ram_tracing[];
extern struct ram_tracing_state  ram_tracing_state;

#define BUF_SIZE CONFIG_RAM_TRACING_BUFFER_SIZE   /* 512 */
#define RT_HDR   2U

/*
 * Write a synthetic record directly into the backend, bypassing the
 * CTF path so background kernel events do not pollute the buffer.
 */
static void inject(uint8_t fill, uint32_t length)
{
	extern const struct tracing_backend_api tracing_backend_ram_api;
	uint8_t buf[256];

	zassert_true(length <= sizeof(buf), "%s: length too large", __func__);
	(void)memset(buf, fill, length);
	tracing_backend_ram_api.output(NULL, buf, length);
}

/* Read the length prefix at a given offset in ram_tracing. */
static uint16_t read_len(uint32_t off)
{
	return (uint16_t)((uint32_t)ram_tracing[off] |
			  ((uint32_t)ram_tracing[off + 1U] << 8));
}

/* ------------------------------------------------------------------ */

ZTEST(ram_circular, test_single_write)
{
	uint8_t data[20];

	(void)memset(data, 0xAB, sizeof(data));
	inject(0xABU, sizeof(data));

	zassert_equal(ram_tracing_state.used, RT_HDR + sizeof(data),
		      "used mismatch after single write");
	zassert_equal(ram_tracing_state.tail, 0U, "tail should be 0");
	zassert_equal(read_len(0), (uint16_t)sizeof(data),
		      "length prefix mismatch");
	zassert_mem_equal(&ram_tracing[RT_HDR], data, sizeof(data),
			  "payload mismatch");
}

ZTEST(ram_circular, test_fill_exactly)
{
	/*
	 * Fill the buffer exactly with records of 30 bytes each:
	 * framed size = 32 bytes, 512/32 = 16 records.
	 */
	const uint32_t rec = 30U;
	const uint32_t framed = RT_HDR + rec;
	const uint32_t count  = BUF_SIZE / framed;

	for (uint32_t i = 0U; i < count; i++) {
		inject((uint8_t)i, rec);
	}

	zassert_equal(ram_tracing_state.used, count * framed,
		      "used should equal filled bytes");
	zassert_equal(ram_tracing_state.tail, 0U,
		      "tail should still be 0");
	zassert_equal(ram_tracing_state.head, 0U,
		      "head should wrap to 0 at the physical end");
	zassert_equal(ram_tracing_state.wrapped, 1U,
		      "wrapped should be set when head wraps to 0");
}

ZTEST(ram_circular, test_evict_on_full)
{
	/* Completely fill buffer then write one more record — the oldest
	 * must be evicted.
	 */
	const uint32_t rec    = 30U;
	const uint32_t framed = RT_HDR + rec;
	const uint32_t count  = BUF_SIZE / framed;
	uint32_t tail_before;

	for (uint32_t i = 0U; i < count; i++) {
		inject(0x11U, rec);
	}
	tail_before = ram_tracing_state.tail;

	/* One more record — evicts the oldest. */
	inject(0x22U, rec);

	zassert_true(ram_tracing_state.tail != tail_before,
		     "tail should advance after eviction");
	zassert_equal(ram_tracing_state.tail, framed,
		      "tail should advance by exactly one framed record");
	/* newest record payload should be 0x22 */
	zassert_equal(ram_tracing[ram_tracing_state.head - rec], 0x22U,
		      "newest payload mismatch");
}

ZTEST(ram_circular, test_oversize_rejected)
{
	uint32_t used_before = ram_tracing_state.used;
	uint32_t head_before = ram_tracing_state.head;
	uint8_t  big[BUF_SIZE]; /* exactly buffer size — header makes it over */

	(void)memset(big, 0xFF, sizeof(big));
	tracing_format_raw_data(big, sizeof(big));

	zassert_equal(ram_tracing_state.used, used_before,
		      "used changed after rejected oversize record");
	zassert_equal(ram_tracing_state.head, head_before,
		      "head changed after rejected oversize record");
}

ZTEST(ram_circular, test_wrapped_flag)
{
	/* Write records until head physically crosses the end. The flag
	 * must be set exactly once and stay set.
	 */
	const uint32_t rec    = 60U;
	const uint32_t framed = RT_HDR + rec;
	uint32_t writes = (BUF_SIZE / framed) + 2U; /* guaranteed to wrap */

	for (uint32_t i = 0U; i < writes; i++) {
		inject(0x55U, rec);
	}
	zassert_equal(ram_tracing_state.wrapped, 1U,
		      "wrapped flag must be 1 after physical wrap");
}

ZTEST(ram_circular, test_tail_always_valid)
{
	/* After many writes the tail must always point to a live record
	 * (length prefix > 0, not a PAD sentinel).
	 */
	for (uint32_t i = 0U; i < 500U; i++) {
		inject((uint8_t)(i & 0xFFU), 20U + (i % 40U));
	}

	uint32_t tail = ram_tracing_state.tail;

	zassert_true(tail + RT_HDR <= BUF_SIZE,
		     "tail out of range");
	zassert_true(read_len(tail) > 0U,
		     "tail points to PAD or zero — invariant violated");
}

ZTEST(ram_circular, test_magic_constant)
{
	zassert_equal(ram_tracing_state.magic, 0x31525452U,
		      "magic constant wrong");
	zassert_equal(ram_tracing_state.size, BUF_SIZE,
		      "exported size wrong");
}

/* Re-initialise backend before each test via a fresh tracing enable. */
static void before(void *f)
{
	ARG_UNUSED(f);
	extern const struct tracing_backend_api tracing_backend_ram_api;

	/*
	 * Stop the CTF frontend so kernel events do not race into the
	 * backend while the test body is setting up its assertions.
	 * inject() calls the backend output function directly, so it
	 * still works with tracing disabled.
	 */
	tracing_set_enabled(false);
	tracing_backend_ram_api.init();
}

ZTEST_SUITE(ram_circular, NULL, NULL, before, NULL, NULL);
