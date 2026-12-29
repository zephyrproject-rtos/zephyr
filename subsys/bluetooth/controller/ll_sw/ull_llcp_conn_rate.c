/*
 * Copyright (c) 2026 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Shorter Connection Intervals, Connection Rate Request and Connection Rate Update
 * procedures, Bluetooth Core Specification v6.2:
 *   - The Central initiates the Connection Rate Update procedure by sending an
 *     LL_CONNECTION_RATE_IND with an instant, unsolicited or in response to a
 *     Peripheral's LL_CONNECTION_RATE_REQ.
 *   - The Peripheral initiates the Connection Rate Request procedure by sending an
 *     LL_CONNECTION_RATE_REQ; the Central responds with an LL_CONNECTION_RATE_IND or
 *     rejects it using an LL_REJECT_EXT_IND.
 *
 * Connection interval, window offset and periodicity are in 125 us units, supervision
 * timeout in 10 ms units. At the instant the connection interval, peripheral latency,
 * supervision timeout and the subrate parameters (subrate factor, continuation number)
 * are applied together. Connection intervals below 7.5 ms use the low latency connection
 * scheduling in ULL and LLL (overhead only time reservation, prepare pipelining) and the
 * frame spaces negotiated by the Frame Space Update procedure.
 */

#include <zephyr/kernel.h>

#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/slist.h>
#include <zephyr/sys/util.h>

#include <zephyr/bluetooth/hci_types.h>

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
#include "ull_conn_iso_internal.h"

#include "ull_conn_internal.h"
#include "ull_conn_types.h"

#include "ull_internal.h"
#include "ull_llcp.h"
#include "ull_llcp_features.h"
#include "ull_llcp_internal.h"

#include <soc.h>
#include "hal/debug.h"

/* Parameter ranges */
#define CONN_RATE_INTERVAL_MIN        0x0001U /* 125 us */
#define CONN_RATE_INTERVAL_MAX        0x7D00U /* 4 s */
#define CONN_RATE_SUBRATE_FACTOR_MIN  0x0001U
#define CONN_RATE_SUBRATE_FACTOR_MAX  0x01F4U /* 500 */
#define CONN_RATE_LATENCY_MAX         0x01F3U /* 499 */
#define CONN_RATE_CONT_NUM_MAX        0x01F3U /* 499 */
#define CONN_RATE_TIMEOUT_MIN         0x000AU /* 100 ms */
#define CONN_RATE_TIMEOUT_MAX         0x0C80U /* 32 s */

/* subrate_factor * (latency + 1) shall be <= 500 */
#define CONN_RATE_FACTOR_LATENCY_PRODUCT_MAX 500U

/* Minimum supported connection interval of this Controller, in 125 us units */
#define CONN_RATE_INTERVAL_LOCAL_MIN \
	DIV_ROUND_UP(CONFIG_BT_CTLR_SCI_MIN_US, CONN_SCI_INT_UNIT_US)

/* Minimum number of connection events, and minimum time, between the connection event in
 * which the LL_CONNECTION_RATE_IND is enqueued and the instant. Very short connection
 * intervals need more connection events for the PDU to be received, acknowledged and
 * processed by the peer before the instant.
 */
#define CONN_RATE_INSTANT_DELTA       6U
#define CONN_RATE_INSTANT_DELTA_US    10000U

/* LLCP Local Procedure Connection Rate FSM states */
enum {
	LP_CR_STATE_IDLE = LLCP_STATE_IDLE,
	/* Peripheral, Connection Rate Request procedure */
	LP_CR_STATE_WAIT_TX_CONN_RATE_REQ,
	LP_CR_STATE_WAIT_RX_CONN_RATE_IND,
	/* Central, Connection Rate Update procedure */
	LP_CR_STATE_WAIT_TX_CONN_RATE_IND,
	LP_CR_STATE_WAIT_NTF_AVAIL,
	LP_CR_STATE_WAIT_INSTANT,
};

/* LLCP Local Procedure Connection Rate FSM events */
enum {
	/* Procedure run */
	LP_CR_EVT_RUN,
	/* Indication received */
	LP_CR_EVT_CONN_RATE_IND,
	/* Reject response received */
	LP_CR_EVT_REJECT,
	/* Unknown response received */
	LP_CR_EVT_UNKNOWN,
};

/* LLCP Remote Procedure Connection Rate FSM states */
enum {
	RP_CR_STATE_IDLE = LLCP_STATE_IDLE,
	/* Central, handling a Peripheral request */
	RP_CR_STATE_WAIT_RX_CONN_RATE_REQ,
	RP_CR_STATE_WAIT_TX_CONN_RATE_IND,
	RP_CR_STATE_WAIT_TX_REJECT_EXT_IND,
	/* Peripheral, handling a Central indication */
	RP_CR_STATE_WAIT_RX_CONN_RATE_IND,
	RP_CR_STATE_WAIT_INSTANT,
};

/* LLCP Remote Procedure Connection Rate FSM events */
enum {
	/* Procedure run */
	RP_CR_EVT_RUN,
	/* Request received */
	RP_CR_EVT_CONN_RATE_REQ,
	/* Indication received */
	RP_CR_EVT_CONN_RATE_IND,
};

/* Controller default rate parameters, set using HCI LE Set Default Rate Parameters; used
 * by the Central to accept Connection Rate Requests from the Peripheral.
 */
static struct {
	uint16_t interval_min;
	uint16_t interval_max;
	uint16_t subrate_min;
	uint16_t subrate_max;
	uint16_t max_latency;
	uint16_t continuation_number;
	uint16_t supervision_timeout;
} rate_defaults = {
	.interval_min = CONN_RATE_INTERVAL_MIN,
	.interval_max = CONN_RATE_INTERVAL_MAX,
	.subrate_min = CONN_RATE_SUBRATE_FACTOR_MIN,
	.subrate_max = CONN_RATE_SUBRATE_FACTOR_MAX,
	.max_latency = CONN_RATE_LATENCY_MAX,
	.continuation_number = CONN_RATE_CONT_NUM_MAX,
	.supervision_timeout = CONN_RATE_TIMEOUT_MAX,
};

void ll_default_rate_params_set(uint16_t interval_min, uint16_t interval_max,
				uint16_t subrate_min, uint16_t subrate_max,
				uint16_t max_latency, uint16_t continuation_number,
				uint16_t supervision_timeout)
{
	rate_defaults.interval_min = interval_min;
	rate_defaults.interval_max = interval_max;
	rate_defaults.subrate_min = subrate_min;
	rate_defaults.subrate_max = subrate_max;
	rate_defaults.max_latency = max_latency;
	rate_defaults.continuation_number = continuation_number;
	rate_defaults.supervision_timeout = supervision_timeout;
}

uint16_t ll_conn_rate_interval_min_get(void)
{
	return CONN_RATE_INTERVAL_LOCAL_MIN;
}

/*
 * Shared helpers
 */

/* Supervision timeout shall be larger than (1 + latency) * subrate factor * interval * 2 */
static bool conn_rate_timeout_is_valid(uint16_t interval, uint16_t factor, uint16_t latency,
				       uint16_t timeout)
{
	return ((uint64_t)timeout * 10U * USEC_PER_MSEC) >
	       ((uint64_t)interval * CONN_SCI_INT_UNIT_US * factor * (latency + 1U) * 2U);
}

#if defined(CONFIG_BT_CENTRAL)
/* Validate the parameters in a received LL_CONNECTION_RATE_REQ */
static bool conn_rate_req_is_valid(struct proc_ctx *ctx)
{
	const uint16_t interval_min = ctx->data.conn_rate.interval_min;
	const uint16_t interval_max = ctx->data.conn_rate.interval_max;
	const uint16_t factor_min = ctx->data.conn_rate.subrate_factor_min;
	const uint16_t factor_max = ctx->data.conn_rate.subrate_factor_max;
	const uint16_t latency = ctx->data.conn_rate.max_latency;
	const uint16_t cont = ctx->data.conn_rate.continuation_number;
	const uint16_t timeout = ctx->data.conn_rate.timeout;

	return !((interval_min < CONN_RATE_INTERVAL_MIN) ||
		 (interval_max > CONN_RATE_INTERVAL_MAX) ||
		 (interval_min > interval_max) ||
		 (factor_min < CONN_RATE_SUBRATE_FACTOR_MIN) ||
		 (factor_max > CONN_RATE_SUBRATE_FACTOR_MAX) ||
		 (factor_min > factor_max) ||
		 (latency > CONN_RATE_LATENCY_MAX) ||
		 ((factor_max * (latency + 1U)) > CONN_RATE_FACTOR_LATENCY_PRODUCT_MAX) ||
		 (cont >= factor_max) ||
		 (timeout < CONN_RATE_TIMEOUT_MIN) || (timeout > CONN_RATE_TIMEOUT_MAX));
}

/* LL_CONNECTION_RATE_IND shall be sent promptly so that the instant is not missed, hence
 * wait for the data tx queue to be empty and pause data.
 */
static bool conn_rate_ind_tx_is_blocked(struct ll_conn *conn, struct proc_ctx *ctx)
{
	return !llcp_tx_alloc_peek(conn, ctx) || (ull_tx_q_peek(&conn->tx_q) != NULL) ||
	       !ull_conn_lll_tx_queue_is_empty(conn);
}
#endif /* CONFIG_BT_CENTRAL */

#if defined(CONFIG_BT_PERIPHERAL)
/* Validate the parameters in a received LL_CONNECTION_RATE_IND */
static bool conn_rate_ind_is_valid(struct proc_ctx *ctx)
{
	const uint16_t interval = ctx->data.conn_rate.interval;
	const uint16_t factor = ctx->data.conn_rate.subrate_factor;
	const uint16_t latency = ctx->data.conn_rate.latency;
	const uint16_t cont = ctx->data.conn_rate.continuation_number;
	const uint16_t timeout = ctx->data.conn_rate.timeout;

	return !((interval < CONN_RATE_INTERVAL_MIN) || (interval > CONN_RATE_INTERVAL_MAX) ||
		 (ctx->data.conn_rate.win_offset >= interval) ||
		 (factor < CONN_RATE_SUBRATE_FACTOR_MIN) ||
		 (factor > CONN_RATE_SUBRATE_FACTOR_MAX) ||
		 (latency > CONN_RATE_LATENCY_MAX) ||
		 ((factor * (latency + 1U)) > CONN_RATE_FACTOR_LATENCY_PRODUCT_MAX) ||
		 (cont >= factor) ||
		 (timeout < CONN_RATE_TIMEOUT_MIN) || (timeout > CONN_RATE_TIMEOUT_MAX) ||
		 !conn_rate_timeout_is_valid(interval, factor, latency, timeout));
}
#endif /* CONFIG_BT_PERIPHERAL */

/* Select the connection parameters to be sent in the LL_CONNECTION_RATE_IND, from the
 * requested ranges in ctx limited to the acceptable ranges. The shortest connection
 * interval and the smallest subrate factor are chosen, for lowest latency.
 * Returns BT_HCI_ERR_SUCCESS or the error code to reject with.
 */
__maybe_unused static uint8_t conn_rate_params_select(struct ll_conn *conn, struct proc_ctx *ctx,
						      uint16_t acc_interval_min,
						      uint16_t acc_interval_max,
						      uint16_t acc_factor_min,
						      uint16_t acc_factor_max,
						      uint16_t acc_latency, uint16_t acc_cont,
						      uint16_t acc_timeout)
{
	const uint16_t periodicity = ctx->data.conn_rate.preferred_periodicity;
	uint16_t interval_min;
	uint16_t interval_max;
	uint16_t factor_min;
	uint16_t factor_max;
	uint16_t interval;
	uint16_t latency;
	uint16_t timeout;
	uint16_t factor;
	uint16_t cont;
	uint32_t delta;

	interval_min = MAX(ctx->data.conn_rate.interval_min,
			   MAX(acc_interval_min, CONN_RATE_INTERVAL_LOCAL_MIN));
	interval_max = MIN(ctx->data.conn_rate.interval_max, acc_interval_max);
	if (interval_min > interval_max) {
		return BT_HCI_ERR_UNSUPP_LL_PARAM_VAL;
	}

	factor_min = MAX(ctx->data.conn_rate.subrate_factor_min, acc_factor_min);
	factor_max = MIN(ctx->data.conn_rate.subrate_factor_max, acc_factor_max);
	if (factor_min > factor_max) {
		return BT_HCI_ERR_UNSUPP_LL_PARAM_VAL;
	}

	timeout = ctx->data.conn_rate.timeout;
	if (timeout > acc_timeout) {
		return BT_HCI_ERR_UNSUPP_LL_PARAM_VAL;
	}

	/* Shortest interval, a multiple of the preferred periodicity when possible */
	interval = interval_min;
	if ((periodicity != 0U) && ((interval % periodicity) != 0U)) {
		uint32_t interval_periodic = ((interval / periodicity) + 1U) * periodicity;

		if (interval_periodic <= interval_max) {
			interval = interval_periodic;
		}
	}

	factor = factor_min;

	latency = MIN(ctx->data.conn_rate.max_latency, acc_latency);
	if ((factor * (latency + 1U)) > CONN_RATE_FACTOR_LATENCY_PRODUCT_MAX) {
		latency = (CONN_RATE_FACTOR_LATENCY_PRODUCT_MAX / factor) - 1U;
	}

	/* Reduce the latency to satisfy the supervision timeout requirement */
	while (!conn_rate_timeout_is_valid(interval, factor, latency, timeout)) {
		if (latency == 0U) {
			return BT_HCI_ERR_UNSUPP_LL_PARAM_VAL;
		}
		latency--;
	}

	cont = MIN(ctx->data.conn_rate.continuation_number, acc_cont);
	cont = MIN(cont, (uint16_t)(factor - 1U));

	ctx->data.conn_rate.interval = interval;
	ctx->data.conn_rate.subrate_factor = factor;
	ctx->data.conn_rate.latency = latency;
	ctx->data.conn_rate.continuation_number = cont;
	ctx->data.conn_rate.timeout = timeout;
	ctx->data.conn_rate.win_offset = 0U;

	/* Place the instant far enough in the future for the Peripheral to receive the
	 * PDU, considering its peripheral latency and subrating.
	 */
	delta = MAX(CONN_RATE_INSTANT_DELTA,
		    DIV_ROUND_UP(CONN_RATE_INSTANT_DELTA_US, lll_conn_interval_us(&conn->lll)));
	delta += conn->lll.latency;
	if (conn->subrate.factor > 1U) {
		delta += conn->subrate.factor * (conn->subrate.peripheral_latency + 1U);
	}
	ctx->data.conn_rate.instant = ull_conn_event_counter(conn) + delta;

	return BT_HCI_ERR_SUCCESS;
}

/* Apply the new connection rate at the instant */
static void conn_rate_apply(struct ll_conn *conn, struct proc_ctx *ctx)
{
	ull_conn_update_parameters(conn, 1U, 1U,
				   (uint32_t)ctx->data.conn_rate.win_offset * CONN_SCI_INT_UNIT_US,
				   ctx->data.conn_rate.interval, ctx->data.conn_rate.latency,
				   ctx->data.conn_rate.timeout, ctx->data.conn_rate.instant, 1U);

	/* Subrate parameters take effect at the instant, the instant is a subrated event */
	conn->subrate.factor = ctx->data.conn_rate.subrate_factor;
	conn->subrate.base_event = ctx->data.conn_rate.instant;
	conn->subrate.continuation_number = ctx->data.conn_rate.continuation_number;
	conn->subrate.peripheral_latency = ctx->data.conn_rate.latency;
	conn->subrate.cont_num_left = 0U;
}

/* Generate the LE Connection Rate Change notification, using the retained or allocated
 * rx node in ctx->node_ref.rx, or piggy-backing on the rx node being processed.
 */
static void conn_rate_ntf(struct ll_conn *conn, struct proc_ctx *ctx)
{
	struct node_rx_conn_rate_change *cr;
	struct node_rx_pdu *ntf;
	uint8_t piggy_back;

	ntf = ctx->node_ref.rx;
	ctx->node_ref.rx = NULL;
	LL_ASSERT_DBG(ntf);

	piggy_back = (ntf->hdr.type != NODE_RX_TYPE_RETAIN);

	ntf->hdr.type = NODE_RX_TYPE_CONN_RATE_CHANGE;
	ntf->hdr.handle = conn->lll.handle;

	cr = (struct node_rx_conn_rate_change *)ntf->pdu;
	cr->status = ctx->data.conn_rate.error;
	cr->interval = DIV_ROUND_UP(lll_conn_interval_us(&conn->lll), CONN_SCI_INT_UNIT_US);
	cr->subrate_factor = MAX(conn->subrate.factor, 1U);
	cr->peripheral_latency = (conn->subrate.factor > 1U) ? conn->subrate.peripheral_latency :
							       conn->lll.latency;
	cr->continuation_number = conn->subrate.continuation_number;
	cr->supervision_timeout = conn->supervision_timeout;

	if (piggy_back == 0U) {
		/* Enqueue notification towards LL, unless piggy-backing, in which case this is
		 * done on the rx return path.
		 */
		ll_rx_put_sched(ntf->hdr.link, ntf);
	}
}

static void conn_rate_tx(struct ll_conn *conn, struct proc_ctx *ctx, uint8_t opcode)
{
	struct pdu_data *pdu;
	struct node_tx *tx;

	tx = llcp_tx_alloc(conn, ctx);
	LL_ASSERT_DBG(tx);

	pdu = (struct pdu_data *)tx->pdu;

	switch (opcode) {
	case PDU_DATA_LLCTRL_TYPE_CONN_RATE_REQ:
		llcp_pdu_encode_conn_rate_req(ctx, pdu);
		break;
	case PDU_DATA_LLCTRL_TYPE_CONN_RATE_IND:
		llcp_pdu_encode_conn_rate_ind(ctx, pdu);
		break;
	case PDU_DATA_LLCTRL_TYPE_REJECT_EXT_IND:
		/* Only the Central rejects, an LL_CONNECTION_RATE_REQ */
		llcp_pdu_encode_reject_ext_ind(pdu, PDU_DATA_LLCTRL_TYPE_CONN_RATE_REQ,
					       ctx->data.conn_rate.error);
		break;
	default:
		LL_ASSERT_DBG(0);
		break;
	}

	ctx->tx_opcode = pdu->llctrl.opcode;

	llcp_tx_enqueue(conn, tx);
}

/*
 * LLCP Local Procedure Connection Rate FSM
 */

static void lp_cr_complete(struct ll_conn *conn, struct proc_ctx *ctx)
{
	llcp_lr_prt_stop(conn);
	llcp_lr_complete(conn);
	ctx->state = LP_CR_STATE_IDLE;
}

static void lp_cr_ntf_complete(struct ll_conn *conn, struct proc_ctx *ctx)
{
	conn_rate_ntf(conn, ctx);
	lp_cr_complete(conn, ctx);
}

static void lp_cr_check_instant(struct ll_conn *conn, struct proc_ctx *ctx, uint16_t event_counter)
{
	if (is_instant_reached_or_passed(ctx->data.conn_rate.instant, event_counter)) {
		llcp_rr_set_incompat(conn, INCOMPAT_NO_COLLISION);
		conn_rate_apply(conn, ctx);
		ctx->data.conn_rate.error = BT_HCI_ERR_SUCCESS;
		lp_cr_ntf_complete(conn, ctx);
	}
}

#if defined(CONFIG_BT_PERIPHERAL)
static void lp_cr_send_conn_rate_req(struct ll_conn *conn, struct proc_ctx *ctx)
{
	if (llcp_lr_ispaused(conn) || llcp_rr_get_collision(conn) ||
	    !llcp_tx_alloc_peek(conn, ctx)) {
		ctx->state = LP_CR_STATE_WAIT_TX_CONN_RATE_REQ;
	} else {
		llcp_rr_set_incompat(conn, INCOMPAT_RESOLVABLE);

		ctx->data.conn_rate.reference_conn_event_count = ull_conn_event_counter(conn);
		conn_rate_tx(conn, ctx, PDU_DATA_LLCTRL_TYPE_CONN_RATE_REQ);
		llcp_lr_prt_restart(conn);

		ctx->rx_opcode = PDU_DATA_LLCTRL_TYPE_CONN_RATE_IND;
		ctx->state = LP_CR_STATE_WAIT_RX_CONN_RATE_IND;
	}
}

static void lp_cr_st_wait_rx_conn_rate_ind(struct ll_conn *conn, struct proc_ctx *ctx,
					   uint8_t evt, void *param)
{
	struct pdu_data *pdu = (struct pdu_data *)param;

	switch (evt) {
	case LP_CR_EVT_CONN_RATE_IND:
		llcp_pdu_decode_conn_rate_ind(ctx, pdu);

		if (!conn_rate_ind_is_valid(ctx) ||
		    (ctx->data.conn_rate.interval < CONN_RATE_INTERVAL_LOCAL_MIN)) {
			conn->llcp_terminate.reason_final = BT_HCI_ERR_INVALID_LL_PARAM;
			llcp_rr_set_incompat(conn, INCOMPAT_NO_COLLISION);
			lp_cr_complete(conn, ctx);
			break;
		}

		if (!is_instant_not_passed(ctx->data.conn_rate.instant,
					   ull_conn_event_counter(conn))) {
			conn->llcp_terminate.reason_final = BT_HCI_ERR_INSTANT_PASSED;
			llcp_rr_set_incompat(conn, INCOMPAT_NO_COLLISION);
			lp_cr_complete(conn, ctx);
			break;
		}

		llcp_rr_set_incompat(conn, INCOMPAT_RESERVED);

		/* Keep RX node to use for NTF */
		llcp_rx_node_retain(ctx);

		/* Procedure response received, stop procedure response timeout */
		llcp_lr_prt_stop(conn);

		ctx->rx_opcode = PDU_DATA_LLCTRL_TYPE_UNUSED;
		ctx->state = LP_CR_STATE_WAIT_INSTANT;

		/* In case the instant is reached in this connection event */
		lp_cr_check_instant(conn, ctx, ull_conn_event_counter(conn));
		break;
	case LP_CR_EVT_UNKNOWN:
		/* Peer does not support Shorter Connection Intervals */
		conn->llcp.fex.sci_unsupported = 1U;
		ctx->data.conn_rate.error = BT_HCI_ERR_UNSUPP_REMOTE_FEATURE;
		llcp_rr_set_incompat(conn, INCOMPAT_NO_COLLISION);
		lp_cr_ntf_complete(conn, ctx);
		break;
	case LP_CR_EVT_REJECT:
		ctx->data.conn_rate.error = pdu->llctrl.reject_ext_ind.error_code;
		llcp_rr_set_incompat(conn, INCOMPAT_NO_COLLISION);
		lp_cr_ntf_complete(conn, ctx);
		break;
	default:
		break;
	}
}
#endif /* CONFIG_BT_PERIPHERAL */

#if defined(CONFIG_BT_CENTRAL)
static void lp_cr_send_conn_rate_ind_finalize(struct ll_conn *conn, struct proc_ctx *ctx)
{
	/* Pre-allocate the notification, so that it is available at the instant */
	ctx->node_ref.rx = llcp_ntf_alloc();
	ctx->node_ref.rx->hdr.type = NODE_RX_TYPE_RETAIN;

	llcp_rr_set_incompat(conn, INCOMPAT_RESOLVABLE);

	conn_rate_tx(conn, ctx, PDU_DATA_LLCTRL_TYPE_CONN_RATE_IND);
	llcp_tx_resume_data(conn, LLCP_TX_QUEUE_PAUSE_DATA_CONN_RATE);

	ctx->rx_opcode = PDU_DATA_LLCTRL_TYPE_UNUSED;
	ctx->state = LP_CR_STATE_WAIT_INSTANT;
}

static void lp_cr_send_conn_rate_ind(struct ll_conn *conn, struct proc_ctx *ctx)
{
	if (llcp_lr_ispaused(conn) || llcp_rr_get_collision(conn) ||
	    conn_rate_ind_tx_is_blocked(conn, ctx)) {
		llcp_tx_pause_data(conn, LLCP_TX_QUEUE_PAUSE_DATA_CONN_RATE);
		ctx->state = LP_CR_STATE_WAIT_TX_CONN_RATE_IND;
		return;
	}

	/* Parameters are selected just before transmission so that the instant is relative
	 * to the current connection event.
	 */
	ctx->data.conn_rate.error =
		conn_rate_params_select(conn, ctx, CONN_RATE_INTERVAL_MIN, CONN_RATE_INTERVAL_MAX,
					CONN_RATE_SUBRATE_FACTOR_MIN, CONN_RATE_SUBRATE_FACTOR_MAX,
					CONN_RATE_LATENCY_MAX, CONN_RATE_CONT_NUM_MAX,
					CONN_RATE_TIMEOUT_MAX);
	if (ctx->data.conn_rate.error != BT_HCI_ERR_SUCCESS) {
		llcp_tx_resume_data(conn, LLCP_TX_QUEUE_PAUSE_DATA_CONN_RATE);

		if (llcp_ntf_alloc_is_available()) {
			ctx->node_ref.rx = llcp_ntf_alloc();
			ctx->node_ref.rx->hdr.type = NODE_RX_TYPE_RETAIN;
			lp_cr_ntf_complete(conn, ctx);
		} else {
			ctx->state = LP_CR_STATE_WAIT_NTF_AVAIL;
		}

		return;
	}

	if (!llcp_ntf_alloc_is_available()) {
		llcp_tx_pause_data(conn, LLCP_TX_QUEUE_PAUSE_DATA_CONN_RATE);
		ctx->state = LP_CR_STATE_WAIT_NTF_AVAIL;
		return;
	}

	lp_cr_send_conn_rate_ind_finalize(conn, ctx);
}

static void lp_cr_st_wait_ntf_avail(struct ll_conn *conn, struct proc_ctx *ctx, uint8_t evt,
				    void *param)
{
	switch (evt) {
	case LP_CR_EVT_RUN:
		if (!llcp_ntf_alloc_is_available()) {
			break;
		}

		if (ctx->data.conn_rate.error != BT_HCI_ERR_SUCCESS) {
			ctx->node_ref.rx = llcp_ntf_alloc();
			ctx->node_ref.rx->hdr.type = NODE_RX_TYPE_RETAIN;
			lp_cr_ntf_complete(conn, ctx);
		} else {
			/* Re-select parameters, the instant is relative to the current event */
			lp_cr_send_conn_rate_ind(conn, ctx);
		}
		break;
	default:
		break;
	}
}
#endif /* CONFIG_BT_CENTRAL */

static void lp_cr_st_idle(struct ll_conn *conn, struct proc_ctx *ctx, uint8_t evt, void *param)
{
	switch (evt) {
	case LP_CR_EVT_RUN:
		switch (conn->lll.role) {
#if defined(CONFIG_BT_CENTRAL)
		case BT_HCI_ROLE_CENTRAL:
			lp_cr_send_conn_rate_ind(conn, ctx);
			break;
#endif /* CONFIG_BT_CENTRAL */
#if defined(CONFIG_BT_PERIPHERAL)
		case BT_HCI_ROLE_PERIPHERAL:
			lp_cr_send_conn_rate_req(conn, ctx);
			break;
#endif /* CONFIG_BT_PERIPHERAL */
		default:
			LL_ASSERT_DBG(0);
			break;
		}
		break;
	default:
		break;
	}
}

static void lp_cr_st_wait_instant(struct ll_conn *conn, struct proc_ctx *ctx, uint8_t evt,
				  void *param)
{
	switch (evt) {
	case LP_CR_EVT_RUN:
		lp_cr_check_instant(conn, ctx, ull_conn_event_counter_at_prepare(conn));
		break;
	case LP_CR_EVT_UNKNOWN:
	case LP_CR_EVT_REJECT:
		/* Central: Peripheral does not support or rejected the LL_CONNECTION_RATE_IND
		 * before the instant, connection parameters are not changed.
		 */
		if (evt == LP_CR_EVT_UNKNOWN) {
			conn->llcp.fex.sci_unsupported = 1U;
			ctx->data.conn_rate.error = BT_HCI_ERR_UNSUPP_REMOTE_FEATURE;
		} else {
			struct pdu_data *pdu = (struct pdu_data *)param;

			ctx->data.conn_rate.error = pdu->llctrl.reject_ext_ind.error_code;
		}
		llcp_rr_set_incompat(conn, INCOMPAT_NO_COLLISION);
		lp_cr_ntf_complete(conn, ctx);
		break;
	default:
		break;
	}
}

static void lp_cr_execute_fsm(struct ll_conn *conn, struct proc_ctx *ctx, uint8_t evt,
			      void *param)
{
	switch (ctx->state) {
	case LP_CR_STATE_IDLE:
		lp_cr_st_idle(conn, ctx, evt, param);
		break;
#if defined(CONFIG_BT_PERIPHERAL)
	case LP_CR_STATE_WAIT_TX_CONN_RATE_REQ:
		if (evt == LP_CR_EVT_RUN) {
			lp_cr_send_conn_rate_req(conn, ctx);
		}
		break;
	case LP_CR_STATE_WAIT_RX_CONN_RATE_IND:
		lp_cr_st_wait_rx_conn_rate_ind(conn, ctx, evt, param);
		break;
#endif /* CONFIG_BT_PERIPHERAL */
#if defined(CONFIG_BT_CENTRAL)
	case LP_CR_STATE_WAIT_TX_CONN_RATE_IND:
		if (evt == LP_CR_EVT_RUN) {
			lp_cr_send_conn_rate_ind(conn, ctx);
		}
		break;
	case LP_CR_STATE_WAIT_NTF_AVAIL:
		lp_cr_st_wait_ntf_avail(conn, ctx, evt, param);
		break;
#endif /* CONFIG_BT_CENTRAL */
	case LP_CR_STATE_WAIT_INSTANT:
		lp_cr_st_wait_instant(conn, ctx, evt, param);
		break;
	default:
		LL_ASSERT_DBG(0);
		break;
	}
}

void llcp_lp_conn_rate_rx(struct ll_conn *conn, struct proc_ctx *ctx, struct node_rx_pdu *rx)
{
	struct pdu_data *pdu = (struct pdu_data *)rx->pdu;

	switch (pdu->llctrl.opcode) {
	case PDU_DATA_LLCTRL_TYPE_CONN_RATE_IND:
		lp_cr_execute_fsm(conn, ctx, LP_CR_EVT_CONN_RATE_IND, pdu);
		break;
	case PDU_DATA_LLCTRL_TYPE_UNKNOWN_RSP:
		lp_cr_execute_fsm(conn, ctx, LP_CR_EVT_UNKNOWN, pdu);
		break;
	case PDU_DATA_LLCTRL_TYPE_REJECT_EXT_IND:
		lp_cr_execute_fsm(conn, ctx, LP_CR_EVT_REJECT, pdu);
		break;
	default:
		/* Invalid PDU received, terminate connection */
		conn->llcp_terminate.reason_final = BT_HCI_ERR_LMP_PDU_NOT_ALLOWED;
		lp_cr_complete(conn, ctx);
		break;
	}
}

void llcp_lp_conn_rate_tx_ack(struct ll_conn *conn, struct proc_ctx *ctx, struct node_tx *tx)
{
	/* Nothing to do, the parameters are applied at the instant */
}

void llcp_lp_conn_rate_init_proc(struct proc_ctx *ctx)
{
	ctx->state = LP_CR_STATE_IDLE;
}

void llcp_lp_conn_rate_run(struct ll_conn *conn, struct proc_ctx *ctx, void *param)
{
	lp_cr_execute_fsm(conn, ctx, LP_CR_EVT_RUN, param);
}

/*
 * LLCP Remote Procedure Connection Rate FSM
 */

static void rp_cr_complete(struct ll_conn *conn, struct proc_ctx *ctx)
{
	llcp_rr_complete(conn);
	ctx->state = RP_CR_STATE_IDLE;
}

static void rp_cr_check_instant(struct ll_conn *conn, struct proc_ctx *ctx, uint16_t event_counter)
{
	if (is_instant_reached_or_passed(ctx->data.conn_rate.instant, event_counter)) {
		conn_rate_apply(conn, ctx);
		ctx->data.conn_rate.error = BT_HCI_ERR_SUCCESS;
		conn_rate_ntf(conn, ctx);
		rp_cr_complete(conn, ctx);
	}
}

#if defined(CONFIG_BT_CENTRAL)
static void rp_cr_send_reject_ext_ind(struct ll_conn *conn, struct proc_ctx *ctx)
{
	if (llcp_rr_ispaused(conn) || !llcp_tx_alloc_peek(conn, ctx)) {
		ctx->state = RP_CR_STATE_WAIT_TX_REJECT_EXT_IND;
	} else {
		conn_rate_tx(conn, ctx, PDU_DATA_LLCTRL_TYPE_REJECT_EXT_IND);
		rp_cr_complete(conn, ctx);
	}
}

static void rp_cr_send_conn_rate_ind(struct ll_conn *conn, struct proc_ctx *ctx)
{
	uint8_t err;

	if (llcp_rr_ispaused(conn) || conn_rate_ind_tx_is_blocked(conn, ctx)) {
		llcp_tx_pause_data(conn, LLCP_TX_QUEUE_PAUSE_DATA_CONN_RATE);
		ctx->state = RP_CR_STATE_WAIT_TX_CONN_RATE_IND;
		return;
	}

	/* Parameters are selected just before transmission so that the instant is relative
	 * to the current connection event; the acceptance was checked on reception.
	 */
	err = conn_rate_params_select(conn, ctx, rate_defaults.interval_min,
				      rate_defaults.interval_max, rate_defaults.subrate_min,
				      rate_defaults.subrate_max, rate_defaults.max_latency,
				      rate_defaults.continuation_number,
				      rate_defaults.supervision_timeout);
	LL_ASSERT_DBG(err == BT_HCI_ERR_SUCCESS);
	ARG_UNUSED(err);

	conn_rate_tx(conn, ctx, PDU_DATA_LLCTRL_TYPE_CONN_RATE_IND);
	llcp_tx_resume_data(conn, LLCP_TX_QUEUE_PAUSE_DATA_CONN_RATE);

	ctx->rx_opcode = PDU_DATA_LLCTRL_TYPE_UNUSED;
	ctx->state = RP_CR_STATE_WAIT_INSTANT;
}

static void rp_cr_st_wait_rx_conn_rate_req(struct ll_conn *conn, struct proc_ctx *ctx,
					   uint8_t evt, void *param)
{
	switch (evt) {
	case RP_CR_EVT_CONN_RATE_REQ:
		llcp_pdu_decode_conn_rate_req(ctx, (struct pdu_data *)param);

		if ((ll_feat_ext_get() & LL_FEAT_EXT_HOST_BITS_SHORTER_CONN_INTERVALS) == 0U) {
			/* Host has not enabled Shorter Connection Intervals */
			ctx->data.conn_rate.error = BT_HCI_ERR_UNSUPP_REMOTE_FEATURE;
		} else if (!conn_rate_req_is_valid(ctx)) {
			ctx->data.conn_rate.error = BT_HCI_ERR_INVALID_LL_PARAM;
		} else {
			/* Check acceptance, parameters are re-selected at transmission */
			ctx->data.conn_rate.error =
				conn_rate_params_select(conn, ctx, rate_defaults.interval_min,
							rate_defaults.interval_max,
							rate_defaults.subrate_min,
							rate_defaults.subrate_max,
							rate_defaults.max_latency,
							rate_defaults.continuation_number,
							rate_defaults.supervision_timeout);
		}

		if (ctx->data.conn_rate.error != BT_HCI_ERR_SUCCESS) {
			rp_cr_send_reject_ext_ind(conn, ctx);
			break;
		}

		/* Keep RX node to use for NTF */
		llcp_rx_node_retain(ctx);

		rp_cr_send_conn_rate_ind(conn, ctx);
		break;
	default:
		break;
	}
}
#endif /* CONFIG_BT_CENTRAL */

#if defined(CONFIG_BT_PERIPHERAL)
static void rp_cr_st_wait_rx_conn_rate_ind(struct ll_conn *conn, struct proc_ctx *ctx,
					   uint8_t evt, void *param)
{
	switch (evt) {
	case RP_CR_EVT_CONN_RATE_IND:
		llcp_pdu_decode_conn_rate_ind(ctx, (struct pdu_data *)param);

		if (!conn_rate_ind_is_valid(ctx) ||
		    (ctx->data.conn_rate.interval < CONN_RATE_INTERVAL_LOCAL_MIN)) {
			conn->llcp_terminate.reason_final = BT_HCI_ERR_INVALID_LL_PARAM;
			rp_cr_complete(conn, ctx);
			break;
		}

		if (!is_instant_not_passed(ctx->data.conn_rate.instant,
					   ull_conn_event_counter(conn))) {
			conn->llcp_terminate.reason_final = BT_HCI_ERR_INSTANT_PASSED;
			rp_cr_complete(conn, ctx);
			break;
		}

		/* Keep RX node to use for NTF */
		llcp_rx_node_retain(ctx);

		ctx->rx_opcode = PDU_DATA_LLCTRL_TYPE_UNUSED;
		ctx->state = RP_CR_STATE_WAIT_INSTANT;

		/* In case the instant is reached in this connection event */
		rp_cr_check_instant(conn, ctx, ull_conn_event_counter(conn));
		break;
	default:
		break;
	}
}
#endif /* CONFIG_BT_PERIPHERAL */

static void rp_cr_st_idle(struct ll_conn *conn, struct proc_ctx *ctx, uint8_t evt, void *param)
{
	switch (evt) {
	case RP_CR_EVT_RUN:
		switch (conn->lll.role) {
#if defined(CONFIG_BT_CENTRAL)
		case BT_HCI_ROLE_CENTRAL:
			ctx->state = RP_CR_STATE_WAIT_RX_CONN_RATE_REQ;
			break;
#endif /* CONFIG_BT_CENTRAL */
#if defined(CONFIG_BT_PERIPHERAL)
		case BT_HCI_ROLE_PERIPHERAL:
			ctx->state = RP_CR_STATE_WAIT_RX_CONN_RATE_IND;
			break;
#endif /* CONFIG_BT_PERIPHERAL */
		default:
			LL_ASSERT_DBG(0);
			break;
		}
		break;
	default:
		break;
	}
}

static void rp_cr_execute_fsm(struct ll_conn *conn, struct proc_ctx *ctx, uint8_t evt,
			      void *param)
{
	switch (ctx->state) {
	case RP_CR_STATE_IDLE:
		rp_cr_st_idle(conn, ctx, evt, param);
		break;
#if defined(CONFIG_BT_CENTRAL)
	case RP_CR_STATE_WAIT_RX_CONN_RATE_REQ:
		rp_cr_st_wait_rx_conn_rate_req(conn, ctx, evt, param);
		break;
	case RP_CR_STATE_WAIT_TX_CONN_RATE_IND:
		if (evt == RP_CR_EVT_RUN) {
			rp_cr_send_conn_rate_ind(conn, ctx);
		}
		break;
	case RP_CR_STATE_WAIT_TX_REJECT_EXT_IND:
		if (evt == RP_CR_EVT_RUN) {
			rp_cr_send_reject_ext_ind(conn, ctx);
		}
		break;
#endif /* CONFIG_BT_CENTRAL */
#if defined(CONFIG_BT_PERIPHERAL)
	case RP_CR_STATE_WAIT_RX_CONN_RATE_IND:
		rp_cr_st_wait_rx_conn_rate_ind(conn, ctx, evt, param);
		break;
#endif /* CONFIG_BT_PERIPHERAL */
	case RP_CR_STATE_WAIT_INSTANT:
		if (evt == RP_CR_EVT_RUN) {
			rp_cr_check_instant(conn, ctx, ull_conn_event_counter_at_prepare(conn));
		}
		break;
	default:
		LL_ASSERT_DBG(0);
		break;
	}
}

void llcp_rp_conn_rate_rx(struct ll_conn *conn, struct proc_ctx *ctx, struct node_rx_pdu *rx)
{
	struct pdu_data *pdu = (struct pdu_data *)rx->pdu;

	switch (pdu->llctrl.opcode) {
	case PDU_DATA_LLCTRL_TYPE_CONN_RATE_REQ:
		rp_cr_execute_fsm(conn, ctx, RP_CR_EVT_CONN_RATE_REQ, pdu);
		break;
	case PDU_DATA_LLCTRL_TYPE_CONN_RATE_IND:
		rp_cr_execute_fsm(conn, ctx, RP_CR_EVT_CONN_RATE_IND, pdu);
		break;
	default:
		/* Invalid PDU received, terminate connection */
		conn->llcp_terminate.reason_final = BT_HCI_ERR_LMP_PDU_NOT_ALLOWED;
		rp_cr_complete(conn, ctx);
		break;
	}
}

void llcp_rp_conn_rate_tx_ack(struct ll_conn *conn, struct proc_ctx *ctx, struct node_tx *tx)
{
	/* Nothing to do, the parameters are applied at the instant */
}

void llcp_rp_conn_rate_init_proc(struct proc_ctx *ctx)
{
	ctx->state = RP_CR_STATE_IDLE;
}

void llcp_rp_conn_rate_run(struct ll_conn *conn, struct proc_ctx *ctx, void *param)
{
	rp_cr_execute_fsm(conn, ctx, RP_CR_EVT_RUN, param);
}
