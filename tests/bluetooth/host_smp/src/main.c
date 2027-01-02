/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Silicon Laboratories Inc.
 * SPDX-License-Identifier: Apache-2.0
 */

/* A legacy pairing as central that fails, or that the application deletes, around the time when
 * the link is encrypted with the key of the pairing. The test is the peer and the Controller.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/bluetooth/addr.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/buf.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/crypto.h>
#include <zephyr/bluetooth/hci.h>
#include <zephyr/bluetooth/hci_types.h>
#include <zephyr/bluetooth/l2cap.h>
#include <zephyr/kernel.h>
#include <zephyr/net_buf.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/ztest.h>

#include <fake_hci.h>

#include "host/smp.h"

#define TEST_CONN_HANDLE 0x0001U

/* A Pairing Request or Response PDU */
#define PAIRING_PDU_SIZE (sizeof(struct bt_smp_hdr) + sizeof(struct bt_smp_pairing))

/* What the Host sent to the Controller */
static struct {
	/* The last SMP PDU, and as much of it as a Pairing Request has */
	uint8_t pdu[PAIRING_PDU_SIZE];
	unsigned int encryption_count;
	unsigned int disconnect_count;
} sent;

/* What the Host reported to the application */
static struct {
	unsigned int count;
	bt_security_t level;
	enum bt_security_err err;
} security_changed;

static struct bt_conn *test_conn;

static bool cmd_cb(uint16_t opcode, struct net_buf *cmd)
{
	ARG_UNUSED(cmd);

	if (opcode == BT_HCI_OP_LE_START_ENCRYPTION) {
		sent.encryption_count++;
	} else if (opcode == BT_HCI_OP_DISCONNECT) {
		sent.disconnect_count++;
	} else {
		/* Of no interest here */
	}

	return false;
}

static void acl_cb(struct net_buf *buf)
{
	/* After the ACL and L2CAP headers */
	(void)net_buf_pull(buf, sizeof(struct bt_hci_acl_hdr) + BT_L2CAP_HDR_SIZE);
	(void)memcpy(sent.pdu, buf->data, MIN(buf->len, sizeof(sent.pdu)));
}

static void security_changed_cb(struct bt_conn *conn, bt_security_t level, enum bt_security_err err)
{
	ARG_UNUSED(conn);

	security_changed.count++;
	security_changed.level = level;
	security_changed.err = err;
}

BT_CONN_CB_DEFINE(conn_cb) = {
	.security_changed = security_changed_cb,
};

static void smp_recv(uint8_t code, const void *params, uint8_t len)
{
	struct net_buf *buf = bt_buf_get_rx(BT_BUF_ACL_IN, K_NO_WAIT);

	zassert_not_null(buf);
	/* The ACL header, then the length and the channel of the L2CAP PDU */
	net_buf_add_le16(buf, bt_acl_handle_pack(TEST_CONN_HANDLE, BT_ACL_START));
	net_buf_add_le16(buf, BT_L2CAP_HDR_SIZE + sizeof(code) + len);
	net_buf_add_le16(buf, sizeof(code) + len);
	net_buf_add_le16(buf, BT_L2CAP_CID_SMP);
	(void)net_buf_add_u8(buf, code);
	(void)net_buf_add_mem(buf, params, len);
	fake_hci_recv(buf);
}

static void pairing_failed_recv(void)
{
	static const struct bt_smp_pairing_fail fail = {
		.reason = BT_SMP_ERR_UNSPECIFIED,
	};

	smp_recv(BT_SMP_CMD_PAIRING_FAIL, &fail, sizeof(fail));
}

static void encrypt_change_recv(void)
{
	struct net_buf *buf =
		fake_hci_evt(BT_HCI_EVT_ENCRYPT_CHANGE, sizeof(struct bt_hci_evt_encrypt_change));
	struct bt_hci_evt_encrypt_change *evt = net_buf_add(buf, sizeof(*evt));

	evt->status = BT_HCI_ERR_SUCCESS;
	evt->handle = sys_cpu_to_le16(TEST_CONN_HANDLE);
	evt->encrypt = 0x01U;
	fake_hci_recv(buf);
}

/* The confirm value generation function c1 (Core 7.0 Vol 3 Part H 2.2.3) for a TK and a random
 * value of zero. pres and preq are the Pairing Response and Request PDUs.
 */
static void confirm_value(const uint8_t *preq, const uint8_t *pres, uint8_t confirm[16])
{
	static const uint8_t tk[16];
	struct bt_conn_info info;
	uint8_t p2[16] = {0};

	zassert_ok(bt_conn_get_info(test_conn, &info));

	confirm[0] = info.le.local->type;
	confirm[1] = info.le.remote->type;
	(void)memcpy(&confirm[2], preq, PAIRING_PDU_SIZE);
	(void)memcpy(&confirm[2U + PAIRING_PDU_SIZE], pres, PAIRING_PDU_SIZE);
	zassert_ok(bt_encrypt_le(tk, confirm, confirm));

	(void)memcpy(&p2[0], info.le.remote->a.val, sizeof(bt_addr_t));
	(void)memcpy(&p2[sizeof(bt_addr_t)], info.le.local->a.val, sizeof(bt_addr_t));
	for (size_t i = 0U; i < sizeof(p2); i++) {
		confirm[i] ^= p2[i];
	}

	zassert_ok(bt_encrypt_le(tk, confirm, confirm));
}

static void *setup(void)
{
	static const struct fake_hci_cb cb = {
		.cmd = cmd_cb,
		.acl = acl_cb,
	};

	fake_hci.le_features[0] = BIT(BT_LE_FEAT_BIT_ENC);
	/* For the three PDUs that the Host sends in a pairing */
	fake_hci.le_acl_num = 3U;
	fake_hci_cb_set(&cb);
	zassert_ok(bt_enable(NULL));

	return NULL;
}

/* Connect, and pair until the Host has started the encryption with the key of the pairing. The
 * peer still has a key to distribute after it.
 */
static void before(void *fixture)
{
	static const bt_addr_le_t peer = {
		.type = BT_ADDR_LE_RANDOM,
		.a.val = {0x01U, 0x02U, 0x03U, 0x04U, 0x05U, 0xc6U},
	};
	/* The responder distributes its LTK once the link is encrypted */
	static const struct bt_smp_pairing rsp = {
		.io_capability = BT_SMP_IO_NO_INPUT_OUTPUT,
		.auth_req = BT_SMP_AUTH_BONDING,
		.max_key_size = BT_SMP_MAX_ENC_KEY_SIZE,
		.resp_key_dist = BT_SMP_DIST_ENC_KEY,
	};
	static const uint8_t random[16];
	uint8_t pres[PAIRING_PDU_SIZE] = {BT_SMP_CMD_PAIRING_RSP};
	uint8_t confirm[16];

	ARG_UNUSED(fixture);

	(void)memset(&sent, 0, sizeof(sent));
	(void)memset(&security_changed, 0, sizeof(security_changed));

	zassert_ok(bt_conn_le_create(&peer, BT_CONN_LE_CREATE_CONN, BT_LE_CONN_PARAM_DEFAULT,
				     &test_conn));
	fake_hci_le_conn_complete(TEST_CONN_HANDLE, BT_HCI_ROLE_CENTRAL, &peer);

	zassert_ok(bt_conn_set_security(test_conn, BT_SECURITY_L2));
	zassert_equal(sent.pdu[0], BT_SMP_CMD_PAIRING_REQ);
	(void)memcpy(&pres[sizeof(struct bt_smp_hdr)], &rsp, sizeof(rsp));
	confirm_value(sent.pdu, pres, confirm);

	smp_recv(BT_SMP_CMD_PAIRING_RSP, &rsp, sizeof(rsp));
	zassert_equal(sent.pdu[0], BT_SMP_CMD_PAIRING_CONFIRM);
	smp_recv(BT_SMP_CMD_PAIRING_CONFIRM, confirm, sizeof(confirm));
	zassert_equal(sent.pdu[0], BT_SMP_CMD_PAIRING_RANDOM);
	smp_recv(BT_SMP_CMD_PAIRING_RANDOM, random, sizeof(random));
	zassert_equal(sent.encryption_count, 1U, "The Host has not started the encryption");
	zassert_equal(security_changed.count, 0U);
}

static void after(void *fixture)
{
	ARG_UNUSED(fixture);

	fake_hci_disconn_complete(TEST_CONN_HANDLE, BT_HCI_ERR_LOCALHOST_TERM_CONN);
	bt_conn_drop(&test_conn);
}

static void teardown(void *fixture)
{
	ARG_UNUSED(fixture);

	zassert_ok(bt_disable());
}

ZTEST_SUITE(host_smp_pairing_failed, NULL, setup, before, after, teardown);

/* The peer fails the pairing before the Host knows that the link is encrypted. The Host
 * disconnects, and does not report the encryption, which no longer belongs to a pairing.
 */
static ZTEST(host_smp_pairing_failed, test_before_encryption_change)
{
	pairing_failed_recv();
	zexpect_equal(security_changed.count, 1U);
	zexpect_not_equal(security_changed.err, BT_SECURITY_ERR_SUCCESS);
	zexpect_equal(sent.disconnect_count, 1U, "The Host has not disconnected the link");

	encrypt_change_recv();
	zexpect_equal(security_changed.count, 1U, "The encryption was reported (level %u, err %d)",
		      security_changed.level, security_changed.err);
	zexpect_equal(bt_conn_get_security(test_conn), BT_SECURITY_L1);
}

/* The application deletes the pairing at the same moment: it must not get a bond after all */
static ZTEST(host_smp_pairing_failed, test_unpair_before_encryption_change)
{
	static const uint8_t ltk[16] = {0x01U};
	const bt_addr_le_t *peer = bt_conn_get_dst(test_conn);

	zexpect_ok(bt_unpair(BT_ID_DEFAULT, peer));
	zexpect_equal(sent.disconnect_count, 1U, "The Host has not disconnected the link");

	encrypt_change_recv();
	zexpect_equal(security_changed.count, 0U, "The encryption was reported (level %u, err %d)",
		      security_changed.level, security_changed.err);

	smp_recv(BT_SMP_CMD_ENCRYPT_INFO, ltk, sizeof(ltk));
	zexpect_false(bt_le_bond_exists(BT_ID_DEFAULT, peer));
}

/* Pairing Failed after the encryption: the Host has reported the encryption, and disconnects */
static ZTEST(host_smp_pairing_failed, test_after_encryption_change)
{
	encrypt_change_recv();
	zexpect_equal(security_changed.count, 1U);
	zexpect_equal(security_changed.level, BT_SECURITY_L2);
	zexpect_equal(security_changed.err, BT_SECURITY_ERR_SUCCESS);

	pairing_failed_recv();
	zexpect_equal(security_changed.count, 1U);
	zexpect_equal(sent.disconnect_count, 1U, "The Host has not disconnected the link");
}
