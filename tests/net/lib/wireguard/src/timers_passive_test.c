/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/ztest.h>
#include <zephyr/net/socket.h>

#include <zephyr/net/net_if.h>
#include <zephyr/net/wireguard.h>
#include <zephyr/net/virtual.h>

#include "wg_internal.h"
#include "wg_test_helpers.h"

struct wg_peer *peer_lookup_by_id(int id);
bool should_send_keepalive(struct wg_peer *peer);

static int passive_peer_id;

static struct wireguard_test_session passive_session = {
	.recv_key = { 5 },
	.send_key = { 6 },
	.local_index = 0x55556666,
	.remote_index = 0x77778888,
};

/* A data packet is dropped after decryption, as no allowed IP matches its
 * source, but by then it has armed the passive keepalive.
 */
static int inject(uint64_t counter, size_t plaintext_len)
{
	struct net_sockaddr_storage ss = { 0 };
	struct net_sockaddr_in *addr4 = (struct net_sockaddr_in *)&ss;
	uint8_t plaintext[20] = { 0x45, 0, 0, 20 };
	uint8_t ciphertext[64];
	size_t ciphertext_len;
	int ret;

	addr4->sin_family = NET_AF_INET;
	addr4->sin_port = net_htons(51820);
	addr4->sin_addr.s_addr = net_htonl(0xC0000201);

	ret = wireguard_test_encrypt(passive_session.recv_key, counter,
				     plaintext_len > 0 ? plaintext : NULL, plaintext_len,
				     ciphertext, sizeof(ciphertext), &ciphertext_len);
	zassert_equal(ret, 0);

	return wireguard_test_inject_transport(passive_peer_id, net_sad(&ss), counter,
					       ciphertext, ciphertext_len);
}

/* Whitepaper 6.5: after received data, send a keepalive if nothing was sent
 * back for Keepalive-Timeout (10 s).
 */
ZTEST(wireguard_passive, test_data_arms_passive_keepalive)
{
	struct wg_peer *peer = peer_lookup_by_id(passive_peer_id);

	(void)inject(0, 20);

	zexpect_true(peer->passive_keepalive);
	zexpect_false(should_send_keepalive(peer));

	k_sleep(K_MSEC(9500));
	zexpect_false(should_send_keepalive(peer));

	k_sleep(K_MSEC(600));
	zexpect_true(should_send_keepalive(peer));
}

/* A received keepalive does not warrant a keepalive in return. */
ZTEST(wireguard_passive, test_keepalive_does_not_arm)
{
	struct wg_peer *peer = peer_lookup_by_id(passive_peer_id);
	int ret;

	ret = inject(0, 0);
	zassert_equal(ret, 0);

	zexpect_false(peer->passive_keepalive);
	k_sleep(K_SECONDS(11));
	zexpect_false(should_send_keepalive(peer));
}

/* Without a session there is nothing to keep alive. */
ZTEST(wireguard_passive, test_no_keepalive_without_session)
{
	struct wg_peer *peer = peer_lookup_by_id(passive_peer_id);

	(void)inject(0, 20);
	zexpect_true(peer->passive_keepalive);

	zassert_equal(wireguard_test_clear_session(passive_peer_id), 0);
	k_sleep(K_SECONDS(11));
	zexpect_false(should_send_keepalive(peer));
}

static void *passive_setup(void)
{
	passive_peer_id = wireguard_test_peer_add(NULL);
	zassert_true(passive_peer_id > 0);

	return NULL;
}

static void passive_before(void *fixture)
{
	struct wg_peer *peer = peer_lookup_by_id(passive_peer_id);

	ARG_UNUSED(fixture);

	zassert_equal(wireguard_test_install_session(passive_peer_id, &passive_session), 0);
	peer->passive_keepalive = false;
	peer->keepalive_interval = 0;
}

ZTEST_SUITE(wireguard_passive, NULL, passive_setup, passive_before, NULL, NULL);
