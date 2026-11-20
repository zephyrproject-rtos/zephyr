/*
 * Copyright (c) 2026 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/types.h>
#include <zephyr/ztest.h>

#define ULL_LLCP_UNITTEST

#include <zephyr/bluetooth/hci.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/slist.h>
#include <zephyr/sys/util.h>
#include "hal/ccm.h"

#include "util/util.h"
#include "util/mem.h"
#include "util/memq.h"
#include "util/dbuf.h"

#include "pdu_df.h"
#include "lll/pdu_vendor.h"
#include "pdu.h"
#include "ll.h"
#include "ll_feat.h"
#include "ll_settings.h"

#include "lll.h"
#include "lll/lll_df_types.h"
#include "lll_conn.h"
#include "lll_conn_iso.h"

#include "ull_tx_queue.h"

#include "isoal.h"
#include "ull_iso_types.h"
#include "ull_conn_iso_types.h"
#include "ull_conn_types.h"
#include "ull_llcp.h"
#include "ull_conn_internal.h"
#include "ull_llcp_internal.h"

#include "helper_pdu.h"
#include "helper_util.h"

/* Connection defaults, 7.5 ms in 1.25 ms units */
#define INTERVAL            6U
#define SUPERVISION_TIMEOUT 100U

/* Requested shorter connection interval range, in 125 us units */
#define SCI_INTERVAL_MIN 4U /* 500 us */
#define SCI_INTERVAL_MAX 8U /* 1 ms */
#define SCI_TIMEOUT      100U

/* LL Feature bit number of Shorter Connection Intervals (Host Support) */
#define FEAT_BIT_SCI_HOST_SUPP 73U

static struct ll_conn conn;

static void conn_rate_setup(void *data)
{
	struct lll_conn *lll = &conn.lll;

	test_setup(&conn);

	lll->interval = INTERVAL;
	lll->interval_sci = 0U;
	lll->latency = 0U;
	lll->event_counter = 0U;
	conn.supervision_timeout = SUPERVISION_TIMEOUT;

	conn.subrate.factor = 0U;
	conn.subrate.base_event = 0U;
	conn.subrate.continuation_number = 0U;
	conn.subrate.peripheral_latency = 0U;
	conn.subrate.cont_num_left = 0U;

	ll_set_host_feature(FEAT_BIT_SCI_HOST_SUPP, 1U);
}

static bool is_instant_reached(struct ll_conn *llconn, uint16_t instant)
{
	return ((event_counter(llconn) - instant) & 0xFFFF) <= 0x7FFF;
}

/* Run connection events up to and including the instant, no PDUs nor notifications are
 * expected before the instant.
 */
static void run_to_instant(uint16_t instant)
{
	while (!is_instant_reached(&conn, instant)) {
		event_prepare(&conn);
		lt_rx_q_is_empty(&conn);
		event_done(&conn);
		ut_rx_q_is_empty();
	}

	event_prepare(&conn);
	lt_rx_q_is_empty(&conn);
	event_done(&conn);
}

static void verify_sci_applied(uint16_t interval)
{
	zassert_true(lll_conn_interval_is_sci(&conn.lll), "Interval not in SCI units");
	zassert_equal(conn.lll.interval, interval, "interval %u", conn.lll.interval);
	zassert_equal(lll_conn_interval_us(&conn.lll), interval * CONN_SCI_INT_UNIT_US,
		      "interval us %u", lll_conn_interval_us(&conn.lll));
	zassert_equal(conn.subrate.factor, 1U, "factor %u", conn.subrate.factor);
}

static void verify_unchanged(void)
{
	zassert_false(lll_conn_interval_is_sci(&conn.lll), "Interval in SCI units");
	zassert_equal(conn.lll.interval, INTERVAL, "interval %u", conn.lll.interval);
}

static void verify_ctx_free(void)
{
	zassert_equal(llcp_ctx_buffers_free(), test_ctx_buffers_cnt(), "Free CTX buffers %d",
		      llcp_ctx_buffers_free());
}

/*
 * Central initiated Connection Rate Update procedure, the Central selects the shortest
 * interval, sends LL_CONNECTION_RATE_IND and applies the new parameters at the instant.
 *
 * +-----+                    +-------+                    +-----+
 * | UT  |                    | LL_C  |                    | LT  |
 * +-----+                    +-------+                    +-----+
 *    |                           |                           |
 *    | LE Connection Rate        |                           |
 *    | Request                   |                           |
 *    |-------------------------->|                           |
 *    |                           |                           |
 *    |                           | LL_CONNECTION_RATE_IND    |
 *    |                           |-------------------------->|
 *    |                           |                           |
 *    ~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~
 *    |                           |                           |
 *    |                           | Instant, 500 us interval  |
 *    |                           |                           |
 *    |        LE Connection Rate |                           |
 *    |                    Change |                           |
 *    |<--------------------------|                           |
 *    |                           |                           |
 */
ZTEST(conn_rate_central_loc, test_conn_rate_central_initiated)
{
	struct pdu_data_llctrl_conn_rate_ind ind = {
		.win_offset = 0U,
		.interval = SCI_INTERVAL_MIN,
		.subrate_factor = 1U,
		.latency = 0U,
		.continuation_number = 0U,
		.timeout = SCI_TIMEOUT,
	};
	struct node_rx_conn_rate_change exp_ntf = {
		.status = BT_HCI_ERR_SUCCESS,
		.interval = SCI_INTERVAL_MIN,
		.subrate_factor = 1U,
		.peripheral_latency = 0U,
		.continuation_number = 0U,
		.supervision_timeout = SCI_TIMEOUT,
	};
	struct node_rx_pdu *ntf;
	struct node_tx *tx;
	uint8_t err;

	test_set_role(&conn, BT_HCI_ROLE_CENTRAL);
	ull_cp_state_set(&conn, ULL_CP_CONNECTED);

	err = ull_cp_conn_rate_req(&conn, SCI_INTERVAL_MIN, SCI_INTERVAL_MAX, 1U, 1U, 0U, 0U,
				   SCI_TIMEOUT);
	zassert_equal(err, BT_HCI_ERR_SUCCESS, "err %u", err);

	event_prepare(&conn);
	ind.instant = event_counter(&conn) + 6U;
	lt_rx(LL_CONN_RATE_IND, &conn, &tx, &ind);
	lt_rx_q_is_empty(&conn);
	event_tx_ack(&conn, tx);
	event_done(&conn);
	ull_cp_release_tx(&conn, tx);

	/* Parameters are not applied on the acknowledgment */
	verify_unchanged();
	ut_rx_q_is_empty();

	run_to_instant(ind.instant);

	ut_rx_node(NODE_CONN_RATE_CHANGE, &ntf, &exp_ntf);
	ut_rx_q_is_empty();

	verify_sci_applied(SCI_INTERVAL_MIN);

	release_ntf(ntf);
	verify_ctx_free();
}

/*
 * Central initiated procedure requesting the minimum supported connection interval of
 * 375 us, used for the lowest latency.
 *
 * +-----+                    +-------+                    +-----+
 * | UT  |                    | LL_C  |                    | LT  |
 * +-----+                    +-------+                    +-----+
 *    |                           |                           |
 *    | LE Connection Rate        |                           |
 *    | Request                   |                           |
 *    |-------------------------->|                           |
 *    |                           |                           |
 *    |                           | LL_CONNECTION_RATE_IND    |
 *    |                           |-------------------------->|
 *    |                           |                           |
 *    ~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~
 *    |                           |                           |
 *    |                           | Instant, 375 us interval  |
 *    |                           |                           |
 *    |        LE Connection Rate |                           |
 *    |                    Change |                           |
 *    |<--------------------------|                           |
 *    |                           |                           |
 */
ZTEST(conn_rate_central_loc, test_conn_rate_central_min_interval)
{
	struct pdu_data_llctrl_conn_rate_ind ind = {
		.win_offset = 0U,
		.interval = 3U,
		.subrate_factor = 1U,
		.latency = 0U,
		.continuation_number = 0U,
		.timeout = SCI_TIMEOUT,
	};
	struct node_rx_conn_rate_change exp_ntf = {
		.status = BT_HCI_ERR_SUCCESS,
		.interval = 3U,
		.subrate_factor = 1U,
		.peripheral_latency = 0U,
		.continuation_number = 0U,
		.supervision_timeout = SCI_TIMEOUT,
	};
	struct node_rx_pdu *ntf;
	struct node_tx *tx;
	uint8_t err;

	test_set_role(&conn, BT_HCI_ROLE_CENTRAL);
	ull_cp_state_set(&conn, ULL_CP_CONNECTED);

	err = ull_cp_conn_rate_req(&conn, 3U, 3U, 1U, 1U, 0U, 0U, SCI_TIMEOUT);
	zassert_equal(err, BT_HCI_ERR_SUCCESS, "err %u", err);

	event_prepare(&conn);
	ind.instant = event_counter(&conn) + 6U;
	lt_rx(LL_CONN_RATE_IND, &conn, &tx, &ind);
	lt_rx_q_is_empty(&conn);
	event_tx_ack(&conn, tx);
	event_done(&conn);
	ull_cp_release_tx(&conn, tx);

	run_to_instant(ind.instant);

	ut_rx_node(NODE_CONN_RATE_CHANGE, &ntf, &exp_ntf);
	ut_rx_q_is_empty();

	/* 375 us connection interval */
	verify_sci_applied(3U);

	release_ntf(ntf);
	verify_ctx_free();
}

/*
 * Central initiated procedure, the Peripheral does not support Shorter Connection
 * Intervals and responds with LL_UNKNOWN_RSP before the instant; parameters are not
 * changed and subsequent requests are rejected locally.
 *
 * +-----+                    +-------+                    +-----+
 * | UT  |                    | LL_C  |                    | LT  |
 * +-----+                    +-------+                    +-----+
 *    |                           |                           |
 *    | LE Connection Rate        |                           |
 *    | Request                   |                           |
 *    |-------------------------->|                           |
 *    |                           |                           |
 *    |                           | LL_CONNECTION_RATE_IND    |
 *    |                           |-------------------------->|
 *    |                           |                           |
 *    |                           |            LL_UNKNOWN_RSP |
 *    |                           |<--------------------------|
 *    |                           |                           |
 *    |        LE Connection Rate |                           |
 *    |                    Change |                           |
 *    |<--------------------------|                           |
 *    |                           |                           |
 */
ZTEST(conn_rate_central_loc, test_conn_rate_central_unknown_rsp)
{
	struct pdu_data_llctrl_conn_rate_ind ind = {
		.win_offset = 0U,
		.interval = SCI_INTERVAL_MIN,
		.subrate_factor = 1U,
		.latency = 0U,
		.continuation_number = 0U,
		.timeout = SCI_TIMEOUT,
	};
	struct pdu_data_llctrl_unknown_rsp unknown = {
		.type = PDU_DATA_LLCTRL_TYPE_CONN_RATE_IND,
	};
	struct node_rx_conn_rate_change exp_ntf = {
		.status = BT_HCI_ERR_UNSUPP_REMOTE_FEATURE,
		.interval = INTERVAL * CONN_INT_UNIT_US / CONN_SCI_INT_UNIT_US,
		.subrate_factor = 1U,
		.peripheral_latency = 0U,
		.continuation_number = 0U,
		.supervision_timeout = SUPERVISION_TIMEOUT,
	};
	struct node_rx_pdu *ntf;
	struct node_tx *tx;
	uint8_t err;

	test_set_role(&conn, BT_HCI_ROLE_CENTRAL);
	ull_cp_state_set(&conn, ULL_CP_CONNECTED);

	err = ull_cp_conn_rate_req(&conn, SCI_INTERVAL_MIN, SCI_INTERVAL_MAX, 1U, 1U, 0U, 0U,
				   SCI_TIMEOUT);
	zassert_equal(err, BT_HCI_ERR_SUCCESS, "err %u", err);

	event_prepare(&conn);
	ind.instant = event_counter(&conn) + 6U;
	lt_rx(LL_CONN_RATE_IND, &conn, &tx, &ind);
	lt_rx_q_is_empty(&conn);
	event_tx_ack(&conn, tx);
	event_done(&conn);
	ull_cp_release_tx(&conn, tx);

	event_prepare(&conn);
	lt_tx(LL_UNKNOWN_RSP, &conn, &unknown);
	event_done(&conn);

	ut_rx_node(NODE_CONN_RATE_CHANGE, &ntf, &exp_ntf);
	ut_rx_q_is_empty();

	verify_unchanged();

	release_ntf(ntf);
	verify_ctx_free();

	err = ull_cp_conn_rate_req(&conn, SCI_INTERVAL_MIN, SCI_INTERVAL_MAX, 1U, 1U, 0U, 0U,
				   SCI_TIMEOUT);
	zassert_equal(err, BT_HCI_ERR_UNSUPP_REMOTE_FEATURE, "err %u", err);
}

/*
 * Peripheral initiated Connection Rate Request procedure, the Peripheral sends
 * LL_CONNECTION_RATE_REQ and applies the Central's LL_CONNECTION_RATE_IND at the instant.
 *
 * +-----+                    +-------+                    +-----+
 * | UT  |                    | LL_P  |                    | LT  |
 * +-----+                    +-------+                    +-----+
 *    |                           |                           |
 *    | LE Connection Rate        |                           |
 *    | Request                   |                           |
 *    |-------------------------->|                           |
 *    |                           |                           |
 *    |                           | LL_CONNECTION_RATE_REQ    |
 *    |                           |-------------------------->|
 *    |                           |                           |
 *    |                           |    LL_CONNECTION_RATE_IND |
 *    |                           |<--------------------------|
 *    |                           |                           |
 *    ~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~
 *    |                           |                           |
 *    |                           | Instant, 1 ms interval    |
 *    |                           |                           |
 *    |        LE Connection Rate |                           |
 *    |                    Change |                           |
 *    |<--------------------------|                           |
 *    |                           |                           |
 */
ZTEST(conn_rate_periph_loc, test_conn_rate_periph_initiated)
{
	struct pdu_data_llctrl_conn_rate_req req = {
		.interval_min = SCI_INTERVAL_MIN,
		.interval_max = SCI_INTERVAL_MAX,
		.subrate_factor_min = 1U,
		.subrate_factor_max = 1U,
		.max_latency = 0U,
		.continuation_number = 0U,
		.timeout = SCI_TIMEOUT,
		.offset0 = 0xFFFFU,
	};
	struct pdu_data_llctrl_conn_rate_ind ind = {
		.win_offset = 0U,
		.interval = SCI_INTERVAL_MAX,
		.subrate_factor = 1U,
		.latency = 0U,
		.continuation_number = 0U,
		.timeout = SCI_TIMEOUT,
	};
	struct node_rx_conn_rate_change exp_ntf = {
		.status = BT_HCI_ERR_SUCCESS,
		.interval = SCI_INTERVAL_MAX,
		.subrate_factor = 1U,
		.peripheral_latency = 0U,
		.continuation_number = 0U,
		.supervision_timeout = SCI_TIMEOUT,
	};
	struct node_rx_pdu *ntf;
	struct node_tx *tx;
	uint8_t err;

	test_set_role(&conn, BT_HCI_ROLE_PERIPHERAL);
	ull_cp_state_set(&conn, ULL_CP_CONNECTED);

	err = ull_cp_conn_rate_req(&conn, SCI_INTERVAL_MIN, SCI_INTERVAL_MAX, 1U, 1U, 0U, 0U,
				   SCI_TIMEOUT);
	zassert_equal(err, BT_HCI_ERR_SUCCESS, "err %u", err);

	event_prepare(&conn);
	lt_rx(LL_CONN_RATE_REQ, &conn, &tx, &req);
	lt_rx_q_is_empty(&conn);
	event_done(&conn);
	ull_cp_release_tx(&conn, tx);

	event_prepare(&conn);
	ind.instant = event_counter(&conn) + 6U;
	lt_tx(LL_CONN_RATE_IND, &conn, &ind);
	event_done(&conn);

	ut_rx_q_is_empty();
	verify_unchanged();

	run_to_instant(ind.instant);

	ut_rx_node(NODE_CONN_RATE_CHANGE, &ntf, &exp_ntf);
	ut_rx_q_is_empty();

	verify_sci_applied(SCI_INTERVAL_MAX);

	release_ntf(ntf);
	verify_ctx_free();
}

/*
 * Peripheral initiated procedure, the Central rejects the request using
 * LL_REJECT_EXT_IND; the Host is notified with the error code.
 *
 * +-----+                    +-------+                    +-----+
 * | UT  |                    | LL_P  |                    | LT  |
 * +-----+                    +-------+                    +-----+
 *    |                           |                           |
 *    | LE Connection Rate        |                           |
 *    | Request                   |                           |
 *    |-------------------------->|                           |
 *    |                           |                           |
 *    |                           | LL_CONNECTION_RATE_REQ    |
 *    |                           |-------------------------->|
 *    |                           |                           |
 *    |                           |         LL_REJECT_EXT_IND |
 *    |                           |<--------------------------|
 *    |                           |                           |
 *    |        LE Connection Rate |                           |
 *    |                    Change |                           |
 *    |<--------------------------|                           |
 *    |                           |                           |
 */
ZTEST(conn_rate_periph_loc, test_conn_rate_periph_rejected)
{
	struct pdu_data_llctrl_conn_rate_req req = {
		.interval_min = SCI_INTERVAL_MIN,
		.interval_max = SCI_INTERVAL_MAX,
		.subrate_factor_min = 1U,
		.subrate_factor_max = 1U,
		.max_latency = 0U,
		.continuation_number = 0U,
		.timeout = SCI_TIMEOUT,
		.offset0 = 0xFFFFU,
	};
	struct pdu_data_llctrl_reject_ext_ind reject = {
		.reject_opcode = PDU_DATA_LLCTRL_TYPE_CONN_RATE_REQ,
		.error_code = BT_HCI_ERR_UNSUPP_LL_PARAM_VAL,
	};
	struct node_rx_conn_rate_change exp_ntf = {
		.status = BT_HCI_ERR_UNSUPP_LL_PARAM_VAL,
		.interval = INTERVAL * CONN_INT_UNIT_US / CONN_SCI_INT_UNIT_US,
		.subrate_factor = 1U,
		.peripheral_latency = 0U,
		.continuation_number = 0U,
		.supervision_timeout = SUPERVISION_TIMEOUT,
	};
	struct node_rx_pdu *ntf;
	struct node_tx *tx;
	uint8_t err;

	test_set_role(&conn, BT_HCI_ROLE_PERIPHERAL);
	ull_cp_state_set(&conn, ULL_CP_CONNECTED);

	err = ull_cp_conn_rate_req(&conn, SCI_INTERVAL_MIN, SCI_INTERVAL_MAX, 1U, 1U, 0U, 0U,
				   SCI_TIMEOUT);
	zassert_equal(err, BT_HCI_ERR_SUCCESS, "err %u", err);

	event_prepare(&conn);
	lt_rx(LL_CONN_RATE_REQ, &conn, &tx, &req);
	lt_rx_q_is_empty(&conn);
	event_done(&conn);
	ull_cp_release_tx(&conn, tx);

	event_prepare(&conn);
	lt_tx(LL_REJECT_EXT_IND, &conn, &reject);
	event_done(&conn);

	ut_rx_node(NODE_CONN_RATE_CHANGE, &ntf, &exp_ntf);
	ut_rx_q_is_empty();

	verify_unchanged();

	release_ntf(ntf);
	verify_ctx_free();
}

/*
 * Central receives LL_CONNECTION_RATE_REQ, accepts it and responds with
 * LL_CONNECTION_RATE_IND, applying the shortest acceptable interval at the instant.
 *
 * +-----+                    +-------+                    +-----+
 * | UT  |                    | LL_C  |                    | LT  |
 * +-----+                    +-------+                    +-----+
 *    |                           |                           |
 *    |                           |    LL_CONNECTION_RATE_REQ |
 *    |                           |<--------------------------|
 *    |                           |                           |
 *    |                           | LL_CONNECTION_RATE_IND    |
 *    |                           |-------------------------->|
 *    |                           |                           |
 *    ~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~
 *    |                           |                           |
 *    |                           | Instant, 500 us interval  |
 *    |                           |                           |
 *    |        LE Connection Rate |                           |
 *    |                    Change |                           |
 *    |<--------------------------|                           |
 *    |                           |                           |
 */
ZTEST(conn_rate_central_rem, test_conn_rate_central_accepts)
{
	struct pdu_data_llctrl_conn_rate_req req = {
		.interval_min = SCI_INTERVAL_MIN,
		.interval_max = SCI_INTERVAL_MAX,
		.subrate_factor_min = 1U,
		.subrate_factor_max = 1U,
		.max_latency = 0U,
		.continuation_number = 0U,
		.timeout = SCI_TIMEOUT,
		.offset0 = 0xFFFFU,
		.offset1 = 0xFFFFU,
		.offset2 = 0xFFFFU,
		.offset3 = 0xFFFFU,
	};
	struct pdu_data_llctrl_conn_rate_ind ind = {
		.win_offset = 0U,
		.interval = SCI_INTERVAL_MIN,
		.subrate_factor = 1U,
		.latency = 0U,
		.continuation_number = 0U,
		.timeout = SCI_TIMEOUT,
	};
	struct node_rx_conn_rate_change exp_ntf = {
		.status = BT_HCI_ERR_SUCCESS,
		.interval = SCI_INTERVAL_MIN,
		.subrate_factor = 1U,
		.peripheral_latency = 0U,
		.continuation_number = 0U,
		.supervision_timeout = SCI_TIMEOUT,
	};
	struct node_rx_pdu *ntf;
	struct node_tx *tx;

	test_set_role(&conn, BT_HCI_ROLE_CENTRAL);
	ull_cp_state_set(&conn, ULL_CP_CONNECTED);

	event_prepare(&conn);
	lt_tx(LL_CONN_RATE_REQ, &conn, &req);
	event_done(&conn);

	/* Instant is relative to the event in which the LL_CONNECTION_RATE_IND is sent */
	event_prepare(&conn);
	ind.instant = event_counter(&conn) + 6U;
	lt_rx(LL_CONN_RATE_IND, &conn, &tx, &ind);
	lt_rx_q_is_empty(&conn);
	event_tx_ack(&conn, tx);
	event_done(&conn);
	ull_cp_release_tx(&conn, tx);

	ut_rx_q_is_empty();
	verify_unchanged();

	run_to_instant(ind.instant);

	ut_rx_node(NODE_CONN_RATE_CHANGE, &ntf, &exp_ntf);
	ut_rx_q_is_empty();

	verify_sci_applied(SCI_INTERVAL_MIN);

	release_ntf(ntf);
	verify_ctx_free();
}

/*
 * Central rejects LL_CONNECTION_RATE_REQ when its Host has not enabled Shorter
 * Connection Intervals (Host Support).
 *
 * +-----+                    +-------+                    +-----+
 * | UT  |                    | LL_C  |                    | LT  |
 * +-----+                    +-------+                    +-----+
 *    |                           |                           |
 *    |                           |    LL_CONNECTION_RATE_REQ |
 *    |                           |<--------------------------|
 *    |                           |                           |
 *    |                           | LL_REJECT_EXT_IND         |
 *    |                           |-------------------------->|
 *    |                           |                           |
 */
ZTEST(conn_rate_central_rem, test_conn_rate_central_no_host_support)
{
	struct pdu_data_llctrl_conn_rate_req req = {
		.interval_min = SCI_INTERVAL_MIN,
		.interval_max = SCI_INTERVAL_MAX,
		.subrate_factor_min = 1U,
		.subrate_factor_max = 1U,
		.max_latency = 0U,
		.continuation_number = 0U,
		.timeout = SCI_TIMEOUT,
	};
	struct pdu_data_llctrl_reject_ext_ind reject = {
		.reject_opcode = PDU_DATA_LLCTRL_TYPE_CONN_RATE_REQ,
		.error_code = BT_HCI_ERR_UNSUPP_REMOTE_FEATURE,
	};
	struct node_tx *tx;

	ll_set_host_feature(FEAT_BIT_SCI_HOST_SUPP, 0U);

	test_set_role(&conn, BT_HCI_ROLE_CENTRAL);
	ull_cp_state_set(&conn, ULL_CP_CONNECTED);

	event_prepare(&conn);
	lt_tx(LL_CONN_RATE_REQ, &conn, &req);
	event_done(&conn);

	event_prepare(&conn);
	lt_rx(LL_REJECT_EXT_IND, &conn, &tx, &reject);
	lt_rx_q_is_empty(&conn);
	event_done(&conn);
	ull_cp_release_tx(&conn, tx);

	ut_rx_q_is_empty();
	verify_unchanged();
	verify_ctx_free();
}

/*
 * Central rejects LL_CONNECTION_RATE_REQ with invalid parameters (continuation number
 * not less than the maximum subrate factor).
 *
 * +-----+                    +-------+                    +-----+
 * | UT  |                    | LL_C  |                    | LT  |
 * +-----+                    +-------+                    +-----+
 *    |                           |                           |
 *    |                           |    LL_CONNECTION_RATE_REQ |
 *    |                           |<--------------------------|
 *    |                           |                           |
 *    |                           | LL_REJECT_EXT_IND         |
 *    |                           |-------------------------->|
 *    |                           |                           |
 */
ZTEST(conn_rate_central_rem, test_conn_rate_central_invalid_req)
{
	struct pdu_data_llctrl_conn_rate_req req = {
		.interval_min = SCI_INTERVAL_MIN,
		.interval_max = SCI_INTERVAL_MAX,
		.subrate_factor_min = 1U,
		.subrate_factor_max = 1U,
		.max_latency = 0U,
		.continuation_number = 1U,
		.timeout = SCI_TIMEOUT,
	};
	struct pdu_data_llctrl_reject_ext_ind reject = {
		.reject_opcode = PDU_DATA_LLCTRL_TYPE_CONN_RATE_REQ,
		.error_code = BT_HCI_ERR_INVALID_LL_PARAM,
	};
	struct node_tx *tx;

	test_set_role(&conn, BT_HCI_ROLE_CENTRAL);
	ull_cp_state_set(&conn, ULL_CP_CONNECTED);

	event_prepare(&conn);
	lt_tx(LL_CONN_RATE_REQ, &conn, &req);
	event_done(&conn);

	event_prepare(&conn);
	lt_rx(LL_REJECT_EXT_IND, &conn, &tx, &reject);
	lt_rx_q_is_empty(&conn);
	event_done(&conn);
	ull_cp_release_tx(&conn, tx);

	ut_rx_q_is_empty();
	verify_unchanged();
	verify_ctx_free();
}

/*
 * Peripheral receives LL_CONNECTION_RATE_IND with the minimum 375 us interval and a
 * subrate factor, and applies it at the instant.
 *
 * +-----+                    +-------+                    +-----+
 * | UT  |                    | LL_P  |                    | LT  |
 * +-----+                    +-------+                    +-----+
 *    |                           |                           |
 *    |                           |    LL_CONNECTION_RATE_IND |
 *    |                           |<--------------------------|
 *    |                           |                           |
 *    ~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~~
 *    |                           |                           |
 *    |                           | Instant, 375 us interval, |
 *    |                           | subrate factor 2          |
 *    |                           |                           |
 *    |        LE Connection Rate |                           |
 *    |                    Change |                           |
 *    |<--------------------------|                           |
 *    |                           |                           |
 */
ZTEST(conn_rate_periph_rem, test_conn_rate_periph_applies)
{
	struct pdu_data_llctrl_conn_rate_ind ind = {
		.win_offset = 0U,
		.interval = 3U,
		.subrate_factor = 2U,
		.latency = 0U,
		.continuation_number = 1U,
		.timeout = SCI_TIMEOUT,
	};
	struct node_rx_conn_rate_change exp_ntf = {
		.status = BT_HCI_ERR_SUCCESS,
		.interval = 3U,
		.subrate_factor = 2U,
		.peripheral_latency = 0U,
		.continuation_number = 1U,
		.supervision_timeout = SCI_TIMEOUT,
	};
	struct node_rx_pdu *ntf;

	test_set_role(&conn, BT_HCI_ROLE_PERIPHERAL);
	ull_cp_state_set(&conn, ULL_CP_CONNECTED);

	event_prepare(&conn);
	ind.instant = event_counter(&conn) + 6U;
	lt_tx(LL_CONN_RATE_IND, &conn, &ind);
	event_done(&conn);

	ut_rx_q_is_empty();
	verify_unchanged();

	run_to_instant(ind.instant);

	ut_rx_node(NODE_CONN_RATE_CHANGE, &ntf, &exp_ntf);
	ut_rx_q_is_empty();

	zassert_true(lll_conn_interval_is_sci(&conn.lll), "Interval not in SCI units");
	zassert_equal(lll_conn_interval_us(&conn.lll), 375U, "interval us %u",
		      lll_conn_interval_us(&conn.lll));
	zassert_equal(conn.subrate.factor, 2U, "factor %u", conn.subrate.factor);
	zassert_equal(conn.subrate.base_event, ind.instant, "base event %u",
		      conn.subrate.base_event);
	zassert_equal(conn.subrate.continuation_number, 1U, "cont %u",
		      conn.subrate.continuation_number);

	release_ntf(ntf);
	verify_ctx_free();
}

/*
 * Peripheral receives LL_CONNECTION_RATE_IND with an instant in the past, the
 * connection is terminated with Instant Passed.
 *
 * +-----+                    +-------+                    +-----+
 * | UT  |                    | LL_P  |                    | LT  |
 * +-----+                    +-------+                    +-----+
 *    |                           |                           |
 *    |                           |    LL_CONNECTION_RATE_IND |
 *    |                           |<--------------------------|
 *    |                           |                           |
 *    |                           | Instant passed,           |
 *    |                           | terminate                 |
 *    |                           |                           |
 */
ZTEST(conn_rate_periph_rem, test_conn_rate_periph_instant_passed)
{
	struct pdu_data_llctrl_conn_rate_ind ind = {
		.win_offset = 0U,
		.interval = SCI_INTERVAL_MIN,
		.subrate_factor = 1U,
		.latency = 0U,
		.continuation_number = 0U,
		.timeout = SCI_TIMEOUT,
	};

	test_set_role(&conn, BT_HCI_ROLE_PERIPHERAL);
	ull_cp_state_set(&conn, ULL_CP_CONNECTED);

	conn.lll.event_counter = 10U;

	event_prepare(&conn);
	ind.instant = event_counter(&conn) - 1U;
	lt_tx(LL_CONN_RATE_IND, &conn, &ind);
	event_done(&conn);

	zassert_equal(conn.llcp_terminate.reason_final, BT_HCI_ERR_INSTANT_PASSED,
		      "Terminate reason %d", conn.llcp_terminate.reason_final);
	ut_rx_q_is_empty();
	verify_unchanged();
}

/*
 * Peripheral receives LL_CONNECTION_RATE_IND with invalid parameters (supervision
 * timeout too short for the subrated interval), the connection is terminated.
 *
 * +-----+                    +-------+                    +-----+
 * | UT  |                    | LL_P  |                    | LT  |
 * +-----+                    +-------+                    +-----+
 *    |                           |                           |
 *    |                           |    LL_CONNECTION_RATE_IND |
 *    |                           |<--------------------------|
 *    |                           |                           |
 *    |                           | Invalid parameters,       |
 *    |                           | terminate                 |
 *    |                           |                           |
 */
ZTEST(conn_rate_periph_rem, test_conn_rate_periph_invalid_ind)
{
	struct pdu_data_llctrl_conn_rate_ind ind = {
		.win_offset = 0U,
		.interval = 0x7D00U,
		.subrate_factor = 1U,
		.latency = 0U,
		.continuation_number = 0U,
		.timeout = SCI_TIMEOUT,
	};

	test_set_role(&conn, BT_HCI_ROLE_PERIPHERAL);
	ull_cp_state_set(&conn, ULL_CP_CONNECTED);

	event_prepare(&conn);
	ind.instant = event_counter(&conn) + 6U;
	lt_tx(LL_CONN_RATE_IND, &conn, &ind);
	event_done(&conn);

	zassert_equal(conn.llcp_terminate.reason_final, BT_HCI_ERR_INVALID_LL_PARAM,
		      "Terminate reason %d", conn.llcp_terminate.reason_final);
	ut_rx_q_is_empty();
	verify_unchanged();
}

ZTEST_SUITE(conn_rate_central_loc, NULL, NULL, conn_rate_setup, NULL, NULL);
ZTEST_SUITE(conn_rate_periph_loc, NULL, NULL, conn_rate_setup, NULL, NULL);
ZTEST_SUITE(conn_rate_central_rem, NULL, NULL, conn_rate_setup, NULL, NULL);
ZTEST_SUITE(conn_rate_periph_rem, NULL, NULL, conn_rate_setup, NULL, NULL);
