/*
 * Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/ztest.h>
#include <zephyr/net/dummy.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_ip.h>
#include <zephyr/net/net_mgmt.h>
#include <zephyr/net/net_pkt.h>
#include <zephyr/net/virtual.h>
#include <zephyr/net/virtual_mgmt.h>
#include <zephyr/net/wireguard.h>
#include <zephyr/sys/base64.h>

#include "wg_test_helpers.h"

#define KEY_LEN    32
#define KEY_B64LEN 45

#define MY_ADDR    0xC6336401U /* 198.51.100.1 */
#define MIRROR     0xC6336402U /* 198.51.100.2 */

/* The server and its second client are both here, on the same UDP port, and the
 * stack drops what it gets from its own address and port. This interface sends
 * every packet back with its addresses swapped: each end sees the other one at
 * the MIRROR address.
 */
static int mirror_send(const struct device *dev, struct net_pkt *pkt)
{
	struct net_pkt *back;
	struct net_ipv4_hdr *hdr;
	uint8_t src[NET_IPV4_ADDR_SIZE];

	ARG_UNUSED(dev);

	back = net_pkt_rx_clone(pkt, K_NO_WAIT);
	if (back == NULL) {
		return -ENOMEM;
	}

	hdr = (struct net_ipv4_hdr *)net_pkt_ip_data(back);
	memcpy(src, hdr->src, sizeof(src));
	memcpy(hdr->src, hdr->dst, sizeof(hdr->src));
	memcpy(hdr->dst, src, sizeof(hdr->dst));

	if (net_recv_data(net_pkt_iface(pkt), back) < 0) {
		net_pkt_unref(back);
	}

	return 0;
}

static void mirror_init(struct net_if *iface)
{
	struct net_in_addr addr = { .s_addr = net_htonl(MY_ADDR) };
	struct net_in_addr netmask = { .s_addr = net_htonl(0xFFFFFF00U) };

	(void)net_if_ipv4_addr_add(iface, &addr, NET_ADDR_MANUAL, 0);
	(void)net_if_ipv4_set_netmask_by_addr(iface, &addr, &netmask);
}

static DEVICE_API(dummy, mirror_api) = {
	.iface_api.init = mirror_init,
	.send = mirror_send,
};

NET_DEVICE_INIT(wg_test_mirror, "wg_test_mirror", NULL, NULL, NULL, NULL,
		CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, &mirror_api, DUMMY_L2,
		NET_L2_GET_CTX_TYPE(DUMMY_L2), 1500);

/* The server has an interface per client, all with its one key pair */
enum {
	SERVER_FIRST,
	SERVER_SECOND,
	CLIENT,
	IFACES,
};

struct vpn_ifaces {
	struct net_if *iface[IFACES];
	int count;
};

static void collect_vpn_iface(struct net_if *iface, void *user_data)
{
	struct vpn_ifaces *ifaces = user_data;

	if (ifaces->count < IFACES && net_if_l2(iface) == &NET_L2_GET_NAME(VIRTUAL) &&
	    net_virtual_get_iface_capabilities(iface) == VIRTUAL_INTERFACE_VPN &&
	    net_virtual_get_iface(iface) == NULL) {
		ifaces->iface[ifaces->count++] = iface;
	}
}

static void set_key(struct net_if *iface, uint8_t seed, char public_key[KEY_B64LEN])
{
	struct virtual_interface_req_params params = { 0 };
	uint8_t key[KEY_LEN];
	size_t olen;
	int ret;

	(void)memset(key, seed, sizeof(key));
	params.private_key.data = key;
	params.private_key.len = sizeof(key);

	ret = net_mgmt(NET_REQUEST_VIRTUAL_INTERFACE_SET_PRIVATE_KEY, iface, &params,
		       sizeof(params));
	zassert_equal(ret, 0, "Cannot set the private key (%d)", ret);

	(void)memset(&params, 0, sizeof(params));
	ret = net_mgmt(NET_REQUEST_VIRTUAL_INTERFACE_GET_PUBLIC_KEY, iface, &params,
		       sizeof(params));
	zassert_equal(ret, 0, "Cannot get the public key (%d)", ret);

	ret = base64_encode(public_key, KEY_B64LEN, &olen, params.public_key.data,
			    params.public_key.len);
	zassert_equal(ret, 0, "Cannot encode the public key (%d)", ret);
}

static bool wait_for_session(int peer_id)
{
	struct wireguard_test_keypair_state state = { 0 };
	k_timepoint_t end = sys_timepoint_calc(K_SECONDS(2));

	do {
		if (wireguard_test_peer_keypair_state(peer_id, &state) == 0 &&
		    state.current_valid) {
			return true;
		}

		k_sleep(K_MSEC(10));
	} while (!sys_timepoint_expired(end));

	return false;
}

static int add_peer(const char *public_key, uint32_t endpoint, struct net_if *expected)
{
	struct wireguard_peer_config config = {
		.public_key = public_key,
	};
	struct net_sockaddr_in *server = (struct net_sockaddr_in *)&config.endpoint_ip;
	struct net_if *peer_iface = NULL;
	int peer_id;

	if (endpoint != 0U) {
		server->sin_family = NET_AF_INET;
		server->sin_port = net_htons(CONFIG_WIREGUARD_PORT);
		server->sin_addr.s_addr = net_htonl(endpoint);
	}

	peer_id = wireguard_peer_add(&config, &peer_iface);
	zexpect_true(peer_id > 0, "Peer add failed (%d)", peer_id);
	zexpect_equal(peer_iface, expected, "Peer on another interface");

	return peer_id;
}

/* A client that is not the first peer of the server gets a session too */
ZTEST(wireguard_peers, test_server_session_with_second_client)
{
	char first_client_key[KEY_B64LEN];
	char client_key[KEY_B64LEN];
	char server_key[KEY_B64LEN];
	struct vpn_ifaces ifaces = { 0 };
	int peer_id[IFACES];

	net_if_foreach(collect_vpn_iface, &ifaces);
	zassert_equal(ifaces.count, IFACES, "Only %d VPN interfaces", ifaces.count);

	set_key(ifaces.iface[SERVER_FIRST], 0x40, server_key);
	set_key(ifaces.iface[SERVER_SECOND], 0x40, server_key);
	set_key(ifaces.iface[CLIENT], 0x50, first_client_key);
	set_key(ifaces.iface[CLIENT], 0x60, client_key);

	/* The peers take the interfaces in this order */
	peer_id[SERVER_FIRST] = add_peer(first_client_key, 0, ifaces.iface[SERVER_FIRST]);
	peer_id[SERVER_SECOND] = add_peer(client_key, 0, ifaces.iface[SERVER_SECOND]);
	peer_id[CLIENT] = add_peer(server_key, MIRROR, ifaces.iface[CLIENT]);

	/* The first keepalive starts the handshake. The next one is the first data
	 * of the session, which the server needs to start using it.
	 */
	zexpect_equal(wireguard_peer_keepalive(peer_id[CLIENT]), 0);
	zexpect_true(wait_for_session(peer_id[CLIENT]), "The client has no session");
	zexpect_equal(wireguard_peer_keepalive(peer_id[CLIENT]), 0);
	zexpect_true(wait_for_session(peer_id[SERVER_SECOND]), "The server has no session");

	for (int i = 0; i < IFACES; i++) {
		if (peer_id[i] > 0) {
			zexpect_equal(wireguard_peer_remove(peer_id[i]), 0);
		}
	}
}

ZTEST_SUITE(wireguard_peers, NULL, NULL, NULL, NULL, NULL);
