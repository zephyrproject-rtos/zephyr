/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/ztest.h>

#include <zephyr/net/net_if.h>
#include <zephyr/net/wireguard.h>
#include <zephyr/net/virtual.h>

#include "wg_internal.h"
#include "wg_test_helpers.h"

struct wg_peer *peer_lookup_by_id(int id);
bool should_send_init(struct wg_peer *peer);
void keypair_destroy(struct wg_keypair *keypair);

static int rekey_peer_id;

static struct wireguard_test_session rekey_session = {
	.recv_key = { 1 },
	.send_key = { 2 },
	.local_index = 0x11112222,
	.remote_index = 0x33334444,
};

static struct wg_peer *responder_peer(uint16_t keepalive_interval, uint32_t remaining_s)
{
	struct wg_peer *peer;
	int ret;

	ret = wireguard_test_install_session(rekey_peer_id, &rekey_session);
	zassert_equal(ret, 0);

	peer = peer_lookup_by_id(rekey_peer_id);
	zassert_not_null(peer);

	peer->session.keypair.current.is_initiator = false;
	peer->session.keypair.current.expires = sys_timepoint_calc(K_SECONDS(remaining_s));
	peer->keepalive_interval = keepalive_interval;
	peer->send_handshake = false;
	peer->last_initiation_tx = 0;

	return peer;
}

/* A session the peer has just initiated must not make us initiate another. */
ZTEST(wireguard_rekey, test_fresh_responder_session_no_init)
{
	zexpect_false(should_send_init(responder_peer(25, REJECT_AFTER_TIME)));
	zexpect_false(should_send_init(responder_peer(0, REJECT_AFTER_TIME)));
}

/* Whitepaper 6.2: time-based rekeying is restricted to the initiator. */
ZTEST(wireguard_rekey, test_aged_responder_session_no_init)
{
	zexpect_false(should_send_init(responder_peer(0, 10)));
	zexpect_false(should_send_init(responder_peer(25, 10)));
}

/* A responder session is replaced once its keypair is destroyed at Reject-After-Time. */
ZTEST(wireguard_rekey, test_expired_responder_session_init)
{
	struct wg_peer *peer = responder_peer(0, 10);

	keypair_destroy(&peer->session.keypair.current);
	zexpect_true(should_send_init(peer));
}

static void *rekey_setup(void)
{
	rekey_peer_id = wireguard_test_peer_add(NULL);
	zassert_true(rekey_peer_id > 0);

	return NULL;
}

ZTEST_SUITE(wireguard_rekey, NULL, rekey_setup, NULL, NULL, NULL);
