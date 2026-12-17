/*
 * Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "cbs_accounting.h"
#include <stdint.h>
#ifdef CBS_HOST_TEST
#include <assert.h>
#include <stdio.h>
#define CHECK(x) assert(x)
#else
#include <zephyr/ztest.h>
#define CHECK(x) zassert_true(x)
#endif

static void preemption(void)
{
	struct z_cbs_account s;

	CHECK(z_cbs_init(&s, 3, 7));
	CHECK(z_cbs_activate(&s, 1));
	CHECK(z_cbs_dispatch(&s, 1));
	CHECK(z_cbs_preempt(&s, 3));
	CHECK(s.remaining == 1 && s.deadline == 8 && s.active && !s.running);
	CHECK(z_cbs_dispatch(&s, 6));
	CHECK(z_cbs_account_until(&s, 7));
	CHECK(s.remaining == 3 && s.deadline == 15 && s.running);
	CHECK(z_cbs_block(&s, 9));
	CHECK(s.remaining == 1 && s.deadline == 15 && !s.active && !s.running);
	CHECK(z_cbs_activate(&s, 10));
	CHECK(s.remaining == 1 && s.deadline == 15);
	CHECK(z_cbs_dispatch(&s, 10));
	CHECK(z_cbs_preempt(&s, 20));
	CHECK(s.remaining == 3 && s.deadline == 43);
}

static void reactivation(void)
{
	struct z_cbs_account s;

	/* At equal residual bandwidth, reactivate with a fresh reservation. */
	CHECK(z_cbs_init(&s, 3U, 12U));
	CHECK(z_cbs_activate(&s, 10U));
	CHECK(z_cbs_dispatch(&s, 10U));
	CHECK(z_cbs_block(&s, 11U));
	CHECK(s.remaining == 2U && s.deadline == 22U);
	CHECK(z_cbs_activate(&s, 14U));
	CHECK(s.remaining == 3U && s.deadline == 26U);

	/* A strictly larger residual bandwidth also resets the reservation. */
	CHECK(z_cbs_init(&s, 3U, 12U));
	CHECK(z_cbs_activate(&s, 10U));
	CHECK(z_cbs_dispatch(&s, 10U));
	CHECK(z_cbs_block(&s, 11U));
	CHECK(z_cbs_activate(&s, 15U));
	CHECK(s.remaining == 3U && s.deadline == 27U);

	/* Initial activation overflow must not change the initialized state. */
	CHECK(z_cbs_init(&s, 3U, 7U));
	CHECK(!z_cbs_activate(&s, UINT64_MAX - 6U));
	CHECK(s.budget == 3U && s.period == 7U && s.remaining == 0U);
	CHECK(s.deadline == 0U && s.started == 0U && s.last_event == 0U);
	CHECK(!s.active && !s.running);

	/* A reset of an existing reservation must also be atomic on overflow. */
	CHECK(z_cbs_activate(&s, UINT64_MAX - 7U));
	CHECK(z_cbs_block(&s, UINT64_MAX - 7U));
	CHECK(!z_cbs_activate(&s, UINT64_MAX - 1U));
	CHECK(s.deadline == UINT64_MAX && s.remaining == 3U);
	CHECK(s.budget == 3U && s.period == 7U && s.started == 0U);
	CHECK(s.last_event == UINT64_MAX - 7U && !s.active && !s.running);
}

static void boundaries(void)
{
	struct z_cbs_account s;

	CHECK(!z_cbs_init(&s, 0, 1));
	CHECK(!z_cbs_init(&s, 2, 1));
	CHECK(z_cbs_init(&s, 1, 1));
	CHECK(!z_cbs_dispatch(&s, 0));
	CHECK(z_cbs_activate(&s, UINT64_MAX - 2));
	CHECK(z_cbs_dispatch(&s, UINT64_MAX - 2));
	CHECK(!z_cbs_dispatch(&s, UINT64_MAX - 2));
	CHECK(!z_cbs_preempt(&s, UINT64_MAX - 3));
	CHECK(z_cbs_account_until(&s, UINT64_MAX - 1));
	CHECK(s.deadline == UINT64_MAX && s.remaining == 1);
	CHECK(!z_cbs_block(&s, UINT64_MAX));
	CHECK(s.running && s.active && s.started == UINT64_MAX - 1);
	CHECK(z_cbs_init(&s, 1, 1));
	CHECK(z_cbs_activate(&s, 0));
	CHECK(z_cbs_dispatch(&s, 0));
	CHECK(!z_cbs_account_until(&s, UINT64_MAX));
	CHECK(s.deadline == 1 && s.started == 0 && s.remaining == 1);
	/* Keep absolute deadlines across the legacy 32-bit cycle boundary. */
	CHECK(z_cbs_init(&s, 1, UINT32_MAX));
	CHECK(z_cbs_activate(&s, UINT32_MAX));
	CHECK(s.deadline == 2ULL * UINT32_MAX);
	CHECK(z_cbs_dispatch(&s, UINT32_MAX));
	CHECK(z_cbs_preempt(&s, (uint64_t)UINT32_MAX + 1U));
	CHECK(s.deadline == 3ULL * UINT32_MAX);
	CHECK(s.remaining == 1U);
}

static void exhaustive(void)
{
	/* Compare a single late accounting interval to unit-by-unit charging. */
	for (uint32_t p = 1; p <= 20; p++) {
		for (uint32_t b = 1; b <= p; b++) {
			for (uint32_t n = 0; n <= 100; n++) {
				struct z_cbs_account a, ref;
				uint64_t deadline = p;
				uint32_t remaining = b;

				CHECK(z_cbs_init(&a, b, p));
				CHECK(z_cbs_activate(&a, 0));
				CHECK(z_cbs_dispatch(&a, 0));
				ref = a;
				CHECK(z_cbs_account_until(&a, n));
				for (uint32_t t = 1; t <= n; t++) {
					if (--remaining == 0) {
						remaining = b;
						deadline += p;
					}
					CHECK(z_cbs_account_until(&ref, t));
				}
				CHECK(a.deadline == deadline && a.remaining == remaining);
				CHECK(ref.deadline == deadline && ref.remaining == remaining);
			}
		}
	}
}

#ifdef CBS_HOST_TEST
int main(void)
{
	preemption();
	reactivation();
	boundaries();
	exhaustive();
	puts("PASS: CBS lifecycle, boundaries, and 21210 exhaustive cases");
	return 0;
}
#else
ZTEST(cbs_accounting, test_preemption)
{
	preemption();
}

ZTEST(cbs_accounting, test_reactivation)
{
	reactivation();
}

ZTEST(cbs_accounting, test_boundaries)
{
	boundaries();
}

ZTEST(cbs_accounting, test_exhaustive)
{
	exhaustive();
}

ZTEST_SUITE(cbs_accounting, NULL, NULL, NULL, NULL, NULL);
#endif
