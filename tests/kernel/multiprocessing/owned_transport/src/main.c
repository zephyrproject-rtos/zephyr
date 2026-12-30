/*
 * SPDX-FileCopyrightText: Copyright Felipe Neves <ryukokki.felipe@gmail.com>
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/ztest.h>

#include "transport.h"

/* Only the test thread accesses these inboxes. CPU IDs model the endpoints. */
static void check_empty(unsigned int dst)
{
	zassert_false(z_owned_pending(dst));
	zassert_is_null(z_owned_take(dst));
}

ZTEST(owned_transport, test_bidirectional_saturation)
{
	sys_dnode_t nodes[2][10] = {0};

	for (size_t i = 0U; i < ARRAY_SIZE(nodes[0]); i++) {
		for (unsigned int dst = 0U; dst < 2U; dst++) {
			sys_dnode_t *node = &nodes[dst][i];

			zassert_equal(z_owned_post(1U - dst, dst, node), i == 0U);
			zassert_false(z_owned_post(1U - dst, dst, node));
		}
	}

	for (unsigned int dst = 0U; dst < 2U; dst++) {
		for (size_t i = 0U; i < ARRAY_SIZE(nodes[dst]); i++) {
			zassert_true(z_owned_pending(dst));
			zassert_equal_ptr(z_owned_take(dst), &nodes[dst][i]);
			zassert_false(sys_dnode_is_linked(&nodes[dst][i]));
		}
		check_empty(dst);
	}
}

ZTEST(owned_transport, test_wrap_and_repost)
{
	sys_dnode_t nodes[6] = {0};

	for (size_t i = 0U; i < ARRAY_SIZE(nodes); i++) {
		zassert_equal(z_owned_post(0U, 1U, &nodes[i]), i == 0U);
	}

	/* Reuse each head behind the remaining overflow, across repeated wraps. */
	for (size_t i = 0U; i < 32U; i++) {
		sys_dnode_t *node = &nodes[i % ARRAY_SIZE(nodes)];

		zassert_equal_ptr(z_owned_take(1U), node);
		zassert_false(z_owned_post(0U, 1U, node));
	}
	for (size_t i = 0U; i < ARRAY_SIZE(nodes); i++) {
		zassert_equal_ptr(z_owned_take(1U), &nodes[(32U + i) % ARRAY_SIZE(nodes)]);
	}
	check_empty(1U);
}

ZTEST(owned_transport, test_cancel_and_reuse)
{
	sys_dnode_t nodes[9] = {0};
	const uint8_t canceled[] = {6U, 2U, 0U, 5U, 8U};
	const uint8_t survivors[] = {1U, 3U, 4U, 7U};

	for (size_t i = 0U; i < ARRAY_SIZE(nodes); i++) {
		zassert_equal(z_owned_post(0U, 1U, &nodes[i]), i == 0U);
	}
	for (size_t i = 0U; i < ARRAY_SIZE(canceled); i++) {
		sys_dnode_t *node = &nodes[canceled[i]];

		z_owned_cancel(1U, node);
		zassert_false(sys_dnode_is_linked(node));
		z_owned_cancel(1U, node);
		zassert_equal(z_owned_post(1U, 0U, node), i == 0U);
	}
	for (size_t i = 0U; i < ARRAY_SIZE(survivors); i++) {
		zassert_equal_ptr(z_owned_take(1U), &nodes[survivors[i]]);
	}
	check_empty(1U);
	for (size_t i = 0U; i < ARRAY_SIZE(canceled); i++) {
		zassert_equal_ptr(z_owned_take(0U), &nodes[canceled[i]]);
	}
	check_empty(0U);

	zassert_true(z_owned_post(0U, 1U, &nodes[0]));
	z_owned_cancel(1U, &nodes[0]);
	check_empty(1U);
	zassert_true(z_owned_post(0U, 1U, &nodes[0]));
	zassert_equal_ptr(z_owned_take(1U), &nodes[0]);
	check_empty(1U);
}

ZTEST(owned_transport, test_round_robin)
{
	static sys_dnode_t nodes[CONFIG_MP_MAX_NUM_CPUS][6];
	const unsigned int last = CONFIG_MP_MAX_NUM_CPUS - 1U;

	for (unsigned int dst = 0U; dst <= last; dst++) {
		unsigned int src = dst == last ? last - 1U : last;
		sys_dnode_t seed = {0};

		/* Start the next round at the lowest remote ID regardless of test order. */
		zassert_true(z_owned_post(src, dst, &seed));
		zassert_equal_ptr(z_owned_take(dst), &seed);

		for (src = 0U; src <= last; src++) {
			if (src == dst) {
				continue;
			}
			for (size_t i = 0U; i < ARRAY_SIZE(nodes[src]); i++) {
				bool first = (src == (dst == 0U ? 1U : 0U)) && (i == 0U);

				zassert_equal(z_owned_post(src, dst, &nodes[src][i]), first);
			}
		}

		for (size_t i = 0U; i < ARRAY_SIZE(nodes[0]); i++) {
			for (src = 0U; src <= last; src++) {
				if (src != dst) {
					zassert_equal_ptr(z_owned_take(dst), &nodes[src][i]);
				}
			}
		}
		check_empty(dst);
	}
}

ZTEST_SUITE(owned_transport, NULL, NULL, NULL, NULL, NULL);
