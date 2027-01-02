/* main.c - Bluetooth PAN User sample */

/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>

#include <zephyr/device.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/printk.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_mgmt.h>
#include <zephyr/net/net_ip.h>
#include <zephyr/net/icmp.h>
#include <zephyr/net/dhcpv4.h>

#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/assigned_numbers.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/hci_types.h>
#include <zephyr/bluetooth/l2cap.h>
#include <zephyr/bluetooth/classic/sdp.h>
#include <zephyr/bluetooth/classic/pan.h>

#define MAX_CANDIDATES 8

BT_PAN_NET_DEVICE_DEFINE(pan_panu0, "pan_panu0", 0x02, 0x00, 0x00, 0x44, 0x00, 0x02);

NET_BUF_POOL_DEFINE(sdp_discover_pool, 1, BT_L2CAP_BUF_SIZE(CONFIG_BT_L2CAP_TX_MTU),
		    CONFIG_BT_CONN_TX_USER_DATA_SIZE, NULL);

static struct net_if *pan_iface;
static struct bt_conn *default_conn;
static struct bt_pan *active_pan;
static struct net_in_addr gateway;
static struct k_work_delayable ping_work;
static struct k_work discover_work;
static struct k_work next_work;

static struct bt_br_discovery_param br_discover = {
	.length = 10,
	.limited = false,
};

/* Devices that may be NAPs, tried in turn until one accepts a PAN connection. */
static bt_addr_t candidates[MAX_CANDIDATES];
static size_t candidate_count;
static size_t candidate_next;
static bool pan_was_connected;

/*
 * Class of Device is only a hint. Dedicated NAPs advertise LAN/Network Access
 * Point, while phones sharing their network often keep Phone as the major
 * class and may only set the Networking service bit. The NAP SDP record is
 * what decides.
 */
static bool may_be_nap(const struct bt_br_discovery_result *result)
{
	uint32_t cod = sys_get_le24(result->cod);
	uint8_t major = (uint8_t)BT_COD_MAJOR_DEVICE_CLASS(result->cod);

	return (major == BT_COD_MAJOR_DEVICE_CLASS_LAN_NETWORK) ||
	       (major == BT_COD_MAJOR_DEVICE_CLASS_PHONE) ||
	       ((cod & BT_COD_MAJOR_SVC_CLASS_NETWORKING) != 0U);
}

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

static void send_ping(struct k_work *work)
{
	struct net_sockaddr_in dst = {
		.sin_family = NET_AF_INET,
		.sin_port = 0,
		.sin_addr = gateway,
	};
	struct net_icmp_ping_params params = {
		.identifier = 0x5678,
		.sequence = 1,
		.data_size = 32,
	};
	char addr_str[NET_IPV4_ADDR_LEN];
	int ret;

	ARG_UNUSED(work);

	if (active_pan == NULL || bt_pan_get_state(active_pan) != BT_PAN_STATE_CONNECTED) {
		return;
	}

	(void)net_addr_ntop(NET_AF_INET, &gateway, addr_str, sizeof(addr_str));

	ret = net_icmp_send_echo_request_no_wait(&ping_ctx, pan_iface,
						 (struct net_sockaddr *)&dst, &params, NULL);
	if (ret == 0) {
		printk("Ping sent to %s\n", addr_str);
	} else {
		printk("Ping to %s failed (%d)\n", addr_str, ret);
	}

	(void)k_work_schedule(&ping_work, K_SECONDS(5));
}

static void ipv4_addr_add_handler(struct net_mgmt_event_callback *cb, uint64_t mgmt_event,
				  struct net_if *iface)
{
	char buf[NET_IPV4_ADDR_LEN];

	ARG_UNUSED(cb);

	if (mgmt_event != NET_EVENT_IPV4_ADDR_ADD || iface != pan_iface) {
		return;
	}

	for (int i = 0; i < NET_IF_MAX_IPV4_ADDR; i++) {
		if (iface->config.ip.ipv4->unicast[i].ipv4.addr_type != NET_ADDR_DHCP) {
			continue;
		}

		gateway = iface->config.ip.ipv4->gw;

		printk("DHCP address: %s\n",
		       net_addr_ntop(NET_AF_INET,
				     &iface->config.ip.ipv4->unicast[i].ipv4.address.in_addr, buf,
				     sizeof(buf)));
		if (net_ipv4_is_addr_unspecified(&gateway)) {
			printk("DHCP offered no router, nothing to ping\n");
			return;
		}

		printk("DHCP gateway: %s\n",
		       net_addr_ntop(NET_AF_INET, &gateway, buf, sizeof(buf)));

		(void)k_work_schedule(&ping_work, K_SECONDS(1));
		return;
	}
}

static void pan_connected(struct bt_pan *pan)
{
	int err;

	printk("PAN connected\n");

	err = bt_pan_net_attach(pan, pan_iface);
	if (err != 0) {
		printk("PAN attach failed (%d)\n", err);
		(void)bt_pan_disconnect(pan);
		return;
	}

	active_pan = pan;
	pan_was_connected = true;
	net_dhcpv4_restart(pan_iface);
	printk("DHCPv4 client started\n");
}

static void pan_disconnected(struct bt_pan *pan)
{
	struct bt_conn *conn;

	printk("PAN disconnected\n");

	if (active_pan == pan) {
		(void)k_work_cancel_delayable(&ping_work);
		net_dhcpv4_stop(pan_iface);
		active_pan = NULL;
	}

	/* The ACL can stay up after BNEP closes. Drop it to move on. */
	conn = bt_pan_get_conn(pan);
	if (conn != NULL) {
		(void)bt_conn_disconnect(conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
	}
}

static struct bt_pan_cb pan_cb = {
	.connected = pan_connected,
	.disconnected = pan_disconnected,
};

static void start_pan(struct bt_conn *conn)
{
	struct bt_pan *pan;
	int err;

	pan = bt_pan_lookup(conn);
	if (pan == NULL) {
		printk("No PAN session\n");
		(void)bt_conn_disconnect(conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
		return;
	}

	err = bt_pan_connect(conn, pan);
	if (err != 0) {
		printk("PAN connect failed (%d)\n", err);
		(void)bt_conn_disconnect(conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
	}
}

static uint8_t sdp_discover_cb(struct bt_conn *conn, struct bt_sdp_client_result *result,
			       const struct bt_sdp_discover_params *params)
{
	ARG_UNUSED(params);

	if ((result == NULL) || (result->resp_buf == NULL)) {
		printk("Peer has no NAP service\n");
		(void)bt_conn_disconnect(conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
		return BT_SDP_DISCOVER_UUID_STOP;
	}

	printk("Peer offers NAP, connecting PAN\n");
	start_pan(conn);

	return BT_SDP_DISCOVER_UUID_STOP;
}

static struct bt_sdp_discover_params sdp_discover = {
	.uuid = BT_UUID_DECLARE_16(BT_SDP_NAP_SVCLASS),
	.type = BT_SDP_DISCOVER_SERVICE_SEARCH_ATTR,
	.func = sdp_discover_cb,
	.pool = &sdp_discover_pool,
};

static void acl_connected(struct bt_conn *conn, uint8_t err)
{
	int ret;

	if (conn != default_conn) {
		return;
	}

	if (err != 0) {
		printk("ACL connection failed (err %u)\n", err);
		default_conn = NULL;
		(void)k_work_submit(&next_work);
		return;
	}

	printk("ACL connected, looking for the NAP service\n");

	ret = bt_sdp_discover(conn, &sdp_discover);
	if (ret != 0) {
		printk("SDP discovery failed (%d)\n", ret);
		(void)bt_conn_disconnect(conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
	}
}

static void acl_disconnected(struct bt_conn *conn, uint8_t reason)
{
	printk("ACL disconnected (reason 0x%02x)\n", reason);

	if (default_conn != conn) {
		return;
	}

	/* Creation reference was released in connect_candidate(). */
	default_conn = NULL;

	if (pan_was_connected) {
		/* Start over: the peer list may be stale by now. */
		candidate_next = candidate_count;
		pan_was_connected = false;
	}

	(void)k_work_submit(&next_work);
}

BT_CONN_CB_DEFINE(conn_callbacks) = {
	.connected = acl_connected,
	.disconnected = acl_disconnected,
};

static void next_work_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	while (candidate_next < candidate_count) {
		const bt_addr_t *addr = &candidates[candidate_next++];
		char addr_str[BT_ADDR_STR_LEN];

		bt_addr_to_str(addr, addr_str, sizeof(addr_str));
		printk("Trying %s\n", addr_str);

		default_conn = bt_conn_create_br(addr, BT_BR_CONN_PARAM_DEFAULT);
		if (default_conn != NULL) {
			/* The connection callbacks track it from here. */
			bt_conn_unref(default_conn);
			return;
		}

		printk("Failed to create connection\n");
	}

	(void)k_work_submit(&discover_work);
}

static void discovery_timeout_cb(const struct bt_br_discovery_result *results, size_t count)
{
	candidate_count = 0U;
	candidate_next = 0U;

	for (size_t i = 0; i < count; i++) {
		printk("Device[%zu]: %s, rssi %d, cod 0x%02x%02x%02x\n", i,
		       bt_addr_str(&results[i].addr), results[i].rssi, results[i].cod[2],
		       results[i].cod[1], results[i].cod[0]);

		if (may_be_nap(&results[i]) && (candidate_count < ARRAY_SIZE(candidates))) {
			bt_addr_copy(&candidates[candidate_count++], &results[i].addr);
		}
	}

	(void)k_work_submit(&next_work);
}

static void discover_work_handler(struct k_work *work)
{
	static struct bt_br_discovery_result scan_result[MAX_CANDIDATES];
	int err;

	ARG_UNUSED(work);

	err = bt_br_discovery_start(&br_discover, scan_result, ARRAY_SIZE(scan_result));
	if (err != 0) {
		printk("Discovery start failed (%d)\n", err);
	}
}

static struct bt_br_discovery_cb discovery_cb = {
	.timeout = discovery_timeout_cb,
};

static int pan_iface_init(void)
{
	int err;

	pan_iface = bt_pan_net_get_iface(DEVICE_GET(pan_panu0));
	if (pan_iface == NULL) {
		printk("PAN network interface not found\n");
		return -ENODEV;
	}

	err = net_if_up(pan_iface);
	if ((err != 0) && (err != -EALREADY)) {
		printk("PAN network interface up failed (%d)\n", err);
		return err;
	}

	return 0;
}

static void bt_ready(int err)
{
	if (err != 0) {
		printk("Bluetooth init failed (err %d)\n", err);
		return;
	}

	printk("Bluetooth PAN User initialized\n");

	if (pan_iface_init() != 0) {
		return;
	}

	err = bt_pan_register(BT_PAN_ROLE_PANU, &pan_cb, NULL);
	if (err != 0) {
		printk("PAN register failed (err %d)\n", err);
		return;
	}

	bt_br_discovery_cb_register(&discovery_cb);

	(void)k_work_submit(&discover_work);
}

int main(void)
{
	static struct net_mgmt_event_callback ipv4_cb;
	int err;

	k_work_init_delayable(&ping_work, send_ping);
	k_work_init(&discover_work, discover_work_handler);
	k_work_init(&next_work, next_work_handler);

	net_mgmt_init_event_callback(&ipv4_cb, ipv4_addr_add_handler, NET_EVENT_IPV4_ADDR_ADD);
	net_mgmt_add_event_callback(&ipv4_cb);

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
