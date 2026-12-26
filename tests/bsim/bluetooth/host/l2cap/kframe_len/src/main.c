/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/* The central sends 1000-octet SDUs over an LE credit-based channel at LL data
 * lengths of 27 and 251 octets, then a 248-octet SDU at 251 octets. The peripheral
 * checks that every K-frame but the last of an SDU fills a whole number of LL Data
 * PDUs instead of being cut at its MPS of 251 octets, and that an SDU fitting the
 * MPS is not split at all. A final 1000-octet SDU is sent with only four credits
 * and no credit returns, so it must fall back to MPS-sized K-frames to complete.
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

#define SDU_MAX_LEN 1000U
#define SDU_COUNT   4U
#define L2CAP_MPS   BT_L2CAP_RX_MTU
#define L2CAP_PSM   0x0080U

#define INITIAL_CREDITS 5U
/* 2 octets of SDU length and data in K-frames: 1000-octet SDUs at LL lengths of
 * 27 and 251 octets use 5 K-frames of 239 and 247 octets, then a 248-octet SDU
 * stays whole in one 250-octet K-frame since it fits the MPS. The last SDU has
 * only four credits and no credit returns, so it uses four MPS-sized K-frames.
 */
static const struct sdu_expectation {
	size_t len;
	uint16_t kframe_len;
	uint32_t kframe_count;
	bool refund_credit;
} sdu_expect[SDU_COUNT] = {
	{1000U, 239U, 5U, true},
	{1000U, 247U, 5U, true},
	{248U, 250U, 1U, false},
	{1000U, 251U, 4U, false},
};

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
	static uint32_t sdu_idx;
	static uint32_t kframes;
	size_t payload = seg->len;
	bool refund_credit;
	bool last;
	int err;

	TEST_ASSERT(sdu_idx < SDU_COUNT, "Unexpected SDU %u", sdu_idx);
	refund_credit = sdu_expect[sdu_idx].refund_credit;
	TEST_ASSERT(sdu_len == sdu_expect[sdu_idx].len, "SDU length %zu, expected %zu", sdu_len,
		    sdu_expect[sdu_idx].len);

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
		TEST_ASSERT(payload <= sdu_expect[sdu_idx].kframe_len,
			    "Last K-frame payload %zu", payload);
		TEST_ASSERT(kframes == sdu_expect[sdu_idx].kframe_count,
			    "SDU %u in %u K-frames", sdu_idx, kframes);
		kframes = 0U;
		sdu_idx++;
		k_sem_give(&sdu_done);
	} else {
		TEST_ASSERT(payload == sdu_expect[sdu_idx].kframe_len,
			    "K-frame payload %zu, expected %u", payload,
			    sdu_expect[sdu_idx].kframe_len);
	}

	if (refund_credit) {
		err = bt_l2cap_chan_give_credits(chan, 1U);
		TEST_ASSERT(err == 0, "Giving credits failed (err %d)", err);
	}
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
		.rx.mtu = SDU_MAX_LEN,
		.rx.mps = L2CAP_MPS,
	};
}

static int server_accept_cb(struct bt_conn *conn, struct bt_l2cap_server *server,
			    struct bt_l2cap_chan **chan)
{
	int err;

	chan_init();
	*chan = &le_chan.chan;

	err = bt_l2cap_chan_give_credits(*chan, INITIAL_CREDITS);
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

NET_BUF_POOL_DEFINE(sdu_pool, 1, BT_L2CAP_SDU_BUF_SIZE(SDU_MAX_LEN),
		    CONFIG_BT_CONN_TX_USER_DATA_SIZE, NULL);

static void send_sdu(size_t len)
{
	struct net_buf *buf;
	int err;

	buf = net_buf_alloc(&sdu_pool, K_NO_WAIT);
	TEST_ASSERT(buf != NULL, "No SDU buffer");

	net_buf_reserve(buf, BT_L2CAP_SDU_CHAN_SEND_RESERVE);
	for (size_t i = 0; i < len; i++) {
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

static void wait_for_tx_credits(uint32_t expected)
{
	for (uint32_t i = 0U; i < 1000U; i++) {
		if ((uint32_t)atomic_get(&le_chan.tx.credits) == expected) {
			return;
		}

		k_sleep(K_MSEC(1));
	}

	TEST_ASSERT(false, "Timed out waiting for %u TX credits (have %ld)", expected,
		    atomic_get(&le_chan.tx.credits));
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
	send_sdu(sdu_expect[0].len);
	wait_for_tx_credits(INITIAL_CREDITS);

	err = bt_conn_le_data_len_update(conn, &dlu);
	TEST_ASSERT(err == 0, "Data length update failed (err %d)", err);
	WAIT_FOR_FLAG(flag_data_len_updated);

	check_ll_len(conn, BT_GAP_DATA_LEN_MAX);
	send_sdu(sdu_expect[1].len);
	wait_for_tx_credits(INITIAL_CREDITS);
	send_sdu(sdu_expect[2].len);
	wait_for_tx_credits(INITIAL_CREDITS - 1U);
	send_sdu(sdu_expect[3].len);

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
			.test_descr = "Central sending SDUs at two LL data lengths",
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
