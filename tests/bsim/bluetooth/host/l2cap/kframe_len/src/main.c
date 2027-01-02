/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/* The central sends SDUs over LE credit-based channels with different MPS
 * values. The peripheral checks that the K-frames fill a whole number of LL
 * Data PDUs only when that saves LL Data PDUs compared to cutting them at the
 * MPS, accounting for the Host splitting each PDU into HCI ACL packets.
 *
 * The channel with an MPS of 251 octets sends 1000-octet SDUs at LL data
 * lengths of 27 and 251 octets, then a 248-octet SDU at 251 octets, and a
 * final 1000-octet SDU with only four credits and no credit returns that must
 * fall back to MPS-sized K-frames.
 *
 * The channels with an MPS of 495 and 47 octets cover the cases where the
 * aligned cut takes more LL Data PDUs than the MPS cut: K-frames of 495 and
 * 47 octets are expected instead of 482/247 and 23 octets.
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
#define INITIAL_CREDITS 5U

#define L2CAP_PSM_BASE  0x0080U
#define L2CAP_PSM_LARGE 0x0081U
#define L2CAP_PSM_SMALL 0x0082U

#define MPS_BASE  251U
#define MPS_LARGE 495U
#define MPS_SMALL 47U

struct sdu_expectation {
	size_t len;
	uint16_t kframe_len;
	uint32_t kframe_count;
	bool refund_credit;
};

#if defined(CONFIG_BT_USER_DATA_LEN_UPDATE)
/* 2 octets of SDU length and data in K-frames. */
static const struct sdu_expectation expect_251[] = {
	{1000U, 239U, 5U, true},
	{1000U, 247U, 5U, true},
	{248U, 250U, 1U, false},
	{1000U, 251U, 4U, false},
};

/* With an MPS of 495, the aligned cuts of 247 and 482 octets take more LL
 * Data PDUs than the MPS cut at LL lengths 251 and 27.
 */
static const struct sdu_expectation expect_495[] = {
	{728U, 495U, 2U, true},
	{988U, 495U, 2U, true},
};

/* With an MPS of 47, the aligned cut of 23 octets takes more LL Data PDUs
 * than the MPS cut at an LL length of 27.
 */
static const struct sdu_expectation expect_47[] = {
	{92U, 47U, 2U, true},
};

#else
/* The controller initiates the Data Length Update after the connection is
 * established and the Host does not expose the data length to the application.
 * The K-frame sizes show that the negotiated LL length is used.
 */
static const struct sdu_expectation expect_251[] = {
	{1000U, 247U, 5U, true},
};
#endif

struct chan_def {
	uint16_t psm;
	uint16_t mps;
	const struct sdu_expectation *expect;
	size_t expect_count;
};

static const struct chan_def chan_defs[] = {
#if defined(CONFIG_BT_USER_DATA_LEN_UPDATE)
	{L2CAP_PSM_BASE, MPS_BASE, expect_251, ARRAY_SIZE(expect_251)},
	{L2CAP_PSM_LARGE, MPS_LARGE, expect_495, ARRAY_SIZE(expect_495)},
	{L2CAP_PSM_SMALL, MPS_SMALL, expect_47, ARRAY_SIZE(expect_47)},
#else
	{L2CAP_PSM_BASE, MPS_BASE, expect_251, ARRAY_SIZE(expect_251)},
#endif
};

#define CHAN_COUNT ARRAY_SIZE(chan_defs)

/* LE 1M PHY time for a 251-octet payload: (1 + 4 + 2 + 251 + 4 + 3) * 8 us */
#define LL_TIME_251_1M 2120U

#if defined(CONFIG_BT_USER_DATA_LEN_UPDATE)
DEFINE_FLAG_STATIC(flag_data_len_updated);
#endif

static K_SEM_DEFINE(sdu_done, 0, 1);
static K_SEM_DEFINE(chan_connected, 0, CHAN_COUNT);

struct test_chan {
	struct bt_l2cap_le_chan le_chan;
	const struct sdu_expectation *expect;
	size_t expect_count;
	size_t sdu_idx;
	uint32_t kframes;
};

static uint8_t sdu_data(size_t offset)
{
	return (uint8_t)offset;
}

static void seg_recv_cb(struct bt_l2cap_chan *chan, size_t sdu_len, off_t seg_offset,
			struct net_buf_simple *seg)
{
	struct test_chan *tc = CONTAINER_OF(chan, struct test_chan, le_chan.chan);
	const struct sdu_expectation *expect;
	size_t payload = seg->len;
	bool refund_credit;
	bool last;
	int err;

	TEST_ASSERT(tc->sdu_idx < tc->expect_count, "Unexpected SDU %zu", tc->sdu_idx);
	expect = &tc->expect[tc->sdu_idx];
	refund_credit = expect->refund_credit;
	TEST_ASSERT(sdu_len == expect->len, "SDU length %zu, expected %zu", sdu_len, expect->len);

	for (size_t i = 0; i < seg->len; i++) {
		TEST_ASSERT(seg->data[i] == sdu_data((size_t)seg_offset + i), "Wrong data at %zu",
			    (size_t)seg_offset + i);
	}

	if (seg_offset == 0) {
		payload += BT_L2CAP_SDU_HDR_SIZE;
	}

	last = ((size_t)seg_offset + seg->len) == sdu_len;
	tc->kframes++;

	TEST_PRINT("SDU %zu K-frame %u payload %zu", tc->sdu_idx, tc->kframes, payload);

	if (last) {
		TEST_ASSERT(payload <= expect->kframe_len, "Last K-frame payload %zu", payload);
		TEST_ASSERT(tc->kframes == expect->kframe_count, "SDU %zu in %u K-frames",
			    tc->sdu_idx, tc->kframes);
		tc->kframes = 0U;
		tc->sdu_idx++;
		k_sem_give(&sdu_done);
	} else {
		TEST_ASSERT(payload == expect->kframe_len, "K-frame payload %zu, expected %u",
			    payload, expect->kframe_len);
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
	k_sem_give(&chan_connected);
}

static void chan_init(struct test_chan *tc, const struct chan_def *def)
{
	static const struct bt_l2cap_chan_ops ops = {
		.connected = l2cap_connected_cb,
		.seg_recv = seg_recv_cb,
		.sent = sent_cb,
	};

	*tc = (struct test_chan){
		.expect = def->expect,
		.expect_count = def->expect_count,
		.le_chan = {
			.chan.ops = &ops,
			.rx.mtu = SDU_MAX_LEN,
			.rx.mps = def->mps,
		},
	};
}

struct test_server {
	struct bt_l2cap_server server;
	struct test_chan chan;
	const struct chan_def *def;
};

static int server_accept_cb(struct bt_conn *conn, struct bt_l2cap_server *server,
			    struct bt_l2cap_chan **chan)
{
	struct test_server *srv = CONTAINER_OF(server, struct test_server, server);
	int err;

	chan_init(&srv->chan, srv->def);
	*chan = &srv->chan.le_chan.chan;

	err = bt_l2cap_chan_give_credits(*chan, INITIAL_CREDITS);
	TEST_ASSERT(err == 0, "Giving credits failed (err %d)", err);

	return 0;
}

#if defined(CONFIG_BT_USER_DATA_LEN_UPDATE)
static void data_len_updated(struct bt_conn *conn, struct bt_conn_le_data_len_info *info)
{
	if (info->tx_max_len == BT_GAP_DATA_LEN_MAX) {
		SET_FLAG(flag_data_len_updated);
	}
}

BT_CONN_CB_DEFINE(conn_callbacks) = {
	.le_data_len_updated = data_len_updated,
};
#endif

static void test_peripheral_main(void)
{
	static struct test_server servers[CHAN_COUNT];
	struct bt_conn *conn = NULL;
	size_t total_sdus = 0U;
	int err;

	for (size_t i = 0U; i < CHAN_COUNT; i++) {
		servers[i].def = &chan_defs[i];
		servers[i].server.psm = chan_defs[i].psm;
		servers[i].server.sec_level = BT_SECURITY_L1;
		servers[i].server.accept = server_accept_cb;
		total_sdus += chan_defs[i].expect_count;
	}

	err = bt_enable(NULL);
	TEST_ASSERT(err == 0, "Bluetooth init failed (err %d)", err);

	err = bk_sync_init();
	TEST_ASSERT(err == 0, "Backchannel init failed (err %d)", err);

	for (size_t i = 0U; i < CHAN_COUNT; i++) {
		err = bt_l2cap_server_register(&servers[i].server);
		TEST_ASSERT(err == 0, "Server %zu register failed (err %d)", i, err);
	}

	err = bt_testlib_adv_conn(&conn, BT_ID_DEFAULT, CONFIG_BT_DEVICE_NAME);
	TEST_ASSERT(err == 0, "Advertising failed (err %d)", err);

	for (size_t i = 0U; i < total_sdus; i++) {
		err = k_sem_take(&sdu_done, K_SECONDS(10));
		TEST_ASSERT(err == 0, "SDU %zu not received", i);
	}

	bt_testlib_conn_unref(&conn);

	/* The central ends the simulation once it gets this */
	TEST_PASS("Peripheral done");
	bk_sync_send();
}

NET_BUF_POOL_DEFINE(sdu_pool, 1, BT_L2CAP_SDU_BUF_SIZE(SDU_MAX_LEN),
		    CONFIG_BT_CONN_TX_USER_DATA_SIZE, NULL);

static void send_sdu(struct test_chan *tc, size_t len)
{
	struct net_buf *buf;
	int err;

	buf = net_buf_alloc(&sdu_pool, K_NO_WAIT);
	TEST_ASSERT(buf != NULL, "No SDU buffer");

	net_buf_reserve(buf, BT_L2CAP_SDU_CHAN_SEND_RESERVE);
	for (size_t i = 0; i < len; i++) {
		(void)net_buf_add_u8(buf, sdu_data(i));
	}

	err = bt_l2cap_chan_send(&tc->le_chan.chan, buf);
	TEST_ASSERT(err == 0, "Sending failed (err %d)", err);

	err = k_sem_take(&sdu_done, K_SECONDS(10));
	TEST_ASSERT(err == 0, "SDU not sent");
}

#if defined(CONFIG_BT_USER_DATA_LEN_UPDATE)
static void check_ll_len(struct bt_conn *conn, uint16_t expected)
{
	struct bt_conn_info info;
	int err;

	err = bt_conn_get_info(conn, &info);
	TEST_ASSERT(err == 0, "Getting connection info failed (err %d)", err);
	TEST_ASSERT(info.le.data_len->tx_max_len == expected, "LL TX length %u, expected %u",
		    info.le.data_len->tx_max_len, expected);
}

static void wait_for_tx_credits(struct test_chan *tc, uint32_t expected)
{
	for (uint32_t i = 0U; i < 1000U; i++) {
		if ((uint32_t)atomic_get(&tc->le_chan.tx.credits) == expected) {
			return;
		}

		k_sleep(K_MSEC(1));
	}

	TEST_ASSERT(false, "Timed out waiting for %u TX credits (have %ld)", expected,
		    atomic_get(&tc->le_chan.tx.credits));
}
#endif

static void test_central_main(void)
{
#if defined(CONFIG_BT_USER_DATA_LEN_UPDATE)
	const struct bt_conn_le_data_len_param dlu = {
		.tx_max_len = BT_GAP_DATA_LEN_MAX,
		.tx_max_time = LL_TIME_251_1M,
	};
#endif
	static struct test_chan chans[CHAN_COUNT];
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

	for (size_t i = 0U; i < CHAN_COUNT; i++) {
		chan_init(&chans[i], &chan_defs[i]);
		err = bt_l2cap_chan_connect(conn, &chans[i].le_chan.chan, chan_defs[i].psm);
		TEST_ASSERT(err == 0, "L2CAP connect %zu failed (err %d)", i, err);
	}

	for (size_t i = 0U; i < CHAN_COUNT; i++) {
		err = k_sem_take(&chan_connected, K_SECONDS(5));
		TEST_ASSERT(err == 0, "L2CAP channel %zu not connected", i);
	}

	for (size_t i = 0U; i < CHAN_COUNT; i++) {
		TEST_ASSERT(chans[i].le_chan.tx.mps == chan_defs[i].mps, "Peer MPS %u, expected %u",
			    chans[i].le_chan.tx.mps, chan_defs[i].mps);
	}

#if defined(CONFIG_BT_USER_DATA_LEN_UPDATE)
	check_ll_len(conn, BT_GAP_DATA_LEN_DEFAULT);
	send_sdu(&chans[0], 1000U);
	send_sdu(&chans[1], 728U);
	send_sdu(&chans[2], 92U);
	wait_for_tx_credits(&chans[0], INITIAL_CREDITS);

	err = bt_conn_le_data_len_update(conn, &dlu);
	TEST_ASSERT(err == 0, "Data length update failed (err %d)", err);
	WAIT_FOR_FLAG(flag_data_len_updated);

	check_ll_len(conn, BT_GAP_DATA_LEN_MAX);
	send_sdu(&chans[0], 1000U);
	wait_for_tx_credits(&chans[0], INITIAL_CREDITS);
	send_sdu(&chans[0], 248U);
	wait_for_tx_credits(&chans[0], INITIAL_CREDITS - 1U);
	send_sdu(&chans[0], 1000U);
	send_sdu(&chans[1], 988U);
#else
	/* The controller initiates the Data Length Update once the connection is
	 * established. The Host has no data length notification in this
	 * configuration, so wait for the procedure to complete.
	 */
	k_sleep(K_SECONDS(1));
	send_sdu(&chans[0], 1000U);
#endif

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
			.test_descr = "Central sending SDUs with different LL data lengths and MPS",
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
