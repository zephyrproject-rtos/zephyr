/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>
#include <zephyr/net/net_core.h>
#include <zephyr/net/net_l2.h>
#include <zephyr/ztest.h>

static enum net_verdict packet_handler(struct net_if *iface, uint16_t type, struct net_pkt *packet)
{
	ARG_UNUSED(iface);
	ARG_UNUSED(type);
	ARG_UNUSED(packet);
	return NET_CONTINUE;
}

NET_L3_REGISTER(&NET_L2_GET_NAME(DUMMY), initializer_probe, 16962, packet_handler);

ZTEST(initializer_probe, test_l3)
{
	const struct net_l3_register *registration = &NET_L3_GET_NAME(initializer_probe, 16962);

	zassert_equal(strcmp(registration->name, "initializer_probe"), 0);
	zassert_equal_ptr(registration->l2, &NET_L2_GET_NAME(DUMMY));
	zassert_true(registration->handler == packet_handler);
	zassert_equal(registration->ptype, 16962);
}

ZTEST_SUITE(initializer_probe, NULL, NULL, NULL, NULL, NULL);
