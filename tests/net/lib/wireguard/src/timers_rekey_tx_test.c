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
bool should_send_keepalive(struct wg_peer *peer);

static int tx_peer_id;

static struct wireguard_test_session tx_session = {
	.recv_key = { 7 },
	.send_key = { 8 },
	.local_index = 0x9999aaaa,
	.remote_index = 0xbbbbcccc,
};

/* Install a session that is age_s seconds old and send a keepalive through
 * interface_send(). Returns the keepalive result.
 */
static int send_on_session(bool initiator, uint32_t age_s, struct wg_peer **peer_out)
{
	struct wg_peer *peer;

	zassert_equal(wireguard_test_install_session(tx_peer_id, &tx_session), 0);

	peer = peer_lookup_by_id(tx_peer_id);
	zassert_not_null(peer);

	peer->session.keypair.current.is_initiator = initiator;
	/* A responder sends only once it has received on the keypair */
	peer->session.keypair.current.last_rx = initiator ? 0 : 1;
	peer->session.keypair.current.expires =
		sys_timepoint_calc(K_SECONDS(REJECT_AFTER_TIME - age_s));
	peer->last_tx = 1;
	peer->send_handshake = false;
	peer->keepalive_interval = 0;
	/* Keep the periodic timer from consuming send_handshake */
	peer->last_initiation_tx = 1;
	peer->rekey_expires = sys_timepoint_calc(K_SECONDS(60));

	*peer_out = peer;

	return wireguard_peer_keepalive(tx_peer_id);
}

/* Whitepaper 6.2: the initiator rekeys after Rekey-After-Time on send. */
ZTEST(wireguard_rekey_tx, test_sending_initiator_rekeys_after_rekey_time)
{
	struct wg_peer *peer;
	int ret;

	ret = send_on_session(true, REKEY_AFTER_TIME + 5, &peer);
	zexpect_equal(ret, 0, "keepalive %d", ret);
	zexpect_true(peer->send_handshake);
}

/* One second before the keypair is rejected, a rekey must have been asked for. */
ZTEST(wireguard_rekey_tx, test_sending_initiator_rekeys_before_reject)
{
	struct wg_peer *peer;
	int ret;

	ret = send_on_session(true, REJECT_AFTER_TIME - 1, &peer);
	zexpect_equal(ret, 0, "keepalive %d", ret);
	zexpect_true(peer->send_handshake);
}

ZTEST(wireguard_rekey_tx, test_sending_initiator_young_session_no_rekey)
{
	struct wg_peer *peer;
	int ret;

	ret = send_on_session(true, REKEY_AFTER_TIME - 5, &peer);
	zexpect_equal(ret, 0, "keepalive %d", ret);
	zexpect_false(peer->send_handshake);
}

ZTEST(wireguard_rekey_tx, test_sending_responder_no_rekey)
{
	struct wg_peer *peer;
	int ret;

	ret = send_on_session(false, REKEY_AFTER_TIME + 5, &peer);
	zexpect_equal(ret, 0, "keepalive %d", ret);
	zexpect_false(peer->send_handshake);
}

/* Any transport send answers received data, so no passive keepalive is due. */
ZTEST(wireguard_rekey_tx, test_send_clears_passive_keepalive)
{
	struct wg_peer *peer;
	int ret;

	ret = send_on_session(true, 0, &peer);
	zassert_equal(ret, 0, "keepalive %d", ret);

	peer->passive_keepalive = true;
	peer->passive_keepalive_at = sys_timepoint_calc(K_NO_WAIT);
	zassert_true(should_send_keepalive(peer));

	ret = wireguard_peer_keepalive(tx_peer_id);
	zassert_equal(ret, 0, "keepalive %d", ret);
	zexpect_false(peer->passive_keepalive);
	zexpect_false(should_send_keepalive(peer));
}

/* A responder that has only received sends its first packet, such as a
 * passive keepalive, on the session and to the endpoint it learnt.
 */
ZTEST(wireguard_rekey_tx, test_responder_first_send_uses_session)
{
	struct net_sockaddr_storage learnt = { 0 };
	struct wg_peer *peer;
	int ret;

	zassert_equal(wireguard_test_install_session(tx_peer_id, &tx_session), 0);

	peer = peer_lookup_by_id(tx_peer_id);
	zassert_not_null(peer);

	peer->session.keypair.current.is_initiator = false;
	peer->session.keypair.current.last_rx = 1;
	peer->last_tx = 0;
	peer->send_handshake = false;
	peer->keepalive_interval = 0;

	net_sin(net_sad(&learnt))->sin_family = NET_AF_INET;
	net_sin(net_sad(&learnt))->sin_port = net_htons(51821);
	net_sin(net_sad(&learnt))->sin_addr.s_addr = net_htonl(0xC0000263); /* 192.0.2.99 */
	memcpy(&peer->endpoint, &learnt, sizeof(peer->endpoint));

	ret = wireguard_peer_keepalive(tx_peer_id);
	zexpect_equal(ret, 0, "keepalive %d", ret);
	zexpect_false(peer->send_handshake);
	zexpect_mem_equal(&peer->endpoint, &learnt, sizeof(learnt));

	memcpy(&peer->endpoint, &peer->cfg_endpoint, sizeof(peer->endpoint));
}

static void *tx_setup(void)
{
	struct net_if *vpn_iface = NULL;
	struct net_if *ctrl_iface;

	/* The library takes a zero tick count for "never sent", so leave the
	 * first tick behind before sending anything.
	 */
	k_sleep(K_MSEC(10));

	tx_peer_id = wireguard_test_peer_add(&vpn_iface);
	zassert_true(tx_peer_id > 0);

	/* wireguard_peer_add() attaches the peer interface to wg_ctrl */
	ctrl_iface = net_if_get_by_index(net_if_get_by_name("wg_ctrl"));
	zassert_not_null(ctrl_iface);
	zassert_equal(net_virtual_interface_attach(vpn_iface, ctrl_iface), 0);
	(void)net_if_up(ctrl_iface);

	return NULL;
}

ZTEST_SUITE(wireguard_rekey_tx, NULL, tx_setup, NULL, NULL, NULL);
