/* main.c - Bluetooth PAN Access Point sample */

/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <string.h>

#include <zephyr/device.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/printk.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_ip.h>
#include <zephyr/net/icmp.h>
#include <zephyr/net/dhcpv4_server.h>

#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/classic/pan.h>

#define DHCP_POOL_BASE CONFIG_NET_CONFIG_PEER_IPV4_ADDR
#define MAC_LEN        6

/*
 * This sample is a single-peer IP endpoint: one PANU at a time is bound to
 * the one PAN interface, and it reaches the AP's own IP stack only. No frames
 * are forwarded between PANUs or to another network.
 */
BT_PAN_NET_DEVICE_DEFINE(pan_ap0, "pan_ap0", 0x02, 0x00, 0x00, 0x44, 0x00, 0x01);

static const struct bt_pan_nap_info nap_info = {
	/* No uplink: the only network reachable through this NAP is its own. */
	.net_access_type = BT_PAN_NET_ACCESS_OTHER,
	.max_net_access_rate = 0,
};

static struct net_if *pan_iface;
static K_MUTEX_DEFINE(peer_lock);
static struct bt_pan *active_pan;
static uint8_t active_peer_mac[MAC_LEN];
static uint32_t session_gen;
static struct k_work_delayable ping_work;
static bool dhcp_server_running;

static enum net_verdict ping_reply(struct net_icmp_ctx *ctx, struct net_pkt *pkt,
				   struct net_icmp_ip_hdr *hdr, struct net_icmp_hdr *icmp_hdr,
				   void *user_data)
{
	ARG_UNUSED(ctx);
	ARG_UNUSED(pkt);
	ARG_UNUSED(hdr);
	ARG_UNUSED(icmp_hdr);
	ARG_UNUSED(user_data);

	printk("Ping reply received\n");
	return NET_OK;
}

static struct net_icmp_ctx ping_ctx;

struct lease_query {
	uint8_t mac[MAC_LEN];
	struct net_in_addr addr;
};

static void lease_cb(struct net_if *iface, struct dhcpv4_addr_slot *lease, void *user_data)
{
	struct lease_query *query = user_data;

	ARG_UNUSED(iface);

	if ((lease->state == DHCPV4_SERVER_ADDR_ALLOCATED) &&
	    (lease->client_id.hw_addr_len == MAC_LEN) &&
	    (memcmp(lease->client_id.hw_addr_buf, query->mac, MAC_LEN) == 0)) {
		query->addr = lease->addr;
	}
}

/* The address leased to the connected peer, by its MAC address. */
static int ping_target(const uint8_t peer_mac[MAC_LEN], struct net_in_addr *target)
{
	struct lease_query query = {
		.addr = { .s_addr = 0U },
	};

	memcpy(query.mac, peer_mac, MAC_LEN);
	(void)net_dhcpv4_server_foreach_lease(pan_iface, lease_cb, &query);
	*target = query.addr;

	return (target->s_addr != 0U) ? 0 : -ENOENT;
}

static void send_ping(struct k_work *work)
{
	struct net_sockaddr_in dst = {
		.sin_family = NET_AF_INET,
		.sin_port = 0,
	};
	struct net_icmp_ping_params params = {
		.identifier = 0x1234,
		.sequence = 1,
		.data_size = 32,
	};
	char addr_str[NET_IPV4_ADDR_LEN];
	uint8_t peer_mac[MAC_LEN];
	uint32_t gen;
	int ret;

	ARG_UNUSED(work);

	k_mutex_lock(&peer_lock, K_FOREVER);
	if ((active_pan == NULL) || (bt_pan_get_state(active_pan) != BT_PAN_STATE_CONNECTED)) {
		k_mutex_unlock(&peer_lock);
		return;
	}
	memcpy(peer_mac, active_peer_mac, MAC_LEN);
	gen = session_gen;
	k_mutex_unlock(&peer_lock);

	ret = ping_target(peer_mac, &dst.sin_addr);
	if (ret != 0) {
		printk("Peer has no DHCP lease yet\n");
	} else {
		(void)net_addr_ntop(NET_AF_INET, &dst.sin_addr, addr_str, sizeof(addr_str));

		ret = net_icmp_send_echo_request_no_wait(&ping_ctx, pan_iface,
							 (struct net_sockaddr *)&dst, &params,
							 NULL);
		if (ret == 0) {
			printk("Ping sent to %s\n", addr_str);
		} else {
			printk("Ping to %s failed (%d)\n", addr_str, ret);
		}
	}

	k_mutex_lock(&peer_lock, K_FOREVER);
	if ((active_pan != NULL) && (session_gen == gen)) {
		(void)k_work_schedule(&ping_work, K_SECONDS(5));
	}
	k_mutex_unlock(&peer_lock);
}

static int start_dhcp_server(void)
{
	struct net_in_addr pool_start;
	int ret;

	if (dhcp_server_running) {
		return 0;
	}

	ret = net_addr_pton(NET_AF_INET, DHCP_POOL_BASE, &pool_start);
	if (ret != 0) {
		printk("Invalid DHCP pool base %s\n", DHCP_POOL_BASE);
		return ret;
	}

	ret = net_dhcpv4_server_start(pan_iface, &pool_start);
	if (ret != 0) {
		printk("DHCP server start failed (%d)\n", ret);
		return ret;
	}

	dhcp_server_running = true;
	printk("DHCPv4 server started, pool base %s\n", DHCP_POOL_BASE);
	return 0;
}

static int pan_accept(struct bt_conn *conn)
{
	int err;

	ARG_UNUSED(conn);

	/* The single PAN interface carries one peer at a time. */
	k_mutex_lock(&peer_lock, K_FOREVER);
	err = (active_pan == NULL) ? 0 : -EBUSY;
	k_mutex_unlock(&peer_lock);

	return err;
}

static void pan_connected(struct bt_pan *pan)
{
	const bt_addr_t *peer;
	int err;

	printk("PAN connected\n");

	err = bt_pan_net_attach(pan, pan_iface);
	if (err != 0) {
		printk("PAN attach failed (%d)\n", err);
		(void)bt_pan_disconnect(pan);
		return;
	}

	/* BNEP peers use their Bluetooth address, in Ethernet order, as MAC. */
	peer = bt_conn_get_dst_br(bt_pan_get_conn(pan));

	k_mutex_lock(&peer_lock, K_FOREVER);
	sys_memcpy_swap(active_peer_mac, peer->val, MAC_LEN);
	active_pan = pan;
	session_gen++;
	/* Allow time for the peer to obtain a DHCP lease before pinging. */
	(void)k_work_reschedule(&ping_work, K_SECONDS(5));
	k_mutex_unlock(&peer_lock);
}

static void pan_disconnected(struct bt_pan *pan)
{
	printk("PAN disconnected\n");

	k_mutex_lock(&peer_lock, K_FOREVER);
	if (active_pan == pan) {
		active_pan = NULL;
		session_gen++;
		memset(active_peer_mac, 0, sizeof(active_peer_mac));
		(void)k_work_cancel_delayable(&ping_work);
	}
	k_mutex_unlock(&peer_lock);
}

static struct bt_pan_cb pan_cb = {
	.accept = pan_accept,
	.connected = pan_connected,
	.disconnected = pan_disconnected,
};

/*
 * The interface has no carrier until a PANU connects, so configure the AP
 * address here instead of relying on the net_config helper to wait for it.
 */
static int configure_ipv4(void)
{
	struct net_in_addr addr;
	struct net_in_addr netmask;
	struct net_in_addr gw;

	if (net_addr_pton(NET_AF_INET, CONFIG_NET_CONFIG_MY_IPV4_ADDR, &addr) != 0) {
		printk("Invalid AP address %s\n", CONFIG_NET_CONFIG_MY_IPV4_ADDR);
		return -EINVAL;
	}

	if (net_if_ipv4_addr_add(pan_iface, &addr, NET_ADDR_MANUAL, 0) == NULL) {
		printk("Failed to set AP address %s\n", CONFIG_NET_CONFIG_MY_IPV4_ADDR);
		return -EADDRNOTAVAIL;
	}

	if (net_addr_pton(NET_AF_INET, CONFIG_NET_CONFIG_MY_IPV4_NETMASK, &netmask) != 0) {
		printk("Invalid netmask %s\n", CONFIG_NET_CONFIG_MY_IPV4_NETMASK);
		return -EINVAL;
	}

	if (!net_if_ipv4_set_netmask_by_addr(pan_iface, &addr, &netmask)) {
		printk("Failed to set netmask %s\n", CONFIG_NET_CONFIG_MY_IPV4_NETMASK);
		return -EINVAL;
	}

	/* Handed to DHCP clients as their router. */
	if (net_addr_pton(NET_AF_INET, CONFIG_NET_CONFIG_MY_IPV4_GW, &gw) == 0) {
		net_if_ipv4_set_gw(pan_iface, &gw);
	}

	printk("PAN AP address %s\n", CONFIG_NET_CONFIG_MY_IPV4_ADDR);

	return 0;
}

static int pan_iface_init(void)
{
	int err;

	pan_iface = bt_pan_net_get_iface(DEVICE_GET(pan_ap0));
	if (pan_iface == NULL) {
		printk("PAN network interface not found\n");
		return -ENODEV;
	}

	err = net_if_up(pan_iface);
	if ((err != 0) && (err != -EALREADY)) {
		printk("PAN network interface up failed (%d)\n", err);
		return err;
	}

	return configure_ipv4();
}

static void bt_ready(int err)
{
	if (err != 0) {
		printk("Bluetooth init failed (err %d)\n", err);
		return;
	}

	printk("Bluetooth PAN AP initialized\n");

	if (pan_iface_init() != 0) {
		return;
	}

	if (start_dhcp_server() != 0) {
		return;
	}

	err = bt_pan_register(BT_PAN_ROLE_NAP, &pan_cb, &nap_info);
	if (err != 0) {
		printk("PAN register failed (err %d)\n", err);
		return;
	}

	err = bt_br_set_connectable(true, NULL);
	if (err != 0) {
		printk("Set connectable failed (err %d)\n", err);
		return;
	}

	err = bt_br_set_discoverable(true, false);
	if (err != 0) {
		printk("Set discoverable failed (err %d)\n", err);
		return;
	}

	printk("Waiting for PANU connection...\n");
}

int main(void)
{
	int err;

	k_work_init_delayable(&ping_work, send_ping);

	err = net_icmp_init_ctx(&ping_ctx, NET_AF_INET, NET_ICMPV4_ECHO_REPLY, 0, ping_reply);
	if (err != 0) {
		printk("ICMP init failed (%d)\n", err);
		return 0;
	}

	err = bt_enable(bt_ready);
	if (err != 0) {
		printk("Bluetooth init failed (err %d)\n", err);
		return 0;
	}

	return 0;
}
