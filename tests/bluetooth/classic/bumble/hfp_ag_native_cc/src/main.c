/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Xiaomi Corporation
 * SPDX-License-Identifier: Apache-2.0
 */

/* The hfp_hf suite sends its AT commands over RFCOMM itself, so it can send a
 * command while another one is deferred. Both suites run the same steps and
 * synchronize only through the AT commands and result codes.
 */

#include <errno.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/classic/classic.h>
#include <zephyr/bluetooth/classic/hfp_ag.h>
#include <zephyr/bluetooth/classic/rfcomm.h>
#include <zephyr/bluetooth/classic/sdp.h>
#include <zephyr/logging/log.h>
#include <zephyr/net_buf.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/ztest.h>

#include "nsi_main.h"
#include "soc.h"
#include "cmdline.h"

LOG_MODULE_REGISTER(test_hfp_ag_native_cc, LOG_LEVEL_DBG);

#define DEFER_TIMEOUT_MS CONFIG_BT_HFP_AG_NATIVE_CALL_CONTROL_TIMEOUT

/* Type of a number in an unknown format, 3GPP TS 24.008 10.5.4.7 */
#define NUMBER_TYPE_UNKNOWN 129U

/* Bounds each wait for the peer, except for a deferred command timeout */
#define STEP_TIMEOUT K_SECONDS(30)

static bt_addr_t peer_addr;

static void *bt_setup(void)
{
	int err;

	err = bt_enable(NULL);
	zassert_equal(err, 0, "Bluetooth init failed (err %d)", err);

	return NULL;
}

/* AG */

static K_SEM_DEFINE(ag_connected_sem, 0, 1);
static K_SEM_DEFINE(ag_disconnected_sem, 0, 1);
static K_SEM_DEFINE(number_call_sem, 0, 1);
static K_SEM_DEFINE(hangup_sem, 0, 1);
static K_SEM_DEFINE(clcc_sem, 0, 1);

static struct bt_hfp_ag *hfp_ag;
static char dialed_number[CONFIG_BT_HFP_AG_PHONE_NUMBER_MAX_LEN + 1];
static bool call_dialing;
static bool clcc_overlong;
static char overlong_number[CONFIG_BT_HFP_AG_PHONE_NUMBER_MAX_LEN + 2];
static atomic_t clcc_count;

static void ag_connected(struct bt_conn *conn, struct bt_hfp_ag *ag)
{
	LOG_DBG("AG connected: conn %p ag %p", (void *)conn, (void *)ag);
	hfp_ag = ag;
	k_sem_give(&ag_connected_sem);
}

static void ag_disconnected(struct bt_hfp_ag *ag)
{
	LOG_DBG("AG disconnected: ag %p", (void *)ag);
	k_sem_give(&ag_disconnected_sem);
}

/* Defers every dial command, the test thread completes it */
static int cc_number_call(struct bt_hfp_ag *ag, const char *number)
{
	if (strlen(number) >= sizeof(dialed_number)) {
		return -ENAMETOOLONG;
	}

	strcpy(dialed_number, number);
	call_dialing = true;
	k_sem_give(&number_call_sem);

	return -EINPROGRESS;
}

static int cc_hangup(struct bt_hfp_ag *ag)
{
	int err;

	call_dialing = false;
	err = bt_hfp_ag_native_call_control_set_indicator(ag, BT_HFP_AG_CALL_SETUP_IND, 0);
	k_sem_give(&hangup_sem);

	return err;
}

static int cc_clcc(struct bt_hfp_ag *ag)
{
	const char *number = NULL;
	int err = 0;

	atomic_inc(&clcc_count);

	if (clcc_overlong) {
		number = overlong_number;
	} else if (call_dialing) {
		number = dialed_number;
	}

	if (number != NULL) {
		err = bt_hfp_ag_native_call_control_clcc(ag, 1, BT_HFP_AG_CALL_DIR_OUTGOING,
							 BT_HFP_AG_CALL_STATUS_DIALING, false,
							 number, NUMBER_TYPE_UNKNOWN);
	}

	k_sem_give(&clcc_sem);

	return err;
}

ZTEST(hfp_ag, test_01_connect)
{
	static struct bt_hfp_ag_cb ag_cb = {
		.connected = ag_connected,
		.disconnected = ag_disconnected,
	};
	static const struct bt_hfp_ag_native_call_control_cb cc_cb = {
		.number_call = cc_number_call,
		.hangup = cc_hangup,
		.clcc = cc_clcc,
	};
	int err;

	err = bt_hfp_ag_register(&ag_cb);
	zassert_equal(err, 0, "Failed to register AG (err %d)", err);

	err = bt_hfp_ag_native_call_control_register(&cc_cb);
	zassert_equal(err, 0, "Failed to register call control (err %d)", err);

	err = bt_br_set_connectable(true, NULL);
	zassert_equal(err, 0, "Failed to set connectable (err %d)", err);

	err = k_sem_take(&ag_connected_sem, K_SECONDS(60));
	zassert_equal(err, 0, "SLC timeout (err %d)", err);
}

/* A deferred ATD rejects the AT+CLCC the HF sends meanwhile, and completes
 * with OK. A second completion finds no command.
 */
ZTEST(hfp_ag, test_02_deferred_complete)
{
	int err;

	err = k_sem_take(&number_call_sem, STEP_TIMEOUT);
	zassert_equal(err, 0, "No dial command (err %d)", err);
	zassert_str_equal(dialed_number, "1234", "Wrong number %s", dialed_number);

	/* The HF sends AT+CLCC when it receives the indicator */
	err = bt_hfp_ag_native_call_control_set_indicator(hfp_ag, BT_HFP_AG_CALL_SETUP_IND, 2);
	zassert_equal(err, 0, "Failed to set call setup (err %d)", err);

	/* Leave the AT+CLCC of the HF time to arrive while ATD is deferred */
	k_sleep(K_SECONDS(1));
	zassert_equal(atomic_get(&clcc_count), 0, "AT+CLCC processed while ATD is deferred");

	err = bt_hfp_ag_native_call_control_complete(hfp_ag, 0);
	zassert_equal(err, 0, "Failed to complete ATD (err %d)", err);

	err = bt_hfp_ag_native_call_control_complete(hfp_ag, 0);
	zassert_equal(err, -ESRCH, "Completed ATD twice (err %d)", err);

	err = k_sem_take(&clcc_sem, STEP_TIMEOUT);
	zassert_equal(err, 0, "No AT+CLCC after ATD (err %d)", err);

	err = k_sem_take(&hangup_sem, STEP_TIMEOUT);
	zassert_equal(err, 0, "No AT+CHUP (err %d)", err);
}

/* A deferred ATD that is not completed in time fails with ERROR, and its
 * late completion returns -ESRCH.
 */
ZTEST(hfp_ag, test_03_timeout)
{
	int err;

	err = k_sem_take(&number_call_sem, STEP_TIMEOUT);
	zassert_equal(err, 0, "No dial command (err %d)", err);
	zassert_str_equal(dialed_number, "5678", "Wrong number %s", dialed_number);

	err = bt_hfp_ag_native_call_control_set_indicator(hfp_ag, BT_HFP_AG_CALL_SETUP_IND, 2);
	zassert_equal(err, 0, "Failed to set call setup (err %d)", err);

	k_sleep(K_MSEC(DEFER_TIMEOUT_MS + 1000));

	err = bt_hfp_ag_native_call_control_complete(hfp_ag, 0);
	zassert_equal(err, -ESRCH, "Completed ATD after its timeout (err %d)", err);

	call_dialing = false;
	err = bt_hfp_ag_native_call_control_set_indicator(hfp_ag, BT_HFP_AG_CALL_SETUP_IND, 0);
	zassert_equal(err, 0, "Failed to roll back call setup (err %d)", err);

	err = k_sem_take(&clcc_sem, STEP_TIMEOUT);
	zassert_equal(err, 0, "No AT+CLCC after the timeout (err %d)", err);
}

/* An over-long number is omitted from the +CLCC response. */
ZTEST(hfp_ag, test_04_clcc_overlong)
{
	int err;

	memset(overlong_number, '1', sizeof(overlong_number) - 1U);
	overlong_number[sizeof(overlong_number) - 1U] = '\0';

	err = k_sem_take(&number_call_sem, STEP_TIMEOUT);
	zassert_equal(err, 0, "No dial command (err %d)", err);
	zassert_str_equal(dialed_number, "1234", "Wrong number %s", dialed_number);

	clcc_overlong = true;

	err = bt_hfp_ag_native_call_control_complete(hfp_ag, 0);
	zassert_equal(err, 0, "Failed to complete ATD (err %d)", err);

	err = k_sem_take(&clcc_sem, STEP_TIMEOUT);
	zassert_equal(err, 0, "No AT+CLCC with an over-long number (err %d)", err);

	err = k_sem_take(&hangup_sem, STEP_TIMEOUT);
	zassert_equal(err, 0, "No AT+CHUP (err %d)", err);

	clcc_overlong = false;
}

ZTEST(hfp_ag, test_05_disconnect)
{
	int err;

	err = k_sem_take(&ag_disconnected_sem, STEP_TIMEOUT);
	zassert_equal(err, 0, "Disconnection timeout (err %d)", err);
}

ZTEST_SUITE(hfp_ag, NULL, bt_setup, NULL, NULL, NULL);

/* HF */

/* Longer lines are cut, the test only checks the start of those */
#define HF_LINE_MAX 64

K_MSGQ_DEFINE_STATIC(hf_lines, HF_LINE_MAX, 8, 1);

NET_BUF_POOL_FIXED_DEFINE(hf_tx_pool, 2, BT_RFCOMM_BUF_SIZE(HF_LINE_MAX),
			  CONFIG_BT_CONN_TX_USER_DATA_SIZE, NULL);

static K_SEM_DEFINE(acl_connected_sem, 0, 1);
static K_SEM_DEFINE(acl_disconnected_sem, 0, 1);
static K_SEM_DEFINE(dlc_connected_sem, 0, 1);

static uint8_t acl_connected_err;

static void br_connected(struct bt_conn *conn, uint8_t conn_err)
{
	LOG_DBG("connected: conn %p err 0x%02x", (void *)conn, conn_err);
	acl_connected_err = conn_err;
	k_sem_give(&acl_connected_sem);
}

static void br_disconnected(struct bt_conn *conn, uint8_t reason)
{
	LOG_DBG("disconnected: conn %p reason 0x%02x", (void *)conn, reason);
	k_sem_give(&acl_disconnected_sem);
}

BT_CONN_CB_DEFINE(conn_callbacks) = {
	.connected = br_connected,
	.disconnected = br_disconnected,
};

static void hf_dlc_connected(struct bt_rfcomm_dlc *dlc)
{
	LOG_DBG("DLC connected: dlc %p", (void *)dlc);
	k_sem_give(&dlc_connected_sem);
}

static void hf_dlc_disconnected(struct bt_rfcomm_dlc *dlc)
{
	LOG_DBG("DLC disconnected: dlc %p", (void *)dlc);
}

/* Splits the result codes into lines, dropping the empty ones */
static int hf_dlc_recv(struct bt_rfcomm_dlc *dlc, struct net_buf *buf)
{
	static char line[HF_LINE_MAX];
	static size_t len;

	for (size_t i = 0; i < buf->len; i++) {
		char c = (char)buf->data[i];

		if ((c != '\r') && (c != '\n')) {
			if (len < (sizeof(line) - 1U)) {
				line[len++] = c;
			}
			continue;
		}

		if (len == 0U) {
			continue;
		}

		line[len] = '\0';
		len = 0U;
		LOG_DBG("HF received: %s", line);
		if (k_msgq_put(&hf_lines, line, K_NO_WAIT) != 0) {
			LOG_ERR("Line dropped: %s", line);
		}
	}

	return 0;
}

static struct bt_rfcomm_dlc_ops hf_dlc_ops = {
	.connected = hf_dlc_connected,
	.disconnected = hf_dlc_disconnected,
	.recv = hf_dlc_recv,
};

static struct bt_rfcomm_dlc hf_dlc = {
	.ops = &hf_dlc_ops,
	.mtu = CONFIG_BT_RFCOMM_L2CAP_MTU,
};

static struct bt_conn *hf_conn;

static void hf_send(const char *cmd)
{
	struct net_buf *buf;
	int err;

	LOG_DBG("HF sends: %s", cmd);

	buf = bt_rfcomm_create_pdu(&hf_tx_pool);
	net_buf_add_mem(buf, cmd, strlen(cmd));
	net_buf_add_u8(buf, '\r');

	err = bt_rfcomm_dlc_send(&hf_dlc, buf);
	if (err < 0) {
		net_buf_unref(buf);
	}
	zassert_true(err >= 0, "Failed to send %s (err %d)", cmd, err);
}

static void hf_expect_within(const char *expected, bool prefix, k_timeout_t timeout)
{
	char line[HF_LINE_MAX];
	int err;

	err = k_msgq_get(&hf_lines, line, timeout);
	zassert_equal(err, 0, "No \"%s\" (err %d)", expected, err);

	if (prefix) {
		zassert_true(strncmp(line, expected, strlen(expected)) == 0,
			     "Received \"%s\" instead of \"%s...\"", line, expected);
	} else {
		zassert_str_equal(line, expected, "Received \"%s\" instead of \"%s\"", line,
				  expected);
	}
}

static void hf_expect(const char *expected)
{
	hf_expect_within(expected, false, STEP_TIMEOUT);
}

/* HF 1.9 without optional features, at file scope for the SDP compound literals */
static struct bt_sdp_attribute hf_attrs[] = {
	BT_SDP_NEW_SERVICE,
	BT_SDP_LIST(
		BT_SDP_ATTR_SVCLASS_ID_LIST,
		BT_SDP_TYPE_SIZE_VAR(BT_SDP_SEQ8, 6),
		BT_SDP_DATA_ELEM_LIST(
		{
			BT_SDP_TYPE_SIZE(BT_SDP_UUID16),
			BT_SDP_ARRAY_16(BT_SDP_HANDSFREE_SVCLASS)
		},
		{
			BT_SDP_TYPE_SIZE(BT_SDP_UUID16),
			BT_SDP_ARRAY_16(BT_SDP_GENERIC_AUDIO_SVCLASS)
		},
		)
	),
	BT_SDP_LIST(
		BT_SDP_ATTR_PROTO_DESC_LIST,
		BT_SDP_TYPE_SIZE_VAR(BT_SDP_SEQ8, 12),
		BT_SDP_DATA_ELEM_LIST(
		{
			BT_SDP_TYPE_SIZE_VAR(BT_SDP_SEQ8, 3),
			BT_SDP_DATA_ELEM_LIST(
			{
				BT_SDP_TYPE_SIZE(BT_SDP_UUID16),
				BT_SDP_ARRAY_16(BT_SDP_PROTO_L2CAP)
			},
			)
		},
		{
			BT_SDP_TYPE_SIZE_VAR(BT_SDP_SEQ8, 5),
			BT_SDP_DATA_ELEM_LIST(
			{
				BT_SDP_TYPE_SIZE(BT_SDP_UUID16),
				BT_SDP_ARRAY_16(BT_SDP_PROTO_RFCOMM)
			},
			{
				BT_SDP_TYPE_SIZE(BT_SDP_UINT8),
				BT_SDP_ARRAY_8(BT_RFCOMM_CHAN_HFP_HF)
			},
			)
		},
		)
	),
	BT_SDP_LIST(
		BT_SDP_ATTR_PROFILE_DESC_LIST,
		BT_SDP_TYPE_SIZE_VAR(BT_SDP_SEQ8, 8),
		BT_SDP_DATA_ELEM_LIST(
		{
			BT_SDP_TYPE_SIZE_VAR(BT_SDP_SEQ8, 6),
			BT_SDP_DATA_ELEM_LIST(
			{
				BT_SDP_TYPE_SIZE(BT_SDP_UUID16),
				BT_SDP_ARRAY_16(BT_SDP_HANDSFREE_SVCLASS)
			},
			{
				BT_SDP_TYPE_SIZE(BT_SDP_UINT16),
				BT_SDP_ARRAY_16(0x0109U)
			},
			)
		},
		)
	),
	BT_SDP_SUPPORTED_FEATURES(0),
};

ZTEST(hfp_hf, test_01_connect)
{
	static struct bt_sdp_record hf_rec = BT_SDP_RECORD(hf_attrs);
	int err;

	err = bt_sdp_register_service(&hf_rec);
	zassert_equal(err, 0, "Failed to register SDP record (err %d)", err);

	hf_conn = bt_conn_create_br(&peer_addr, BT_BR_CONN_PARAM_DEFAULT);
	zassert_not_null(hf_conn, "BR connection creating failed");

	err = k_sem_take(&acl_connected_sem, K_SECONDS(CONFIG_BT_CREATE_CONN_TIMEOUT));
	zassert_equal(err, 0, "Connection timeout (err %d)", err);
	zassert_equal(acl_connected_err, 0, "Connection failed (err 0x%02x)", acl_connected_err);

	err = bt_rfcomm_dlc_connect(hf_conn, &hf_dlc, BT_RFCOMM_CHAN_HFP_AG);
	zassert_equal(err, 0, "Failed to connect DLC (err %d)", err);

	err = k_sem_take(&dlc_connected_sem, STEP_TIMEOUT);
	zassert_equal(err, 0, "DLC connection timeout (err %d)", err);

	hf_send("AT+BRSF=0");
	hf_expect_within("+BRSF:", true, STEP_TIMEOUT);
	hf_expect("OK");
	hf_send("AT+CIND=?");
	hf_expect_within("+CIND:(", true, STEP_TIMEOUT);
	hf_expect("OK");
	hf_send("AT+CIND?");
	hf_expect_within("+CIND:", true, STEP_TIMEOUT);
	hf_expect("OK");
	hf_send("AT+CMER=3,0,0,1");
	hf_expect("OK");

	/* No btrh_query callback: AT+BTRH? is answered with OK */
	hf_send("AT+BTRH?");
	hf_expect("OK");
}

ZTEST(hfp_hf, test_02_deferred_complete)
{
	hf_send("ATD1234;");
	hf_expect("+CIEV:3,2");

	/* Sent before the final result of ATD */
	hf_send("AT+CLCC");
	hf_expect("ERROR");

	hf_expect("OK");

	hf_send("AT+CLCC");
	hf_expect("+CLCC:1,0,2,0,0,\"1234\",129");
	hf_expect("OK");

	hf_send("AT+CHUP");
	hf_expect("+CIEV:3,0");
	hf_expect("OK");
}

ZTEST(hfp_hf, test_03_timeout)
{
	int64_t start;
	int64_t elapsed;

	start = k_uptime_get();
	hf_send("ATD5678;");
	hf_expect("+CIEV:3,2");

	hf_expect_within("ERROR", false, K_MSEC(DEFER_TIMEOUT_MS + 3000));
	elapsed = k_uptime_get() - start;
	/* The AG measures the timeout on its own clock */
	zassert_true(elapsed >= (DEFER_TIMEOUT_MS / 2), "ERROR after %lld ms only", elapsed);

	hf_expect("+CIEV:3,0");

	hf_send("AT+CLCC");
	hf_expect("OK");
}

ZTEST(hfp_hf, test_04_clcc_overlong)
{
	hf_send("ATD1234;");
	hf_expect("OK");

	hf_send("AT+CLCC");
	hf_expect("+CLCC:1,0,2,0,0");
	hf_expect("OK");

	hf_send("AT+CHUP");
	hf_expect("+CIEV:3,0");
	hf_expect("OK");
}

ZTEST(hfp_hf, test_05_disconnect)
{
	int err;

	err = bt_conn_disconnect(hf_conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
	zassert_equal(err, 0, "Failed to disconnect (err %d)", err);

	err = k_sem_take(&acl_disconnected_sem, STEP_TIMEOUT);
	zassert_equal(err, 0, "Disconnection timeout (err %d)", err);

	bt_conn_unref(hf_conn);
	hf_conn = NULL;
}

ZTEST_SUITE(hfp_hf, NULL, bt_setup, NULL, NULL, NULL);

static void cmd_peer_bd_address_found(char *argv, int offset)
{
	char *addr_str = &argv[offset];
	int err;

	err = bt_addr_from_str(addr_str, &peer_addr);
	if (err != 0) {
		LOG_ERR("Failed to parse peer Bluetooth address: %s (err %d)", addr_str, err);
		nsi_exit(err);
	}
}

static void hfp_ag_native_cc_args(void)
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
		ARG_TABLE_ENDMARKER
	};

	native_add_command_line_opts(args);
}

NATIVE_TASK(hfp_ag_native_cc_args, PRE_BOOT_1, 20);
