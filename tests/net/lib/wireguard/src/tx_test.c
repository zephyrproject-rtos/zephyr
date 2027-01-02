/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/ztest.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_ip.h>
#include <zephyr/net/net_mgmt.h>
#include <zephyr/net/net_pkt.h>
#include <zephyr/net/virtual.h>
#include <zephyr/net/virtual_mgmt.h>
#include <zephyr/net/wireguard.h>
#include <zephyr/sys/base64.h>

#include "wg_test_helpers.h"

static const struct wireguard_test_session session = {
	.recv_key = { 0x01, 0x02, 0x03, 0x04 },
	.send_key = { 0x11, 0x12, 0x13, 0x14 },
	.local_index = 1,
	.remote_index = 2,
};

static struct net_if *peer_iface;
static int peer_id;

/* Find the interface that the next peer gets, the first one not attached yet */
static void find_vpn_iface(struct net_if *iface, void *user_data)
{
	struct net_if **found = user_data;

	if (*found == NULL && net_if_l2(iface) == &NET_L2_GET_NAME(VIRTUAL) &&
	    net_virtual_get_iface_capabilities(iface) == VIRTUAL_INTERFACE_VPN &&
	    net_virtual_get_iface(iface) == NULL) {
		*found = iface;
	}
}

static void set_private_key(void)
{
	static const char *private_key = "lmAIbJR8PQOpgJxmfOydBiDbexTMEKsjglZ1sj3kIjs=";
	struct virtual_interface_req_params params = { 0 };
	struct net_if *vpn_iface = NULL;
	uint8_t key[32];
	size_t olen;
	int ret;

	net_if_foreach(find_vpn_iface, &vpn_iface);
	zassert_not_null(vpn_iface, "No VPN interface");

	ret = base64_decode(key, sizeof(key), &olen, private_key, strlen(private_key));
	zassert_true(ret == 0 && olen == sizeof(key), "Cannot decode the private key");

	params.private_key.data = key;
	params.private_key.len = sizeof(key);

	ret = net_mgmt(NET_REQUEST_VIRTUAL_INTERFACE_SET_PRIVATE_KEY, vpn_iface, &params,
		       sizeof(params));
	zassert_ok(ret, "Cannot set the private key (%d)", ret);
}

static void tx_before(void *fixture)
{
	struct wireguard_peer_config config = {
		/* Not the key of another test, peers left by those can still hold it */
		.public_key = "u2uZTrysYhXDnXZ1YTxkGqTQZYECqSW58QBM3GHFoCA=",
	};
	struct net_sockaddr_in src = {
		.sin_family = NET_AF_INET,
		.sin_port = net_htons(40000),
		.sin_addr = NET_INADDR_LOOPBACK_INIT,
	};
	uint8_t keepalive[16];
	size_t len;
	int ret;

	ARG_UNUSED(fixture);

	set_private_key();

	peer_id = wireguard_peer_add(&config, &peer_iface);
	zassert_true(peer_id > 0, "Peer add failed (%d)", peer_id);

	ret = wireguard_test_install_session(peer_id, &session);
	zassert_ok(ret, "Session install failed (%d)", ret);

	/* The peer endpoint is learnt from an authenticated message */
	ret = wireguard_test_encrypt(session.recv_key, 0, NULL, 0, keepalive,
				     sizeof(keepalive), &len);
	zassert_ok(ret, "Cannot encrypt a keepalive (%d)", ret);

	ret = wireguard_test_inject_transport(peer_id, (struct net_sockaddr *)&src, 0,
					      keepalive, len);
	zassert_ok(ret, "Cannot receive a keepalive (%d)", ret);
}

static void tx_after(void *fixture)
{
	ARG_UNUSED(fixture);

	(void)wireguard_peer_remove(peer_id);
}

/* An empty packet passes the allowed IP check */
static int send_packet(void)
{
	const struct virtual_interface_driver_api *api = net_if_get_device(peer_iface)->api;
	struct net_pkt *pkt;
	int ret;

	pkt = net_pkt_alloc_with_buffer(peer_iface, 0, NET_AF_INET, 0, K_NO_WAIT);
	zassert_not_null(pkt, "Cannot allocate a packet");

	ret = api->send(peer_iface, pkt);
	if (ret < 0) {
		/* A packet that is not sent is left to the caller */
		net_pkt_unref(pkt);
	}

	return ret;
}

/* A packet that could not be encrypted must be dropped, and its buffer freed */
ZTEST(wireguard_tx, test_encrypt_failure_drops_packet)
{
	struct net_stats_vpn before;
	struct net_stats_vpn after;
	int ret;

	ret = send_packet();
	zassert_ok(ret, "Cannot send with a valid key (%d)", ret);

	ret = wireguard_test_destroy_sending_key(peer_id);
	zassert_ok(ret, "Cannot destroy the sending key (%d)", ret);

	ret = wireguard_test_get_stats(peer_id, &before);
	zassert_ok(ret, "Cannot read the statistics (%d)", ret);

	/* More rounds than there are buffers */
	for (int i = 0; i <= CONFIG_WIREGUARD_BUF_COUNT; i++) {
		ret = send_packet();
		zexpect_equal(ret, -EINVAL, "Round %d: unexpected result %d", i, ret);
	}

	ret = wireguard_test_get_stats(peer_id, &after);
	zassert_ok(ret, "Cannot read the statistics (%d)", ret);

	zexpect_equal(after.valid_tx, before.valid_tx, "Unencrypted packet sent");
	zexpect_equal(after.drop_tx, before.drop_tx + CONFIG_WIREGUARD_BUF_COUNT + 1,
		      "Drops not counted");
	zexpect_equal(after.alloc_failed, before.alloc_failed, "Buffer leaked");
}

ZTEST_SUITE(wireguard_tx, NULL, NULL, tx_before, tx_after, NULL);
