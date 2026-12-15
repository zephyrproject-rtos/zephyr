/*
 * Copyright (c) 2026 The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* Two BIGs of two BISes each, with fewer BISes per BIG supported than ISO
 * streams in the Controller: the streams of the second BIG have stream pool
 * indices at or above the per BIG maximum.
 */

#include <zephyr/kernel.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/printk.h>
#include <zephyr/sys/util.h>

#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/hci.h>
#include <zephyr/bluetooth/hci_types.h>
#include <zephyr/bluetooth/hci_vs.h>
#include <zephyr/bluetooth/iso.h>

#include "subsys/bluetooth/controller/include/ll.h"
#include "subsys/bluetooth/controller/util/memq.h"
#include "subsys/bluetooth/controller/ll_sw/lll.h"

/* Only taken by pointer in hci_internal.h */
struct pdu_data;
#include "subsys/bluetooth/controller/hci/hci_internal.h"

#include "bs_types.h"
#include "bs_tracing.h"
#include "bstests.h"

#define FAIL(...)                                                                                  \
	do {                                                                                       \
		bst_result = Failed;                                                               \
		bs_trace_error_time_line(__VA_ARGS__);                                             \
	} while (0)

#define PASS(...)                                                                                  \
	do {                                                                                       \
		bst_result = Passed;                                                               \
		bs_trace_info_time(1, __VA_ARGS__);                                                \
	} while (0)

extern enum bst_result_t bst_result;

#define BIG_COUNT      2U
#define BIS_PER_BIG    2U
#define SDU_INTERVAL   10000U /* us */
#define SDU_LEN        4U     /* BIG index, BIS index, 16-bit sequence number */
#define RX_SDU_MIN     50U    /* valid SDUs required on each BIS */
#define TX_DURATION_MS 8000U

BUILD_ASSERT(CONFIG_BT_CTLR_ADV_ISO_STREAM_MAX == BIS_PER_BIG);
BUILD_ASSERT(CONFIG_BT_CTLR_ADV_ISO_STREAM_COUNT == (BIG_COUNT * BIS_PER_BIG));
BUILD_ASSERT(CONFIG_BT_CTLR_SYNC_ISO_STREAM_MAX == BIS_PER_BIG);
BUILD_ASSERT(CONFIG_BT_CTLR_SYNC_ISO_STREAM_COUNT == (BIG_COUNT * BIS_PER_BIG));

static struct bt_iso_chan chans[BIG_COUNT][BIS_PER_BIG];
static struct bt_iso_chan *chan_ptrs[BIG_COUNT][BIS_PER_BIG];
static struct bt_iso_chan_io_qos io_qos;
static struct bt_iso_chan_qos chan_qos;
static struct bt_iso_chan_path hci_path = {
	.pid = BT_HCI_DATAPATH_ID_HCI,
	.format = BT_HCI_CODING_FORMAT_TRANSPARENT,
};
static atomic_t connected_count;
static atomic_t disconnected_count;
static atomic_t rx_valid[BIG_COUNT][BIS_PER_BIG];
static atomic_t rx_wrong;

NET_BUF_POOL_FIXED_DEFINE(tx_pool, BIG_COUNT * BIS_PER_BIG * 2U, BT_ISO_SDU_BUF_SIZE(SDU_LEN),
			  CONFIG_BT_CONN_TX_USER_DATA_SIZE, NULL);
#define HCI_ISO_LEN (sizeof(struct bt_hci_iso_hdr) + sizeof(struct bt_hci_iso_sdu_hdr) + SDU_LEN)
NET_BUF_POOL_FIXED_DEFINE(hci_iso_pool, 1U, HCI_ISO_LEN, 0U, NULL);

static void chan_position(const struct bt_iso_chan *chan, uint8_t *big, uint8_t *bis)
{
	for (uint8_t i = 0U; i < BIG_COUNT; i++) {
		for (uint8_t j = 0U; j < BIS_PER_BIG; j++) {
			if (chan == &chans[i][j]) {
				*big = i;
				*bis = j;
				return;
			}
		}
	}

	*big = UINT8_MAX;
	*bis = UINT8_MAX;
}

static void iso_connected(struct bt_iso_chan *chan)
{
	struct bt_iso_info info;
	uint8_t dir;
	int err;

	err = bt_iso_chan_get_info(chan, &info);
	if (err) {
		FAIL("Failed to get ISO info: %d\n", err);
		return;
	}

	dir = info.can_send ? BT_HCI_DATAPATH_DIR_HOST_TO_CTLR : BT_HCI_DATAPATH_DIR_CTLR_TO_HOST;
	err = bt_iso_setup_data_path(chan, dir, &hci_path);
	if (err) {
		FAIL("Failed to setup ISO data path on channel %p: %d\n", chan, err);
		return;
	}

	printk("ISO channel %p connected, data path set up\n", chan);
	atomic_inc(&connected_count);
}

static void iso_disconnected(struct bt_iso_chan *chan, uint8_t reason)
{
	printk("ISO channel %p disconnected, reason 0x%02x\n", chan, reason);
	atomic_inc(&disconnected_count);
}

static void iso_recv(struct bt_iso_chan *chan, const struct bt_iso_recv_info *info,
		     struct net_buf *buf)
{
	uint8_t big;
	uint8_t bis;

	if (!(info->flags & BT_ISO_FLAGS_VALID) || (buf->len != SDU_LEN)) {
		return;
	}

	chan_position(chan, &big, &bis);
	if ((big == UINT8_MAX) || (buf->data[0] != big) || (buf->data[1] != bis)) {
		printk("SDU of BIG %u BIS %u received on BIG %u BIS %u\n", buf->data[0],
		       buf->data[1], big, bis);
		atomic_inc(&rx_wrong);
		return;
	}

	atomic_inc(&rx_valid[big][bis]);
}

static struct bt_iso_chan_ops iso_ops = {
	.connected = iso_connected,
	.disconnected = iso_disconnected,
	.recv = iso_recv,
};

static void chans_init(bool tx)
{
	io_qos.sdu = SDU_LEN;
	io_qos.rtn = 2U;
	io_qos.phy = BT_GAP_LE_PHY_2M;
	chan_qos.tx = tx ? &io_qos : NULL;
	chan_qos.rx = tx ? NULL : &io_qos;

	for (uint8_t i = 0U; i < BIG_COUNT; i++) {
		for (uint8_t j = 0U; j < BIS_PER_BIG; j++) {
			chans[i][j].ops = &iso_ops;
			chans[i][j].qos = &chan_qos;
			chan_ptrs[i][j] = &chans[i][j];
		}
	}
}

static void wait_connected(uint32_t count)
{
	for (uint16_t i = 0U; i < 100U; i++) {
		if (atomic_get(&connected_count) >= count) {
			return;
		}

		k_sleep(K_MSEC(100));
	}

	FAIL("%u of %u ISO channels connected\n", (uint32_t)atomic_get(&connected_count), count);
}

static bool chan_handle(struct bt_iso_chan *chan, uint16_t *handle)
{
	int err;

	err = bt_hci_get_conn_handle(chan->iso, handle);
	if (err) {
		FAIL("Failed to get the handle of channel %p: %d\n", chan, err);
		return false;
	}

	return true;
}

static void check_status(const char *what, uint16_t handle, uint8_t status, uint8_t expected)
{
	printk("%s, handle 0x%03x: 0x%02x\n", what, handle, status);
	if (status != expected) {
		FAIL("%s, handle 0x%03x: 0x%02x, expected 0x%02x\n", what, handle, status,
		     expected);
	}
}

/* ISO data from the Host on a handle: one complete SDU, as the HCI driver
 * passes it to the Controller
 */
static int iso_data_to_ctlr(uint16_t handle)
{
	struct bt_hci_iso_sdu_hdr *sdu_hdr;
	struct bt_hci_iso_hdr *hdr;
	struct net_buf *evt;
	struct net_buf *buf;
	int err;

	buf = net_buf_alloc(&hci_iso_pool, K_NO_WAIT);
	if (!buf) {
		FAIL("No buffer for ISO data\n");
		return 0;
	}

	hdr = net_buf_add(buf, sizeof(*hdr));
	hdr->handle = sys_cpu_to_le16(bt_iso_handle_pack(handle, BT_ISO_SINGLE, 0U));
	hdr->len = sys_cpu_to_le16(sizeof(*sdu_hdr) + SDU_LEN);
	sdu_hdr = net_buf_add(buf, sizeof(*sdu_hdr));
	sdu_hdr->sn = 0U;
	sdu_hdr->slen = sys_cpu_to_le16(SDU_LEN);
	(void)memset(net_buf_add(buf, SDU_LEN), 0U, SDU_LEN);

	evt = NULL;
	err = hci_iso_handle(buf, &evt);
	if (evt) {
		net_buf_unref(evt);
	}
	net_buf_unref(buf);

	return err;
}

/* The handle of a stream that is in no BIG names no BIS: the commands that
 * take a BIS handle answer for it as for a handle outside the range of BIS
 * handles, and ISO data from the Host on it is dropped.
 */
static void check_free_adv_handle(uint16_t handle)
{
	uint32_t timestamp;
	uint32_t received;
	uint32_t offset;
	uint32_t missed;
	uint32_t failed;
	uint16_t seq;
	int err;

	check_status("LE Setup ISO Data Path on a free stream", handle,
		     ll_setup_iso_path(handle, BT_HCI_DATAPATH_DIR_HOST_TO_CTLR,
				       BT_HCI_DATAPATH_ID_HCI, BT_HCI_CODING_FORMAT_TRANSPARENT, 0U,
				       0U, 0U, 0U, NULL),
		     BT_HCI_ERR_UNKNOWN_CONN_ID);
	check_status("LE Remove ISO Data Path on a free stream", handle,
		     ll_remove_iso_path(handle, BIT(BT_HCI_DATAPATH_DIR_HOST_TO_CTLR)),
		     BT_HCI_ERR_UNKNOWN_CONN_ID);
	check_status("LE Read ISO TX Sync on a free stream", handle,
		     ll_read_iso_tx_sync(handle, &seq, &timestamp, &offset),
		     BT_HCI_ERR_UNKNOWN_CONN_ID);
	check_status("LE ISO Transmit Test on a free stream", handle,
		     ll_iso_transmit_test(handle, 0U), BT_HCI_ERR_UNKNOWN_CONN_ID);
	check_status("LE ISO Test End on a free stream", handle,
		     ll_iso_test_end(handle, &received, &missed, &failed),
		     BT_HCI_ERR_UNKNOWN_CONN_ID);

	err = iso_data_to_ctlr(handle);
	printk("ISO data on a free stream, handle 0x%03x: %d\n", handle, err);
	if (err != -EINVAL) {
		FAIL("ISO data on a free stream, handle 0x%03x: %d, expected %d\n", handle, err,
		     -EINVAL);
	}
}

/* As check_free_adv_handle(), for a Synchronized Receiver stream */
static void check_free_sync_handle(uint16_t handle)
{
	uint32_t timestamp;
	uint32_t received;
	uint32_t offset;
	uint32_t missed;
	uint32_t failed;
	uint16_t seq;

	check_status("LE Setup ISO Data Path on a free stream", handle,
		     ll_setup_iso_path(handle, BT_HCI_DATAPATH_DIR_CTLR_TO_HOST,
				       BT_HCI_DATAPATH_ID_HCI, BT_HCI_CODING_FORMAT_TRANSPARENT, 0U,
				       0U, 0U, 0U, NULL),
		     BT_HCI_ERR_UNKNOWN_CONN_ID);
	check_status("LE Remove ISO Data Path on a free stream", handle,
		     ll_remove_iso_path(handle, BIT(BT_HCI_DATAPATH_DIR_CTLR_TO_HOST)),
		     BT_HCI_ERR_UNKNOWN_CONN_ID);
	check_status("LE Read ISO TX Sync on a free stream", handle,
		     ll_read_iso_tx_sync(handle, &seq, &timestamp, &offset),
		     BT_HCI_ERR_UNKNOWN_CONN_ID);
	check_status("LE ISO Receive Test on a free stream", handle,
		     ll_iso_receive_test(handle, 0U), BT_HCI_ERR_UNKNOWN_CONN_ID);
	check_status("LE ISO Read Test Counters on a free stream", handle,
		     ll_iso_read_test_counters(handle, &received, &missed, &failed),
		     BT_HCI_ERR_UNKNOWN_CONN_ID);
	check_status("LE ISO Test End on a free stream", handle,
		     ll_iso_test_end(handle, &received, &missed, &failed),
		     BT_HCI_ERR_UNKNOWN_CONN_ID);

#if defined(CONFIG_BT_CTLR_READ_ISO_LINK_QUALITY)
	uint32_t lq[7];

	check_status("LE Read ISO Link Quality on a free stream", handle,
		     ll_read_iso_link_quality(handle, &lq[0], &lq[1], &lq[2], &lq[3], &lq[4],
					      &lq[5], &lq[6]),
		     BT_HCI_ERR_UNKNOWN_CONN_ID);
#endif /* CONFIG_BT_CTLR_READ_ISO_LINK_QUALITY */
}

static void check_tx_sync(uint16_t handle)
{
	uint32_t timestamp;
	uint32_t offset;
	uint16_t seq;

	check_status("LE Read ISO TX Sync", handle,
		     ll_read_iso_tx_sync(handle, &seq, &timestamp, &offset), BT_HCI_ERR_SUCCESS);
}

static bool tx_sdus(uint8_t big_count, uint16_t *seq_num)
{
	for (uint8_t i = 0U; i < big_count; i++) {
		for (uint8_t j = 0U; j < BIS_PER_BIG; j++) {
			struct net_buf *buf;
			uint8_t *data;
			int err;

			buf = net_buf_alloc(&tx_pool, K_NO_WAIT);
			if (!buf) {
				continue;
			}

			net_buf_reserve(buf, BT_ISO_CHAN_SEND_RESERVE);
			data = net_buf_add(buf, SDU_LEN);
			data[0] = i;
			data[1] = j;
			sys_put_le16(*seq_num, &data[2]);

			err = bt_iso_chan_send(&chans[i][j], buf, *seq_num);
			if (err < 0) {
				net_buf_unref(buf);
				FAIL("Could not send on BIG %u BIS %u: %d\n", i, j + 1U, err);
				return false;
			}
		}
	}

	(*seq_num)++;

	return true;
}

static bool big_create(struct bt_le_ext_adv *adv, uint8_t i, uint8_t num_bis,
		       struct bt_iso_big **big)
{
	struct bt_iso_big_create_param big_param = {0};
	int err;

	big_param.bis_channels = chan_ptrs[i];
	big_param.num_bis = num_bis;
	big_param.interval = SDU_INTERVAL;
	big_param.latency = 10U;
	big_param.packing = BT_ISO_PACKING_SEQUENTIAL;
	big_param.framing = BT_ISO_FRAMING_UNFRAMED;
	err = bt_iso_big_create(adv, &big_param, big);
	if (err) {
		FAIL("Could not create BIG %u: %d\n", i, err);
		return false;
	}

	return true;
}

static void test_broadcast_main(void)
{
	struct bt_le_ext_adv *adv[BIG_COUNT];
	uint16_t handles[BIG_COUNT][BIS_PER_BIG];
	struct bt_iso_big *big[BIG_COUNT];
	uint8_t free_count = 0U;
	uint16_t seq_num = 0U;
	uint16_t handle;
	int64_t end;
	int err;

	printk("\n*Two BIGs broadcast test*\n");

	err = bt_enable(NULL);
	if (err) {
		FAIL("Could not init BT: %d\n", err);
		return;
	}

	chans_init(true);

	for (uint8_t i = 0U; i < BIG_COUNT; i++) {
		struct bt_le_adv_param param = *BT_LE_EXT_ADV_NCONN;

		param.sid = i;
		err = bt_le_ext_adv_create(&param, NULL, &adv[i]);
		if (err) {
			FAIL("Failed to create advertising set %u: %d\n", i, err);
			return;
		}

		err = bt_le_per_adv_set_param(adv[i], BT_LE_PER_ADV_DEFAULT);
		if (!err) {
			err = bt_le_per_adv_start(adv[i]);
		}
		if (!err) {
			err = bt_le_ext_adv_start(adv[i], BT_LE_EXT_ADV_START_DEFAULT);
		}
		if (err) {
			FAIL("Failed to start advertising set %u: %d\n", i, err);
			return;
		}

		if (!big_create(adv[i], i, BIS_PER_BIG, &big[i])) {
			return;
		}

		printk("Waiting for the BISes of BIG %u...\n", i);
		wait_connected((i + 1U) * BIS_PER_BIG);
		if (bst_result == Failed) {
			return;
		}
	}

	/* Both BIGs use every stream, so the second BIG has the last ones */
	for (uint8_t i = 0U; i < BIG_COUNT; i++) {
		for (uint8_t j = 0U; j < BIS_PER_BIG; j++) {
			if (!chan_handle(&chans[i][j], &handles[i][j])) {
				return;
			}

			printk("BIG %u BIS %u: handle 0x%03x\n", i, j + 1U, handles[i][j]);
			if ((handles[i][j] < LL_BIS_ADV_HANDLE_FROM_IDX(0U)) ||
			    (handles[i][j] >=
			     LL_BIS_ADV_HANDLE_FROM_IDX(CONFIG_BT_CTLR_ADV_ISO_STREAM_COUNT))) {
				FAIL("Handle 0x%03x is not a Broadcast ISO stream handle\n",
				     handles[i][j]);
				return;
			}
		}
	}

	printk("Sending on all BISes...\n");
	end = k_uptime_get() + TX_DURATION_MS;
	while (k_uptime_get() < end) {
		if (!tx_sdus(BIG_COUNT, &seq_num)) {
			return;
		}

		k_sleep(K_USEC(SDU_INTERVAL));
	}

	/* Every stream of both BIGs has an ISO-AL source that has sent SDUs */
	for (uint8_t i = 0U; i < BIG_COUNT; i++) {
		for (uint8_t j = 0U; j < BIS_PER_BIG; j++) {
			check_tx_sync(handles[i][j]);
		}
	}

	/* The streams of the first BIG return to the pool. The BIG handle
	 * stored in a free stream is free list data: in the stream released
	 * first, now at the end of the list, it is 0, which names the first BIG,
	 * terminated, whose stream list still holds that stream.
	 */
	err = bt_iso_big_terminate(big[0]);
	if (err) {
		FAIL("Could not terminate BIG 0: %d\n", err);
		return;
	}

	for (uint16_t t = 0U; (atomic_get(&disconnected_count) < BIS_PER_BIG) && (t < 100U); t++) {
		k_sleep(K_MSEC(100));
	}

	if (atomic_get(&disconnected_count) != BIS_PER_BIG) {
		FAIL("%u BISes of BIG 0 disconnected\n", (uint32_t)atomic_get(&disconnected_count));
		return;
	}

	for (uint8_t j = 0U; j < BIS_PER_BIG; j++) {
		check_free_adv_handle(handles[0][j]);
		check_tx_sync(handles[1][j]);
	}

	/* Create the first BIG again with one BIS. It takes one of the two free
	 * streams, and the other keeps the BIG handle 0, which now names an
	 * active BIG that does not hold it.
	 */
	if (!big_create(adv[0], 0U, 1U, &big[0])) {
		return;
	}

	wait_connected((BIG_COUNT * BIS_PER_BIG) + 1U);
	if (bst_result == Failed) {
		return;
	}

	if (!chan_handle(&chans[0][0], &handle)) {
		return;
	}

	printk("BIG 0 created again, BIS 1: handle 0x%03x\n", handle);
	for (uint8_t j = 0U; j < BIS_PER_BIG; j++) {
		if (handles[0][j] != handle) {
			check_free_adv_handle(handles[0][j]);
			free_count++;
		}
	}

	if (free_count != (BIS_PER_BIG - 1U)) {
		FAIL("BIG 0 created again on handle 0x%03x, not one of its earlier ones\n", handle);
	}

	if (bst_result != Failed) {
		PASS("Two BIGs broadcast test passed\n");
	}
}

static struct {
	bt_addr_le_t addr;
	struct bt_le_per_adv_sync *sync;
	volatile bool found;
	volatile bool synced;
	volatile bool biginfo;
} pa[BIG_COUNT];

static void scan_recv(const struct bt_le_scan_recv_info *info, struct net_buf_simple *buf)
{
	if (info->interval && (info->sid < BIG_COUNT) && !pa[info->sid].found) {
		bt_addr_le_copy(&pa[info->sid].addr, info->addr);
		pa[info->sid].found = true;
	}
}

static struct bt_le_scan_cb scan_callbacks = {
	.recv = scan_recv,
};

static int pa_index(const struct bt_le_per_adv_sync *sync)
{
	for (uint8_t i = 0U; i < BIG_COUNT; i++) {
		if (pa[i].sync == sync) {
			return i;
		}
	}

	return -1;
}

static void pa_synced(struct bt_le_per_adv_sync *sync, struct bt_le_per_adv_sync_synced_info *info)
{
	int i = pa_index(sync);

	if (i >= 0) {
		pa[i].synced = true;
	}
}

static void pa_biginfo(struct bt_le_per_adv_sync *sync, const struct bt_iso_biginfo *biginfo)
{
	int i = pa_index(sync);

	if ((i >= 0) && !pa[i].biginfo) {
		printk("BIGInfo on PA %d: %u BISes\n", i, biginfo->num_bis);
		pa[i].biginfo = true;
	}
}

static void pa_term(struct bt_le_per_adv_sync *sync,
		    const struct bt_le_per_adv_sync_term_info *info)
{
	FAIL("PA sync %d terminated, reason 0x%02x\n", pa_index(sync), info->reason);
}

static struct bt_le_per_adv_sync_cb sync_cb = {
	.synced = pa_synced,
	.term = pa_term,
	.biginfo = pa_biginfo,
};

static bool wait_flag(const volatile bool *flag)
{
	for (uint16_t i = 0U; i < 100U; i++) {
		if (*flag) {
			return true;
		}

		k_sleep(K_MSEC(100));
	}

	return false;
}

static bool pa_sync_create(uint8_t i)
{
	struct bt_le_per_adv_sync_param sync_param = {0};
	int err;

	if (!wait_flag(&pa[i].found)) {
		FAIL("Periodic advertising with SID %u not found\n", i);
		return false;
	}

	bt_addr_le_copy(&sync_param.addr, &pa[i].addr);
	sync_param.sid = i;
	sync_param.timeout = 0xa;
	err = bt_le_per_adv_sync_create(&sync_param, &pa[i].sync);
	if (err) {
		FAIL("Could not create PA sync %u: %d\n", i, err);
		return false;
	}

	if (!wait_flag(&pa[i].synced)) {
		FAIL("PA sync %u not established\n", i);
		return false;
	}

	return true;
}

static bool big_sync(uint8_t i, uint8_t num_bis, struct bt_iso_big **big)
{
	struct bt_iso_big_sync_param big_param = {0};
	int err;

	if (!wait_flag(&pa[i].biginfo)) {
		FAIL("No BIGInfo on PA sync %u\n", i);
		return false;
	}

	big_param.bis_channels = chan_ptrs[i];
	big_param.num_bis = num_bis;
	big_param.bis_bitfield = BIT_MASK(num_bis); /* BIS 1 to num_bis */
	big_param.mse = BT_ISO_SYNC_MSE_ANY;
	big_param.sync_timeout = 100U; /* 1 second */
	err = bt_iso_big_sync(pa[i].sync, &big_param, big);
	if (err) {
		FAIL("Could not sync to BIG %u: %d\n", i, err);
		return false;
	}

	return true;
}

static void receiver_start(void)
{
	struct bt_le_scan_param scan_param = {
		.type = BT_LE_SCAN_TYPE_PASSIVE,
		.options = BT_LE_SCAN_OPT_NONE,
		.interval = 0x0004,
		.window = 0x0004,
	};
	int err;

	err = bt_enable(NULL);
	if (err) {
		FAIL("Could not init BT: %d\n", err);
		return;
	}

	chans_init(false);
	bt_le_scan_cb_register(&scan_callbacks);
	bt_le_per_adv_sync_cb_register(&sync_cb);

	err = bt_le_scan_start(&scan_param, NULL);
	if (err) {
		FAIL("Could not start scan: %d\n", err);
	}
}

static void check_rx(uint8_t big)
{
	for (uint16_t t = 0U; t < 100U; t++) {
		bool all = true;

		for (uint8_t j = 0U; j < BIS_PER_BIG; j++) {
			all = all && (atomic_get(&rx_valid[big][j]) >= RX_SDU_MIN);
		}

		if (all) {
			break;
		}

		k_sleep(K_MSEC(100));
	}

	for (uint8_t j = 0U; j < BIS_PER_BIG; j++) {
		uint32_t count = atomic_get(&rx_valid[big][j]);

		printk("BIG %u BIS %u: %u valid SDUs\n", big, j + 1U, count);
		if (count < RX_SDU_MIN) {
			FAIL("BIG %u BIS %u: %u valid SDUs, expected %u or more\n", big, j + 1U,
			     count, RX_SDU_MIN);
		}
	}

	if (atomic_get(&rx_wrong)) {
		FAIL("%u SDUs received on another BIS than the one they were sent on\n",
		     (uint32_t)atomic_get(&rx_wrong));
	}
}

/* Synchronize to the second BIG only, and receive on both its BISes */
static void test_receive_big1_main(void)
{
	struct bt_iso_big *big;

	printk("\n*Second BIG receive test*\n");

	receiver_start();
	if ((bst_result == Failed) || !pa_sync_create(1U) || bt_le_scan_stop()) {
		FAIL("Could not synchronize to the second periodic advertising\n");
		return;
	}

	if (!big_sync(1U, BIS_PER_BIG, &big)) {
		return;
	}

	wait_connected(BIS_PER_BIG);
	if (bst_result == Failed) {
		return;
	}

	check_rx(1U);

	if (bst_result != Failed) {
		PASS("Second BIG receive test passed\n");
	}
}

/* Count the Synchronized Receiver handles that name a BIS, and check the
 * answers for the others. Without a receive test, LE ISO Read Test Counters
 * answers Unsupported Feature or Parameter Value for a BIS, and Unknown
 * Connection Identifier for a handle that names no BIS.
 */
static void check_sync_handles(uint8_t expected)
{
	uint8_t allocated = 0U;
	uint8_t free_count = 0U;

	for (uint16_t idx = 0U; idx < CONFIG_BT_CTLR_SYNC_ISO_STREAM_COUNT; idx++) {
		uint16_t handle = LL_BIS_SYNC_HANDLE_FROM_IDX(idx);
		uint32_t received;
		uint32_t missed;
		uint32_t failed;
		uint8_t status;

		status = ll_iso_read_test_counters(handle, &received, &missed, &failed);
		printk("LE ISO Read Test Counters, handle 0x%03x: 0x%02x\n", handle, status);
		if (status == BT_HCI_ERR_UNSUPP_FEATURE_PARAM_VAL) {
			allocated++;
		} else if (status == BT_HCI_ERR_UNKNOWN_CONN_ID) {
			free_count++;
			check_free_sync_handle(handle);
		} else {
			FAIL("LE ISO Read Test Counters, handle 0x%03x: 0x%02x\n", handle, status);
		}
	}

	if ((allocated != expected) ||
	    (free_count != (CONFIG_BT_CTLR_SYNC_ISO_STREAM_COUNT - expected))) {
		FAIL("%u BIS handles and %u free handles, expected %u BIS handles\n", allocated,
		     free_count, expected);
	}
}

/* Synchronize to both BIGs, which uses every stream of the receiver: the
 * streams of the second BIG sync have stream pool indices at or above the BISes
 * supported per BIG, the last one at the top of the pool. Their handles name
 * BISes from when LE BIG Create Sync is accepted, and the Controller keeps
 * running while the PDUs of the second BIG are received. Then terminate the
 * first BIG sync and synchronize to the first BIG again with one BIS, so that
 * one stream is free while the BIG sync that its stored BIG handle names, free
 * list data, is active.
 */
static void test_receive_two_bigs_main(void)
{
	struct bt_iso_big *big[BIG_COUNT];
	int err;

	printk("\n*Two BIGs receive test*\n");

	receiver_start();
	if ((bst_result == Failed) || !pa_sync_create(0U) || !pa_sync_create(1U) ||
	    bt_le_scan_stop()) {
		FAIL("Could not synchronize to both periodic advertising\n");
		return;
	}

	if (!big_sync(0U, BIS_PER_BIG, &big[0])) {
		return;
	}

	wait_connected(BIS_PER_BIG);
	if (bst_result == Failed) {
		return;
	}

	if (!big_sync(1U, BIS_PER_BIG, &big[1])) {
		return;
	}

	check_sync_handles(BIG_COUNT * BIS_PER_BIG);

	printk("Receiving the PDUs of both BIGs...\n");
	k_sleep(K_SECONDS(3));

	err = bt_iso_big_terminate(big[0]);
	if (err) {
		FAIL("Could not terminate BIG sync 0: %d\n", err);
		return;
	}

	for (uint16_t t = 0U; (atomic_get(&disconnected_count) < BIS_PER_BIG) && (t < 100U); t++) {
		k_sleep(K_MSEC(100));
	}

	if (atomic_get(&disconnected_count) != BIS_PER_BIG) {
		FAIL("%u BISes of BIG sync 0 disconnected\n",
		     (uint32_t)atomic_get(&disconnected_count));
		return;
	}

	if (!big_sync(0U, 1U, &big[0])) {
		return;
	}

	check_sync_handles(BIS_PER_BIG + 1U);

	if (bst_result != Failed) {
		PASS("Two BIGs receive test passed\n");
	}
}

static void test_init(void)
{
	bst_ticker_set_next_tick_absolute(60e6);
	bst_result = In_progress;
}

static void test_tick(bs_time_t HW_device_time)
{
	if (bst_result != Passed) {
		FAIL("Test failed (not passed after %u seconds)\n",
		     (uint32_t)(HW_device_time / 1e6));
	}
}

static const struct bst_test_instance test_def[] = {
	{
		.test_id = "broadcast_two_bigs",
		.test_descr = "Two BIGs of two BISes, more streams than BISes per BIG",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = test_broadcast_main,
	},
	{
		.test_id = "receive_two_bigs",
		.test_descr = "Synchronize to two BIGs: the handles of the second BIG sync name "
			      "BISes and its PDUs do not halt the Controller",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = test_receive_two_bigs_main,
	},
	{
		.test_id = "receive_big1",
		.test_descr = "Synchronize to the second BIG and receive on its BISes",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = test_receive_big1_main,
	},
	BSTEST_END_MARKER,
};

struct bst_test_list *test_two_bigs_install(struct bst_test_list *tests)
{
	return bst_add_tests(tests, test_def);
}
