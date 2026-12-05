/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>
#include <zephyr/net/net_config.h>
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

ZTEST(net_initializers, test_ssh)
{
	static uint8_t private_key[128];
	static uint8_t public_key[64];

	NET_CONFIG_SSH_PRIV_KEY_DEFINE_STATIC(private_config, private_key, sizeof(private_key),
					      "private", 7, SSH_HOST_KEY_TYPE_RSA, 1024);
	NET_CONFIG_SSH_PUB_KEY_DEFINE_STATIC(public_config, public_key, sizeof(public_key),
					     "public", 9);

	zassert_equal(strcmp(private_config.key_name, "private"), 0);
	zassert_equal_ptr(private_config.key_buf, private_key);
	zassert_equal(private_config.key_buf_len, sizeof(private_key));
	zassert_equal(private_config.key_id, 7);
	zassert_equal(private_config.key_type, SSH_HOST_KEY_TYPE_RSA);
	zassert_equal(private_config.key_bits, 1024);
	zassert_true(private_config.is_private);
	zassert_equal(strcmp(public_config.key_name, "public"), 0);
	zassert_equal_ptr(public_config.key_buf, public_key);
	zassert_equal(public_config.key_buf_len, sizeof(public_key));
	zassert_equal(public_config.key_id, 9);
	zassert_equal(public_config.key_bits, 0);
	zassert_false(public_config.is_private);
}

ZTEST(net_initializers, test_l3)
{
	const struct net_l3_register *registration = &NET_L3_GET_NAME(initializer_probe, 16962);

	zassert_equal(strcmp(registration->name, "initializer_probe"), 0);
	zassert_equal_ptr(registration->l2, &NET_L2_GET_NAME(DUMMY));
	zassert_true(registration->handler == packet_handler);
	zassert_equal(registration->ptype, 16962);
}

ZTEST_SUITE(net_initializers, NULL, NULL, NULL, NULL, NULL);
