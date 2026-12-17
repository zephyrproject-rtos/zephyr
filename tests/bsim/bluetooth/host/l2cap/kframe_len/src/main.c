/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/* The central sends one SDU over an LE credit-based channel before and one after
 * raising the LL data length from 27 to 251 octets. The peripheral checks that every
 * K-frame but the last of an SDU fills a whole number of LL Data PDUs instead of
 * being cut at its MPS of 251 octets.
 */

#include <stdint.h>
#include <string.h>

#include <testlib/adv.h>
#include <testlib/conn.h>
#include <testlib/scan.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gap.h>
#include <zephyr/bluetooth/hci.h>
#include <zephyr/bluetooth/l2cap.h>
#include <zephyr/kernel.h>
#include <zephyr/net_buf.h>
#include <zephyr/sys/util.h>

#include "babblekit/flags.h"
#include "babblekit/sync.h"
#include "babblekit/testcase.h"

#define SDU_LEN   1000U
#define SDU_COUNT 2U
#define L2CAP_MPS BT_L2CAP_RX_MTU
#define L2CAP_PSM 0x0080U

/* 2 octets of SDU length and 1000 of data in K-frames of at most 239 or 247 octets */
#define KFRAME_COUNT 5U

/* LE 1M PHY time for a 251-octet payload: (1 + 4 + 2 + 251 + 4 + 3) * 8 us */
#define LL_TIME_251_1M 2120U

DEFINE_FLAG_STATIC(flag_l2cap_connected);
DEFINE_FLAG_STATIC(flag_data_len_updated);

static K_SEM_DEFINE(sdu_done, 0, 1);

static struct bt_l2cap_le_chan le_chan;

static uint8_t sdu_data(size_t offset)
{
	return (uint8_t)offset;
}

static void seg_recv_cb(struct bt_l2cap_chan *chan, size_t sdu_len, off_t seg_offset,
			struct net_buf_simple *seg)
{
	/* For an LL data length of 27 and then 251 octets, the largest payload not above
	 * the MPS whose PDU is a multiple of the LL length: 9 * 27 - 4 and 251 - 4
	 */
	static const uint16_t kframe_len[SDU_COUNT] = {239U, 247U};
	static uint32_t sdu_idx;
	static uint32_t kframes;
	size_t payload = seg->len;
	bool last;
	int err;

	TEST_ASSERT(sdu_idx < SDU_COUNT, "Unexpected SDU %u", sdu_idx);
	TEST_ASSERT(sdu_len == SDU_LEN, "SDU length %zu", sdu_len);

	for (size_t i = 0; i < seg->len; i++) {
		TEST_ASSERT(seg->data[i] == sdu_data((size_t)seg_offset + i), "Wrong data at %zu",
			    (size_t)seg_offset + i);
	}

	if (seg_offset == 0) {
		payload += BT_L2CAP_SDU_HDR_SIZE;
	}

	last = ((size_t)seg_offset + seg->len) == sdu_len;
	kframes++;

	TEST_PRINT("SDU %u K-frame %u payload %zu", sdu_idx, kframes, payload);

	if (last) {
		TEST_ASSERT(payload <= kframe_len[sdu_idx], "Last K-frame payload %zu", payload);
		TEST_ASSERT(kframes == KFRAME_COUNT, "SDU %u in %u K-frames", sdu_idx, kframes);
		kframes = 0U;
		sdu_idx++;
		k_sem_give(&sdu_done);
	} else {
		TEST_ASSERT(payload == kframe_len[sdu_idx], "K-frame payload %zu, expected %u",
			    payload, kframe_len[sdu_idx]);
	}

	err = bt_l2cap_chan_give_credits(chan, 1U);
	TEST_ASSERT(err == 0, "Giving credits failed (err %d)", err);
}

static void sent_cb(struct bt_l2cap_chan *chan)
{
	k_sem_give(&sdu_done);
}

static void l2cap_connected_cb(struct bt_l2cap_chan *chan)
{
	SET_FLAG(flag_l2cap_connected);
}

static void l2cap_disconnected_cb(struct bt_l2cap_chan *chan)
{
	UNSET_FLAG(flag_l2cap_connected);
}

static void chan_init(void)
{
	static const struct bt_l2cap_chan_ops ops = {
		.connected = l2cap_connected_cb,
		.disconnected = l2cap_disconnected_cb,
		.seg_recv = seg_recv_cb,
		.sent = sent_cb,
	};

	le_chan = (struct bt_l2cap_le_chan){
		.chan.ops = &ops,
		.rx.mtu = SDU_LEN,
		.rx.mps = L2CAP_MPS,
	};
}

static int server_accept_cb(struct bt_conn *conn, struct bt_l2cap_server *server,
			    struct bt_l2cap_chan **chan)
{
	int err;

	chan_init();
	*chan = &le_chan.chan;

	err = bt_l2cap_chan_give_credits(*chan, KFRAME_COUNT);
	TEST_ASSERT(err == 0, "Giving credits failed (err %d)", err);

	return 0;
}

static void data_len_updated(struct bt_conn *conn, struct bt_conn_le_data_len_info *info)
{
	if (info->tx_max_len == BT_GAP_DATA_LEN_MAX) {
		SET_FLAG(flag_data_len_updated);
	}
}

BT_CONN_CB_DEFINE(conn_callbacks) = {
	.le_data_len_updated = data_len_updated,
};

static void test_peripheral_main(void)
{
	static struct bt_l2cap_server server = {
		.psm = L2CAP_PSM,
		.sec_level = BT_SECURITY_L1,
		.accept = server_accept_cb,
	};
	struct bt_conn *conn = NULL;
	int err;

	err = bt_enable(NULL);
	TEST_ASSERT(err == 0, "Bluetooth init failed (err %d)", err);

	err = bk_sync_init();
	TEST_ASSERT(err == 0, "Backchannel init failed (err %d)", err);

	err = bt_l2cap_server_register(&server);
	TEST_ASSERT(err == 0, "Server register failed (err %d)", err);

	err = bt_testlib_adv_conn(&conn, BT_ID_DEFAULT, CONFIG_BT_DEVICE_NAME);
	TEST_ASSERT(err == 0, "Advertising failed (err %d)", err);

	for (uint32_t i = 0U; i < SDU_COUNT; i++) {
		err = k_sem_take(&sdu_done, K_SECONDS(10));
		TEST_ASSERT(err == 0, "SDU %u not received", i);
	}

	bt_testlib_conn_unref(&conn);

	/* The central ends the simulation once it gets this */
	TEST_PASS("Peripheral done");
	bk_sync_send();
}

NET_BUF_POOL_DEFINE(sdu_pool, 1, BT_L2CAP_SDU_BUF_SIZE(SDU_LEN), CONFIG_BT_CONN_TX_USER_DATA_SIZE,
		    NULL);

static void send_sdu(void)
{
	struct net_buf *buf;
	int err;

	buf = net_buf_alloc(&sdu_pool, K_NO_WAIT);
	TEST_ASSERT(buf != NULL, "No SDU buffer");

	net_buf_reserve(buf, BT_L2CAP_SDU_CHAN_SEND_RESERVE);
	for (size_t i = 0; i < SDU_LEN; i++) {
		(void)net_buf_add_u8(buf, sdu_data(i));
	}

	err = bt_l2cap_chan_send(&le_chan.chan, buf);
	TEST_ASSERT(err == 0, "Sending failed (err %d)", err);

	err = k_sem_take(&sdu_done, K_SECONDS(10));
	TEST_ASSERT(err == 0, "SDU not sent");
}

static void check_ll_len(struct bt_conn *conn, uint16_t expected)
{
	struct bt_conn_info info;
	int err;

	err = bt_conn_get_info(conn, &info);
	TEST_ASSERT(err == 0, "Getting connection info failed (err %d)", err);
	TEST_ASSERT(info.le.data_len->tx_max_len == expected, "LL TX length %u, expected %u",
		    info.le.data_len->tx_max_len, expected);
}

static void test_central_main(void)
{
	const struct bt_conn_le_data_len_param dlu = {
		.tx_max_len = BT_GAP_DATA_LEN_MAX,
		.tx_max_time = LL_TIME_251_1M,
	};
	struct bt_conn *conn = NULL;
	bt_addr_le_t peer;
	int err;

	err = bt_enable(NULL);
	TEST_ASSERT(err == 0, "Bluetooth init failed (err %d)", err);

	err = bk_sync_init();
	TEST_ASSERT(err == 0, "Backchannel init failed (err %d)", err);

	err = bt_testlib_scan_find_name(&peer, CONFIG_BT_DEVICE_NAME);
	TEST_ASSERT(err == 0, "Scanning failed (err %d)", err);

	err = bt_testlib_connect(&peer, &conn);
	TEST_ASSERT(err == 0, "Connecting failed (err %d)", err);

	chan_init();
	err = bt_l2cap_chan_connect(conn, &le_chan.chan, L2CAP_PSM);
	TEST_ASSERT(err == 0, "L2CAP connect failed (err %d)", err);
	WAIT_FOR_FLAG(flag_l2cap_connected);

	TEST_ASSERT(le_chan.tx.mps == L2CAP_MPS, "Peer MPS %u", le_chan.tx.mps);

	check_ll_len(conn, BT_GAP_DATA_LEN_DEFAULT);
	send_sdu();

	err = bt_conn_le_data_len_update(conn, &dlu);
	TEST_ASSERT(err == 0, "Data length update failed (err %d)", err);
	WAIT_FOR_FLAG(flag_data_len_updated);

	check_ll_len(conn, BT_GAP_DATA_LEN_MAX);
	send_sdu();

	bk_sync_wait();
	bt_testlib_conn_unref(&conn);

	TEST_PASS_AND_EXIT("Central done");
}

static struct bst_test_list *test_kframe_len_install(struct bst_test_list *tests)
{
	static const struct bst_test_instance test_def[] = {
		{
			.test_id = "peripheral",
			.test_descr = "Peripheral checking the K-frame lengths it receives",
			.test_main_f = test_peripheral_main,
		},
		{
			.test_id = "central",
			.test_descr = "Central sending an SDU at two LL data lengths",
			.test_main_f = test_central_main,
		},
		BSTEST_END_MARKER,
	};

	return bst_add_tests(tests, test_def);
}

bst_test_install_t test_installers[] = {test_kframe_len_install, NULL};

int main(void)
{
	bst_main();
	return 0;
}
