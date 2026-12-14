/*
 * Copyright (c) 2018-2021 Nordic Semiconductor ASA
 * SPDX-FileCopyrightText: Copyright (c) 2026 Silicon Laboratories Inc.
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdint.h>
#include <stdbool.h>
#include <limits.h>
#include <stddef.h>
#include <string.h>

#include <zephyr/toolchain.h>
#include <zephyr/sys/util.h>
#include <zephyr/bluetooth/hci_types.h>

#include "hal/ccm.h"
#include "hal/radio.h"
#include "hal/ticker.h"

#include "util/util.h"
#include "util/mem.h"
#include "util/memq.h"
#include "util/mayfly.h"
#include "util/dbuf.h"

#include "ticker/ticker.h"

#include "pdu_df.h"
#include "pdu_vendor.h"
#include "pdu.h"

#include "lll.h"
#include "lll_clock.h"
#include "lll_adv_types.h"
#include "lll_adv.h"
#include "lll_adv_pdu.h"
#include "lll_df_types.h"
#include "lll_conn.h"
#include "lll_filter.h"

#include "lll_internal.h"
#include "lll_tim_internal.h"
#include "lll_radio.h"
#include "lll_addr.h"

#include "hal/debug.h"

/* The gap before the PDU on the next channel, the ramp up time of a fast
 * ramping radio.
 */
#define ADV_CHAN_SWITCH_US 40U

static void isr_tx(const struct lll_radio_evt *e, void *param);

static struct {
	struct nbr_pkt_cfg cfg;
	const struct lll_filter *filter;
	bool resolve;
	uint32_t ticks_ref;
} evt;

int lll_adv_init(void)
{
	return lll_adv_pdu_init_reset();
}

int lll_adv_reset(void)
{
	return lll_adv_pdu_init_reset();
}

#if defined(CONFIG_BT_PERIPHERAL)
/* The advertising stops once connected, so its events in the prepare pipeline
 * are aborted too.
 */
static void event_close_all(struct lll_adv *lll)
{
	static memq_link_t link;
	static struct mayfly mfy = {0, 0, &link, NULL, lll_disable};
	uint32_t ret;

	lll_isr_cleanup(lll);

	mfy.param = lll;
	ret = mayfly_enqueue(TICKER_USER_ID_LLL, TICKER_USER_ID_LLL, 1U, &mfy);
	LL_ASSERT_ERR(ret == 0U);
}

static int connect_ind_report(struct lll_adv *lll, const struct lll_radio_evt *e,
			      const struct lll_addr_match *match, uint8_t rl_idx)
{
	struct node_rx_ftr *ftr;
	struct node_rx_pdu *rx;

	/* One more for the channel selection algorithm report */
	rx = ull_pdu_rx_alloc_peek(IS_ENABLED(CONFIG_BT_CTLR_CHAN_SEL_2) ? 4U : 3U);
	if (rx == NULL) {
		return -ENOBUFS;
	}

#if defined(CONFIG_BT_CTLR_CONN_RSSI)
	lll->conn->rssi_latest = lll_rssi_get(e->rssi);
#endif /* CONFIG_BT_CTLR_CONN_RSSI */

	/* Stop further LLL radio events */
	lll->conn->periph.initiated = 1U;

	/* The CONNECT_IND is in the node rx PDU */
	rx = ull_pdu_rx_alloc();

	rx->hdr.type = NODE_RX_TYPE_CONNECTION;
	rx->hdr.handle = LLL_HANDLE_INVALID;

	ftr = &rx->rx_ftr;
	ftr->param = lll;
	ftr->ticks_anchor = evt.ticks_ref;
	ftr->radio_end_us = e->ts_end - HAL_TICKER_TICKS_TO_US(evt.ticks_ref);

#if defined(CONFIG_BT_CTLR_PRIVACY)
	ftr->rl_idx = (match->irkmatch_ok != 0U) ? rl_idx : FILTER_IDX_NONE;
#else /* !CONFIG_BT_CTLR_PRIVACY */
	ARGS_UNUSED(match, rl_idx);
#endif /* !CONFIG_BT_CTLR_PRIVACY */

	if (IS_ENABLED(CONFIG_BT_CTLR_CHAN_SEL_2)) {
		ftr->extra = ull_pdu_rx_alloc();
	}

	ull_rx_put_sched(rx->hdr.link, rx);

	return 0;
}
#endif /* CONFIG_BT_PERIPHERAL */

static int scan_req_report(struct lll_adv *lll, const struct lll_radio_evt *e, uint8_t rl_idx)
{
	struct node_rx_pdu *node_rx;

	node_rx = ull_pdu_rx_alloc_peek(3);
	if (node_rx == NULL) {
		return -ENOBUFS;
	}
	(void)ull_pdu_rx_alloc();

	/* The SCAN_REQ is in the node rx PDU */
	node_rx->hdr.type = NODE_RX_TYPE_SCAN_REQ;
	node_rx->hdr.handle = ull_adv_lll_handle_get(lll);

	node_rx->rx_ftr.rssi = lll_rssi_get(e->rssi);

#if defined(CONFIG_BT_CTLR_PRIVACY)
	node_rx->rx_ftr.rl_idx = rl_idx;
#else /* !CONFIG_BT_CTLR_PRIVACY */
	ARG_UNUSED(rl_idx);
#endif /* !CONFIG_BT_CTLR_PRIVACY */

	ull_rx_put_sched(node_rx->hdr.link, node_rx);

	return 0;
}

static void chan_tx(struct lll_adv *lll, uint32_t at)
{
	struct pdu_adv *pdu;
	uint8_t chan;
	uint8_t upd;

	chan = find_lsb_set(lll->chan_map_curr);
	LL_ASSERT_DBG(chan != 0U);

	lll->chan_map_curr &= (lll->chan_map_curr - 1U);

	evt.cfg.freq_mhz = lll_radio_freq_get(36U + chan);

	upd = 0U;
	pdu = lll_adv_data_latest_get(lll, &upd);
	LL_ASSERT_DBG(pdu != NULL);

	if (pdu->type != PDU_ADV_TYPE_NONCONN_IND) {
		struct pdu_adv *scan_pdu;

		/* Also picks up an update of the scan response */
		scan_pdu = lll_adv_scan_rsp_latest_get(lll, &upd);
		LL_ASSERT_DBG(scan_pdu != NULL);

		/* A new advertising or scan response PDU gets the AdvA of the
		 * advertising PDU, which can be a new resolvable private address.
		 */
		if (IS_ENABLED(CONFIG_BT_CTLR_PRIVACY) && (upd != 0U)) {
			(void)memcpy(&scan_pdu->scan_rsp.addr[0], &pdu->adv_ind.addr[0],
				     BDADDR_SIZE);
		}
	}

	lll_radio_tx(&evt.cfg, at, pdu, isr_tx, lll);
}

/* Connectable advertising that is being disabled, which the ULL flags from
 * thread context.
 */
static bool is_cancelled(const struct lll_adv *lll)
{
#if defined(CONFIG_BT_PERIPHERAL)
	return (lll->conn != NULL) && (lll->conn->periph.cancelled != 0U);
#else /* !CONFIG_BT_PERIPHERAL */
	ARG_UNUSED(lll);

	return false;
#endif /* !CONFIG_BT_PERIPHERAL */
}

static void isr_done(const struct lll_radio_evt *e, void *param)
{
	struct lll_adv *lll = param;

	ARG_UNUSED(e);

#if defined(CONFIG_BT_PERIPHERAL)
	/* High duty cycle directed advertising goes on until it is preempted
	 * or stopped.
	 */
	if (!IS_ENABLED(CONFIG_BT_CTLR_LOW_LAT) && (lll->is_hdcd != 0U) &&
	    (lll->chan_map_curr == 0U)) {
		lll->chan_map_curr = lll->chan_map;
	}
#endif /* CONFIG_BT_PERIPHERAL */

	if ((lll->chan_map_curr != 0U) && !is_cancelled(lll)) {
		chan_tx(lll, lll_radio_now() + ADV_CHAN_SWITCH_US);

		return;
	}

	if (IS_ENABLED(CONFIG_BT_CTLR_ADV_INDICATION)) {
		struct node_rx_pdu *node_rx = ull_pdu_rx_alloc_peek(3);

		if (node_rx != NULL) {
			(void)ull_pdu_rx_alloc();

			node_rx->hdr.type = NODE_RX_TYPE_ADV_INDICATION;

			ull_rx_put_sched(node_rx->hdr.link, node_rx);
		}
	}

#if defined(CONFIG_BT_CTLR_JIT_SCHEDULING)
	struct event_done_extra *extra;

	extra = ull_done_extra_type_set(EVENT_DONE_EXTRA_TYPE_ADV);
	LL_ASSERT_ERR(extra != NULL);
#endif /* CONFIG_BT_CTLR_JIT_SCHEDULING */

	lll_isr_cleanup(lll);
}

static int isr_rx_pdu(struct lll_adv *lll, const struct lll_radio_evt *e, struct pdu_adv *pdu_rx,
		      const struct lll_addr_match *match)
{
	struct pdu_adv *adv_pdu;
	uint8_t *tgt_addr;
	uint8_t tx_addr;
	uint8_t rx_addr;
	uint8_t rl_idx;
	uint8_t *addr;

	/* An IRK match implies address resolution enabled */
	if (IS_ENABLED(CONFIG_BT_CTLR_PRIVACY) && (match->irkmatch_ok != 0U)) {
		rl_idx = ull_filter_lll_rl_irk_idx(match->irkmatch_id);
	} else {
		rl_idx = FILTER_IDX_NONE;
	}

	adv_pdu = lll_adv_data_curr_get(lll);

	addr = adv_pdu->adv_ind.addr;
	tx_addr = adv_pdu->tx_addr;
	rx_addr = adv_pdu->rx_addr;

	if (adv_pdu->type == PDU_ADV_TYPE_DIRECT_IND) {
		tgt_addr = adv_pdu->direct_ind.tgt_addr;
	} else {
		tgt_addr = NULL;
	}

	if ((pdu_rx->type == PDU_ADV_TYPE_SCAN_REQ) &&
	    (pdu_rx->len == sizeof(struct pdu_adv_scan_req)) && (tgt_addr == NULL) &&
	    lll_adv_scan_req_check(lll, pdu_rx, tx_addr, addr, rx_addr, tgt_addr,
				   match->devmatch_ok, &rl_idx)) {
		if (IS_ENABLED(CONFIG_BT_CTLR_SCAN_REQ_NOTIFY)) {
			int err;

			/* Without a report, the scan response is not transmitted */
			err = scan_req_report(lll, e, rl_idx);
			if (err != 0) {
				return err;
			}
		}

		lll_radio_tx(&evt.cfg, e->ts_end + EVENT_IFS_US, lll_adv_scan_rsp_curr_get(lll),
			     isr_done, lll);

		return 0;
	}

#if defined(CONFIG_BT_PERIPHERAL)
	/* A CONNECT_IND is not accepted once the advertising is being disabled,
	 * so that the thread which set the cancelled flag does not race with
	 * the initiated flag set here. The initiator then sees a connection
	 * that fails to be established.
	 */
	if ((pdu_rx->type == PDU_ADV_TYPE_CONNECT_IND) &&
	    (pdu_rx->len == sizeof(struct pdu_adv_connect_ind)) && (lll->conn != NULL) &&
	    (lll->conn->periph.cancelled == 0U) &&
	    lll_adv_connect_ind_check(lll, pdu_rx, tx_addr, addr, rx_addr, tgt_addr,
				      match->devmatch_ok, &rl_idx)) {
		int err;

		err = connect_ind_report(lll, e, match, rl_idx);
		if (err != 0) {
			return err;
		}

		event_close_all(lll);

		return 0;
	}
#endif /* CONFIG_BT_PERIPHERAL */

	return -EINVAL;
}

static void isr_rx(const struct lll_radio_evt *e, void *param)
{
	struct lll_adv *lll = param;

	if (e->status == NBR_STATUS_OK) {
		struct node_rx_pdu *node_rx;
		struct lll_addr_match match;
		struct pdu_adv *pdu_rx;
		int err;

		node_rx = ull_pdu_rx_alloc_peek(1);
		LL_ASSERT_DBG(node_rx != NULL);

		pdu_rx = (void *)node_rx->pdu;
		lll_addr_match(pdu_rx, evt.filter, evt.resolve, &match);

		err = isr_rx_pdu(lll, e, pdu_rx, &match);
		if (err == 0) {
			return;
		}
	}

	isr_done(e, lll);
}

static void isr_tx(const struct lll_radio_evt *e, void *param)
{
	struct node_rx_pdu *node_rx;
	struct lll_adv *lll = param;
	struct pdu_adv *pdu;

	pdu = lll_adv_data_curr_get(lll);
	if ((e->status != NBR_STATUS_OK) || (pdu->type == PDU_ADV_TYPE_NONCONN_IND)) {
		isr_done(e, lll);
		return;
	}

	node_rx = ull_pdu_rx_alloc_peek(1);
	LL_ASSERT_DBG(node_rx != NULL);

	lll_radio_rx(&evt.cfg, lll_radio_tifs_rx_start(e->ts_end, EVENT_IFS_US),
		     lll_radio_tifs_rx_window(PHY_1M), node_rx->pdu, isr_rx, lll);
}

static int prepare_cb(struct lll_prepare_param *p)
{
	struct lll_adv *lll = p->param;
	uint32_t overhead;
	uint32_t start_us;
	int err;

	DEBUG_RADIO_START_A(1);

#if defined(CONFIG_BT_PERIPHERAL)
	/* Not started once a connection is being established, or when
	 * connectable advertising is being disabled.
	 */
	if (unlikely((lll->conn != NULL) && ((lll->conn->periph.initiated != 0U) ||
					     (lll->conn->periph.cancelled != 0U)))) {
		lll_event_abort(lll);

		return 0;
	}
#endif /* CONFIG_BT_PERIPHERAL */

	overhead = lll_preempt_calc(p);
	if (overhead != 0U) {
		LL_ASSERT_OVERHEAD(overhead);

		lll_event_abort(lll);

		return -ECANCELED;
	}

	evt.cfg.aa = PDU_AC_ACCESS_ADDR;
	evt.cfg.crc_init = PDU_AC_CRC_IV;
	evt.cfg.phy = NBR_PHY_1M;
	evt.cfg.max_len = PDU_AC_LEG_PAYLOAD_SIZE_MAX;
#if defined(CONFIG_BT_CTLR_TX_PWR_DYNAMIC_CONTROL)
	evt.cfg.tx_power = lll->tx_pwr_lvl;
#else /* !CONFIG_BT_CTLR_TX_PWR_DYNAMIC_CONTROL */
	evt.cfg.tx_power = RADIO_TXP_DEFAULT;
#endif /* !CONFIG_BT_CTLR_TX_PWR_DYNAMIC_CONTROL */

	/* With address resolution enabled, the filter has the identity
	 * addresses of the resolving list, or of the Filter Accept List when
	 * it is used.
	 */
	evt.filter = NULL;
	evt.resolve = false;
	if (IS_ENABLED(CONFIG_BT_CTLR_PRIVACY) && ull_filter_lll_rl_enabled()) {
		evt.filter = ull_filter_lll_get(lll->filter_policy != 0U);
		evt.resolve = true;
	} else if (IS_ENABLED(CONFIG_BT_CTLR_FILTER_ACCEPT_LIST) && (lll->filter_policy != 0U)) {
		evt.filter = ull_filter_lll_get(true);
	} else {
		/* No filter */
	}

	start_us = lll_event_start_get(p, &evt.ticks_ref);

	lll->chan_map_curr = lll->chan_map;
	chan_tx(lll, start_us);

	err = lll_prepare_done(lll);
	LL_ASSERT_ERR(err == 0);

	DEBUG_RADIO_START_A(1);

	return 0;
}

#if defined(CONFIG_BT_PERIPHERAL)
static int resume_prepare_cb(struct lll_prepare_param *p)
{
	lll_resume_param_set(p);

	return prepare_cb(p);
}
#endif /* CONFIG_BT_PERIPHERAL */

static int is_abort_cb(void *next, void *curr, lll_prepare_cb_t *resume_cb)
{
#if defined(CONFIG_BT_PERIPHERAL)
	struct lll_adv *lll = curr;

	if (next != curr) {
		/* High duty cycle directed advertising is resumed after the
		 * event that preempts it.
		 */
		if (lll->is_hdcd != 0U) {
			int err;

			*resume_cb = resume_prepare_cb;

			/* Keep the HF clock on until the resume */
			err = lll_hfclock_on();
			LL_ASSERT_ERR(err >= 0);

			return -EAGAIN;
		}

		return -ECANCELED;
	}

	/* A directed advertising event continues over its next prepare */
	if (lll_adv_data_curr_get(lll)->type == PDU_ADV_TYPE_DIRECT_IND) {
		return 0;
	}
#else /* !CONFIG_BT_PERIPHERAL */
	ARGS_UNUSED(next, curr, resume_cb);
#endif /* !CONFIG_BT_PERIPHERAL */

	/* Cutting any other advertising event short only delays the
	 * advertising, so it gives way and is not resumed.
	 */
	return -ECANCELED;
}

void lll_adv_prepare(void *param)
{
	int err;

	err = lll_hfclock_on();
	LL_ASSERT_ERR(err >= 0);

	err = lll_prepare(is_abort_cb, lll_abort_cb, prepare_cb, 0, param);
	LL_ASSERT_ERR((err == 0) || (err == -EINPROGRESS));
}
