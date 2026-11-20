/*
 * Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stddef.h>
#include <stdint.h>

#include <zephyr/kernel.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/hci.h>

#include "util/util.h"
#include "util/memq.h"
#include "util/dbuf.h"

#include "hal/ccm.h"

#include "pdu_df.h"
#include "lll/pdu_vendor.h"
#include "pdu.h"

#include "lll.h"
#include "lll/lll_df_types.h"
#include "lll_conn.h"
#include "lll_conn_iso.h"

#include "ull_tx_queue.h"

#include "isoal.h"
#include "ull_iso_types.h"
#include "ull_conn_iso_types.h"
#include "ull_conn_types.h"
#include "ull_conn_internal.h"

#include "bs_types.h"
#include "bs_tracing.h"
#include "bstests.h"

#include "babblekit/flags.h"
#include "babblekit/sync.h"
#include "babblekit/testcase.h"

/* Minimum connection interval supported by the Controller */
#define CONN_RATE_MIN_US       CONFIG_BT_CTLR_SCI_MIN_US

/* Nordic proprietary 4M PHY, bit 3 of the PHY fields */
#define TEST_PHY_4M            BIT(3)

/* Subrating requested by the peripheral, full rate after a data exchange */
#define CONN_RATE_SUBRATE      4U
#define CONN_RATE_CONT_NUM     1U

/* Supervision timeout, short so that missed connection events disconnect */
#define CONN_RATE_TIMEOUT_10MS 10U

/* Smallest frame space supported by the radio, selected by the responder */
#define FSU_RADIO_MIN_US       CONFIG_BT_CTLR_FRAME_SPACE_MIN_US

/* Window to count the connection events the Central is present for, with the
 * tolerance in percent of the expected count.
 */
#define EVENT_COUNT_WINDOW_MS  1000U
#define EVENT_COUNT_TOL_PCT    5U

#define WAIT_TIME_S            60U
#define POLL_TIME_MS           10U
#define POLL_TIMEOUT_MS        5000U

/* Write Commands sent back-to-back, so that the connection events have data in both
 * directions at the shortest connection interval.
 */
#define TRAFFIC_TIME_MS        1000U
#define TRAFFIC_PERIOD_MS      10U
#define TRAFFIC_BURST          4U
#define TRAFFIC_HANDLE         0x0001U

extern enum bst_result_t bst_result;
extern volatile uint32_t ll_test_conn_event_count[];
extern volatile uint32_t ll_test_conn_trx_count[];

/* PHYs stepped up through and then stepped down through, with the shortest connection interval
 * that fits a Tx-Rx exchange with the smallest frame space on each PHY.
 */
struct phy_step {
	uint8_t phy;
	const char *name;
	uint32_t interval_us;
};

static const struct phy_step phy_steps[] = {
	{ BT_GAP_LE_PHY_1M, "1M", CONFIG_TEST_CONN_RATE_1M_US },
	{ BT_GAP_LE_PHY_2M, "2M", CONFIG_TEST_CONN_RATE_2M_US },
#if defined(CONFIG_BT_CTLR_PHY_4M)
	{ TEST_PHY_4M, "4M", CONFIG_TEST_CONN_RATE_4M_US },
#endif /* CONFIG_BT_CTLR_PHY_4M */
};

#define PHY_STEP_FASTEST (&phy_steps[ARRAY_SIZE(phy_steps) - 1U])

static struct bt_conn *default_conn;
static uint32_t rate_interval_us;
static uint16_t rate_subrate_factor;

DEFINE_FLAG_STATIC(flag_connected);
DEFINE_FLAG_STATIC(flag_disconnected);
DEFINE_FLAG_STATIC(flag_phy_updated);
DEFINE_FLAG_STATIC(flag_frame_space_updated);
DEFINE_FLAG_STATIC(flag_rate_changed);

static void connected(struct bt_conn *conn, uint8_t err)
{
	if (err != 0U) {
		TEST_FAIL("Connection failed (err 0x%02x)", err);
		return;
	}

	if (default_conn == NULL) {
		default_conn = bt_conn_ref(conn);
	}

	TEST_PRINT("Connected");
	SET_FLAG(flag_connected);
}

static void disconnected(struct bt_conn *conn, uint8_t reason)
{
	TEST_PRINT("Disconnected (reason 0x%02x)", reason);

	if (default_conn == conn) {
		bt_conn_unref(default_conn);
		default_conn = NULL;
	}

	SET_FLAG(flag_disconnected);
}

static void le_phy_updated(struct bt_conn *conn, struct bt_conn_le_phy_info *param)
{
	/* Host reports the Nordic proprietary 4M PHY as 0x00 */
	TEST_PRINT("PHY updated: tx 0x%02x rx 0x%02x", param->tx_phy, param->rx_phy);

	SET_FLAG(flag_phy_updated);
}

static void frame_space_updated(struct bt_conn *conn,
				const struct bt_conn_le_frame_space_updated *params)
{
	if (params->status != BT_HCI_ERR_SUCCESS) {
		TEST_FAIL("Frame space update failed (status 0x%02x)", params->status);
		return;
	}

	TEST_PRINT("Frame space updated: %u us phys 0x%02x", params->frame_space,
		   params->phys);

	if (params->frame_space == FSU_RADIO_MIN_US) {
		SET_FLAG(flag_frame_space_updated);
	}
}

static void conn_rate_changed(struct bt_conn *conn, uint8_t status,
			      const struct bt_conn_le_conn_rate_changed *params)
{
	if (status != BT_HCI_ERR_SUCCESS) {
		TEST_FAIL("Connection rate change failed (status 0x%02x)", status);
		return;
	}

	TEST_PRINT("Connection rate changed: interval %u us factor %u latency %u cont %u "
		   "timeout %u", params->interval_us, params->subrate_factor,
		   params->peripheral_latency, params->continuation_number,
		   params->supervision_timeout_10ms);

	rate_interval_us = params->interval_us;
	rate_subrate_factor = params->subrate_factor;
	SET_FLAG(flag_rate_changed);
}

BT_CONN_CB_DEFINE(conn_callbacks) = {
	.connected = connected,
	.disconnected = disconnected,
	.le_phy_updated = le_phy_updated,
	.frame_space_updated = frame_space_updated,
	.conn_rate_changed = conn_rate_changed,
};

static uint16_t conn_handle_get(struct bt_conn *conn)
{
	uint16_t handle;
	int err;

	err = bt_hci_get_conn_handle(conn, &handle);
	if (err != 0) {
		TEST_FAIL("Failed to get connection handle (err %d)", err);
	}

	return handle;
}

static void min_conn_interval_check(void)
{
	uint16_t min_interval_us;
	int err;

	err = bt_conn_le_read_min_conn_interval(&min_interval_us);
	if (err != 0) {
		TEST_FAIL("Read minimum connection interval failed (err %d)", err);
		return;
	}

	if (min_interval_us != CONN_RATE_MIN_US) {
		TEST_FAIL("Minimum connection interval %u us, expected %u us", min_interval_us,
			  CONN_RATE_MIN_US);
		return;
	}

	TEST_PRINT("Minimum supported connection interval %u us", min_interval_us);
}

static void frame_space_update(struct bt_conn *conn)
{
	const struct bt_conn_le_frame_space_update_param param = {
		.phys = BT_HCI_LE_FRAME_SPACE_UPDATE_PHY_1M_MASK |
			BT_HCI_LE_FRAME_SPACE_UPDATE_PHY_2M_MASK,
		.spacing_types = BT_CONN_LE_FRAME_SPACE_TYPES_MASK_ACL_IFS,
		.frame_space_min = 0U,
		.frame_space_max = BT_CONN_LE_FRAME_SPACE_MAX,
	};
	int err;

	err = bt_conn_le_frame_space_update(conn, &param);
	if (err != 0) {
		TEST_FAIL("Frame space update failed (err %d)", err);
	}
}

static void conn_rate_request(struct bt_conn *conn, uint32_t interval_us,
			      uint16_t subrate_factor, uint16_t continuation_number)
{
	const uint16_t interval_125us = interval_us / BT_HCI_LE_SCI_INTERVAL_UNIT_US;
	const struct bt_conn_le_conn_rate_param param = {
		.interval_min_125us = interval_125us,
		.interval_max_125us = interval_125us,
		.subrate_min = subrate_factor,
		.subrate_max = subrate_factor,
		.max_latency = 0U,
		.continuation_number = continuation_number,
		.supervision_timeout_10ms = CONN_RATE_TIMEOUT_10MS,
		.min_ce_len_125us = BT_HCI_LE_SCI_CE_LEN_MIN_125US,
		.max_ce_len_125us = interval_125us,
	};
	int err;

	err = bt_conn_le_conn_rate_request(conn, &param);
	if (err != 0) {
		TEST_FAIL("Connection rate request failed (err %d)", err);
		return;
	}

	TEST_PRINT("Connection rate request: interval %u us factor %u cont %u",
		   interval_us, subrate_factor, continuation_number);
}

static void conn_rate_wait(uint32_t interval_us, uint16_t subrate_factor)
{
	WAIT_FOR_FLAG(flag_rate_changed);
	UNSET_FLAG(flag_rate_changed);

	if ((rate_interval_us != interval_us) || (rate_subrate_factor != subrate_factor)) {
		TEST_FAIL("Connection rate interval %u us factor %u, expected %u us factor %u",
			  rate_interval_us, rate_subrate_factor, interval_us, subrate_factor);
	}
}

static struct ll_conn *test_ll_conn_get(struct bt_conn *conn)
{
	struct ll_conn *ll_conn;

	ll_conn = ll_connected_get(conn_handle_get(conn));
	if (ll_conn == NULL) {
		TEST_FAIL("Connection context not found");
	}

	return ll_conn;
}

/* PHY in use by the Controller, polled as the Host does not know the Nordic proprietary 4M PHY.
 * The LE Set PHY command is sent directly, as bt_conn_le_phy_update() rejects other than the
 * LE 1M, LE 2M and LE Coded PHYs.
 */
static void phy_update(struct bt_conn *conn, const struct phy_step *step)
{
	struct bt_hci_cp_le_set_phy *cp;
	struct ll_conn *ll_conn;
	struct net_buf *buf;
	int err;

	ll_conn = test_ll_conn_get(conn);
	if (ll_conn == NULL) {
		return;
	}

	UNSET_FLAG(flag_phy_updated);

	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (buf == NULL) {
		TEST_FAIL("Failed to allocate HCI command");
		return;
	}

	cp = net_buf_add(buf, sizeof(*cp));
	cp->handle = sys_cpu_to_le16(conn_handle_get(conn));
	cp->all_phys = 0U;
	cp->tx_phys = step->phy;
	cp->rx_phys = step->phy;
	cp->phy_opts = sys_cpu_to_le16(BT_HCI_LE_PHY_CODED_ANY);

	err = bt_hci_cmd_send_sync(BT_HCI_OP_LE_SET_PHY, buf, NULL);
	if (err != 0) {
		TEST_FAIL("PHY update to %s failed (err %d)", step->name, err);
		return;
	}

	WAIT_FOR_FLAG(flag_phy_updated);

	if ((ll_conn->lll.phy_tx != step->phy) || (ll_conn->lll.phy_rx != step->phy)) {
		TEST_FAIL("PHY tx 0x%02x rx 0x%02x, expected %s", ll_conn->lll.phy_tx,
			  ll_conn->lll.phy_rx, step->name);
		return;
	}

	TEST_PRINT("PHY %s in use", step->name);
}

/* Connection interval in use by the Controller, polled as the Host is notified ahead of the
 * Controller using it on the Peripheral, at the instant.
 */
static void conn_interval_wait(struct bt_conn *conn, uint32_t interval_us)
{
	struct ll_conn *ll_conn;
	uint32_t elapsed_ms;

	ll_conn = test_ll_conn_get(conn);
	if (ll_conn == NULL) {
		return;
	}

	elapsed_ms = 0U;
	while (lll_conn_interval_us(&ll_conn->lll) != interval_us) {
		if (elapsed_ms >= POLL_TIMEOUT_MS) {
			TEST_FAIL("Connection interval %u us, expected %u us",
				  lll_conn_interval_us(&ll_conn->lll), interval_us);
			return;
		}

		k_sleep(K_MSEC(POLL_TIME_MS));
		elapsed_ms += POLL_TIME_MS;
	}

	TEST_PRINT("Connection interval %u us in use", interval_us);
}

/* Connection events the Central is present for, and those with a packet exchanged with the
 * Peripheral.
 */
static void event_count_get(uint16_t handle, uint32_t *events, uint32_t *exchanges)
{
	*events = ll_test_conn_event_count[handle];
	*exchanges = ll_test_conn_trx_count[handle];
}

/* Idle connection, the Central and the Peripheral exchange empty PDUs in every (subrated)
 * connection event at the expected periodicity.
 */
static void event_count_idle_check(struct bt_conn *conn, const struct phy_step *step,
				   uint16_t subrate_factor)
{
	const uint32_t period_us = step->interval_us * subrate_factor;
	uint32_t exchanges_start;
	uint32_t events_start;
	uint32_t exchanges;
	uint32_t expected;
	uint32_t events;
	uint16_t handle;
	uint32_t tol;

	handle = conn_handle_get(conn);
	expected = (EVENT_COUNT_WINDOW_MS * USEC_PER_MSEC) / period_us;
	tol = (expected * EVENT_COUNT_TOL_PCT) / 100U;

	event_count_get(handle, &events_start, &exchanges_start);
	k_sleep(K_MSEC(EVENT_COUNT_WINDOW_MS));
	event_count_get(handle, &events, &exchanges);
	events -= events_start;
	exchanges -= exchanges_start;

	if ((events + tol < expected) || (events > expected + tol) ||
	    (exchanges + tol < expected) || (exchanges > events)) {
		TEST_FAIL("PHY %s interval %u us factor %u idle: connection events %u exchanges "
			  "%u in %u ms, expected %u", step->name, step->interval_us,
			  subrate_factor, events, exchanges, EVENT_COUNT_WINDOW_MS, expected);
		return;
	}

	TEST_PRINT("PHY %s interval %u us factor %u idle: connection events %u exchanges %u in "
		   "%u ms", step->name, step->interval_us, subrate_factor, events, exchanges,
		   EVENT_COUNT_WINDOW_MS);
}

static void traffic(struct bt_conn *conn)
{
	static const uint8_t data[20];

	for (uint32_t elapsed_ms = 0U; elapsed_ms < TRAFFIC_TIME_MS;
	     elapsed_ms += TRAFFIC_PERIOD_MS) {
		for (uint8_t i = 0U; i < TRAFFIC_BURST; i++) {
			int err;

			/* Peer ignores a Write Command to a non-writable attribute */
			err = bt_gatt_write_without_response(conn, TRAFFIC_HANDLE, data,
							     sizeof(data), false);
			if (err != 0) {
				TEST_FAIL("Write Command failed (err %d)", err);
				return;
			}
		}

		k_sleep(K_MSEC(TRAFFIC_PERIOD_MS));
	}

	if (default_conn == NULL) {
		TEST_FAIL("Disconnected while sending data");
	}
}

/* Connection with data, a connection event with non-empty PDUs extends into the following
 * connection intervals, hence fewer connection events than when idle. When subrated, the
 * continuation number has the Central present in the connection events following a
 * subrated event with data, up to every connection event.
 */
static void event_count_traffic_check(struct bt_conn *conn, const struct phy_step *step,
				      uint16_t subrate_factor)
{
	const uint32_t period_us = step->interval_us;
	uint32_t exchanges_start;
	uint32_t events_start;
	uint32_t exchanges;
	uint32_t expected;
	uint32_t events;
	uint16_t handle;
	uint32_t tol;

	handle = conn_handle_get(conn);
	expected = (TRAFFIC_TIME_MS * USEC_PER_MSEC) / period_us;
	tol = (expected * EVENT_COUNT_TOL_PCT) / 100U;

	event_count_get(handle, &events_start, &exchanges_start);
	traffic(conn);
	event_count_get(handle, &events, &exchanges);
	events -= events_start;
	exchanges -= exchanges_start;

	if ((exchanges == 0U) || (exchanges > events) || (events > expected + tol)) {
		TEST_FAIL("PHY %s interval %u us factor %u traffic: connection events %u "
			  "exchanges %u in %u ms, expected up to %u", step->name,
			  step->interval_us, subrate_factor, events, exchanges, TRAFFIC_TIME_MS,
			  expected);
		return;
	}

	TEST_PRINT("PHY %s interval %u us factor %u traffic: connection events %u exchanges %u "
		   "in %u ms", step->name, step->interval_us, subrate_factor, events, exchanges,
		   TRAFFIC_TIME_MS);
}

static void device_found(const bt_addr_le_t *addr, int8_t rssi, uint8_t type,
			 struct net_buf_simple *ad)
{
	int err;

	if (type != BT_GAP_ADV_TYPE_ADV_IND) {
		return;
	}

	err = bt_le_scan_stop();
	if (err != 0) {
		TEST_FAIL("Stop LE scan failed (err %d)", err);
		return;
	}

	err = bt_conn_le_create(addr, BT_CONN_LE_CREATE_CONN, BT_LE_CONN_PARAM_DEFAULT,
				&default_conn);
	if (err != 0) {
		TEST_FAIL("Create connection failed (err %d)", err);
	}
}

/* Connection events counted while idle and while sending data */
static void event_count_measure(struct bt_conn *conn, const struct phy_step *step,
				uint16_t subrate_factor)
{
	event_count_idle_check(conn, step, subrate_factor);
	event_count_traffic_check(conn, step, subrate_factor);
}

/* Central initiated, shortest connection interval of the PHY at full rate */
static void conn_rate_step(struct bt_conn *conn, const struct phy_step *step)
{
	conn_rate_request(conn, step->interval_us, 1U, 0U);
	conn_rate_wait(step->interval_us, 1U);
	conn_interval_wait(conn, step->interval_us);
}

/* Central: requests the smallest frame space, then steps up through the PHYs, updating to the
 * shortest connection interval of each PHY after the PHY update. Accepts the peripheral
 * requested subrating at the shortest connection interval of the fastest PHY, then steps down
 * through the PHYs, updating to the shortest connection interval of the slower PHY before the
 * PHY update. Connection events per second are measured at each PHY.
 */
static void test_central_main(void)
{
	int err;

	TEST_START("central");

	err = bk_sync_init();
	if (err != 0) {
		TEST_FAIL("Backchannel init failed (err %d)", err);
		return;
	}

	err = bt_enable(NULL);
	if (err != 0) {
		TEST_FAIL("Bluetooth init failed (err %d)", err);
		return;
	}

	min_conn_interval_check();

	err = bt_le_scan_start(BT_LE_SCAN_PASSIVE, device_found);
	if (err != 0) {
		TEST_FAIL("Scanning failed to start (err %d)", err);
		return;
	}

	WAIT_FOR_FLAG(flag_connected);

	frame_space_update(default_conn);
	WAIT_FOR_FLAG(flag_frame_space_updated);

	/* Step up, PHY update before the connection interval update */
	for (size_t i = 0U; i < ARRAY_SIZE(phy_steps); i++) {
		if (i != 0U) {
			phy_update(default_conn, &phy_steps[i]);
		}

		conn_rate_step(default_conn, &phy_steps[i]);
		event_count_measure(default_conn, &phy_steps[i], 1U);
	}

	bk_sync_send();

	/* Peripheral initiated, shortest connection interval of the fastest PHY with subrating */
	conn_rate_wait(PHY_STEP_FASTEST->interval_us, CONN_RATE_SUBRATE);
	conn_interval_wait(default_conn, PHY_STEP_FASTEST->interval_us);
	event_count_measure(default_conn, PHY_STEP_FASTEST, CONN_RATE_SUBRATE);

	/* Step down, connection interval update before the PHY update */
	for (size_t i = ARRAY_SIZE(phy_steps) - 1U; i > 0U; i--) {
		conn_rate_step(default_conn, &phy_steps[i - 1U]);
		phy_update(default_conn, &phy_steps[i - 1U]);
		event_count_measure(default_conn, &phy_steps[i - 1U], 1U);
	}

	err = bt_conn_disconnect(default_conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
	if (err != 0) {
		TEST_FAIL("Disconnect failed (err %d)", err);
		return;
	}

	WAIT_FOR_FLAG(flag_disconnected);

	TEST_PASS("central");
}

/* Peripheral: responds to the central requests, then requests subrating at the shortest
 * connection interval of the fastest PHY, a low latency peripheral idle at a lower duty cycle.
 */
static void test_peripheral_main(void)
{
	int err;

	TEST_START("peripheral");

	err = bk_sync_init();
	if (err != 0) {
		TEST_FAIL("Backchannel init failed (err %d)", err);
		return;
	}

	err = bt_enable(NULL);
	if (err != 0) {
		TEST_FAIL("Bluetooth init failed (err %d)", err);
		return;
	}

	min_conn_interval_check();

	err = bt_le_adv_start(BT_LE_ADV_CONN_FAST_1, NULL, 0U, NULL, 0U);
	if (err != 0) {
		TEST_FAIL("Advertising failed to start (err %d)", err);
		return;
	}

	WAIT_FOR_FLAG(flag_connected);
	WAIT_FOR_FLAG(flag_frame_space_updated);

	bk_sync_wait();

	/* Central initiated connection rate changes are complete */
	UNSET_FLAG(flag_rate_changed);

	conn_rate_request(default_conn, PHY_STEP_FASTEST->interval_us, CONN_RATE_SUBRATE,
			  CONN_RATE_CONT_NUM);
	conn_rate_wait(PHY_STEP_FASTEST->interval_us, CONN_RATE_SUBRATE);
	conn_interval_wait(default_conn, PHY_STEP_FASTEST->interval_us);

	WAIT_FOR_FLAG(flag_disconnected);

	TEST_PASS("peripheral");
}

static void test_init(void)
{
	bst_ticker_set_next_tick_absolute(WAIT_TIME_S * USEC_PER_SEC);
	bst_result = In_progress;
}

static void test_tick(bs_time_t HW_device_time)
{
	if (bst_result != Passed) {
		TEST_FAIL("Test not passed after %u seconds", WAIT_TIME_S);
	}
}

static const struct bst_test_instance test_def[] = {
	{
		.test_id = "central",
		.test_descr = "Central steps up and down through the PHYs at the shortest "
			      "connection interval of each PHY",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = test_central_main,
	},
	{
		.test_id = "peripheral",
		.test_descr = "Peripheral initiates Connection Rate Update with subrating",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = test_peripheral_main,
	},
	BSTEST_END_MARKER,
};

static struct bst_test_list *test_conn_rate_install(struct bst_test_list *tests)
{
	return bst_add_tests(tests, test_def);
}

bst_test_install_t test_installers[] = {
	test_conn_rate_install,
	NULL,
};

int main(void)
{
	bst_main();

	return 0;
}
