/*
 * Copyright (c) 2026 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* Check the use of the Core 7.0 encryption commands and events, and the fallback to the earlier
 * ones, with the fake Controller. The supported commands of the Controller depend on the build.
 * The event tests run in the builds where the Controller sends those events: the v3 and v2 events
 * if the Host has enabled them, the v1 events otherwise (Core 7.0 Vol 4 Part E 4.8.2).
 */

#include <stdbool.h>
#include <string.h>

#include <zephyr/bluetooth/addr.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/hci.h>
#include <zephyr/bluetooth/hci_types.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/ztest.h>

#include <fake_hci.h>

/* For bt_conn_le_start_encryption(), which has no public API */
#include "host/conn_internal.h"

#define TEST_CONN_HANDLE 0x0001U

/* The Host is built with support for the 7.0 encryption commands and events */
#define EKS_ENABLED       IS_ENABLED(CONFIG_BT_LE_ENCRYPTION_KEY_SCHEDULE)
/* What the Controller supports */
#define V2_CMD_SUPPORTED  IS_ENABLED(CONFIG_TEST_CMD_LE_START_ENCRYPTION_V2)
#define PAGE_2_SUPPORTED  IS_ENABLED(CONFIG_TEST_CMD_SET_EVENT_MASK_PAGE_2)
/* The Host uses LE Enable Encryption [v2] if it has the support and the Controller supports it */
#define V2_CMD_EXPECTED   (EKS_ENABLED && V2_CMD_SUPPORTED)
/* The Host enables the v3 and v2 events if it has the support and the Controller supports Set
 * Event Mask Page 2, whether or not the Controller supports LE Enable Encryption [v2]
 */
#define PAGE_2_EXPECTED   (EKS_ENABLED && PAGE_2_SUPPORTED)

/* What the Host sent to the Controller on the current link */
static struct {
	/* The last LE Enable Encryption command, v1 or v2. The v1 parameters are the start of
	 * the v2 ones.
	 */
	uint16_t enc_opcode;
	uint16_t enc_len;
	struct bt_hci_cp_le_start_encryption_v2 enc;
	unsigned int enc_count;
	unsigned int disconnect_count;
} sent;

/* What the Host reported to the application on the current link */
static struct {
	unsigned int security_changed_count;
	enum bt_security_err security_err;
} reported;

/* The Host sets the event mask page 2 while it initializes, which is before the first test */
static uint8_t page_2_mask[8];
static unsigned int page_2_count;

/* Record the commands that the test is about. The fake Controller answers them. */
static bool cmd_cb(uint16_t opcode, struct net_buf *cmd)
{
	switch (opcode) {
	case BT_HCI_OP_LE_START_ENCRYPTION:
	case BT_HCI_OP_LE_START_ENCRYPTION_V2:
		sent.enc_opcode = opcode;
		sent.enc_len = cmd->len;
		(void)memcpy(&sent.enc, cmd->data, MIN(cmd->len, sizeof(sent.enc)));
		sent.enc_count++;
		break;
	case BT_HCI_OP_SET_EVENT_MASK_PAGE_2:
		(void)memcpy(page_2_mask, cmd->data, MIN(cmd->len, sizeof(page_2_mask)));
		page_2_count++;
		break;
	case BT_HCI_OP_DISCONNECT:
		sent.disconnect_count++;
		break;
	default:
		break;
	}

	return false;
}

static const struct fake_hci_cb fake_cb = {
	.cmd = cmd_cb,
};

static struct bt_conn *test_conn;

static void evt_send(uint8_t evt, const void *params, uint8_t len)
{
	struct net_buf *buf = fake_hci_evt(evt, len);

	(void)net_buf_add_mem(buf, params, len);
	fake_hci_recv(buf);
}

static void connected(struct bt_conn *conn, uint8_t err)
{
	if (err == 0U) {
		test_conn = bt_conn_ref(conn);
	}
}

static void security_changed(struct bt_conn *conn, bt_security_t level, enum bt_security_err err)
{
	ARG_UNUSED(conn);
	ARG_UNUSED(level);

	reported.security_changed_count++;
	reported.security_err = err;
}

BT_CONN_CB_DEFINE(conn_cb) = {
	.connected = connected,
	.security_changed = security_changed,
};

static const bt_addr_le_t test_peer = {
	.type = BT_ADDR_LE_RANDOM,
	.a.val = {0x01U, 0x02U, 0x03U, 0x04U, 0x05U, 0xc6U},
};

/* Before each test of the event suite */
static void connect_as_peripheral(void *f)
{
	ARG_UNUSED(f);

	zassert_ok(bt_le_adv_start(BT_LE_ADV_CONN_FAST_1, NULL, 0U, NULL, 0U));

	fake_hci_le_conn_complete(TEST_CONN_HANDLE, BT_HCI_ROLE_PERIPHERAL, &test_peer);

	/* The Host has handled the event, and called connected(), by now */
	zassert_not_null(test_conn, "No connection");
}

/* Before each test of the Central suite */
static void connect_as_central(void *f)
{
	struct bt_conn *conn = NULL;

	ARG_UNUSED(f);

	/* The fake Controller has no extended advertising, so the Host sends LE Create
	 * Connection, and the LE Connection Complete event ends it
	 */
	zassert_ok(bt_conn_le_create(&test_peer, BT_CONN_LE_CREATE_CONN,
				     BT_LE_CONN_PARAM_DEFAULT, &conn));

	fake_hci_le_conn_complete(TEST_CONN_HANDLE, BT_HCI_ROLE_CENTRAL, &test_peer);

	/* The Host has handled the event, and called connected(), by now. The test uses the
	 * reference that connected() holds.
	 */
	zassert_equal(test_conn, conn, "No connection");
	bt_conn_unref(conn);
}

/* After each test: the link is gone, and with it what the Host sent on it */
static void disconnect_remote(void *f)
{
	ARG_UNUSED(f);

	fake_hci_disconn_complete(TEST_CONN_HANDLE, BT_HCI_ERR_REMOTE_USER_TERM_CONN);

	bt_conn_unref(test_conn);
	test_conn = NULL;
	(void)memset(&sent, 0, sizeof(sent));
	(void)memset(&reported, 0, sizeof(reported));
}

/* Start again on a new link */
static void reconnect(void)
{
	disconnect_remote(NULL);
	connect_as_peripheral(NULL);
}

static void encrypt_change_send(void)
{
	const struct bt_hci_evt_encrypt_change evt = {
		.status = BT_HCI_ERR_SUCCESS,
		.handle = sys_cpu_to_le16(TEST_CONN_HANDLE),
		.encrypt = 0x01,
	};

	evt_send(BT_HCI_EVT_ENCRYPT_CHANGE, &evt, sizeof(evt));
}

static void encrypt_change_v3_send(uint8_t mic_length, uint8_t key_schedule)
{
	const struct bt_hci_evt_encrypt_change_v3 evt = {
		.status = BT_HCI_ERR_SUCCESS,
		.handle = sys_cpu_to_le16(TEST_CONN_HANDLE),
		.encrypt = 0x01,
		.enc_key_size = 16,
		.mic_length = mic_length,
		.key_schedule_enabled = key_schedule,
	};

	evt_send(BT_HCI_EVT_ENCRYPT_CHANGE_V3, &evt, sizeof(evt));
}

static void key_refresh_send(void)
{
	const struct bt_hci_evt_encrypt_key_refresh_complete evt = {
		.status = BT_HCI_ERR_SUCCESS,
		.handle = sys_cpu_to_le16(TEST_CONN_HANDLE),
	};

	evt_send(BT_HCI_EVT_ENCRYPT_KEY_REFRESH_COMPLETE, &evt, sizeof(evt));
}

static void key_refresh_v2_send(uint8_t mic_length, uint8_t key_schedule)
{
	const struct bt_hci_evt_encrypt_key_refresh_complete_v2 evt = {
		.status = BT_HCI_ERR_SUCCESS,
		.handle = sys_cpu_to_le16(TEST_CONN_HANDLE),
		.mic_length = mic_length,
		.key_schedule_enabled = key_schedule,
	};

	evt_send(BT_HCI_EVT_ENCRYPT_KEY_REFRESH_COMPLETE_V2, &evt, sizeof(evt));
}

static struct bt_conn_info info_get(void)
{
	struct bt_conn_info info;

	zassert_ok(bt_conn_get_info(test_conn, &info));

	return info;
}

/* bt_security_info.mic_length only exists with EKS; without it the MIC is always 32 bits */
static enum bt_security_mic_length mic_length_of(struct bt_conn_info info)
{
#if defined(CONFIG_BT_LE_ENCRYPTION_KEY_SCHEDULE)
	return info.security.mic_length;
#else
	return BT_SECURITY_MIC_LENGTH_32BIT;
#endif
}

/* Skip a test of events that the Controller does not send in this build */
static void skip_unless_events(bool v3_v2)
{
	if (v3_v2 != (bool)PAGE_2_EXPECTED) {
		ztest_test_skip();
	}
}

/* Shared by the suites: the first one to run enables Bluetooth */
static void *setup(void)
{
	if (bt_is_ready()) {
		return NULL;
	}

	fake_hci.le_features[0] = BIT(BT_LE_FEAT_BIT_ENC);
	fake_hci.bd_addr = (bt_addr_t){.val = {0xa1, 0xa2, 0xa3, 0xa4, 0xa5, 0xa6}};
	fake_hci.le_acl_num = 3U;
	/* LE Enable Encryption [v2] and Set Event Mask Page 2 (Core 7.0 Vol 4 Part E 6.27) */
	WRITE_BIT(fake_hci.commands[50], 4, V2_CMD_SUPPORTED);
	WRITE_BIT(fake_hci.commands[22], 2, PAGE_2_SUPPORTED);
	fake_hci_cb_set(&fake_cb);

	zassert_ok(bt_enable(NULL), "bt_enable failed");

	return NULL;
}

ZTEST_SUITE(host_enc_mic, NULL, setup, connect_as_peripheral, disconnect_remote, NULL);

/* LE Enable Encryption is only for the Central (Core 7.0 Vol 4 Part E 7.8.24) */
ZTEST_SUITE(host_enc_mic_central, NULL, setup, connect_as_central, disconnect_remote, NULL);

/* The v3 and v2 events replace the v1 events, but only for a Controller that supports them */
static ZTEST(host_enc_mic, test_event_mask_page_2)
{
	if (!PAGE_2_EXPECTED) {
		zassert_equal(page_2_count, 0U, "Event mask page 2 was set");
		return;
	}

	zassert_equal(page_2_count, 1U);
	zassert_equal(sys_get_le64(page_2_mask),
		      BT_EVT_MASK_ENCRYPT_CHANGE_V3 | BT_EVT_MASK_ENCRYPT_KEY_REFRESH_COMPLETE_V2);
}

/* LE Enable Encryption [v2] is sent if the Controller supports it, otherwise v1. The MIC
 * preference of v2 is 128-bit, as the v1 command has it.
 */
static ZTEST(host_enc_mic_central, test_start_encryption)
{
	uint8_t rand_num[8] = {1, 2, 3, 4, 5, 6, 7, 8};
	uint8_t ediv[2] = {9, 10};
	uint8_t ltk[16] = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88,
			   0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff, 0x00};

	zassert_ok(bt_conn_le_start_encryption(test_conn, rand_num, ediv, ltk, sizeof(ltk), 0U));

	zassert_equal(sent.enc_count, 1U);
	if (V2_CMD_EXPECTED) {
		zassert_equal(sent.enc_opcode, BT_HCI_OP_LE_START_ENCRYPTION_V2);
		zassert_equal(sent.enc_len, sizeof(struct bt_hci_cp_le_start_encryption_v2));
		zassert_equal(sent.enc.hdt_mic_length, BT_HCI_ENC_MIC_LENGTH_128BIT);
		zassert_equal(sent.enc.encryption_type, BT_HCI_LE_ENC_TYPE_LTK);
	} else {
		zassert_equal(sent.enc_opcode, BT_HCI_OP_LE_START_ENCRYPTION);
		zassert_equal(sent.enc_len, sizeof(struct bt_hci_cp_le_start_encryption));
	}

	zassert_equal(sys_le16_to_cpu(sent.enc.handle), TEST_CONN_HANDLE);
	zassert_mem_equal(sent.enc.rand_num, rand_num, sizeof(rand_num));
	zassert_mem_equal(sent.enc.ediv, ediv, sizeof(ediv));
	zassert_mem_equal(sent.enc.ltk, ltk, sizeof(ltk));
}

/* A short key is padded with zeros */
static ZTEST(host_enc_mic_central, test_start_encryption_short_key)
{
	uint8_t rand_num[8] = {0};
	uint8_t ediv[2] = {0};
	uint8_t ltk[7] = {1, 2, 3, 4, 5, 6, 7};

	zassert_ok(bt_conn_le_start_encryption(test_conn, rand_num, ediv, ltk, sizeof(ltk), 0U));

	zassert_mem_equal(sent.enc.ltk, ltk, sizeof(ltk));
	for (size_t i = sizeof(ltk); i < sizeof(sent.enc.ltk); i++) {
		zassert_equal(sent.enc.ltk[i], 0U, "ltk[%zu] is not zero", i);
	}
}

/* Without the v3 and v2 events, an encrypted link and a refreshed key use the 32-bit MIC. Before
 * encryption, the link reports the same default. The Host reports both changes to the application.
 */
static ZTEST(host_enc_mic, test_v1_events)
{
	struct bt_conn_info info;

	skip_unless_events(false);

	info = info_get();
	zassert_equal(info.security.level, BT_SECURITY_L1);
	zassert_equal(mic_length_of(info), BT_SECURITY_MIC_LENGTH_32BIT);

	encrypt_change_send();

	info = info_get();
	zassert_equal(info.security.level, BT_SECURITY_L2);
	zassert_equal(mic_length_of(info), BT_SECURITY_MIC_LENGTH_32BIT);
	zassert_equal(reported.security_changed_count, 1U);
	zassert_equal(reported.security_err, BT_SECURITY_ERR_SUCCESS);

	key_refresh_send();

	info = info_get();
	zassert_equal(info.security.level, BT_SECURITY_L2);
	zassert_equal(mic_length_of(info), BT_SECURITY_MIC_LENGTH_32BIT);
	zassert_equal(reported.security_changed_count, 2U, "Key refresh not reported");
	zassert_equal(reported.security_err, BT_SECURITY_ERR_SUCCESS);
}

/* Encryption Change [v3] reports the MIC length of the link (Core 7.0 Vol 4 Part E 7.7.8,
 * MIC_Length 0x00 to 0x02). A link with EKS (Key_Schedule_Enabled 0x01) is as secure as one
 * without, and the Host does not report the key schedule.
 *
 * A MIC longer than 32 bits is only used on the LE HDT PHY, and HDT requires EKS (Core 7.0 Vol 6
 * Part B 4.6.54), which the link then uses (Core 7.0 Vol 4 Part E 7.8.24, Encryption_Type 0x00).
 * So those come with EKS. EKS on the other PHYs uses the 32-bit MIC.
 */
static ZTEST(host_enc_mic, test_encrypt_change_v3_mic_length)
{
	static const struct {
		uint8_t hci;
		uint8_t key_schedule;
		enum bt_security_mic_length expected;
	} mics[] = {
		{BT_HCI_ENC_MIC_LENGTH_32BIT, BT_HCI_KEY_SCHEDULE_NONE,
		 BT_SECURITY_MIC_LENGTH_32BIT},
		{BT_HCI_ENC_MIC_LENGTH_32BIT, BT_HCI_KEY_SCHEDULE_EKS,
		 BT_SECURITY_MIC_LENGTH_32BIT},
		{BT_HCI_ENC_MIC_LENGTH_64BIT, BT_HCI_KEY_SCHEDULE_EKS,
		 BT_SECURITY_MIC_LENGTH_64BIT},
		{BT_HCI_ENC_MIC_LENGTH_128BIT, BT_HCI_KEY_SCHEDULE_EKS,
		 BT_SECURITY_MIC_LENGTH_128BIT},
	};

	skip_unless_events(true);

	for (size_t i = 0; i < ARRAY_SIZE(mics); i++) {
		struct bt_conn_info info;

		/* Each on a new link: the encryption of an LE link can not be turned off */
		if (i > 0U) {
			reconnect();
		}

		encrypt_change_v3_send(mics[i].hci, mics[i].key_schedule);

		info = info_get();
		zassert_equal(info.security.level, BT_SECURITY_L2, "MIC %zu", i);
		zassert_equal(mic_length_of(info), mics[i].expected, "MIC %zu", i);
		zassert_equal(sent.disconnect_count, 0U, "MIC %zu: The link was disconnected", i);
		zassert_equal(reported.security_changed_count, 1U, "MIC %zu", i);
		zassert_equal(reported.security_err, BT_SECURITY_ERR_SUCCESS, "MIC %zu", i);
	}
}

/* Values that the Host does not accept in Encryption Change [v3] and Key Refresh Complete [v2]:
 *
 * - Key_Schedule_Enabled 0x02 is opportunistic encryption (Core 7.0 Vol 4 Part E 7.7.8, 7.7.39).
 *   The Host never enables it, as it never sets LL feature bit 90, Opportunistic Encryption (Host
 *   Support) (Core 7.0 Vol 6 Part B 4.6.33.8), so a link that uses it is not trusted.
 * - The other values of Key_Schedule_Enabled and MIC_Length are reserved for future use. The
 *   Host treats them as erroneous (Core 7.0 Vol 1 Part E 2.4.1).
 *
 * Each value is sent in Encryption Change [v3], then in Key Refresh Complete [v2] on a link
 * encrypted with valid values. The Host fails the security change, treats the link as not
 * encrypted at security level 1, and disconnects. So it reports the default MIC length, also for a
 * valid MIC length that came with a rejected key schedule.
 */
static ZTEST(host_enc_mic, test_v3_v2_rejected)
{
	static const struct {
		uint8_t mic_length;
		uint8_t key_schedule;
	} rejected[] = {
		{BT_HCI_ENC_MIC_LENGTH_128BIT, BT_HCI_KEY_SCHEDULE_OPPORTUNISTIC},
		{BT_HCI_ENC_MIC_LENGTH_128BIT, 0x03 /* Reserved */},
		{0x03 /* Reserved */, BT_HCI_KEY_SCHEDULE_EKS},
	};

	skip_unless_events(true);

	for (size_t n = 0; n < 2U * ARRAY_SIZE(rejected); n++) {
		const size_t i = n % ARRAY_SIZE(rejected);
		const bool refresh = n >= ARRAY_SIZE(rejected);
		struct bt_conn_info info;

		/* After a rejection the old link is being disconnected */
		if (n > 0U) {
			reconnect();
		}

		if (!refresh) {
			encrypt_change_v3_send(rejected[i].mic_length, rejected[i].key_schedule);
		} else {
			encrypt_change_v3_send(BT_HCI_ENC_MIC_LENGTH_128BIT,
					       BT_HCI_KEY_SCHEDULE_EKS);
			zassert_equal(info_get().security.level, BT_SECURITY_L2, "case %zu", n);

			key_refresh_v2_send(rejected[i].mic_length, rejected[i].key_schedule);
		}

		info = info_get();
		zassert_equal(info.security.level, BT_SECURITY_L1, "case %zu", n);
		zassert_equal(mic_length_of(info), BT_SECURITY_MIC_LENGTH_32BIT,
			      "case %zu", n);
		zassert_equal(sent.disconnect_count, 1U, "case %zu: Not disconnected", n);
		/* After the successful Encryption Change of a refresh case */
		zassert_equal(reported.security_changed_count, refresh ? 2U : 1U, "case %zu", n);
		zassert_equal(reported.security_err, BT_SECURITY_ERR_AUTH_FAIL, "case %zu", n);
	}
}

/* The MIC length can change when the key is refreshed, e.g. by the LE PHY Update and Encryption
 * Refresh procedure that moves the link to the LE HDT PHY (Core 7.0 Vol 4 Part E 7.7.39)
 */
static ZTEST(host_enc_mic, test_key_refresh_v2)
{
	struct bt_conn_info info;

	skip_unless_events(true);

	encrypt_change_v3_send(BT_HCI_ENC_MIC_LENGTH_32BIT, BT_HCI_KEY_SCHEDULE_EKS);
	zassert_equal(mic_length_of(info_get()), BT_SECURITY_MIC_LENGTH_32BIT);

	key_refresh_v2_send(BT_HCI_ENC_MIC_LENGTH_64BIT, BT_HCI_KEY_SCHEDULE_EKS);

	info = info_get();
	zassert_equal(info.security.level, BT_SECURITY_L2);
	zassert_equal(mic_length_of(info), BT_SECURITY_MIC_LENGTH_64BIT);
	zassert_equal(reported.security_changed_count, 2U);
	zassert_equal(reported.security_err, BT_SECURITY_ERR_SUCCESS);
}
