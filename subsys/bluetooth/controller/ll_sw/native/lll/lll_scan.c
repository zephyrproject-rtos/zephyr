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
#include <zephyr/bluetooth/addr.h>
#include <zephyr/bluetooth/hci_types.h>

#include "hal/ccm.h"
#include "hal/radio.h"
#include "hal/ticker.h"

#include "util/util.h"
#include "util/memq.h"
#include "util/mayfly.h"
#include "util/dbuf.h"

#include "ticker/ticker.h"

#include "pdu_df.h"
#include "pdu_vendor.h"
#include "pdu.h"

#include "lll.h"
#include "lll_vendor.h"
#include "lll_clock.h"
#include "lll_df_types.h"
#include "lll_scan.h"
#include "lll_conn.h"
#include "lll_filter.h"
#include "lll_sched.h"

#include "lll_internal.h"
#include "lll_tim_internal.h"
#include "lll_radio.h"
#include "lll_addr.h"

#include "hal/debug.h"

#define ADV_CHAN_MAX 3U

static void isr_rx(const struct lll_radio_evt *e, void *param);

static struct {
	struct nbr_pkt_cfg cfg;
	const struct lll_filter *filter;
	bool resolve;

	/* The times reported to the ULL for a connection are relative to the
	 * current scan window.
	 */
	uint32_t ticks_ref;

	struct pdu_adv pdu_tx;
} evt;

int lll_scan_init(void)
{
	return 0;
}

int lll_scan_reset(void)
{
	return 0;
}

static void ticker_stop_cb(uint32_t ticks_at_expire, uint32_t ticks_drift, uint32_t remainder,
			   uint16_t lazy, uint8_t force, void *param)
{
	static memq_link_t link;
	static struct mayfly mfy = {0, 0, &link, NULL, lll_disable};
	uint32_t ret;

	ARGS_UNUSED(ticks_at_expire, ticks_drift, remainder, lazy, force);

	mfy.param = param;
	ret = mayfly_enqueue(TICKER_USER_ID_ULL_HIGH, TICKER_USER_ID_LLL, 0U, &mfy);
	LL_ASSERT_ERR(ret == 0U);
}

static void ticker_op_start_cb(uint32_t status, void *param)
{
	ARG_UNUSED(param);

	LL_ASSERT_ERR(status == TICKER_STATUS_SUCCESS);
}

static void isr_done_cleanup(const struct lll_radio_evt *e, void *param)
{
	struct lll_scan *lll;
	bool is_resume;

	ARG_UNUSED(e);

	/* Nothing to clean up when the event has been reported done already */
	if (lll_is_done(param, &is_resume)) {
		return;
	}

	lll = param;
	lll->chan++;
	if (lll->chan == ADV_CHAN_MAX) {
		lll->chan = 0U;
	}

	/* Scanner stop can expire while here in this ISR.
	 * Deferred attempt to stop can fail as it would have
	 * expired, hence ignore failure.
	 */
	(void)ticker_stop(TICKER_INSTANCE_ID_CTLR, TICKER_USER_ID_LLL, TICKER_ID_SCAN_STOP, NULL,
			  NULL);

	if (IS_ENABLED(CONFIG_BT_CTLR_SCAN_INDICATION)) {
		struct node_rx_pdu *node_rx;

		/* Check if there are enough free node rx available:
		 * 1. For generating this scan indication
		 * 2. Keep one available free for reception of ACL connection
		 *    Rx data
		 * 3. Keep one available free for reception on ACL connection
		 *    to NACK the PDU
		 */
		node_rx = ull_pdu_rx_alloc_peek(3);
		if (node_rx != NULL) {
			(void)ull_pdu_rx_alloc();

			node_rx->hdr.type = NODE_RX_TYPE_SCAN_INDICATION;

			ull_rx_put_sched(node_rx->hdr.link, node_rx);
		}
	}

	/* Have the scan events in the prepare pipeline aborted too when the scan
	 * is to stop, as on connection setup.
	 */
	if (lll->is_stop != 0U) {
		static memq_link_t link;
		static struct mayfly mfy = {0, 0, &link, NULL, lll_disable};
		uint32_t ret;

		mfy.param = param;

		ret = mayfly_enqueue(TICKER_USER_ID_LLL, TICKER_USER_ID_LLL, 1U, &mfy);
		LL_ASSERT_ERR(ret == 0U);
	}

	lll_isr_cleanup(param);
}

static int isr_rx_scan_report(const struct lll_radio_evt *e, uint8_t irkmatch_ok, uint8_t rl_idx,
			      bool dir_report)
{
	struct node_rx_pdu *node_rx;

	node_rx = ull_pdu_rx_alloc_peek(3);
	if (node_rx == NULL) {
		return -ENOBUFS;
	}
	(void)ull_pdu_rx_alloc();

	/* The advertising PDU or scan response is in the node rx */
	node_rx->hdr.handle = LLL_HANDLE_INVALID;
	node_rx->hdr.type = NODE_RX_TYPE_REPORT;

	node_rx->rx_ftr.rssi = lll_rssi_get(e->rssi);

#if defined(CONFIG_BT_CTLR_PRIVACY)
	node_rx->rx_ftr.rl_idx = (irkmatch_ok != 0U) ? rl_idx : FILTER_IDX_NONE;
#else /* !CONFIG_BT_CTLR_PRIVACY */
	ARGS_UNUSED(irkmatch_ok, rl_idx);
#endif /* !CONFIG_BT_CTLR_PRIVACY */

#if defined(CONFIG_BT_CTLR_EXT_SCAN_FP)
	node_rx->rx_ftr.direct = dir_report;
#else /* !CONFIG_BT_CTLR_EXT_SCAN_FP */
	ARG_UNUSED(dir_report);
#endif /* !CONFIG_BT_CTLR_EXT_SCAN_FP */

	ull_rx_put_sched(node_rx->hdr.link, node_rx);

	return 0;
}

/* The Rx goes on until a PDU is received or the scan window closes */
static void rx(struct lll_scan *lll, uint32_t start)
{
	struct node_rx_pdu *node_rx;

	node_rx = ull_pdu_rx_alloc_peek(1);
	LL_ASSERT_DBG(node_rx != NULL);

	evt.cfg.freq_mhz = lll_radio_freq_get(37U + lll->chan);

	lll_radio_rx(&evt.cfg, start, 0U, node_rx->pdu, isr_rx, lll);
}

static void rx_restart(struct lll_scan *lll)
{
	lll->state = 0U;

	rx(lll, lll_radio_now() + 1U);
}

/* Only the scan response of the advertiser the SCAN_REQ was sent to */
static bool scan_rsp_check(const struct lll_scan *lll, const struct pdu_adv *pdu)
{
	return (pdu->type == PDU_ADV_TYPE_SCAN_RSP) &&
	       (pdu->len >= offsetof(struct pdu_adv_scan_rsp, data)) &&
	       (pdu->len <= sizeof(struct pdu_adv_scan_rsp)) && (lll->state != 0U) &&
	       (evt.pdu_tx.rx_addr == pdu->tx_addr) &&
	       (memcmp(&evt.pdu_tx.scan_req.adv_addr[0], &pdu->scan_rsp.addr[0], BDADDR_SIZE) == 0);
}

static void isr_tx(const struct lll_radio_evt *e, void *param)
{
	struct lll_scan *lll = param;
	struct node_rx_pdu *node_rx;

	if (e->status != NBR_STATUS_OK) {
		rx_restart(lll);

		return;
	}

	node_rx = ull_pdu_rx_alloc_peek(1);
	LL_ASSERT_DBG(node_rx != NULL);

	lll_radio_rx(&evt.cfg, lll_radio_tifs_rx_start(e->ts_end, EVENT_IFS_US),
		     lll_radio_tifs_rx_window(PHY_1M), node_rx->pdu, isr_rx, lll);
}

static bool adv_ind_len_check(const struct pdu_adv *pdu)
{
	return (pdu->len >= offsetof(struct pdu_adv_adv_ind, data)) &&
	       (pdu->len <= sizeof(struct pdu_adv_adv_ind));
}

#if defined(CONFIG_BT_CENTRAL)
static bool init_pdu_check(const struct lll_scan *lll, const struct pdu_adv *pdu, uint8_t rl_idx)
{
	if (((lll->filter_policy & SCAN_FP_FILTER) == 0U) &&
	    !lll_scan_adva_check(lll, pdu->tx_addr, pdu->adv_ind.addr, rl_idx)) {
		return false;
	}

	if (pdu->type == PDU_ADV_TYPE_ADV_IND) {
		return adv_ind_len_check(pdu);
	}

	return (pdu->type == PDU_ADV_TYPE_DIRECT_IND) &&
	       (pdu->len == sizeof(struct pdu_adv_direct_ind)) &&
	       lll_scan_tgta_check(lll, true, pdu->rx_addr, pdu->direct_ind.tgt_addr, rl_idx, NULL);
}

/* Whether a CONNECT_IND in reply to a PDU that ended at pdu_end_us, relative
 * to the start of the scan window, is over before the window is.
 */
static bool connect_ind_fits(const struct lll_scan *lll, uint32_t pdu_end_us)
{
	const struct ull_hdr *ull = HDR_LLL2ULL(lll);
	uint32_t conn_ind_us;

	if (lll->ticks_window == 0U) {
		/* Continuous scanning has a window per scan interval */
		pdu_end_us %= lll->interval * SCAN_INT_UNIT_US;
	}

	/* What follows the received PDU: the inter frame space and the
	 * CONNECT_IND, with a margin for the resolution of the ticker.
	 */
	conn_ind_us = EVENT_IFS_US + PDU_AC_MAX_US(sizeof(struct pdu_adv_connect_ind), PHY_1M) +
		      EVENT_TICKER_RES_MARGIN_US;

	if (pdu_end_us >
	    (HAL_TICKER_TICKS_TO_US(ull->ticks_slot) - EVENT_OVERHEAD_START_US - conn_ind_us)) {
		return false;
	}

	/* A finite scan window is closed by the scan stop ticker, which counts
	 * from EVENT_OVERHEAD_START_US before the start of the window.
	 */
	return (lll->ticks_window == 0U) ||
	       (pdu_end_us <= (HAL_TICKER_TICKS_TO_US(lll->ticks_window) - EVENT_OVERHEAD_START_US -
			       conn_ind_us));
}

static int isr_rx_init(struct lll_scan *lll, const struct lll_radio_evt *e,
		       struct pdu_adv *pdu_adv_rx, const struct lll_addr_match *match,
		       uint8_t rl_idx)
{
	struct node_rx_ftr *ftr;
	struct node_rx_pdu *rx;
	struct pdu_adv *pdu_tx;
	uint32_t conn_space_us;
	uint32_t pdu_end_us;
	uint8_t init_tx_addr;
	uint8_t *init_addr;
	uint8_t chan_sel;
#if defined(CONFIG_BT_CTLR_PRIVACY)
	bt_addr_t *lrpa;
#endif /* CONFIG_BT_CTLR_PRIVACY */

	/* One more for the channel selection algorithm report */
	rx = ull_pdu_rx_alloc_peek(IS_ENABLED(CONFIG_BT_CTLR_CHAN_SEL_2) ? 4U : 3U);
	if (rx == NULL) {
		return -ENOBUFS;
	}

	pdu_end_us = e->ts_end - HAL_TICKER_TICKS_TO_US(evt.ticks_ref);
	if (!connect_ind_fits(lll, pdu_end_us)) {
		return -ETIME;
	}

	/* InitA is the local resolvable private address for the peer, if any */
	init_tx_addr = lll->init_addr_type;
	init_addr = lll->init_addr;
#if defined(CONFIG_BT_CTLR_PRIVACY)
	lrpa = ull_filter_lll_lrpa_get(rl_idx);
	if ((lll->rpa_gen != 0U) && (lrpa != NULL)) {
		init_tx_addr = 1U;
		init_addr = lrpa->val;
	}
#endif /* CONFIG_BT_CTLR_PRIVACY */

	pdu_tx = &evt.pdu_tx;
	pdu_tx->rfu = 0U;
	lll_scan_prepare_connect_req(lll, pdu_tx, PHY_LEGACY, pdu_end_us, lll->conn_win_offset_us,
				     pdu_adv_rx->tx_addr, pdu_adv_rx->adv_ind.addr, init_tx_addr,
				     init_addr, &conn_space_us);

	/* The end of the CONNECT_IND closes the event */
	lll_radio_tx(&evt.cfg, e->ts_end + EVENT_IFS_US, pdu_tx, isr_done_cleanup, lll);

#if defined(CONFIG_BT_CTLR_CONN_RSSI)
	lll->conn->rssi_latest = lll_rssi_get(e->rssi);
#endif /* CONFIG_BT_CTLR_CONN_RSSI */

	/* Stop further connection initiation */
	lll->conn->central.initiated = 1U;

	/* Stop further initiating events */
	lll->is_stop = 1U;

	rx = ull_pdu_rx_alloc();

	rx->hdr.type = NODE_RX_TYPE_CONNECTION;
	rx->hdr.handle = LLL_HANDLE_INVALID;

	/* The ULL gets the CONNECT_IND that is sent in place of the received
	 * PDU, with the channel selection bit of the received PDU.
	 */
	chan_sel = pdu_adv_rx->chan_sel;
	(void)memcpy(rx->pdu, pdu_tx,
		     offsetof(struct pdu_adv, connect_ind) + sizeof(struct pdu_adv_connect_ind));
	pdu_adv_rx = (void *)rx->pdu;
	pdu_adv_rx->chan_sel = chan_sel;

	ftr = &rx->rx_ftr;
	ftr->param = lll;
	ftr->ticks_anchor = evt.ticks_ref;
	ftr->radio_end_us = conn_space_us;

#if defined(CONFIG_BT_CTLR_PRIVACY)
	ftr->rl_idx = (match->irkmatch_ok != 0U) ? rl_idx : FILTER_IDX_NONE;
	ftr->lrpa_used = (lll->rpa_gen != 0U) && (lrpa != NULL);
#else /* !CONFIG_BT_CTLR_PRIVACY */
	ARGS_UNUSED(match, rl_idx);
#endif /* !CONFIG_BT_CTLR_PRIVACY */

	if (IS_ENABLED(CONFIG_BT_CTLR_CHAN_SEL_2)) {
		ftr->extra = ull_pdu_rx_alloc();
	}

	ull_rx_put_sched(rx->hdr.link, rx);

	return 0;
}
#endif /* CONFIG_BT_CENTRAL */

static bool scan_req_pdu_check(const struct lll_scan *lll, const struct pdu_adv *pdu)
{
	return ((pdu->type == PDU_ADV_TYPE_ADV_IND) || (pdu->type == PDU_ADV_TYPE_SCAN_IND)) &&
	       adv_ind_len_check(pdu) && (lll->type != 0U) && (lll->state == 0U);
}

static int isr_rx_scan_req(struct lll_scan *lll, const struct lll_radio_evt *e,
			   const struct pdu_adv *pdu_adv_rx, const struct lll_addr_match *match,
			   uint8_t rl_idx)
{
	struct pdu_adv *pdu_tx;
#if defined(CONFIG_BT_CTLR_PRIVACY)
	bt_addr_t *lrpa;
#endif /* CONFIG_BT_CTLR_PRIVACY */
	int err;

	err = isr_rx_scan_report(e, match->irkmatch_ok, rl_idx, false);
	if (err != 0) {
		return err;
	}

	pdu_tx = &evt.pdu_tx;
	pdu_tx->type = PDU_ADV_TYPE_SCAN_REQ;
	pdu_tx->rfu = 0U;
	pdu_tx->chan_sel = 0U;
	pdu_tx->tx_addr = lll->init_addr_type;
	pdu_tx->rx_addr = pdu_adv_rx->tx_addr;
	pdu_tx->len = sizeof(struct pdu_adv_scan_req);
	(void)memcpy(&pdu_tx->scan_req.scan_addr[0], &lll->init_addr[0], BDADDR_SIZE);
#if defined(CONFIG_BT_CTLR_PRIVACY)
	/* ScanA is the local resolvable private address for the peer, if any */
	lrpa = ull_filter_lll_lrpa_get(rl_idx);
	if ((lll->rpa_gen != 0U) && (lrpa != NULL)) {
		pdu_tx->tx_addr = 1U;
		(void)memcpy(&pdu_tx->scan_req.scan_addr[0], lrpa->val, BDADDR_SIZE);
	}
#endif /* CONFIG_BT_CTLR_PRIVACY */
	(void)memcpy(&pdu_tx->scan_req.adv_addr[0], &pdu_adv_rx->adv_ind.addr[0], BDADDR_SIZE);

	lll->state = 1U;

	lll_radio_tx(&evt.cfg, e->ts_end + EVENT_IFS_US, pdu_tx, isr_tx, lll);

	return 0;
}

static bool report_pdu_check(const struct lll_scan *lll, const struct pdu_adv *pdu, uint8_t rl_idx,
			     bool *dir_report)
{
	if ((pdu->type == PDU_ADV_TYPE_ADV_IND) || (pdu->type == PDU_ADV_TYPE_NONCONN_IND) ||
	    (pdu->type == PDU_ADV_TYPE_SCAN_IND)) {
		return adv_ind_len_check(pdu);
	}

	if (pdu->type == PDU_ADV_TYPE_DIRECT_IND) {
		return (pdu->len == sizeof(struct pdu_adv_direct_ind)) &&
		       lll_scan_tgta_check(lll, false, pdu->rx_addr, pdu->direct_ind.tgt_addr,
					   rl_idx, dir_report);
	}

	return scan_rsp_check(lll, pdu);
}

static int isr_rx_pdu(struct lll_scan *lll, const struct lll_radio_evt *e,
		      struct pdu_adv *pdu_adv_rx, const struct lll_addr_match *match,
		      uint8_t rl_idx)
{
	bool dir_report = false;
	int err;

#if defined(CONFIG_BT_CENTRAL)
	/* An initiator only looks for the advertiser to connect to */
	if (lll->conn != NULL) {
		if ((lll->conn->central.cancelled != 0U) ||
		    !init_pdu_check(lll, pdu_adv_rx, rl_idx)) {
			return -EINVAL;
		}

		return isr_rx_init(lll, e, pdu_adv_rx, match, rl_idx);
	}
#endif /* CONFIG_BT_CENTRAL */

	if (scan_req_pdu_check(lll, pdu_adv_rx)) {
		return isr_rx_scan_req(lll, e, pdu_adv_rx, match, rl_idx);
	}

	if (!report_pdu_check(lll, pdu_adv_rx, rl_idx, &dir_report)) {
		return -EINVAL;
	}

	err = isr_rx_scan_report(e, match->irkmatch_ok, rl_idx, dir_report);
	if (err != 0) {
		return err;
	}

	return -ECANCELED;
}

static void isr_rx(const struct lll_radio_evt *e, void *param)
{
	struct lll_scan *lll = param;
	int err = -EINVAL;

	/* Not when there is no PDU, or one with errors */
	if (e->status == NBR_STATUS_OK) {
		struct node_rx_pdu *node_rx;
		struct lll_addr_match match;
		struct pdu_adv *pdu;
		uint8_t rl_idx;

		node_rx = ull_pdu_rx_alloc_peek(1);
		LL_ASSERT_DBG(node_rx != NULL);

		pdu = (void *)node_rx->pdu;
		lll_addr_match(pdu, evt.filter, evt.resolve, &match);

		if (!IS_ENABLED(CONFIG_BT_CTLR_PRIVACY)) {
			rl_idx = FILTER_IDX_NONE;
		} else if (match.devmatch_ok != 0U) {
			rl_idx = ull_filter_lll_rl_idx((lll->filter_policy & SCAN_FP_FILTER) != 0U,
						       match.devmatch_id);
		} else if (match.irkmatch_ok != 0U) {
			rl_idx = ull_filter_lll_rl_irk_idx(match.irkmatch_id);
		} else {
			rl_idx = FILTER_IDX_NONE;
		}

		if (lll_scan_isr_rx_check(lll, match.irkmatch_ok, match.devmatch_ok, rl_idx)) {
			err = isr_rx_pdu(lll, e, pdu, &match, rl_idx);
			if (err == 0) {
				return;
			}
		}
	}

	if (IS_ENABLED(CONFIG_BT_CTLR_LOW_LAT) && (err == -ECANCELED)) {
		isr_done_cleanup(e, lll);
	} else {
		rx_restart(lll);
	}
}

/* With address resolution enabled, the filter has the identity addresses of
 * the resolving list, or of the Filter Accept List when it is used. Address
 * resolution can be enabled and disabled while passive scanning, so this is
 * set up again for each scan window.
 */
static void filter_setup(const struct lll_scan *lll)
{
	evt.filter = NULL;
	evt.resolve = false;
	if (IS_ENABLED(CONFIG_BT_CTLR_PRIVACY) && ull_filter_lll_rl_enabled()) {
		evt.filter = ull_filter_lll_get((lll->filter_policy & SCAN_FP_FILTER) != 0U);
		evt.resolve = true;
	} else if (IS_ENABLED(CONFIG_BT_CTLR_FILTER_ACCEPT_LIST) &&
		   ((lll->filter_policy & SCAN_FP_FILTER) != 0U)) {
		evt.filter = ull_filter_lll_get(true);
	} else {
		/* No filter */
	}
}

static int common_prepare_cb(struct lll_prepare_param *p, bool is_resume)
{
	struct lll_scan *lll = p->param;
	uint32_t overhead;
	uint32_t start_us;
	int err;

	DEBUG_RADIO_START_O(1);

#if defined(CONFIG_BT_CENTRAL)
	/* Not started once the scan is to stop or a connection is being
	 * established or cancelled, which the ULL and the LLL can race on.
	 */
	if (unlikely((lll->is_stop != 0U) ||
		     ((lll->conn != NULL) && ((lll->conn->central.initiated != 0U) ||
					      (lll->conn->central.cancelled != 0U))))) {
		lll_event_abort(lll);

		return 0;
	}
#endif /* CONFIG_BT_CENTRAL */

	overhead = lll_preempt_calc(p);
	if (overhead != 0U) {
		LL_ASSERT_OVERHEAD(overhead);

		lll_event_abort(lll);

		return -ECANCELED;
	}

	lll->state = 0U;

	evt.cfg.aa = PDU_AC_ACCESS_ADDR;
	evt.cfg.crc_init = PDU_AC_CRC_IV;
	evt.cfg.phy = NBR_PHY_1M;
	evt.cfg.max_len = PDU_AC_LEG_PAYLOAD_SIZE_MAX;
#if defined(CONFIG_BT_CTLR_TX_PWR_DYNAMIC_CONTROL)
	evt.cfg.tx_power = lll->tx_pwr_lvl;
#else /* !CONFIG_BT_CTLR_TX_PWR_DYNAMIC_CONTROL */
	evt.cfg.tx_power = RADIO_TXP_DEFAULT;
#endif /* !CONFIG_BT_CTLR_TX_PWR_DYNAMIC_CONTROL */

	filter_setup(lll);

	start_us = lll_event_start_get(p, &evt.ticks_ref);
	rx(lll, start_us);

	if (!is_resume && (lll->ticks_window != 0U)) {
		uint32_t ret;

		ret = ticker_start(TICKER_INSTANCE_ID_CTLR, TICKER_USER_ID_LLL, TICKER_ID_SCAN_STOP,
				   p->ticks_at_expire +
					   HAL_TICKER_US_TO_TICKS(EVENT_OVERHEAD_XTAL_US),
				   lll->ticks_window, TICKER_NULL_PERIOD, TICKER_NULL_REMAINDER,
				   TICKER_NULL_LAZY, TICKER_NULL_SLOT, ticker_stop_cb, lll,
				   ticker_op_start_cb, NULL);
		LL_ASSERT_ERR((ret == TICKER_STATUS_SUCCESS) || (ret == TICKER_STATUS_BUSY));
	}

#if defined(CONFIG_BT_CENTRAL) && defined(CONFIG_BT_CTLR_SCHED_ADVANCED)
	/* Have the ULL find the free time space after the other central
	 * connections, as an offset from this scan window, to place the first
	 * connection event in.
	 */
	if (lll->conn != NULL) {
		static memq_link_t link;
		static struct mayfly mfy = {0U, 0U, &link, NULL,
					    ull_sched_mfy_after_cen_offset_get};
		struct lll_prepare_param *prepare_param;
		uint32_t ret;

		prepare_param = &lll->prepare_param;
		prepare_param->ticks_at_expire = p->ticks_at_expire;
		prepare_param->remainder = p->remainder;
		prepare_param->param = lll;

		mfy.param = prepare_param;

		ret = mayfly_enqueue(TICKER_USER_ID_LLL, TICKER_USER_ID_ULL_LOW, 1U, &mfy);
		LL_ASSERT_ERR(ret == 0U);
	}
#endif /* CONFIG_BT_CENTRAL && CONFIG_BT_CTLR_SCHED_ADVANCED */

	err = lll_prepare_done(lll);
	LL_ASSERT_ERR(err == 0);

	DEBUG_RADIO_START_O(1);

	return 0;
}

static int prepare_cb(struct lll_prepare_param *p)
{
	return common_prepare_cb(p, false);
}

static int resume_prepare_cb(struct lll_prepare_param *p)
{
	lll_resume_param_set(p);

	return common_prepare_cb(p, true);
}

static void isr_window(const struct lll_radio_evt *e, void *param)
{
	struct lll_scan *lll = param;
	uint32_t ticks_ref_prev;
	uint32_t start;

	ARG_UNUSED(e);

	lll->chan++;
	if (lll->chan == ADV_CHAN_MAX) {
		lll->chan = 0U;
	}

	/* The new window is the reference of the times reported to the ULL */
	ticks_ref_prev = evt.ticks_ref;
	start = lll_radio_now() + 1U;
	evt.ticks_ref = start;

#if defined(CONFIG_BT_CENTRAL) && defined(CONFIG_BT_CTLR_SCHED_ADVANCED)
	if ((lll->conn != NULL) && (lll->conn_win_offset_us != 0U)) {
		/* Keep the offset of the free time space for the first
		 * connection event relative to the new reference. An
		 * underflow is fine: the offset is moved to the future by
		 * connection intervals when the connection is set up.
		 */
		lll->conn_win_offset_us -= HAL_TICKER_TICKS_TO_US(
			ticker_ticks_diff_get(evt.ticks_ref, ticks_ref_prev));
	}
#else /* !CONFIG_BT_CENTRAL || !CONFIG_BT_CTLR_SCHED_ADVANCED */
	ARG_UNUSED(ticks_ref_prev);
#endif /* !CONFIG_BT_CENTRAL || !CONFIG_BT_CTLR_SCHED_ADVANCED */

	lll->state = 0U;
	filter_setup(lll);
	rx(lll, start);
}

static int is_abort_cb(void *next, void *curr, lll_prepare_cb_t *resume_cb)
{
	struct lll_scan *lll = curr;

#if defined(CONFIG_BT_CENTRAL)
	/* Once the CONNECT_IND is on its way, neither an event of this scan
	 * nor one of another role aborts it.
	 */
	if ((lll->conn != NULL) && (lll->conn->central.initiated != 0U)) {
		return 0;
	}
#endif /* CONFIG_BT_CENTRAL */

	if (next != curr) {
		/* Put back to resume state for continuous scanning */
		if (lll->ticks_window == 0U) {
			int err;

			*resume_cb = resume_prepare_cb;

			/* Keep the HF clock on until the resume */
			err = lll_hfclock_on();
			LL_ASSERT_ERR(err >= 0);

			return -EAGAIN;
		}

		return -ECANCELED;
	}

	/* Continuous scanning preempts itself. Once the scan is flagged to stop,
	 * cancel, so that the done event that the scan disable waits for comes.
	 */
	if (lll->is_stop != 0U) {
		return -ECANCELED;
	}

	/* Switch scan window to next radio channel */
	lll_radio_stop(isr_window, lll);

	return 0;
}

static void abort_cb(struct lll_prepare_param *prepare_param, void *param)
{
	int err;

	/* An event in progress rather than one in the prepare pipeline */
	if (prepare_param == NULL) {
#if defined(CONFIG_BT_CENTRAL)
		const struct lll_scan *lll = param;

		/* The end of the CONNECT_IND that is being sent closes the event */
		if ((lll->conn != NULL) && (lll->conn->central.initiated != 0U)) {
			return;
		}
#endif /* CONFIG_BT_CENTRAL */

		/* The event is done once the radio has been stopped */
		lll_radio_stop(isr_done_cleanup, param);

		return;
	}

	err = lll_hfclock_off();
	LL_ASSERT_ERR(err >= 0);

	lll_done(param);
}

void lll_scan_prepare(void *param)
{
	int err;

	err = lll_hfclock_on();
	LL_ASSERT_ERR(err >= 0);

	err = lll_prepare(is_abort_cb, abort_cb, prepare_cb, 0, param);
	LL_ASSERT_ERR((err == 0) || (err == -EINPROGRESS));
}
