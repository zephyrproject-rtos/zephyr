/*
 * Copyright (c) 2020-2025 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stddef.h>

#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/printk.h>
#include <zephyr/sys/util.h>

#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/hci.h>
#include <zephyr/bluetooth/hci_types.h>
#include <zephyr/bluetooth/iso.h>

#include "subsys/bluetooth/host/hci_core.h"
#include "subsys/bluetooth/controller/include/ll.h"
#include "subsys/bluetooth/controller/util/memq.h"
#include "subsys/bluetooth/controller/ll_sw/lll.h"

/* For VS data path */
#include "subsys/bluetooth/controller/ll_sw/isoal.h"
#include "subsys/bluetooth/controller/ll_sw/ull_iso_types.h"

#include "bs_types.h"
#include "bs_tracing.h"
#include "time_machine.h"
#include "bstests.h"

#define FAIL(...)					\
	do {						\
		bst_result = Failed;			\
		bs_trace_error_time_line(__VA_ARGS__);	\
	} while (0)

#define PASS(...)					\
	do {						\
		bst_result = Passed;			\
		bs_trace_info_time(1, __VA_ARGS__);	\
	} while (0)

extern enum bst_result_t bst_result;

static uint8_t mfg_data1[] = { 0xff, 0xff, 0x01, 0x02, 0x03, 0x04 };
static uint8_t mfg_data2[] = { 0xff, 0xff, 0x05 };

static const struct bt_data per_ad_data1[] = {
	BT_DATA(BT_DATA_MANUFACTURER_DATA, mfg_data1, 6),
};

static const struct bt_data per_ad_data2[] = {
	BT_DATA(BT_DATA_MANUFACTURER_DATA, mfg_data2, 3),
};

static uint8_t chan_map[] = { 0x1F, 0XF1, 0x1F, 0xF1, 0x1F };

static bool volatile is_iso_connected;
static uint8_t volatile is_iso_disconnected;
static bool volatile deleting_pa_sync;

#if !defined(CONFIG_TEST_LL_INTERFACE)
static void iso_connected(struct bt_iso_chan *chan);
static void iso_disconnected(struct bt_iso_chan *chan, uint8_t reason);
static void iso_recv(struct bt_iso_chan *chan,
		     const struct bt_iso_recv_info *info, struct net_buf *buf);

static struct bt_iso_chan_ops iso_ops = {
	.connected	= iso_connected,
	.disconnected	= iso_disconnected,
	.recv		= iso_recv,
};

static struct bt_iso_chan_qos bis_iso_qos;
static struct bt_iso_chan_io_qos iso_tx_qos;
static struct bt_iso_chan_io_qos iso_rx_qos;
static struct bt_iso_chan_path hci_path = {
	.pid = BT_HCI_DATAPATH_ID_HCI,
	.format = BT_HCI_CODING_FORMAT_TRANSPARENT,
};

static struct bt_iso_chan bis_iso_chan = {
	.ops = &iso_ops,
	.qos = &bis_iso_qos,
};

/* The second BIS of the tests that use a BIG with two BISes */
static struct bt_iso_chan bis_iso_chan_2 = {
	.ops = &iso_ops,
	.qos = &bis_iso_qos,
};

#define BIS_ISO_CHAN_COUNT 1
#define SDU_SIZE           247U
static struct bt_iso_chan *bis_channels[] = {&bis_iso_chan, &bis_iso_chan_2};
/* Number of BISes that the broadcast and receive tests create and synchronize to */
static uint8_t bis_count = BIS_ISO_CHAN_COUNT;
static uint16_t seq_num;

NET_BUF_POOL_FIXED_DEFINE(bis_tx_pool, BIS_ISO_CHAN_COUNT, BT_ISO_SDU_BUF_SIZE(SDU_SIZE),
			  CONFIG_BT_CONN_TX_USER_DATA_SIZE, NULL);

#if defined(CONFIG_BT_CTLR_ISO_VENDOR_DATA_PATH)
static uint8_t test_rx_buffer[CONFIG_BT_CTLR_SYNC_ISO_PDU_LEN_MAX];
static bool is_iso_vs_emitted;

static isoal_status_t test_sink_sdu_alloc(const struct isoal_sink    *sink_ctx,
					  const struct isoal_pdu_rx  *valid_pdu,
					  struct isoal_sdu_buffer    *sdu_buffer)
{
	sdu_buffer->dbuf = test_rx_buffer;
	sdu_buffer->size = sizeof(test_rx_buffer);

	return ISOAL_STATUS_OK;
}


static isoal_status_t test_sink_sdu_emit(const struct isoal_sink             *sink_ctx,
					 const struct isoal_emitted_sdu_frag *sdu_frag,
					 const struct isoal_emitted_sdu      *sdu)
{
	printk("Vendor sink SDU fragment size %u / %u, seq_num %u, ts %u\n",
		sdu_frag->sdu_frag_size, sdu->total_sdu_size, sdu_frag->sdu.sn,
		sdu_frag->sdu.timestamp);
	is_iso_vs_emitted = true;

	return ISOAL_STATUS_OK;
}

static isoal_status_t test_sink_sdu_write(void *dbuf,
					  const size_t sdu_written,
					  const uint8_t *pdu_payload,
					  const size_t consume_len)
{
	memcpy((uint8_t *)dbuf + sdu_written, pdu_payload, consume_len);

	return ISOAL_STATUS_OK;
}


bool ll_data_path_sink_create(uint16_t handle, struct ll_iso_datapath *datapath,
			      isoal_sink_sdu_alloc_cb *sdu_alloc,
			      isoal_sink_sdu_emit_cb *sdu_emit,
			      isoal_sink_sdu_write_cb *sdu_write,
			      isoal_sink_sdu_free_cb *sdu_free)
{
	ARG_UNUSED(handle);
	ARG_UNUSED(datapath);

	*sdu_alloc = test_sink_sdu_alloc;
	*sdu_emit  = test_sink_sdu_emit;
	*sdu_write = test_sink_sdu_write;
	*sdu_free  = NULL;

	printk("VS data path sink created\n");
	return true;
}
#endif /* CONFIG_BT_CTLR_ISO_VENDOR_DATA_PATH */

/* Have timeout unit sufficient to wait for all enqueued SDU to be transmitted.
 * We retry allocation by yielding out of the system work queue to mitigate
 * deadlock.
 */
#define BUF_ALLOC_TIMEOUT_MS       (10)   /* milliseconds */
#define BUF_ALLOC_RETRY_TIMEOUT_US (1000) /* microseconds */
#define BUF_ALLOC_RETRY_COUNT      (10U)

NET_BUF_POOL_FIXED_DEFINE(tx_pool, CONFIG_BT_ISO_TX_BUF_COUNT, BT_ISO_SDU_BUF_SIZE(SDU_SIZE),
			  CONFIG_BT_CONN_TX_USER_DATA_SIZE, NULL);

static struct k_work_delayable iso_send_work;

BUILD_ASSERT(sizeof(seq_num) <= SDU_SIZE);

static void iso_send(struct k_work *work)
{
	static uint8_t iso_data[SDU_SIZE];
	static bool data_initialized;
	static uint8_t retry_yield_wq;
	static uint8_t chan_idx;
	struct net_buf *buf;
	size_t iso_data_len;
	int ret;

	if (!data_initialized) {
		data_initialized = true;

		for (size_t i = 0; i < ARRAY_SIZE(iso_data); i++) {
			iso_data[i] = (uint8_t)i;
		}
	}

	buf = net_buf_alloc(&tx_pool, K_MSEC(BUF_ALLOC_TIMEOUT_MS));
	if (!buf) {
		/* Blocking in system work queue causes deadlock, hence yield
		 * and try getting the buffer again.
		 */
		if (retry_yield_wq) {
			retry_yield_wq--;

			k_work_schedule(&iso_send_work, K_USEC(BUF_ALLOC_RETRY_TIMEOUT_US));
		} else {
			FAIL("Data buffer allocate timeout on channel\n");
		}

		return;
	}

	retry_yield_wq = BUF_ALLOC_RETRY_COUNT;

	net_buf_reserve(buf, BT_ISO_CHAN_SEND_RESERVE);
	sys_put_le16(seq_num, iso_data);
	iso_data_len = MAX(sizeof(seq_num), ((seq_num % (SDU_SIZE / bis_count)) + 1));
	net_buf_add_mem(buf, iso_data, iso_data_len);

	bs_trace_info_time(4, "ISO send: seq_num %u\n", seq_num);
	ret = bt_iso_chan_send(bis_channels[chan_idx], buf, seq_num);
	if (ret < 0) {
		FAIL("Unable to broadcast data on channel (%d)\n", ret);
		net_buf_unref(buf);
		return;
	}

	/* Each BIS gets the same SDU before the next SDU is due */
	chan_idx++;
	if (chan_idx < bis_count) {
		(void)k_work_schedule(&iso_send_work, K_NO_WAIT);

		return;
	}

	chan_idx = 0U;
	seq_num++;

	/* Ideally we can wait 10 ms to enqueue next SDU, but to mitigate clock
	 * drift between OS clock and Bluetooth Sleep Clock, lets send/enqueue
	 * early towards the Controller so that the SDU is not considered stale
	 * by the Controller.
	 *
	 * As we use `net_buf_alloc()` which will indirectly wait for Number of
	 * Completed Packet event processing in the Host leading to availability
	 * of next buffer, sending early will eventually get sync-ed with the
	 * interval at which the Controller is sending the SDU on-air.
	 */
	k_work_schedule(&iso_send_work, K_USEC(9900));
}
#endif /* !CONFIG_TEST_LL_INTERFACE */

static void setup_ext_adv(struct bt_le_ext_adv **adv)
{
	int err;

	printk("Create advertising set...");
	err = bt_le_ext_adv_create(BT_LE_EXT_ADV_NCONN, NULL, adv);
	if (err) {
		FAIL("Failed to create advertising set (err %d)\n", err);
		return;
	}
	printk("success.\n");

	printk("Setting Periodic Advertising parameters...");
	err = bt_le_per_adv_set_param(*adv, BT_LE_PER_ADV_DEFAULT);
	if (err) {
		FAIL("Failed to set periodic advertising parameters (err %d)\n",
		     err);
		return;
	}
	printk("success.\n");

	printk("Enable Periodic Advertising...");
	err = bt_le_per_adv_start(*adv);
	if (err) {
		FAIL("Failed to enable periodic advertising (err %d)\n", err);
		return;
	}
	printk("success.\n");

	printk("Start extended advertising...");
	err = bt_le_ext_adv_start(*adv, BT_LE_EXT_ADV_START_DEFAULT);
	if (err) {
		printk("Failed to start extended advertising (err %d)\n", err);
		return;
	}
	printk("success.\n");
}

static void teardown_ext_adv(struct bt_le_ext_adv *adv)
{
	int err;

	printk("Stop Periodic Advertising...");
	err = bt_le_per_adv_stop(adv);
	if (err) {
		FAIL("Failed to stop periodic advertising (err %d)\n", err);
		return;
	}
	printk("success.\n");

	printk("Stop Extended Advertising...");
	err = bt_le_ext_adv_stop(adv);
	if (err) {
		FAIL("Failed to stop extended advertising (err %d)\n", err);
		return;
	}
	printk("success.\n");

	printk("Deleting Extended Advertising...");
	err = bt_le_ext_adv_delete(adv);
	if (err) {
		FAIL("Failed to delete extended advertising (err %d)\n", err);
		return;
	}
	printk("success.\n");
}

#if defined(CONFIG_TEST_LL_INTERFACE)
static void create_ll_big(uint8_t big_handle, struct bt_le_ext_adv *adv)
{
	uint16_t max_sdu = CONFIG_BT_CTLR_ADV_ISO_PDU_LEN_MAX;
	uint8_t bcode[BT_ISO_BROADCAST_CODE_SIZE] = { 0 };
	uint32_t sdu_interval = 10000; /* us */
	uint16_t max_latency = 10; /* ms */
	uint8_t encryption = 0;
	uint8_t bis_count = 1; /* TODO: Add support for multiple BIS per BIG */
	uint8_t phy = BIT(1);
	uint8_t packing = 0;
	uint8_t framing = 0;
	uint8_t adv_handle;
	uint8_t rtn = 0;
	int err;

	printk("Creating LL BIG...");
	/* Assume that index == handle */
	adv_handle = bt_le_ext_adv_get_index(adv);

	err = ll_big_create(big_handle, adv_handle, bis_count, sdu_interval,
			    max_sdu, max_latency, rtn, phy, packing, framing,
			    encryption, bcode);
	if (err) {
		FAIL("Could not create BIG: %d\n", err);
		return;
	}
	printk("success.\n");
}

static void terminate_ll_big(uint8_t big_handle)
{
	int err;

	printk("Terminating LL BIG...");
	err = ll_big_terminate(big_handle, BT_HCI_ERR_LOCALHOST_TERM_CONN);
	if (err) {
		FAIL("Could not terminate BIG: %d\n", err);
		return;
	}
	printk("success.\n");
}

#else /* !CONFIG_TEST_LL_INTERFACE */
static void create_big(struct bt_le_ext_adv *adv, struct bt_iso_big **big)
{
	struct bt_iso_big_create_param big_create_param = { 0 };
	int err;

	printk("Creating BIG...\n");
	big_create_param.bis_channels = bis_channels;
	big_create_param.num_bis = bis_count;
	big_create_param.encryption = false;
	big_create_param.interval = 10000; /* us */
	big_create_param.latency = 10; /* milliseconds */
	big_create_param.packing = (IS_ENABLED(CONFIG_TEST_ISO_PACKING_INTERLEAVED) ?
				    BT_ISO_PACKING_INTERLEAVED :
				    BT_ISO_PACKING_SEQUENTIAL);
	big_create_param.framing = 0; /* 0 - unframed; 1 - framed */
	/* The BISes share the SDU size of a single BIS, so that the BIG event
	 * takes about the same part of the ISO interval with any number of
	 * BISes.
	 */
	iso_tx_qos.sdu = SDU_SIZE / bis_count; /* bytes */
	iso_tx_qos.rtn = 2;
	iso_tx_qos.phy = BT_GAP_LE_PHY_2M;
	bis_iso_qos.tx = &iso_tx_qos;
	bis_iso_qos.rx = NULL;
	err = bt_iso_big_create(adv, &big_create_param, big);
	if (err) {
		FAIL("Could not create BIG: %d\n", err);
		return;
	}
	printk("success.\n");

	printk("Wait for ISO connected callback...");
	while (!is_iso_connected) {
		k_sleep(K_MSEC(100));
	}
	printk("ISO connected\n");
}

static void terminate_big(struct bt_iso_big *big)
{
	int err;

	printk("Terminating BIG...\n");
	err = bt_iso_big_terminate(big);
	if (err) {
		FAIL("Could not terminate BIG: %d\n", err);
		return;
	}
	printk("success.\n");

	printk("Wait for ISO disconnected callback...");
	while (is_iso_disconnected == 0U) {
		k_sleep(K_MSEC(100));
	}
	printk("ISO disconnected\n");
}
#endif /* !CONFIG_TEST_LL_INTERFACE */

#if defined(CONFIG_BT_ISO_TEST_PARAMS)
static void create_advanced_big(struct bt_le_ext_adv *adv, struct bt_iso_big **big)
{
	struct bt_iso_big_create_param big_create_param;
	int err;

	printk("Creating BIG...\n");
	big_create_param.bis_channels = bis_channels;
	big_create_param.num_bis = BIS_ISO_CHAN_COUNT;
	big_create_param.encryption = false;
	big_create_param.interval = 10000; /* us */
	big_create_param.packing = 0; /* 0 - sequential; 1 - interleaved */
	big_create_param.framing = 0; /* 0 - unframed; 1 - framed */
	big_create_param.irc = BT_ISO_IRC_MIN;
	big_create_param.pto = BT_ISO_PTO_MIN;
	big_create_param.iso_interval = big_create_param.interval / 1250U; /* N * 10 ms */

	iso_tx_qos.sdu = 502; /* bytes */
	iso_tx_qos.phy = BT_GAP_LE_PHY_2M;
	iso_tx_qos.max_pdu = BT_ISO_PDU_MAX;
	iso_tx_qos.burst_number = BT_ISO_BN_MIN;

	bis_iso_qos.tx = &iso_tx_qos;
	bis_iso_qos.rx = NULL;
	bis_iso_qos.num_subevents = BT_ISO_NSE_MIN;

	err = bt_iso_big_create(adv, &big_create_param, big);
	if (err) {
		FAIL("Could not create BIG: %d\n", err);
		return;
	}
	printk("success.\n");

	printk("Wait for ISO connected callback...");
	while (!is_iso_connected) {
		k_sleep(K_MSEC(100));
	}
	printk("ISO connected\n");
}
#endif /* CONFIG_BT_ISO_TEST_PARAMS */

static void test_iso_main(void)
{
	struct bt_le_ext_adv *adv;
	int err;

	printk("\n*ISO broadcast test*\n");

	printk("Bluetooth initializing...");
	err = bt_enable(NULL);
	if (err) {
		FAIL("Could not init BT: %d\n", err);
		return;
	}
	printk("success.\n");

	setup_ext_adv(&adv);

#if defined(CONFIG_TEST_LL_INTERFACE)
	uint8_t big_handle = 0;

	create_ll_big(big_handle, adv);

#else /* !CONFIG_TEST_LL_INTERFACE */
	struct bt_iso_big *big;

	create_big(adv, &big);

	k_work_init_delayable(&iso_send_work, iso_send);
	k_work_schedule(&iso_send_work, K_NO_WAIT);
#endif /* !CONFIG_TEST_LL_INTERFACE */

	k_sleep(K_MSEC(5000));

	printk("Update periodic advertising data 1...");
	err = bt_le_per_adv_set_data(adv, per_ad_data1,
				     ARRAY_SIZE(per_ad_data1));
	if (err) {
		FAIL("Failed to update periodic advertising data 1 (%d).\n",
		     err);
	}
	printk("success.\n");

	k_sleep(K_MSEC(2500));

	printk("Periodic Advertising and ISO Channel Map Update...");
	err = bt_le_set_chan_map(chan_map);
	if (err) {
		FAIL("Channel Map Update failed.\n");
	}
	printk("success.\n");

	k_sleep(K_MSEC(2500));

	printk("Update periodic advertising data 2...");
	err = bt_le_per_adv_set_data(adv, per_ad_data2,
				     ARRAY_SIZE(per_ad_data2));
	if (err) {
		FAIL("Failed to update periodic advertising data 2 (%d).\n",
		     err);
	}
	printk("success.\n");

	k_sleep(K_MSEC(5000));

#if defined(CONFIG_TEST_LL_INTERFACE)
	terminate_ll_big(big_handle);

#else /* !CONFIG_TEST_LL_INTERFACE */
	k_work_cancel_delayable(&iso_send_work);

	terminate_big(big);
	big = NULL;

#if defined(CONFIG_BT_ISO_TEST_PARAMS)
	/* Quick check to just verify that creating a BIG using advanced/test
	 * parameters work
	 */
	create_advanced_big(adv, &big);

	terminate_big(big);
	big = NULL;
#endif /* CONFIG_BT_ISO_TEST_PARAMS */
#endif /* !CONFIG_TEST_LL_INTERFACE */

	k_sleep(K_MSEC(10000));

	teardown_ext_adv(adv);
	adv = NULL;

	PASS("ISO tests Passed\n");
}

static const char *phy2str(uint8_t phy)
{
	switch (phy) {
	case 0: return "No packets";
	case BT_GAP_LE_PHY_1M: return "LE 1M";
	case BT_GAP_LE_PHY_2M: return "LE 2M";
	case BT_GAP_LE_PHY_CODED: return "LE Coded";
	default: return "Unknown";
	}
}

#if !defined(CONFIG_TEST_LL_INTERFACE)
/** Print data as d_0 d_1 d_2 ... d_(n-2) d_(n-1) d_(n) to show the 3 first and 3 last octets
 *
 * Examples:
 * 01
 * 0102
 * 010203
 * 01020304
 * 0102030405
 * 010203040506
 * 010203...050607
 * 010203...060708
 * etc.
 */
static void iso_print_data(uint8_t *data, size_t data_len)
{
	/* Maximum number of octets from each end of the data */
	const uint8_t max_octets = 3;
	char data_str[35];
	size_t str_len;

	str_len = bin2hex(data, MIN(max_octets, data_len), data_str, sizeof(data_str));
	if (data_len > max_octets) {
		if (data_len > (max_octets * 2)) {
			static const char dots[] = "...";

			strcat(&data_str[str_len], dots);
			str_len += strlen(dots);
		}

		str_len += bin2hex(data + (data_len - MIN(max_octets, data_len - max_octets)),
				   MIN(max_octets, data_len - max_octets),
				   data_str + str_len,
				   sizeof(data_str) - str_len);
	}

	printk("\t %s\n", data_str);
}

#define SEQ_NUM_MAX 1000U
static uint16_t expected_seq_num[CONFIG_BT_ISO_MAX_CHAN];

static void iso_recv(struct bt_iso_chan *chan,
		     const struct bt_iso_recv_info *info, struct net_buf *buf)
{
	uint16_t seq_num;
	uint8_t index;

	index = bt_conn_index(chan->iso);

	printk("Incoming data channel %p (%u) flags 0x%x seq_num %u ts %u len %u:\n",
	       chan, index, info->flags, info->seq_num, info->ts, buf->len);
	iso_print_data(buf->data, buf->len);

	seq_num = sys_get_le16(buf->data);
	if (info->flags & BT_ISO_FLAGS_VALID) {
		if (seq_num != expected_seq_num[index]) {
			if (expected_seq_num[index]) {
				FAIL("ISO data miss match, expected %u actual %u\n",
				     expected_seq_num[index], seq_num);
			}
			expected_seq_num[index] = seq_num;
		}

		expected_seq_num[index]++;

	} else if (expected_seq_num[index] &&
		   expected_seq_num[index] < SEQ_NUM_MAX) {
		FAIL("%s: Invalid ISO data after valid ISO data reception.\n"
		     "Expected %u\n", __func__, expected_seq_num[index]);
	}
}

static void iso_connected(struct bt_iso_chan *chan)
{
	struct bt_iso_info iso_info;
	int err;

	printk("ISO Channel %p connected\n", chan);

	seq_num = 0U;
	/* The BISes of a BIG connect in the order of bis_channels[] */
	is_iso_connected = (chan == bis_channels[bis_count - 1U]);

	err = bt_iso_chan_get_info(chan, &iso_info);
	if (err != 0) {
		FAIL("Failed to get ISO info: %d\n", err);
	} else {
		if (iso_info.can_recv) {
			err = bt_iso_setup_data_path(chan, BT_HCI_DATAPATH_DIR_CTLR_TO_HOST,
						     &hci_path);
			if (err != 0) {
				FAIL("Failed to setup ISO RX data path: %d\n", err);
			}
		}

		if (iso_info.can_send) {
			err = bt_iso_setup_data_path(chan, BT_HCI_DATAPATH_DIR_HOST_TO_CTLR,
						     &hci_path);
			if (err != 0) {
				FAIL("Failed to setup ISO TX data path: %d\n", err);
			}
		}
	}
}

static void iso_disconnected(struct bt_iso_chan *chan, uint8_t reason)
{
	printk("ISO Channel %p disconnected with reason 0x%02x\n", chan, reason);

	is_iso_disconnected = reason;
}
#endif /* !CONFIG_TEST_LL_INTERFACE */

static bool volatile is_sync;

static void pa_sync_cb(struct bt_le_per_adv_sync *sync,
		     struct bt_le_per_adv_sync_synced_info *info)
{
	printk("PER_ADV_SYNC[%u]: [DEVICE]: %s synced, "
	       "Interval 0x%04x (%u ms), PHY %s\n",
	       bt_le_per_adv_sync_get_index(sync), bt_addr_le_str(info->addr),
	       info->interval, info->interval * 5 / 4, phy2str(info->phy));

	is_sync = true;
}

static void pa_terminated_cb(struct bt_le_per_adv_sync *sync,
			     const struct bt_le_per_adv_sync_term_info *info)
{
	printk("PER_ADV_SYNC[%u]: [DEVICE]: %s sync terminated\n",
	       bt_le_per_adv_sync_get_index(sync), bt_addr_le_str(info->addr));

	if (!deleting_pa_sync) {
		FAIL("PA terminated unexpectedly\n");
	} else {
		deleting_pa_sync = false;
	}
}

static bool volatile is_sync_recv;

static void pa_recv_cb(struct bt_le_per_adv_sync *sync,
		       const struct bt_le_per_adv_sync_recv_info *info,
		       struct net_buf_simple *buf)
{
	printk("PER_ADV_SYNC[%u]: [DEVICE]: %s, tx_power %i, "
	       "RSSI %i, CTE %u, data length %u\n",
	       bt_le_per_adv_sync_get_index(sync), bt_addr_le_str(info->addr), info->tx_power,
	       info->rssi, info->cte_type, buf->len);

	is_sync_recv = true;
}

static void
pa_state_changed_cb(struct bt_le_per_adv_sync *sync,
		    const struct bt_le_per_adv_sync_state_info *info)
{
	printk("PER_ADV_SYNC[%u]: state changed, receive %s.\n",
	       bt_le_per_adv_sync_get_index(sync),
	       info->recv_enabled ? "enabled" : "disabled");
}

static bool volatile is_big_info;

static void pa_biginfo_cb(struct bt_le_per_adv_sync *sync,
			  const struct bt_iso_biginfo *biginfo)
{
	printk("BIG INFO[%u]: [DEVICE]: %s, sid 0x%02x, "
	       "num_bis %u, nse %u, interval 0x%04x (%u ms), "
	       "bn %u, pto %u, irc %u, max_pdu %u, "
	       "sdu_interval %u us, max_sdu %u, phy %s, "
	       "%s framing, %sencrypted\n",
	       bt_le_per_adv_sync_get_index(sync), bt_addr_le_str(biginfo->addr), biginfo->sid,
	       biginfo->num_bis, biginfo->sub_evt_count,
	       biginfo->iso_interval,
	       (biginfo->iso_interval * 5 / 4),
	       biginfo->burst_number, biginfo->offset,
	       biginfo->rep_count, biginfo->max_pdu, biginfo->sdu_interval,
	       biginfo->max_sdu, phy2str(biginfo->phy),
	       biginfo->framing ? "with" : "without",
	       biginfo->encryption ? "" : "not ");

	if (!is_big_info) {
		is_big_info = true;
	}
}

static struct bt_le_per_adv_sync_cb sync_cb = {
	.synced = pa_sync_cb,
	.term = pa_terminated_cb,
	.recv = pa_recv_cb,
	.state_changed = pa_state_changed_cb,
	.biginfo = pa_biginfo_cb,
};

#define NAME_LEN 30

static bool data_cb(struct bt_data *data, void *user_data)
{
	char *name = user_data;

	switch (data->type) {
	case BT_DATA_NAME_SHORTENED:
	case BT_DATA_NAME_COMPLETE:
		memcpy(name, data->data, MIN(data->data_len, NAME_LEN - 1));
		return false;
	default:
		return true;
	}
}

static bool volatile is_periodic;
static bt_addr_le_t per_addr;
static uint8_t per_sid;

static void scan_recv(const struct bt_le_scan_recv_info *info,
		      struct net_buf_simple *buf)
{
	char name[NAME_LEN];

	(void)memset(name, 0, sizeof(name));

	bt_data_parse(buf, data_cb, name);

	printk("[DEVICE]: %s, AD evt type %u, Tx Pwr: %i, RSSI %i %s "
	       "C:%u S:%u D:%u SR:%u E:%u Prim: %s, Secn: %s, "
	       "Interval: 0x%04x (%u ms), SID: %u\n",
	       bt_addr_le_str(info->addr), info->adv_type, info->tx_power, info->rssi, name,
	       (info->adv_props & BT_GAP_ADV_PROP_CONNECTABLE) != 0,
	       (info->adv_props & BT_GAP_ADV_PROP_SCANNABLE) != 0,
	       (info->adv_props & BT_GAP_ADV_PROP_DIRECTED) != 0,
	       (info->adv_props & BT_GAP_ADV_PROP_SCAN_RESPONSE) != 0,
	       (info->adv_props & BT_GAP_ADV_PROP_EXT_ADV) != 0,
	       phy2str(info->primary_phy), phy2str(info->secondary_phy),
	       info->interval, info->interval * 5 / 4, info->sid);

	if (info->interval) {
		if (!is_periodic) {
			is_periodic = true;
			per_sid = info->sid;
			bt_addr_le_copy(&per_addr, info->addr);
		}
	}
}

static struct bt_le_scan_cb scan_callbacks = {
	.recv = scan_recv,
};

static void test_iso_recv_main(void)
{
	struct bt_le_scan_param scan_param = {
		.type       = BT_LE_SCAN_TYPE_ACTIVE,
		.options    = BT_LE_SCAN_OPT_NONE,
		.interval   = 0x0004,
		.window     = 0x0004,
	};
	struct bt_le_per_adv_sync_param sync_create_param;
	struct bt_le_per_adv_sync *sync = NULL;
	int err;

	printk("\n*ISO broadcast test*\n");

	printk("Bluetooth initializing...");
	err = bt_enable(NULL);
	if (err) {
		FAIL("Could not init BT: %d\n", err);
		return;
	}
	printk("success.\n");

	printk("Scan callbacks register...");
	bt_le_scan_cb_register(&scan_callbacks);
	printk("success.\n");

	printk("Periodic Advertising callbacks register...");
	bt_le_per_adv_sync_cb_register(&sync_cb);
	printk("Success.\n");

	printk("Start scanning...");
	is_periodic = false;
	err = bt_le_scan_start(&scan_param, NULL);
	if (err) {
		FAIL("Could not start scan: %d\n", err);
		return;
	}
	printk("success.\n");

	while (!is_periodic) {
		k_sleep(K_MSEC(100));
	}
	printk("Periodic Advertising found (SID: %u)\n", per_sid);

	printk("Creating Periodic Advertising Sync...");
	is_sync = false;
	bt_addr_le_copy(&sync_create_param.addr, &per_addr);
	sync_create_param.options =
		BT_LE_PER_ADV_SYNC_OPT_REPORTING_INITIALLY_DISABLED;
	sync_create_param.sid = per_sid;
	sync_create_param.skip = 0;
	sync_create_param.timeout = 0xa;
	err = bt_le_per_adv_sync_create(&sync_create_param, &sync);
	if (err) {
		FAIL("Could not create sync: %d\n", err);
		return;
	}
	printk("success.\n");

	/* TODO: Enable when advertiser is added */
	printk("Waiting for sync...");
	while (!is_sync) {
		k_sleep(K_MSEC(100));
	}

	printk("Stop scanning...");
	err = bt_le_scan_stop();
	if (err) {
		FAIL("Could not stop scan: %d\n", err);
		return;
	}
	printk("success.\n");

	printk("Wait for BIG Info Advertising Report...");
	is_big_info = false;
	while (!is_big_info) {
		k_sleep(K_MSEC(100));
	}
	printk("success.\n");

#if defined(CONFIG_TEST_LL_INTERFACE)
	uint8_t bcode[BT_ISO_BROADCAST_CODE_SIZE] = { 0 };
	uint16_t sync_timeout = 10;
	uint8_t bis[1] = { 0x01, };
	uint8_t big_handle = 0;
	uint8_t encryption = 0;
	uint8_t mse = 0;

	printk("Creating BIG Sync...");
	err = ll_big_sync_create(big_handle, sync->handle, encryption, bcode,
				 mse, sync_timeout, ARRAY_SIZE(bis), bis);
	if (err) {
		FAIL("Could not create BIG sync: %d\n", err);
		return;
	}
	printk("success.\n");

	k_sleep(K_MSEC(5000));

	printk("Terminating BIG Sync...");

	struct node_rx_pdu *node_rx = NULL;

	err = ll_big_sync_terminate(big_handle, (void **)&node_rx);
	if (err) {
		FAIL("Could not terminate BIG sync: %d\n", err);
		return;
	}
	printk("success.\n");

	if (node_rx) {
		FAIL("Generated Node Rx for synchronized BIG.\n");
	}

	k_sleep(K_MSEC(5000));

	printk("Creating BIG Sync after terminate...");
	err = ll_big_sync_create(big_handle, sync->handle, encryption, bcode,
				 mse, sync_timeout, ARRAY_SIZE(bis), bis);
	if (err) {
		FAIL("Could not create BIG sync: %d\n", err);
		return;
	}
	printk("success.\n");

	printk("Terminating BIG Sync...");
	node_rx = NULL;
	err = ll_big_sync_terminate(big_handle, (void **)&node_rx);
	if (err) {
		FAIL("Could not terminate BIG sync: %d\n", err);
		return;
	}
	printk("success.\n");

	if (node_rx) {
		node_rx->hdr.next = NULL;
		ll_rx_mem_release((void **)&node_rx);
	}

	printk("Deleting Periodic Advertising Sync...");
	deleting_pa_sync = true;
	err = bt_le_per_adv_sync_delete(sync);
	if (err) {
		FAIL("Failed to delete periodic advertising sync (err %d)\n",
		     err);
		return;
	}
	printk("success.\n");

#else /* !CONFIG_TEST_LL_INTERFACE */
	struct bt_iso_big_sync_param big_param = { 0, };
	struct bt_iso_big *big;

	printk("ISO BIG create sync...");
	is_iso_connected = false;
	bis_iso_qos.tx = NULL;
	bis_iso_qos.rx = &iso_rx_qos;
	big_param.bis_channels = bis_channels;
	big_param.num_bis = bis_count;
	big_param.bis_bitfield = BIT_MASK(bis_count); /* BIS 1 to bis_count selected */
	big_param.mse = 1;
	big_param.sync_timeout = 100; /* 1000 ms */
	big_param.encryption = false;
	hci_path.pid = BT_HCI_DATAPATH_ID_HCI;
	memset(big_param.bcode, 0, sizeof(big_param.bcode));
	err = bt_iso_big_sync(sync, &big_param, &big);
	if (err) {
		FAIL("Could not create BIG sync: %d\n", err);
		return;
	}
	printk("success.\n");

	printk("Wait for ISO connected callback...");
	while (!is_iso_connected) {
		k_sleep(K_MSEC(100));
	}

	printk("ISO terminate BIG...");
	is_iso_disconnected = 0U;
	err = bt_iso_big_terminate(big);
	if (err) {
		FAIL("Could not terminate BIG sync: %d\n", err);
		return;
	}
	printk("success.\n");

	printk("Waiting for ISO disconnected callback...\n");
	while (!is_iso_disconnected) {
		k_sleep(K_MSEC(100));
	}
	printk("disconnected.\n");

	if (is_iso_disconnected != BT_HCI_ERR_LOCALHOST_TERM_CONN) {
		FAIL("Local Host Terminate Failed.\n");
	}

	printk("ISO BIG create sync (test remote disconnect)...");
	is_iso_connected = false;
	is_iso_disconnected = 0U;
	memset(expected_seq_num, 0U, sizeof(expected_seq_num));
	err = bt_iso_big_sync(sync, &big_param, &big);
	if (err) {
		FAIL("Could not create BIG sync: %d\n", err);
		return;
	}
	printk("success.\n");

	printk("Wait for ISO connected callback...");
	while (!is_iso_connected) {
		k_sleep(K_MSEC(100));
	}
	printk("connected.\n");

	printk("Waiting for ISO disconnected callback...\n");
	while (!is_iso_disconnected) {
		k_sleep(K_MSEC(100));
	}
	printk("disconnected.\n");

	if (is_iso_disconnected != BT_HCI_ERR_REMOTE_USER_TERM_CONN) {
		FAIL("Remote Host Terminate Failed.\n");
	}

	printk("Periodic sync receive enable...\n");
	err = bt_le_per_adv_sync_recv_enable(sync);
	if (err) {
		printk("failed (err %d)\n", err);
		return;
	}
	printk("receive enabled.\n");

	uint8_t check_countdown = 3;

	printk("Waiting for remote BIG terminate by checking for missing "
	       "%u BIG Info report...\n", check_countdown);
	do {
		is_sync_recv = false;
		is_big_info = false;
		while (!is_sync_recv) {
			k_sleep(K_MSEC(100));
		}

		k_sleep(K_MSEC(100));

		if (!is_big_info) {
			if (!--check_countdown) {
				break;
			}
		}
	} while (1);
	printk("success.\n");

	printk("Deleting Periodic Advertising Sync...");
	deleting_pa_sync = true;
	err = bt_le_per_adv_sync_delete(sync);
	if (err) {
		FAIL("Failed to delete periodic advertising sync (err %d)\n",
		     err);
		return;
	}
	printk("success.\n");

	for (int chan = 0; chan < bis_count; chan++) {
		if (expected_seq_num[chan] < SEQ_NUM_MAX) {
			FAIL("ISO Data reception incomplete %u (%u).\n",
			     expected_seq_num[chan], SEQ_NUM_MAX);
			return;
		}
	}
#endif /* !CONFIG_TEST_LL_INTERFACE */

	PASS("ISO recv test Passed\n");
}

#if !defined(CONFIG_TEST_LL_INTERFACE)
#define RESYNC_COUNT           10U
#define RESYNC_DURATION_MS     500U
#define RESYNC_SDU_INTERVAL_MS 10U
#define RESYNC_RELEASE_WAIT_MS 1000U

static uint32_t volatile resync_valid_sdu_count;
static int64_t volatile resync_connected_ms;
static int64_t volatile resync_disconnected_ms;

static void iso_resync_connected(struct bt_iso_chan *chan)
{
	resync_connected_ms = k_uptime_get();
	iso_connected(chan);
}

static void iso_resync_disconnected(struct bt_iso_chan *chan, uint8_t reason)
{
	resync_disconnected_ms = k_uptime_get();
	iso_disconnected(chan, reason);
}

static void iso_resync_recv(struct bt_iso_chan *chan, const struct bt_iso_recv_info *info,
			    struct net_buf *buf)
{
	if ((info->flags & BT_ISO_FLAGS_VALID) != 0U) {
		resync_valid_sdu_count++;
	}
}

static uint8_t iso_rx_free_count(void)
{
	uint8_t count = 0U;

	if (IS_ENABLED(CONFIG_BT_CTLR_SYNC_ISO)) {
		while (ull_iso_pdu_rx_alloc_peek(count + 1U) != NULL) {
			count++;
		}
	}

	return count;
}

static struct bt_iso_chan_ops iso_resync_ops = {
	.connected = iso_resync_connected,
	.disconnected = iso_resync_disconnected,
	.recv = iso_resync_recv,
};

static void test_iso_resync_main(void)
{
	struct bt_le_ext_adv *adv;
	struct bt_iso_big *big;
	int err;

	printk("\n*ISO broadcast for re-sync test*\n");

	err = bt_enable(NULL);
	if (err != 0) {
		FAIL("Could not init BT: %d\n", err);
		return;
	}

	setup_ext_adv(&adv);

	create_big(adv, &big);

	k_work_init_delayable(&iso_send_work, iso_send);
	err = k_work_schedule(&iso_send_work, K_NO_WAIT);
	if (err < 0) {
		FAIL("Could not schedule ISO send: %d\n", err);
		return;
	}

	PASS("ISO broadcast for re-sync test Passed\n");
}

static void test_iso_recv_resync_main(void)
{
	struct bt_le_scan_param scan_param = {
		.type = BT_LE_SCAN_TYPE_ACTIVE,
		.options = BT_LE_SCAN_OPT_NONE,
		.interval = 0x0004,
		.window = 0x0004,
	};
	struct bt_le_per_adv_sync_param sync_create_param;
	struct bt_iso_big_sync_param big_param = {0};
	struct bt_le_per_adv_sync *sync = NULL;
	struct bt_iso_big *big;
	int err;

	printk("\n*ISO receive re-sync test*\n");

	err = bt_enable(NULL);
	if (err != 0) {
		FAIL("Could not init BT: %d\n", err);
		return;
	}

	err = bt_le_scan_cb_register(&scan_callbacks);
	if (err != 0) {
		FAIL("Could not register scan callbacks: %d\n", err);
		return;
	}

	err = bt_le_per_adv_sync_cb_register(&sync_cb);
	if (err != 0) {
		FAIL("Could not register PA sync callbacks: %d\n", err);
		return;
	}

	is_periodic = false;
	err = bt_le_scan_start(&scan_param, NULL);
	if (err != 0) {
		FAIL("Could not start scan: %d\n", err);
		return;
	}

	while (!is_periodic) {
		k_sleep(K_MSEC(100));
	}

	is_sync = false;
	bt_addr_le_copy(&sync_create_param.addr, &per_addr);
	sync_create_param.options = BT_LE_PER_ADV_SYNC_OPT_REPORTING_INITIALLY_DISABLED;
	sync_create_param.sid = per_sid;
	sync_create_param.skip = 0;
	sync_create_param.timeout = 0xa;
	err = bt_le_per_adv_sync_create(&sync_create_param, &sync);
	if (err != 0) {
		FAIL("Could not create sync: %d\n", err);
		return;
	}

	while (!is_sync) {
		k_sleep(K_MSEC(100));
	}

	err = bt_le_scan_stop();
	if (err != 0) {
		FAIL("Could not stop scan: %d\n", err);
		return;
	}

	is_big_info = false;
	while (!is_big_info) {
		k_sleep(K_MSEC(100));
	}

	bis_iso_chan.ops = &iso_resync_ops;
	bis_iso_qos.tx = NULL;
	bis_iso_qos.rx = &iso_rx_qos;
	big_param.bis_channels = bis_channels;
	big_param.num_bis = BIS_ISO_CHAN_COUNT;
	big_param.bis_bitfield = BT_ISO_BIS_INDEX_BIT(1); /* BIS 1 selected */
	big_param.mse = 1;
	big_param.sync_timeout = 100; /* 1000 ms */
	big_param.encryption = false;

	const uint8_t iso_rx_free = iso_rx_free_count();

	for (uint8_t i = 0U; i < RESYNC_COUNT; i++) {
		uint32_t expected;
		uint32_t wait_ms;

		is_iso_connected = false;
		is_iso_disconnected = 0U;
		resync_valid_sdu_count = 0U;
		err = bt_iso_big_sync(sync, &big_param, &big);
		if (err != 0) {
			FAIL("Could not create BIG sync: %d\n", err);
			return;
		}

		while (!is_iso_connected) {
			k_sleep(K_MSEC(100));
		}

		k_sleep(K_MSEC(RESYNC_DURATION_MS));

		err = bt_iso_big_terminate(big);
		if (err != 0) {
			FAIL("Could not terminate BIG sync: %d\n", err);
			return;
		}

		while (is_iso_disconnected == 0U) {
			k_sleep(K_MSEC(100));
		}

		if (is_iso_disconnected != BT_HCI_ERR_LOCALHOST_TERM_CONN) {
			FAIL("Unexpected BIG sync termination reason 0x%02x\n",
			     is_iso_disconnected);
			return;
		}

		wait_ms = 0U;
		while ((iso_rx_free_count() != iso_rx_free) && (wait_ms < RESYNC_RELEASE_WAIT_MS)) {
			k_sleep(K_MSEC(10));
			wait_ms += 10U;
		}

		if (iso_rx_free_count() != iso_rx_free) {
			FAIL("BIG sync %u: %u of %u ISO Rx buffers free\n", i + 1U,
			     iso_rx_free_count(), iso_rx_free);
			return;
		}

		expected = (resync_disconnected_ms - resync_connected_ms) / RESYNC_SDU_INTERVAL_MS;

		printk("BIG sync %u: received %u of %u SDUs\n", i + 1U, resync_valid_sdu_count,
		       expected);
		if (resync_valid_sdu_count < (expected - (expected / 10U))) {
			FAIL("BIG sync %u: received %u of %u SDUs\n", i + 1U,
			     resync_valid_sdu_count, expected);
			return;
		}
	}

	deleting_pa_sync = true;
	err = bt_le_per_adv_sync_delete(sync);
	if (err != 0) {
		FAIL("Failed to delete periodic advertising sync (err %d)\n", err);
		return;
	}

	PASS("ISO re-sync test Passed\n");
}

/* Number of BIG create, send and terminate cycles of the reset test, the
 * first cycle sending one SDU and each next cycle one more. An HCI Reset
 * follows every even cycle and no odd one, so that BIGs are created both
 * after an HCI Reset and after an LE Terminate BIG alone.
 */
#define RESET_CYCLES          8U
#define RESET_SENT_TIMEOUT_MS 1000U

/* Event mask after HCI Reset (Core Spec v6.0, Vol 4, Part E, 7.3.1) */
#define RESET_EVT_MASK_DEFAULT 0x00001FFFFFFFFFFFULL

static uint32_t volatile reset_sent_count;

static void iso_reset_sent(struct bt_iso_chan *chan)
{
	ARG_UNUSED(chan);

	reset_sent_count++;
}

static struct bt_iso_chan_ops iso_reset_ops = {
	.connected = iso_connected,
	.disconnected = iso_disconnected,
	.sent = iso_reset_sent,
};

static int reset_send_sdus(uint32_t count)
{
	static uint8_t iso_data[sizeof(seq_num)];
	int64_t deadline;

	reset_sent_count = 0U;

	for (uint32_t i = 0U; i < count; i++) {
		struct net_buf *buf;
		int err;

		buf = net_buf_alloc(&tx_pool, K_MSEC(RESET_SENT_TIMEOUT_MS));
		if (buf == NULL) {
			FAIL("SDU %u of %u: no buffer, %u SDUs sent\n", i + 1U, count,
			     reset_sent_count);
			return -ENOBUFS;
		}

		net_buf_reserve(buf, BT_ISO_CHAN_SEND_RESERVE);
		sys_put_le16(seq_num, iso_data);
		net_buf_add_mem(buf, iso_data, sizeof(iso_data));

		err = bt_iso_chan_send(&bis_iso_chan, buf, seq_num++);
		if (err < 0) {
			net_buf_unref(buf);
			FAIL("SDU %u of %u: send failed (%d)\n", i + 1U, count, err);
			return err;
		}
	}

	deadline = k_uptime_get() + RESET_SENT_TIMEOUT_MS;
	while ((reset_sent_count < count) && (k_uptime_get() < deadline)) {
		k_sleep(K_MSEC(10));
	}

	if (reset_sent_count != count) {
		FAIL("%u of %u SDUs reported sent\n", reset_sent_count, count);
		return -ETIMEDOUT;
	}

	return 0;
}

static int reset_set_event_mask(uint16_t opcode, uint64_t mask)
{
	struct net_buf *buf;

	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (buf == NULL) {
		return -ENOBUFS;
	}

	/* Both event mask commands take one 8-octet mask */
	sys_put_le64(mask, net_buf_add(buf, sizeof(mask)));

	return bt_hci_cmd_send_sync(opcode, buf, NULL);
}

/* Reset the Controller with an HCI Reset command only, as a Host other than
 * this one may do, without the Controller being closed and opened again.
 */
static int reset_controller(void)
{
	int err;

	err = bt_hci_cmd_send_sync(BT_HCI_OP_RESET, NULL, NULL);
	if (err != 0) {
		return err;
	}

	/* HCI Reset restores the default event masks: enable the LE Meta
	 * event and the LE events again.
	 */
	err = reset_set_event_mask(BT_HCI_OP_SET_EVENT_MASK,
				   RESET_EVT_MASK_DEFAULT | BT_EVT_MASK_LE_META_EVENT);
	if (err != 0) {
		return err;
	}

	return reset_set_event_mask(BT_HCI_OP_LE_SET_EVENT_MASK, UINT64_MAX);
}

static void test_iso_reset_main(void)
{
	int err;

	printk("\n*ISO broadcast across HCI Reset test*\n");

	bis_iso_chan.ops = &iso_reset_ops;

	err = bt_enable(NULL);
	if (err != 0) {
		FAIL("Could not init BT: %d\n", err);
		return;
	}

	for (uint32_t cycle = 0U; cycle < RESET_CYCLES; cycle++) {
		struct bt_le_ext_adv *adv;
		struct bt_iso_big *big;

		setup_ext_adv(&adv);

		is_iso_connected = false;
		create_big(adv, &big);

		err = reset_send_sdus(cycle + 1U);
		if (err != 0) {
			return;
		}
		printk("Cycle %u: %u SDUs reported sent\n", cycle, cycle + 1U);

		is_iso_disconnected = 0U;
		terminate_big(big);

		teardown_ext_adv(adv);

		/* A BIG created after an HCI Reset must not start its stream Tx
		 * queue on a link that the reset returned to the link pool, and
		 * one created after LE Terminate BIG alone must not start it on
		 * a link that the queue released to the pool.
		 */
		if ((cycle % 2U) != 0U) {
			continue;
		}

		err = reset_controller();
		if (err != 0) {
			FAIL("Cycle %u: HCI Reset failed (%d)\n", cycle, err);
			return;
		}
		printk("Cycle %u: HCI Reset\n", cycle);
	}

	PASS("ISO broadcast across HCI Reset test Passed\n");
}
#endif /* !CONFIG_TEST_LL_INTERFACE */

#if defined(CONFIG_BT_CTLR_ISO_VENDOR_DATA_PATH)
static void test_iso_recv_vs_dp_main(void)
{
	struct bt_le_scan_param scan_param = {
		.type       = BT_LE_SCAN_TYPE_ACTIVE,
		.options    = BT_LE_SCAN_OPT_NONE,
		.interval   = 0x0004,
		.window     = 0x0004,
	};
	struct bt_le_per_adv_sync_param sync_create_param;
	struct bt_le_per_adv_sync *sync = NULL;
	int err;

	printk("Bluetooth initializing... ");
	err = bt_enable(NULL);
	if (err) {
		FAIL("Could not init BT: %d\n", err);
		return;
	}
	printk("success.\n");

	printk("Scan callbacks register... ");
	bt_le_scan_cb_register(&scan_callbacks);
	printk("success.\n");

	printk("Periodic Advertising callbacks register... ");
	bt_le_per_adv_sync_cb_register(&sync_cb);
	printk("success.\n");

	printk("Configure vendor data path... ");
	err = bt_configure_data_path(BT_HCI_DATAPATH_DIR_CTLR_TO_HOST,
				     BT_HCI_DATAPATH_ID_VS, 0U, NULL);
	if (err) {
		FAIL("Failed (err %d)\n", err);
		return;
	}

	printk("success.\n");
	printk("Start scanning... ");
	is_periodic = false;
	err = bt_le_scan_start(&scan_param, NULL);
	if (err) {
		FAIL("Could not start scan: %d\n", err);
		return;
	}
	printk("success.\n");

	while (!is_periodic) {
		k_sleep(K_MSEC(100));
	}
	printk("Periodic Advertising found (SID: %u)\n", per_sid);

	printk("Creating Periodic Advertising Sync... ");
	is_sync = false;

	bt_addr_le_copy(&sync_create_param.addr, &per_addr);
	sync_create_param.options =
		BT_LE_PER_ADV_SYNC_OPT_REPORTING_INITIALLY_DISABLED;
	sync_create_param.sid = per_sid;
	sync_create_param.skip = 0;
	sync_create_param.timeout = 0xa;

	err = bt_le_per_adv_sync_create(&sync_create_param, &sync);
	if (err) {
		FAIL("Could not create sync: %d\n", err);
		return;
	}
	printk("success.\n");

	/* TODO: Enable when advertiser is added */
	printk("Waiting for sync...\n");
	while (!is_sync) {
		k_sleep(K_MSEC(100));
	}
	printk("success.\n");

	printk("Stop scanning... ");
	err = bt_le_scan_stop();
	if (err) {
		FAIL("Could not stop scan: %d\n", err);
		return;
	}
	printk("success.\n");

	printk("Wait for BIG Info Advertising Report...\n");
	is_big_info = false;
	while (!is_big_info) {
		k_sleep(K_MSEC(100));
	}
	printk("success.\n");

	struct bt_iso_big_sync_param big_param = { 0, };
	struct bt_iso_big *big;

	printk("ISO BIG create sync... ");
	is_iso_connected = false;
	bis_iso_qos.tx = NULL;
	bis_iso_qos.rx = &iso_rx_qos;
	big_param.bis_channels = bis_channels;
	big_param.num_bis = BIS_ISO_CHAN_COUNT;
	big_param.bis_bitfield = BT_ISO_BIS_INDEX_BIT(1); /* BIS 1 selected */
	big_param.mse = 1;
	big_param.sync_timeout = 100; /* 1000 ms */
	big_param.encryption = false;
	memset(big_param.bcode, 0, sizeof(big_param.bcode));

	is_iso_connected = false;
	is_iso_disconnected = 0U;
	is_iso_vs_emitted = false;
	hci_path.pid = BT_HCI_DATAPATH_ID_VS;

	err = bt_iso_big_sync(sync, &big_param, &big);
	if (err) {
		FAIL("Could not create BIG sync: %d\n", err);
		return;
	}
	printk("success.\n");

	printk("Wait for ISO connected callback... ");
	while (!is_iso_connected) {
		k_sleep(K_MSEC(100));
	}

	/* Allow some SDUs to be received */
	k_sleep(K_MSEC(100));

	printk("ISO terminate BIG... ");
	is_iso_disconnected = 0U;
	err = bt_iso_big_terminate(big);
	if (err) {
		FAIL("Could not terminate BIG sync: %d\n", err);
		return;
	}
	printk("success.\n");

	printk("Waiting for ISO disconnected callback...\n");
	while (!is_iso_disconnected) {
		k_sleep(K_MSEC(100));
	}
	printk("disconnected.\n");

	if (is_iso_disconnected != BT_HCI_ERR_LOCALHOST_TERM_CONN) {
		FAIL("Local Host Terminate Failed.\n");
	}

	if (!is_iso_vs_emitted) {
		FAIL("Emitting of VS SDUs failed.\n");
	}

	printk("success.\n");

	printk("Deleting Periodic Advertising Sync... ");
	deleting_pa_sync = true;
	err = bt_le_per_adv_sync_delete(sync);
	if (err) {
		FAIL("Failed to delete periodic advertising sync (err %d)\n",
		     err);
		return;
	}
	printk("success.\n");

	PASS("ISO recv VS test Passed\n");
}
#endif /* CONFIG_BT_CTLR_ISO_VENDOR_DATA_PATH */

static void test_iso_init(void)
{
	bst_ticker_set_next_tick_absolute(60e6);
	bst_result = In_progress;
}

static void test_iso_tick(bs_time_t HW_device_time)
{
	if (bst_result != Passed) {
		FAIL("test failed (not passed after seconds)\n");
	}
}

#if !defined(CONFIG_TEST_LL_INTERFACE) && (CONFIG_BT_ISO_MAX_CHAN > 1)
static void test_iso_two_bis_init(void)
{
	bis_count = ARRAY_SIZE(bis_channels);

	test_iso_init();
}
#endif /* !CONFIG_TEST_LL_INTERFACE && CONFIG_BT_ISO_MAX_CHAN > 1 */

static const struct bst_test_instance test_def[] = {
	{
		.test_id = "broadcast",
		.test_descr = "ISO broadcast",
		.test_pre_init_f = test_iso_init,
		.test_tick_f = test_iso_tick,
		.test_main_f = test_iso_main
	},
	{
		.test_id = "receive",
		.test_descr = "ISO receive",
		.test_pre_init_f = test_iso_init,
		.test_tick_f = test_iso_tick,
		.test_main_f = test_iso_recv_main
	},
#if !defined(CONFIG_TEST_LL_INTERFACE) && (CONFIG_BT_ISO_MAX_CHAN > 1)
	{
		.test_id = "broadcast_two_bis",
		.test_descr = "ISO broadcast with two BISes",
		.test_pre_init_f = test_iso_two_bis_init,
		.test_tick_f = test_iso_tick,
		.test_main_f = test_iso_main
	},
	{
		.test_id = "receive_two_bis",
		.test_descr = "ISO receive of two BISes",
		.test_pre_init_f = test_iso_two_bis_init,
		.test_tick_f = test_iso_tick,
		.test_main_f = test_iso_recv_main
	},
#endif /* !CONFIG_TEST_LL_INTERFACE && CONFIG_BT_ISO_MAX_CHAN > 1 */
#if !defined(CONFIG_TEST_LL_INTERFACE)
	{
		.test_id = "broadcast_resync",
		.test_descr = "ISO broadcast for re-sync",
		.test_pre_init_f = test_iso_init,
		.test_tick_f = test_iso_tick,
		.test_main_f = test_iso_resync_main
	},
	{
		.test_id = "receive_resync",
		.test_descr = "ISO receive, terminate and re-sync BIG repeatedly",
		.test_pre_init_f = test_iso_init,
		.test_tick_f = test_iso_tick,
		.test_main_f = test_iso_recv_resync_main
	},
	{
		.test_id = "broadcast_reset",
		.test_descr = "ISO broadcast and terminate, with and without HCI Reset",
		.test_pre_init_f = test_iso_init,
		.test_tick_f = test_iso_tick,
		.test_main_f = test_iso_reset_main
	},
#endif /* !CONFIG_TEST_LL_INTERFACE */
#if defined(CONFIG_BT_CTLR_ISO_VENDOR_DATA_PATH)
	{
		.test_id = "receive_vs_dp",
		.test_descr = "ISO receive VS",
		.test_pre_init_f = test_iso_init,
		.test_tick_f = test_iso_tick,
		.test_main_f = test_iso_recv_vs_dp_main
	},
#endif /* CONFIG_BT_CTLR_ISO_VENDOR_DATA_PATH */
	BSTEST_END_MARKER
};

struct bst_test_list *test_iso_install(struct bst_test_list *tests)
{
	return bst_add_tests(tests, test_def);
}
