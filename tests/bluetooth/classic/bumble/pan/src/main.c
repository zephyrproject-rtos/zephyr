/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/bluetooth/assigned_numbers.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/l2cap.h>
#include <zephyr/bluetooth/classic/classic.h>
#include <zephyr/bluetooth/classic/pan.h>
#include <zephyr/bluetooth/classic/sdp.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net_buf.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/ztest.h>

#include "nsi_main.h"
#include "soc.h"
#include "cmdline.h"

LOG_MODULE_REGISTER(test_pan_bumble, LOG_LEVEL_DBG);

#define ETH_HDR_LEN 14U
#define TEST_ETHERTYPE 0x88b5U

static bt_addr_t peer_addr;

NET_BUF_POOL_DEFINE(sdp_pool, 1, BT_L2CAP_BUF_SIZE(CONFIG_BT_L2CAP_TX_MTU),
		    CONFIG_BT_CONN_TX_USER_DATA_SIZE, NULL);

static K_SEM_DEFINE(acl_conn_sem, 0, 1);
static K_SEM_DEFINE(acl_disc_sem, 0, 1);
static K_SEM_DEFINE(sdp_sem, 0, 1);
static K_SEM_DEFINE(pan_conn_sem, 0, 1);
static K_SEM_DEFINE(pan_disc_sem, 0, 1);
static K_SEM_DEFINE(rx_sem, 0, 1);

static struct bt_conn *acl_conn;
static uint8_t acl_conn_err;
static struct bt_pan *active_pan;

static uint8_t rx_buf[64];
static size_t rx_len;

static const uint8_t panu_payload[] = "panu-to-nap";
static const uint8_t nap_payload[] = "nap-to-panu";

static bool sdp_found;
static int sdp_parse_err;
static bool sdp_ascending;
static bool sdp_has_service_desc;
static bool sdp_has_security_desc;
static bool sdp_has_net_access_type;
static bool sdp_has_max_rate;
static uint16_t sdp_prev_id;
static bool sdp_first_attr;

static void br_connected(struct bt_conn *conn, uint8_t err)
{
	if ((err == 0U) && (acl_conn == NULL)) {
		acl_conn = bt_conn_ref(conn);
	}
	acl_conn_err = err;
	k_sem_give(&acl_conn_sem);
}

static void br_disconnected(struct bt_conn *conn, uint8_t reason)
{
	ARG_UNUSED(conn);
	ARG_UNUSED(reason);

	bt_conn_drop(&acl_conn);
	k_sem_give(&acl_disc_sem);
}

BT_CONN_CB_DEFINE(conn_callbacks) = {
	.connected = br_connected,
	.disconnected = br_disconnected,
};

static int pan_accept(struct bt_conn *conn)
{
	ARG_UNUSED(conn);
	return 0;
}

static void pan_connected(struct bt_pan *pan)
{
	active_pan = pan;
	k_sem_give(&pan_conn_sem);
}

static void pan_disconnected(struct bt_pan *pan)
{
	if (active_pan == pan) {
		active_pan = NULL;
	}
	k_sem_give(&pan_disc_sem);
}

static void pan_recv(struct bt_pan *pan, struct net_buf *buf)
{
	ARG_UNUSED(pan);

	rx_len = MIN(buf->len, sizeof(rx_buf));
	memcpy(rx_buf, buf->data, rx_len);
	k_sem_give(&rx_sem);
}

static const struct bt_pan_cb pan_cb = {
	.accept = pan_accept,
	.connected = pan_connected,
	.disconnected = pan_disconnected,
	.recv = pan_recv,
};

static const struct bt_pan_nap_info nap_info = {
	.net_access_type = BT_PAN_NET_ACCESS_ETHERNET_100M,
	.max_net_access_rate = 12500000U,
};

static bool sdp_attr_cb(const struct bt_sdp_attribute *attr, void *user_data)
{
	ARG_UNUSED(user_data);

	if (!sdp_first_attr && (attr->id <= sdp_prev_id)) {
		sdp_ascending = false;
	}
	sdp_first_attr = false;
	sdp_prev_id = attr->id;

	if (attr->id == BT_SDP_ATTR_SVCDESC_PRIMARY) {
		sdp_has_service_desc = true;
	} else if (attr->id == BT_SDP_ATTR_SECURITY_DESC) {
		sdp_has_security_desc = true;
	} else if (attr->id == BT_SDP_ATTR_NET_ACCESS_TYPE) {
		sdp_has_net_access_type = true;
	} else if (attr->id == BT_SDP_ATTR_MAX_NET_ACCESSRATE) {
		sdp_has_max_rate = true;
	}

	return true;
}

static uint8_t sdp_discover_cb(struct bt_conn *conn, struct bt_sdp_client_result *result,
			       const struct bt_sdp_discover_params *params)
{
	ARG_UNUSED(conn);
	ARG_UNUSED(params);

	if ((result != NULL) && (result->resp_buf != NULL)) {
		sdp_found = true;
		sdp_ascending = true;
		sdp_first_attr = true;
		sdp_parse_err = bt_sdp_record_parse(result->resp_buf, sdp_attr_cb, NULL);
	}

	k_sem_give(&sdp_sem);
	return BT_SDP_DISCOVER_UUID_STOP;
}

static struct bt_sdp_discover_params sdp_params = {
	.uuid = BT_UUID_DECLARE_16(BT_SDP_NAP_SVCLASS),
	.type = BT_SDP_DISCOVER_SERVICE_SEARCH_ATTR,
	.func = sdp_discover_cb,
	.pool = &sdp_pool,
};

static int send_test_frame(struct bt_pan *pan, const uint8_t *payload, size_t len)
{
	struct net_buf *buf;
	uint8_t eth_hdr[ETH_HDR_LEN];
	int err;

	memset(eth_hdr, 0xff, 6);
	memset(&eth_hdr[6], 0x02, 6);
	sys_put_be16(TEST_ETHERTYPE, &eth_hdr[12]);

	buf = bt_pan_alloc_buf(sizeof(eth_hdr) + len);
	if (buf == NULL) {
		return -ENOMEM;
	}

	net_buf_add_mem(buf, eth_hdr, sizeof(eth_hdr));
	net_buf_add_mem(buf, payload, len);

	err = bt_pan_send(pan, buf);
	if (err != 0) {
		net_buf_unref(buf);
	}

	return err;
}

static void *bt_setup(void)
{
	int err = bt_enable(NULL);

	zassert_equal(err, 0, "Bluetooth init failed (%d)", err);
	return NULL;
}

ZTEST(pan_panu, test_01_sdp_data_reconnect)
{
	struct bt_conn *conn;
	struct bt_pan *pan;
	int err;

	err = bt_pan_register(BT_PAN_ROLE_PANU, &pan_cb, NULL);
	zassert_equal(err, 0, "PANU register failed (%d)", err);

	conn = bt_conn_create_br(&peer_addr, BT_BR_CONN_PARAM_DEFAULT);
	zassert_not_null(conn);

	zassert_equal(k_sem_take(&acl_conn_sem, K_SECONDS(30)), 0);
	zassert_equal(acl_conn_err, 0);
	bt_conn_unref(conn);

	/* Verify the NAP SDP record has ascending IDs and required attributes. */
	err = bt_sdp_discover(acl_conn, &sdp_params);
	zassert_equal(err, 0, "SDP discover failed (%d)", err);
	zassert_equal(k_sem_take(&sdp_sem, K_SECONDS(15)), 0);
	zassert_true(sdp_found, "NAP SDP record not found");
	zassert_equal(sdp_parse_err, 0, "NAP SDP record parse failed (%d)", sdp_parse_err);
	zassert_true(sdp_ascending, "NAP SDP attributes not in ascending order");
	zassert_true(sdp_has_service_desc, "Missing Service Description");
	zassert_true(sdp_has_security_desc, "Missing Security Description");
	zassert_true(sdp_has_net_access_type, "Missing NetAccessType");
	zassert_true(sdp_has_max_rate, "Missing MaxNetAccessRate");

	/* Two sessions in sequence to cover disconnect and reconnect. */
	for (int round = 0; round < 2; round++) {
		pan = bt_pan_lookup(acl_conn);
		zassert_not_null(pan);

		err = bt_pan_connect(acl_conn, pan);
		zassert_equal(err, 0, "PAN connect failed (%d)", err);
		zassert_equal(k_sem_take(&pan_conn_sem, K_SECONDS(15)), 0);
		zassert_equal(bt_pan_get_state(pan), BT_PAN_STATE_CONNECTED);

		err = send_test_frame(pan, panu_payload, sizeof(panu_payload));
		zassert_equal(err, 0, "PANU send failed (%d)", err);

		zassert_equal(k_sem_take(&rx_sem, K_SECONDS(15)), 0);
		zassert_equal(rx_len, ETH_HDR_LEN + sizeof(nap_payload));
		zassert_mem_equal(&rx_buf[ETH_HDR_LEN], nap_payload, sizeof(nap_payload));

		err = bt_pan_disconnect(pan);
		zassert_equal(err, 0, "PAN disconnect failed (%d)", err);
		zassert_equal(k_sem_take(&pan_disc_sem, K_SECONDS(15)), 0);
	}

	err = bt_conn_disconnect(acl_conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
	zassert_equal(err, 0);
	zassert_equal(k_sem_take(&acl_disc_sem, K_SECONDS(30)), 0);
}

ZTEST_SUITE(pan_panu, NULL, bt_setup, NULL, NULL, NULL);

ZTEST(pan_nap, test_01_sdp_data_reconnect)
{
	int err;

	err = bt_pan_register(BT_PAN_ROLE_NAP, &pan_cb, &nap_info);
	zassert_equal(err, 0, "NAP register failed (%d)", err);

	err = bt_br_set_connectable(true, NULL);
	zassert_equal(err, 0);

	zassert_equal(k_sem_take(&acl_conn_sem, K_SECONDS(60)), 0);
	zassert_equal(acl_conn_err, 0);

	for (int round = 0; round < 2; round++) {
		zassert_equal(k_sem_take(&pan_conn_sem, K_SECONDS(30)), 0);
		zassert_not_null(active_pan);

		zassert_equal(k_sem_take(&rx_sem, K_SECONDS(15)), 0);
		zassert_equal(rx_len, ETH_HDR_LEN + sizeof(panu_payload));
		zassert_mem_equal(&rx_buf[ETH_HDR_LEN], panu_payload, sizeof(panu_payload));

		err = send_test_frame(active_pan, nap_payload, sizeof(nap_payload));
		zassert_equal(err, 0, "NAP send failed (%d)", err);

		zassert_equal(k_sem_take(&pan_disc_sem, K_SECONDS(15)), 0);
	}

	zassert_equal(k_sem_take(&acl_disc_sem, K_SECONDS(30)), 0);
	(void)bt_br_set_connectable(false, NULL);
}

ZTEST_SUITE(pan_nap, NULL, bt_setup, NULL, NULL, NULL);

static void cmd_peer_bd_address_found(char *argv, int offset)
{
	char *addr_str = &argv[offset];
	int err;

	err = bt_addr_from_str(addr_str, &peer_addr);
	if (err != 0) {
		LOG_ERR("Failed to parse peer Bluetooth address: %s (%d)", addr_str, err);
		nsi_exit(err);
	}
}

static void pan_bumble_args(void)
{
	static struct args_struct_t args[] = {
		{
			.is_mandatory = true,
			.option = "peer_bd_address",
			.name = "XX:XX:XX:XX:XX:XX",
			.type = 's',
			.call_when_found = cmd_peer_bd_address_found,
			.descript = "Bluetooth address of the peer device",
		},
		ARG_TABLE_ENDMARKER,
	};

	native_add_command_line_opts(args);
}

NATIVE_TASK(pan_bumble_args, PRE_BOOT_1, 20);
