/*
 * Copyright (c) 2021 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdint.h>
#include <string.h>

#include <soc.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

#include "hal/cpu.h"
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
#include "lll_chan.h"
#include "lll_vendor.h"
#include "lll_adv_types.h"
#include "lll_adv.h"
#include "lll_adv_pdu.h"
#include "lll_adv_iso.h"
#include "lll_scan.h"
#include "lll_df_types.h"
#include "lll_conn.h"
#include "lll_sync.h"
#include "lll_iso_tx.h"

#include "lll_internal.h"
#include "lll_adv_iso_internal.h"
#include "lll_tim_internal.h"
#include "lll_prof_internal.h"

#include "ll_feat.h"

#include "hal/debug.h"

#define TEST_WITH_DUMMY_PDU 0

static int init_reset(void);
static void prepare(void *param);
static void create_prepare_bh(void *param);
static void prepare_bh(void *param);
static int create_prepare_cb(struct lll_prepare_param *p);
static int prepare_cb(struct lll_prepare_param *p);
static int prepare_cb_common(struct lll_prepare_param *p);
#if defined(CONFIG_BT_CTLR_ADV_ISO_SLOT_WINDOW_JITTER)
static int drift_prepare_cb(struct lll_prepare_param *p);
static int resume_prepare_cb(struct lll_prepare_param *p);
static uint16_t se_bis_idx_get(const struct lll_adv_iso *lll, uint8_t bis, uint16_t se_bis);
static uint16_t se_idx_get(const struct lll_adv_iso *lll);
static bool se_rep_end_get(const struct lll_adv_iso *lll, uint8_t bis, uint16_t *se_rep_end);
static uint32_t ticks_resume_get(void *next, uint32_t ticks_now);
static uint16_t se_resume_get(const struct lll_adv_iso *lll, void *next, uint32_t ticks_now);
static bool is_deadline_reached(const struct lll_adv_iso *lll, void *next, uint32_t ticks_now);
static bool is_payload_pending(const struct lll_adv_iso *lll);
static bool is_prepare_pending(const struct lll_adv_iso *lll);
static bool is_next_forced(void *next);
static bool is_next_deadline(void *next);
static bool is_next_scan(void *next);
static void resume_deadline_enqueue(struct lll_adv_iso *lll, void *next, uint32_t ticks_now);
#endif /* CONFIG_BT_CTLR_ADV_ISO_SLOT_WINDOW_JITTER */
static int is_abort_cb(void *next, void *curr, lll_prepare_cb_t *resume_cb);
static void abort_cb(struct lll_prepare_param *prepare_param, void *param);
static void isr_tx_create(void *param);
static void isr_tx_normal(void *param);
static void isr_tx_common(void *param,
			  radio_isr_cb_t isr_tx,
			  radio_isr_cb_t isr_done);
#if defined(CONFIG_BT_CTLR_ADV_ISO_SEQUENTIAL)
static void next_chan_calc_seq(struct lll_adv_iso *lll, uint16_t event_counter,
			       uint16_t data_chan_id);
#endif /* CONFIG_BT_CTLR_ADV_ISO_SEQUENTIAL */
#if defined(CONFIG_BT_CTLR_ADV_ISO_INTERLEAVED)
static void next_chan_calc_int(struct lll_adv_iso *lll, uint16_t event_counter);
#if defined(CONFIG_BT_CTLR_ADV_ISO_SLOT_WINDOW_JITTER)
static uint8_t next_chan_skip_int(struct lll_adv_iso *lll, uint16_t event_counter,
				  uint8_t se_curr);
#endif /* CONFIG_BT_CTLR_ADV_ISO_SLOT_WINDOW_JITTER */
#endif /* CONFIG_BT_CTLR_ADV_ISO_INTERLEAVED */
static void isr_done_create(void *param);
static void isr_done_term(void *param);

int lll_adv_iso_init(void)
{
	int err;

	err = init_reset();
	if (err) {
		return err;
	}

	return 0;
}

int lll_adv_iso_reset(void)
{
	int err;

	err = init_reset();
	if (err) {
		return err;
	}

	return 0;
}

void lll_adv_iso_create_prepare(void *param)
{
	prepare(param);
	create_prepare_bh(param);
}

void lll_adv_iso_prepare(void *param)
{
	prepare(param);
	prepare_bh(param);
}

#if defined(CONFIG_BT_CTLR_ADV_ISO_SLOT_WINDOW_JITTER)
void lll_adv_iso_resume(void *param)
{
	struct lll_prepare_param p;
	struct lll_adv_iso *lll;
	uint32_t ticks_interval;
	struct lll_event *e;
	bool is_resume;
	void *idx;
	int err;

	lll = param;

	/* The yielded current BIG event can be done before the preemptor it yielded to is
	 * dequeued, a resume prepared now would start before the preemptor and be preempted
	 * by it again. Dequeue the preemptor first, so that the resume is prepared after it.
	 */
	if (lll_is_done(param, &is_resume)) {
		ull_prepare_dequeue(TICKER_USER_ID_LLL);
	}

	/* Reservation is not of the current BIG event, its prepare is pending */
	ticks_interval = HAL_TICKER_US_TO_TICKS(lll->iso_interval * ISO_INT_UNIT_US);
	if (ticker_ticks_diff_get(lll->ticks_resume, lll->ticks_anchor) >= ticks_interval) {
		return;
	}

	/* Find the resume of the yielded current BIG event, it is otherwise
	 * dequeued only when there is no other prepare in the pipeline.
	 */
	idx = NULL;
	do {
		e = ull_prepare_dequeue_iter(&idx);
		if ((e != NULL) && (e->is_aborted == 0U) && (e->is_resume != 0U) &&
		    (e->prepare_param.param == param) && (e->prepare_cb == resume_prepare_cb) &&
		    (ticker_ticks_diff_get(e->prepare_param.ticks_at_expire,
					   e->prepare_param.ticks_drift) == lll->ticks_anchor)) {
			break;
		}

		e = NULL;
	} while (idx != NULL);

	if (e == NULL) {
		/* Resume when the BIG event yields later in this event */
		lll->is_resume_due = 1U;

		return;
	}

	/* Prepare the resume at the time reserved for the BIS, so that it
	 * preempts the events that would otherwise use the radio before it.
	 * The HF clock and the event reference retained by the resume are
	 * carried over to the prepare, hence the resume is released without
	 * calling its abort_cb.
	 */
	p = e->prepare_param;
	p.ticks_drift += ticker_ticks_diff_get(lll->ticks_resume, p.ticks_at_expire);
	p.ticks_at_expire = lll->ticks_resume;
	e->is_aborted = 1U;
	lll->is_resume_prepare = 1U;

	err = lll_prepare(is_abort_cb, abort_cb, resume_prepare_cb, 0U, &p);
	LL_ASSERT_ERR(!err || (err == -EINPROGRESS));
}
#endif /* CONFIG_BT_CTLR_ADV_ISO_SLOT_WINDOW_JITTER */

static int init_reset(void)
{
	return 0;
}

static void prepare(void *param)
{
	int err;

	ARG_UNUSED(param);

	err = lll_hfclock_on();
	LL_ASSERT_ERR(err >= 0);
}

static void create_prepare_bh(void *param)
{
	int err;

	/* Invoke common pipeline handling of prepare */
	err = lll_prepare(lll_is_abort_cb, abort_cb, create_prepare_cb, 0U,
			  param);
	LL_ASSERT_ERR(!err || err == -EINPROGRESS);
}

static void prepare_bh(void *param)
{
	int err;

	/* Invoke common pipeline handling of prepare */
	err = lll_prepare(is_abort_cb, abort_cb, prepare_cb, 0U, param);
	LL_ASSERT_ERR(!err || err == -EINPROGRESS);
}

static int create_prepare_cb(struct lll_prepare_param *p)
{
	struct lll_adv_iso *lll;
	int err;

	lll = p->param;

	/* Calculate the current event latency */
	lll->lazy_prepare = p->lazy;
	lll->latency_event = lll->latency_prepare + lll->lazy_prepare;

	/* Update BIS payload counter to next value */
	lll->payload_count += (lll->latency_event + 1U) * lll->bn;

	/* Reset accumulated latencies */
	lll->latency_prepare = 0U;

#if defined(CONFIG_BT_CTLR_ADV_ISO_SLOT_WINDOW_JITTER)
	/* Initialise resume subevent flags */
	lll->ticks_anchor = ticker_ticks_diff_get(p->ticks_at_expire, p->ticks_drift);
	lll->is_lll_resume = 0U;
	lll->is_resume_due = 0U;
#endif /* CONFIG_BT_CTLR_ADV_ISO_SLOT_WINDOW_JITTER */

	err = prepare_cb_common(p);
	if (err) {
		if (err == -EOVERFLOW) {
			err = 0;
		}

		DEBUG_RADIO_START_O(1);

		return err;
	}

	radio_isr_set(isr_tx_create, lll);

	DEBUG_RADIO_START_A(1);

	return 0;
}

static int prepare_cb(struct lll_prepare_param *p)
{
	struct lll_adv_iso *lll;
	int err;

	lll = p->param;

	/* Calculate the current event latency */
	lll->lazy_prepare = p->lazy;
	lll->latency_event = lll->latency_prepare + lll->lazy_prepare;

	/* Update BIS payload counter to next value */
	lll->payload_count += (lll->latency_event + 1U) * lll->bn;

	/* Reset accumulated latencies */
	lll->latency_prepare = 0U;

#if defined(CONFIG_BT_CTLR_ADV_ISO_SLOT_WINDOW_JITTER)
	/* Initialise resume subevent flags */
	lll->ticks_anchor = ticker_ticks_diff_get(p->ticks_at_expire, p->ticks_drift);
	lll->is_lll_resume = 0U;
	lll->is_resume_due = 0U;
#endif /* CONFIG_BT_CTLR_ADV_ISO_SLOT_WINDOW_JITTER */

	err = prepare_cb_common(p);
	if (err) {
		if (err == -EOVERFLOW) {
			err = 0;
		}

		DEBUG_RADIO_START_O(1);

		return err;
	}

	radio_isr_set(isr_tx_normal, lll);

	DEBUG_RADIO_START_A(1);
	return 0;
}

static int prepare_cb_common(struct lll_prepare_param *p)
{
	struct lll_adv_iso *lll;
	uint32_t ticks_at_event;
	uint32_t ticks_at_start;
	uint16_t event_counter;
	uint8_t access_addr[4];
	uint64_t payload_count;
	uint16_t data_chan_id;
	uint8_t data_chan_use;
	uint32_t remainder_us;
	uint8_t crc_init[3];
	struct pdu_bis *pdu;
	struct ull_hdr *ull;
	uint32_t remainder;
	uint8_t pkt_flags;
	uint32_t ret;
	uint8_t phy;

	DEBUG_RADIO_START_A(1);

	lll = p->param;

	/* Calculate the current event counter value */
	event_counter = (lll->payload_count / lll->bn) - 1U;

	payload_count = lll->payload_count - lll->bn;

	/* Initialize to mandatory parameter values */
	lll->bis_curr = 1U;
	lll->ptc_curr = 0U;
	lll->irc_curr = 1U;
	lll->bn_curr = 1U;

	const bool is_sequential_packing = (lll->bis_spacing >= (lll->sub_interval * lll->nse));

#if defined(CONFIG_BT_CTLR_ADV_ISO_SLOT_WINDOW_JITTER)
	uint16_t skipped_int;
	uint8_t skipped_bis;
	uint8_t skipped;

	skipped_int = 0U;

	if (p->ticks_drift != 0U) {
		uint32_t se_spacing_us;
		uint32_t drift_us;

		drift_us = HAL_TICKER_TICKS_TO_US(p->ticks_drift);

#if defined(CONFIG_BT_TICKER_REMAINDER_SUPPORT)
		uint32_t ticks_at_expire;

		ticks_at_expire = p->ticks_at_expire;
		remainder_us = p->remainder;
		hal_ticker_remove_jitter(&ticks_at_expire, &remainder_us);
		drift_us += HAL_TICKER_TICKS_TO_US(p->ticks_at_expire - ticks_at_expire) -
			    remainder_us;
#endif /* CONFIG_BT_TICKER_REMAINDER_SUPPORT */

		if (is_sequential_packing) {
			se_spacing_us = lll->sub_interval;

			/* Skipped subevents in sequential packing since anchor point */
			skipped = DIV_ROUND_UP(drift_us, lll->sub_interval);
			skipped_bis = skipped / lll->nse;
			skipped %= lll->nse;
		} else {
			se_spacing_us = lll->bis_spacing;

			/* Skipped subevents in interleaved packing since anchor point, the
			 * subevents of all BIS with the same index are consecutive.
			 */
			skipped_int = DIV_ROUND_UP(drift_us, lll->bis_spacing);
			skipped_bis = skipped_int % lll->num_bis;
			skipped = skipped_int / lll->num_bis;
			if (skipped >= lll->nse) {
				skipped_bis = lll->num_bis;
			}
		}

		if (skipped_bis > 0U) {
			if (skipped_bis >= lll->num_bis) {
				radio_isr_set(lll_isr_early_abort, lll);
				radio_disable();

				return -EOVERFLOW;
			}

			lll->bis_curr += skipped_bis;

			lll->bn_curr = 1U;
			lll->irc_curr = 1U;
			lll->ptc_curr = 0U;
		}

		/* Calculate the remainder drift for the current BIS subevent */
		drift_us %= se_spacing_us;

		/* Calculate the offset to next BIS subevent for transmission */
		if (drift_us != 0U) {
			drift_us = se_spacing_us - drift_us;
		}

		/* Drift to next BIS subevent */
		p->ticks_at_expire += HAL_TICKER_US_TO_TICKS(drift_us);

#if defined(CONFIG_BT_TICKER_REMAINDER_SUPPORT)
		p->remainder = HAL_TICKER_REMAINDER(drift_us);
#endif /* CONFIG_BT_TICKER_REMAINDER_SUPPORT */
	} else {
		skipped_bis = 0U;
		skipped = 0U;
	}
#endif /* CONFIG_BT_CTLR_ADV_ISO_SLOT_WINDOW_JITTER */

	/* Calculate the Access Address for the BIS event */
	util_bis_aa_le32(lll->bis_curr, lll->seed_access_addr, access_addr);
	data_chan_id = lll_chan_id(access_addr);

	/* Calculate the CRC init value for the BIS event,
	 * preset with the BaseCRCInit value from the BIGInfo data the most
	 * significant 2 octets and the BIS_Number for the specific BIS in the
	 * least significant octet.
	 */
	crc_init[0] = lll->bis_curr;
	(void)memcpy(&crc_init[1], lll->base_crc_init, sizeof(uint16_t));

	/* Calculate the radio channel to use for ISO event */
	data_chan_use = lll_chan_iso_event(event_counter, data_chan_id,
					   lll->data_chan_map,
					   lll->data_chan_count,
					   &lll->data_chan.prn_s,
					   &lll->data_chan.remap_idx);

#if defined(CONFIG_BT_CTLR_ADV_ISO_SLOT_WINDOW_JITTER)
	/* Advance the channel calculation past skipped subevents */
	if ((skipped != 0U) || (skipped_int != 0U)) {
		uint8_t bn_irc;

		/* Calculate the correct bn_curr, irc_curr, ptc_curr for the
		 * skipped subevent position within the current BIS.
		 * Subevent layout per BIS: BN*IRC data subevents then PTC
		 * pre-transmission subevents.
		 */
		bn_irc = lll->bn * lll->irc;
		if (skipped < bn_irc) {
			lll->bn_curr = (skipped % lll->bn) + 1U;
			lll->irc_curr = (skipped / lll->bn) + 1U;
			lll->ptc_curr = 0U;
		} else {
			lll->bn_curr = lll->bn;
			lll->irc_curr = lll->irc;
			lll->ptc_curr = skipped - bn_irc + 1U;
		}

		if (false) {

#if defined(CONFIG_BT_CTLR_ADV_ISO_INTERLEAVED)
		} else if (!is_sequential_packing) {
			data_chan_use = next_chan_skip_int(lll, event_counter, skipped);
#endif /* CONFIG_BT_CTLR_ADV_ISO_INTERLEAVED */

		} else {
			/* Calculate the radio channel to use for subevent */
			uint8_t skip = skipped;

			while (skip != 0U) {
				skip--;

				data_chan_use = lll_chan_iso_subevent(data_chan_id,
							lll->data_chan_map,
							lll->data_chan_count,
							&lll->data_chan.prn_s,
							&lll->data_chan.remap_idx);
			}
		}
	}
#endif /* CONFIG_BT_CTLR_ADV_ISO_SLOT_WINDOW_JITTER */

	/* Start setting up of Radio h/w */
	radio_reset();

#if defined(CONFIG_BT_CTLR_TX_PWR_DYNAMIC_CONTROL)
	radio_tx_power_set(lll->adv->tx_pwr_lvl);
#else
	radio_tx_power_set(RADIO_TXP_DEFAULT);
#endif

	phy = lll->phy;
	radio_phy_set(phy, lll->phy_flags);
	radio_aa_set(access_addr);
	radio_crc_configure(PDU_CRC_POLYNOMIAL, sys_get_le24(crc_init));
	lll_chan_set(data_chan_use);

	/* Get ISO data PDU */
#if !TEST_WITH_DUMMY_PDU
	struct lll_adv_iso_stream *stream;
	memq_link_t *link = NULL;
	uint16_t payload_index;
	struct node_tx_iso *tx;
	uint16_t stream_handle;
	uint16_t handle;
	uint8_t bis_idx;

	bis_idx = lll->num_bis;
	while (bis_idx--) {
		stream_handle = lll->stream_handle[bis_idx];
		handle = LL_BIS_ADV_HANDLE_FROM_IDX(stream_handle);
		stream = ull_adv_iso_lll_stream_get(stream_handle);
		LL_ASSERT_DBG(stream);

		do {
			link = memq_peek(stream->memq_tx.head,
					 stream->memq_tx.tail, (void **)&tx);
			if (link) {
				if (tx->payload_count >= payload_count) {
					break;
				}

				memq_dequeue(stream->memq_tx.tail,
					     &stream->memq_tx.head,
					     NULL);

				tx->next = link;
				ull_iso_lll_ack_enqueue(handle, tx);
			}
		} while (link);
	}

	/* The first subevent is of a BIS other than the first BIS, of a payload other than
	 * the first payload of the burst, or of a pre-transmission, when the BIG event starts
	 * after a drift or is resumed.
	 */
	if (lll->ptc_curr != 0U) {
		uint8_t ptx_idx = lll->ptc_curr - 1U; /* max. nse 5 bits */
		uint8_t ptx_payload_idx;
		uint16_t ptx_group_mult;
		uint8_t ptx_group_idx;

		/* Calculate group index and multiplier for deriving
		 * pre-transmission payload index.
		 */
		ptx_group_idx = ptx_idx / lll->bn; /* 5 bits */
		ptx_payload_idx = ptx_idx - ptx_group_idx * lll->bn; /* 8 bits */
		ptx_group_mult = (ptx_group_idx + 1U) * lll->pto; /* 9 bits */
		payload_index = ptx_payload_idx + ptx_group_mult * lll->bn; /* 13 bits */

		/* FIXME: memq_peek_n function does not support indices > UINT8_MAX,
		 *        add assertion check to honor this limitation.
		 */
		LL_ASSERT_DBG(payload_index <= UINT8_MAX);
	} else {
		payload_index = lll->bn_curr - 1U; /* 3 bits */
	}

	payload_count += payload_index;

	stream_handle = lll->stream_handle[lll->bis_curr - 1U];
	stream = ull_adv_iso_lll_stream_get(stream_handle);
	LL_ASSERT_DBG(stream);

	link = memq_peek_n(stream->memq_tx.head, stream->memq_tx.tail,
			   payload_index, (void **)&tx);
	if (!link || (tx->payload_count != payload_count)) {
		payload_index = 0U;
		do {
			link = memq_peek_n(stream->memq_tx.head,
					   stream->memq_tx.tail,
					   payload_index, (void **)&tx);
			payload_index++;
		} while (link &&
			 (tx->payload_count < payload_count));
	}

	if (!link || (tx->payload_count != payload_count)) {
		pdu = radio_pkt_empty_get();
		pdu->ll_id = lll->framing ? PDU_BIS_LLID_FRAMED : PDU_BIS_LLID_START_CONTINUE;
		pdu->len = 0U;
	} else {
		pdu = (void *)tx->pdu;
	}

#else /* TEST_WITH_DUMMY_PDU */
	pdu = radio_pkt_scratch_get();
	if (lll->bn_curr >= lll->bn) {
		pdu->ll_id = PDU_BIS_LLID_COMPLETE_END;
	} else {
		pdu->ll_id = PDU_BIS_LLID_START_CONTINUE;
	}
	pdu->len = LL_BIS_OCTETS_TX_MAX;

	pdu->payload[0] = lll->bn_curr;
	pdu->payload[1] = lll->irc_curr;
	pdu->payload[2] = lll->ptc_curr;
	pdu->payload[3] = lll->bis_curr;

	pdu->payload[4] = payload_count;
	pdu->payload[5] = payload_count >> 8;
	pdu->payload[6] = payload_count >> 16;
	pdu->payload[7] = payload_count >> 24;
	pdu->payload[8] = payload_count >> 32;
#endif /* TEST_WITH_DUMMY_PDU */

	/* Initialize reserve bit */
	pdu->rfu = 0U;

	/* Handle control procedure */
	if (unlikely(lll->term_req || !!(lll->chm_req - lll->chm_ack))) {
		if (lll->term_req) {
			if (!lll->term_ack) {
				lll->term_ack = 1U;
				lll->ctrl_expire = CONN_ESTAB_COUNTDOWN;
				lll->ctrl_instant = event_counter +
						    lll->ctrl_expire - 1U;
				lll->cssn++;
			}
		} else if (((lll->chm_req - lll->chm_ack) & CHM_STATE_MASK) ==
			   CHM_STATE_REQ) {
			lll->chm_ack--;
			lll->ctrl_expire = CONN_ESTAB_COUNTDOWN;
			lll->ctrl_instant = event_counter + lll->ctrl_expire;
			lll->cssn++;
		}

		pdu->cstf = 1U;
	} else {
		pdu->cstf = 0U;
	}
	pdu->cssn = lll->cssn;

	/* Radio packet configuration */
	pkt_flags = RADIO_PKT_CONF_FLAGS(RADIO_PKT_CONF_PDU_TYPE_BIS, phy,
					 RADIO_PKT_CONF_CTE_DISABLED);
	if (IS_ENABLED(CONFIG_BT_CTLR_BROADCAST_ISO_ENC) &&
	    pdu->len && lll->enc) {
		/* Encryption */
		lll->ccm_tx.counter = payload_count;

		(void)memcpy(lll->ccm_tx.iv, lll->giv, 4U);
		mem_xor_32(lll->ccm_tx.iv, lll->ccm_tx.iv, access_addr);

		radio_pkt_configure(RADIO_PKT_CONF_LENGTH_8BIT,
				    (lll->max_pdu + PDU_MIC_SIZE), pkt_flags);

		radio_pkt_tx_set(radio_ccm_iso_tx_pkt_set(&lll->ccm_tx,
						RADIO_PKT_CONF_PDU_TYPE_BIS,
						pdu));
	} else {
		if (lll->enc) {
			radio_pkt_configure(RADIO_PKT_CONF_LENGTH_8BIT,
					    (lll->max_pdu + PDU_MIC_SIZE),
					    pkt_flags);
		} else {
			radio_pkt_configure(RADIO_PKT_CONF_LENGTH_8BIT,
					    lll->max_pdu, pkt_flags);
		}

		radio_pkt_tx_set(pdu);
	}

	/* Setup radio IFS switching */
	if ((lll->bn_curr == lll->bn) &&
	    (lll->irc_curr == lll->irc) &&
	    (lll->ptc_curr == lll->ptc) &&
	    (lll->bis_curr == lll->num_bis) &&
	    !pdu->cstf) {
		radio_switch_complete_and_disable();
	} else {
		uint16_t iss_us;

		/* Calculate next subevent start based on previous PDU length */
		iss_us = is_sequential_packing ? lll->sub_interval : lll->bis_spacing;
		iss_us -= PDU_BIS_US(pdu->len, ((pdu->len) ? lll->enc : 0U),
				     lll->phy, lll->phy_flags);

		radio_tmr_tifs_set(iss_us);
		radio_switch_complete_and_b2b_tx(lll->phy, lll->phy_flags,
						 lll->phy, lll->phy_flags);
	}

	ticks_at_event = p->ticks_at_expire;
	ull = HDR_LLL2ULL(lll);
	ticks_at_event += lll_event_offset_get(ull);

	ticks_at_start = ticks_at_event;
	ticks_at_start += HAL_TICKER_US_TO_TICKS(EVENT_OVERHEAD_START_US);

	remainder = p->remainder;
	remainder_us = radio_tmr_start(1U, ticks_at_start, remainder);

	if (IS_ENABLED(CONFIG_BT_CTLR_PROFILE_ISR) || IS_ENABLED(HAL_RADIO_GPIO_HAVE_PA_PIN)) {
		/* setup capture of PDU end timestamp */
		radio_tmr_end_capture();
	}

#if defined(HAL_RADIO_GPIO_HAVE_PA_PIN)
	radio_gpio_pa_setup();

	radio_gpio_pa_lna_enable(remainder_us +
				 radio_tx_ready_delay_get(lll->phy,
							  lll->phy_flags) -
				 HAL_RADIO_GPIO_PA_OFFSET);
#else /* !HAL_RADIO_GPIO_HAVE_PA_PIN */
	ARG_UNUSED(remainder_us);
#endif /* !HAL_RADIO_GPIO_HAVE_PA_PIN */

#if defined(CONFIG_BT_CTLR_XTAL_ADVANCED) && \
	(EVENT_OVERHEAD_PREEMPT_US <= EVENT_OVERHEAD_PREEMPT_MIN_US)
	uint32_t overhead;

	overhead = lll_preempt_calc(ull, (TICKER_ID_ADV_ISO_BASE + lll->handle), ticks_at_event);
	/* check if preempt to start has changed */
	if (unlikely(overhead)) {
		LL_ASSERT_OVERHEAD(overhead);

		radio_isr_set(lll_isr_abort, lll);
		radio_disable();

		return -ECANCELED;
	}
#endif /* CONFIG_BT_CTLR_XTAL_ADVANCED */

	ret = lll_prepare_done(lll);
	LL_ASSERT_ERR(!ret);

#if defined(CONFIG_BT_CTLR_ADV_ISO_SLOT_WINDOW_JITTER)
	/* Reset resume subevent flag */
	lll->is_lll_resume = 0U;

	/* Index in the BIG event of the first subevent */
	lll->se_start = se_idx_get(lll);
#endif /* CONFIG_BT_CTLR_ADV_ISO_SLOT_WINDOW_JITTER */

	/* Calculate ahead the next subevent channel index */
	if (false) {

#if defined(CONFIG_BT_CTLR_ADV_ISO_SEQUENTIAL)
	} else if (is_sequential_packing) {
		next_chan_calc_seq(lll, event_counter, data_chan_id);
#endif /* CONFIG_BT_CTLR_ADV_ISO_SEQUENTIAL */

#if defined(CONFIG_BT_CTLR_ADV_ISO_INTERLEAVED)
	} else if (!is_sequential_packing) {
		struct lll_adv_iso_data_chan_interleaved *interleaved_data_chan;

		interleaved_data_chan =
			&lll->interleaved_data_chan[lll->bis_curr - 1U];
		interleaved_data_chan->id = data_chan_id;

		next_chan_calc_int(lll, event_counter);
#endif /* CONFIG_BT_CTLR_ADV_ISO_INTERLEAVED */

	} else {
		LL_ASSERT_DBG(false);
	}

	return 0;
}

#if defined(CONFIG_BT_CTLR_ADV_ISO_SLOT_WINDOW_JITTER)
static int drift_prepare_cb(struct lll_prepare_param *p)
{
	uint32_t ticks_at_expire;
	struct lll_adv_iso *lll;
	uint32_t ticks_offset;
	uint32_t ticks_diff;
	struct ull_hdr *ull;
	uint32_t ticks_now;
	int err;

	LL_ASSERT_DBG(p->defer == 1U);

	lll = p->param;

	ull = HDR_LLL2ULL(lll);
	ticks_offset = lll_event_offset_get(ull);
	ticks_offset += HAL_TICKER_US_TO_TICKS(EVENT_OVERHEAD_START_US - EVENT_OVERHEAD_RESUME_US);
	ticks_now = ticker_ticks_now_get();

	ticks_at_expire = ticker_ticks_diff_get(ticks_now, ticks_offset);
	ticks_diff = ticker_ticks_diff_get(ticks_at_expire, p->ticks_at_expire);
	if ((ticks_diff & BIT(HAL_TICKER_CNTR_MSBIT)) == 0U) {
		uint32_t ticks_at_expire_prev;

		ticks_at_expire_prev = p->ticks_at_expire;
		p->ticks_at_expire = ticks_at_expire;
		p->ticks_drift += ticker_ticks_diff_get(p->ticks_at_expire, ticks_at_expire_prev);
	}

	/* Calculate the current event latency */
	lll->lazy_prepare = p->lazy;
	lll->latency_event = lll->latency_prepare + lll->lazy_prepare;

	/* Update BIS payload counter to next value */
	lll->payload_count += (lll->latency_event + 1U) * lll->bn;

	/* Reset accumulated latencies */
	lll->latency_prepare = 0U;

#if defined(CONFIG_BT_CTLR_ADV_ISO_SLOT_WINDOW_JITTER)
	/* Initialise resume subevent flags */
	lll->ticks_anchor = ticker_ticks_diff_get(p->ticks_at_expire, p->ticks_drift);
	lll->is_lll_resume = 0U;
	lll->is_resume_due = 0U;
#endif /* CONFIG_BT_CTLR_ADV_ISO_SLOT_WINDOW_JITTER */

	err = prepare_cb_common(p);
	if (err) {
		if (err == -EOVERFLOW) {
			err = 0;
		}

		DEBUG_RADIO_START_O(1);

		return err;
	}

	radio_isr_set(isr_tx_normal, lll);

	DEBUG_RADIO_START_A(1);
	return 0;
}

static int resume_prepare_cb(struct lll_prepare_param *p)
{
	uint32_t ticks_at_expire;
	struct lll_adv_iso *lll;
	uint32_t ticks_offset;
	uint32_t ticks_diff;
	struct ull_hdr *ull;
	uint32_t ticks_now;
	int err;

	lll = p->param;
	lll->is_resume_prepare = 0U;

	ull = HDR_LLL2ULL(lll);
	ticks_offset = lll_event_offset_get(ull);
	ticks_offset += HAL_TICKER_US_TO_TICKS(EVENT_OVERHEAD_START_US - EVENT_OVERHEAD_RESUME_US);
	ticks_now = ticker_ticks_now_get();

	ticks_at_expire = ticker_ticks_diff_get(ticks_now, ticks_offset);
	ticks_diff = ticker_ticks_diff_get(ticks_at_expire, p->ticks_at_expire);
	if ((ticks_diff & BIT(HAL_TICKER_CNTR_MSBIT)) == 0U) {
		uint32_t ticks_at_expire_prev;

		ticks_at_expire_prev = p->ticks_at_expire;
		p->ticks_at_expire = ticks_at_expire;
		p->ticks_drift += ticker_ticks_diff_get(p->ticks_at_expire, ticks_at_expire_prev);
	}

	err = prepare_cb_common(p);
	if (!err) {
		radio_isr_set(isr_tx_normal, lll);
	} else if (err == -EOVERFLOW) {
		err = 0;
	}

	return err;
}

/* Index in the BIG event, in the order of transmission of the sequential or interleaved
 * packing, of the subevent of a BIS (zero based) at a subevent index of the BIS.
 */
static uint16_t se_bis_idx_get(const struct lll_adv_iso *lll, uint8_t bis, uint16_t se_bis)
{
	if (lll->bis_spacing >= (lll->sub_interval * lll->nse)) {
		return (bis * lll->nse) + se_bis;
	}

	return (se_bis * lll->num_bis) + bis;
}

/* Index in the BIG event of the subevent on air or next to be transmitted */
static uint16_t se_idx_get(const struct lll_adv_iso *lll)
{
	uint16_t se_bis;

	if (lll->ptc_curr != 0U) {
		se_bis = (lll->bn * lll->irc) + lll->ptc_curr - 1U;
	} else {
		se_bis = ((lll->irc_curr - 1U) * lll->bn) + lll->bn_curr - 1U;
	}

	return se_bis_idx_get(lll, (lll->bis_curr - 1U), se_bis);
}

/* Index in the BIG event of the last subevent of the first repetition of a BIS transmitted
 * in the current BIG event, i.e. of the first repetition not skipped. Returns false when all
 * the repetitions were skipped.
 */
static bool se_rep_end_get(const struct lll_adv_iso *lll, uint8_t bis, uint16_t *se_rep_end)
{
	uint8_t irc;

	for (irc = 0U; irc < lll->irc; irc++) {
		if (se_bis_idx_get(lll, bis, (irc * lll->bn)) >= lll->se_start) {
			*se_rep_end = se_bis_idx_get(lll, bis, ((irc * lll->bn) + lll->bn - 1U));

			return true;
		}
	}

	return false;
}

/* Ticks at expire to date the resume of the current event at, so that it preempts at the end
 * of the reserved radio use of the next event. The preempt timeout of a prepare is
 * EVENT_OVERHEAD_XTAL_US less EVENT_OVERHEAD_PREEMPT_MIN_US after its ticks at expire. The
 * next event uses the radio from its preempt timeout when the current event is preempted
 * before it, the resume is then dated after the ticks at expire of the next event, else the
 * prepare pipeline orders the resume before the next event.
 */
static uint32_t ticks_resume_get(void *next, uint32_t ticks_now)
{
	const struct ull_hdr *ull_next = HDR_LLL2ULL(next);
	uint32_t ticks_preempt_to;
	uint32_t ticks_start;
	struct lll_event *e;
	void *idx;

	ticks_preempt_to = HAL_TICKER_US_TO_TICKS(EVENT_OVERHEAD_XTAL_US) -
			   HAL_TICKER_US_TO_TICKS(EVENT_OVERHEAD_PREEMPT_MIN_US);
	ticks_start = ticks_now;

	idx = NULL;
	while ((e = ull_prepare_dequeue_iter(&idx)) != NULL) {
		if ((e->is_aborted == 0U) && (e->is_resume == 0U) &&
		    (e->prepare_param.param == next)) {
			uint32_t ticks_at_preempt;
			uint32_t ticks_diff;

			ticks_at_preempt = (e->prepare_param.ticks_at_expire + ticks_preempt_to) &
					   HAL_TICKER_CNTR_MASK;
			ticks_diff = ticker_ticks_diff_get(ticks_at_preempt, ticks_now);
			if ((ticks_diff & BIT(HAL_TICKER_CNTR_MSBIT)) == 0U) {
				ticks_start = ticks_at_preempt;
			}

			break;
		}

		if (idx == NULL) {
			break;
		}
	}

	return (ticks_start + ull_next->ticks_slot - ticks_preempt_to) & HAL_TICKER_CNTR_MASK;
}

/* Index in the BIG event of the first subevent that the resume of the current event, dated
 * at the end of the next event, transmits; calculated as the drift in prepare_cb_common(),
 * with a tick of margin for the remainder.
 */
static uint16_t se_resume_get(const struct lll_adv_iso *lll, void *next, uint32_t ticks_now)
{
	uint32_t se_spacing_us;
	uint32_t ticks_diff;

	ticks_diff = ticker_ticks_diff_get(ticks_resume_get(next, ticks_now), lll->ticks_anchor);
	if ((ticks_diff & BIT(HAL_TICKER_CNTR_MSBIT)) != 0U) {
		return 0U;
	}

	if (lll->bis_spacing >= (lll->sub_interval * lll->nse)) {
		se_spacing_us = lll->sub_interval;
	} else {
		se_spacing_us = lll->bis_spacing;
	}

	return DIV_ROUND_UP(HAL_TICKER_TICKS_TO_US(ticks_diff + 1U), se_spacing_us);
}

/* Check if the preemptor event and the resume of the current BIG event would miss the last
 * repetition of a BIS that has no repetition transmitted yet.
 */
static bool is_deadline_reached(const struct lll_adv_iso *lll, void *next, uint32_t ticks_now)
{
	const struct ull_hdr *ull_next;
	uint16_t se_curr;
	uint8_t bis;

	ull_next = HDR_LLL2ULL(next);
	se_curr = se_idx_get(lll);

	for (bis = 0U; bis < lll->num_bis; bis++) {
		uint16_t se_rep_end;
		uint16_t se_last;

		/* Last subevent of the first repetition transmitted in this BIG event */
		if (!se_rep_end_get(lll, bis, &se_rep_end)) {
			/* All repetitions were skipped */
			continue;
		}

		/* BIS has at least one repetition transmitted */
		if (se_rep_end < se_curr) {
			continue;
		}

		/* Start of the last repetition of the BIS */
		se_last = se_bis_idx_get(lll, bis, ((lll->irc - 1U) * lll->bn));

		/* Last repetition already in progress, or a preemptor without a duration that
		 * uses the radio for the rest of the event, or the resume skips the last
		 * repetition.
		 */
		return (se_last < se_curr) || (ull_next->ticks_slot == 0U) ||
		       (se_last < se_resume_get(lll, next, ticks_now));
	}

	return false;
}

/* Check if the prepare of a later event of the BIG is in the pipeline. The pipeline cancels
 * the prepares of an event that is placed back as resume, the later BIG event would be lost.
 */
static bool is_prepare_pending(const struct lll_adv_iso *lll)
{
	struct lll_event *e;
	void *idx;

	idx = NULL;
	while ((e = ull_prepare_dequeue_iter(&idx)) != NULL) {
		if ((e->is_aborted == 0U) && (e->is_resume == 0U) &&
		    (e->prepare_param.param == lll) && (e->prepare_cb != resume_prepare_cb)) {
			return true;
		}

		if (idx == NULL) {
			break;
		}
	}

	return false;
}

/* Check if a BIS of the current BIG event has no repetition transmitted yet and its last
 * repetition is still ahead.
 */
static bool is_payload_pending(const struct lll_adv_iso *lll)
{
	uint16_t se_curr;
	uint8_t bis;

	se_curr = se_idx_get(lll);

	for (bis = 0U; bis < lll->num_bis; bis++) {
		uint16_t se_rep_end;
		uint16_t se_last;

		/* Start of the last repetition of the BIS */
		se_last = se_bis_idx_get(lll, bis, ((lll->irc - 1U) * lll->bn));
		if (se_last < se_curr) {
			/* All repetitions were transmitted or skipped */
			continue;
		}

		/* BIS has no repetition transmitted */
		if (!se_rep_end_get(lll, bis, &se_rep_end) || (se_rep_end >= se_curr)) {
			return true;
		}
	}

	return false;
}

/* Check if the next event is a connection or a periodic sync event near its supervision
 * timeout.
 */
static bool is_next_forced(void *next)
{
	if (IS_ENABLED(CONFIG_BT_CONN)) {
		const struct lll_conn *conn_lll = ull_conn_lll_is_valid_get(next);

		if (conn_lll != NULL) {
			return conn_lll->forced != 0U;
		}
	}

	if (IS_ENABLED(CONFIG_BT_CTLR_SYNC_PERIODIC)) {
		const struct lll_sync *sync_lll = ull_sync_lll_is_valid_get(next);

		if (sync_lll != NULL) {
			return sync_lll->forced != 0U;
		}
	}

	return false;
}

/* Check if the next event is a role with a deadline, i.e. a connection, a periodic sync
 * or another BIG event.
 */
static bool is_next_deadline(void *next)
{
	return (IS_ENABLED(CONFIG_BT_CONN) && (ull_conn_lll_is_valid_get(next) != NULL)) ||
	       (IS_ENABLED(CONFIG_BT_CTLR_SYNC_PERIODIC) &&
		(ull_sync_lll_is_valid_get(next) != NULL)) ||
	       (ull_adv_iso_lll_is_valid_get(next) != NULL);
}

/* Check if the next event is a scan or an auxiliary scan event. */
static bool is_next_scan(void *next)
{
	return IS_ENABLED(CONFIG_BT_OBSERVER) &&
	       ((ull_scan_lll_is_valid_get(next) != NULL) ||
		(ull_scan_aux_lll_is_valid_get(next) != NULL));
}

/* Prepare the resume of the current event to preempt at the end of the reserved radio use of
 * the next event. A resume is otherwise dequeued only when there is no other prepare in the
 * pipeline, which can be after the last repetition of a BIS.
 */
static void resume_deadline_enqueue(struct lll_adv_iso *lll, void *next, uint32_t ticks_now)
{
	static memq_link_t link[CONFIG_BT_CTLR_ADV_ISO_SET];
	static struct mayfly mfy[CONFIG_BT_CTLR_ADV_ISO_SET];
	uint8_t index;
	uint32_t ret;

	lll->ticks_resume = ticks_resume_get(next, ticks_now);
	lll->is_resume_due = 0U;

	/* Assign the link only on the first use, the mayfly exchanges links between the
	 * mayflies in its queue on dequeue, and the initial link can be in use by the queue.
	 */
	index = lll->handle;
	if (mfy[index]._link == NULL) {
		mfy[index]._link = &link[index];
		mfy[index].fp = lll_adv_iso_resume;
	}
	mfy[index].param = lll;

	ret = mayfly_enqueue(TICKER_USER_ID_LLL, TICKER_USER_ID_LLL, 1U, &mfy[index]);
	LL_ASSERT_ERR(!ret);
}
#endif /* CONFIG_BT_CTLR_ADV_ISO_SLOT_WINDOW_JITTER */

static int is_abort_cb(void *next, void *curr, lll_prepare_cb_t *resume_cb)
{
#if defined(CONFIG_BT_CTLR_ADV_ISO_SLOT_WINDOW_JITTER)
	struct lll_adv_iso *lll = curr;

	if (next == NULL) {
		/* This role is the ready (next) event, it did not preempt current event;
		 * return -EAGAIN so that this ready event is placed as resume event.
		 */
		if (lll->is_resume_prepare != 0U) {
			*resume_cb = resume_prepare_cb;
		} else {
			*resume_cb = drift_prepare_cb;
		}

		/* Drift prepare is not a resume, but we set the flag so that abort_cb will
		 * correctly retain the ULL prepare.
		 */
		lll->is_lll_resume = 1U;

		return -EAGAIN;
	}

	if (next != curr) {
		uint32_t ticks_now;

		ticks_now = ticker_ticks_now_get();

#if defined(CONFIG_BT_CTLR_COEX_NRF71_BIG_YIELD)
		const bool is_sequential = (lll->bis_spacing >= (lll->sub_interval * lll->nse));

		/* Each BIS has transmitted its payloads the yield count of times, the remaining
		 * repetitions are below the Wi-Fi priorities and the one on air waits in the TX
		 * ramp-up for the radio grant, which can be for the rest of the BIG event while
		 * Wi-Fi uses the radio. Cancel the current event, a resume would wait too.
		 */
		if (is_payload_sent(lll, is_sequential) && !coex_nrf71_is_granted()) {
			return -ECANCELED;
		}
#endif /* CONFIG_BT_CTLR_COEX_NRF71_BIG_YIELD */

		/* Do not abort current BIG event as next event is a scan or an advertising
		 * event, i.e. not a connection, a periodic sync or another BIG event. A
		 * continuous scan event is deferred and resumed after the current event, an
		 * advertising event has no deadline and is skipped.
		 *
		 * The repetitions of a BIS after its reserved repetition, in sequential packing,
		 * or after the reserved repetition of each BIS, in interleaved packing, are in
		 * the slot window and are not reserved, slot window advertising events are
		 * placed in them. Yield to an advertising event, unless a BIS that has no
		 * repetition transmitted yet would miss its last repetition, otherwise the
		 * advertising event is skipped in every BIG event it is placed in.
		 */
		if (!is_next_deadline(next) &&
		    (is_next_scan(next) || is_deadline_reached(lll, next, ticks_now))) {
			return -EBUSY;
		}

		/* Do not yield when the next event overlaps the last repetition of a BIS that
		 * has not yet been transmitted in this BIG event, unless the next event is near
		 * its supervision timeout. Another BIG event yields to the current event when
		 * it is at its deadline, it is a newer event whose deadline is later or equal,
		 * i.e. earliest deadline then oldest first.
		 */
		if (is_deadline_reached(lll, next, ticks_now) && !is_next_forced(next)) {
			return -EBUSY;
		}

		/* The current event runs into the next BIG event, already prepared, say its
		 * yielded subevents waited for the radio grant. Cancel the current event instead
		 * of placing it back as resume, which would cancel the next BIG event.
		 */
		if (is_prepare_pending(lll)) {
			return -ECANCELED;
		}

		/* Reserved time of the BIS to resume at has already been reached, or a BIS has
		 * no repetition transmitted yet, resume at the end of the next event.
		 */
		if ((lll->is_resume_due != 0U) || is_payload_pending(lll)) {
			resume_deadline_enqueue(lll, next, ticks_now);
		}

		*resume_cb = resume_prepare_cb;

		lll->is_lll_resume = 1U;

		return -EAGAIN;
	}
#else /* !CONFIG_BT_CTLR_ADV_ISO_SLOT_WINDOW_JITTER */
	if (next != curr) {
		return -ECANCELED;
	}
#endif /* !CONFIG_BT_CTLR_ADV_ISO_SLOT_WINDOW_JITTER */

	return -ECANCELED;
}

static void abort_cb(struct lll_prepare_param *prepare_param, void *param)
{
#if defined(CONFIG_BT_CTLR_ADV_ISO_SLOT_WINDOW_JITTER)
	bool is_resume;
#endif /* CONFIG_BT_CTLR_ADV_ISO_SLOT_WINDOW_JITTER */
	struct lll_adv_iso *lll;
	int err;

	/* NOTE: This is not a prepare being cancelled */
	if (!prepare_param) {
		lll = param;

		if (false) {

#if defined(CONFIG_BT_CTLR_ADV_ISO_SLOT_WINDOW_JITTER)
		} else if (lll->is_lll_resume != 0U) {
			/* Retain HF clock */
			err = lll_hfclock_on();
			LL_ASSERT_ERR(err >= 0);

			radio_isr_set(lll_isr_abort, param);
#endif /* CONFIG_BT_CTLR_ADV_ISO_SLOT_WINDOW_JITTER */

		} else {
			radio_isr_set(lll_isr_done, param);
		}

		radio_disable();

		return;
	}

	/* Get reference to LLL context */
	lll = prepare_param->param;

#if defined(CONFIG_BT_CTLR_ADV_ISO_SLOT_WINDOW_JITTER)
	/* Being put back into the pipeline as drift prepare, keep the preparations */
	if (param && (lll->is_lll_resume != 0U)) {
		return;
	}

	/* is_lll_resume is of the BIG, not of the prepare being cancelled; only the resume of a
	 * started event has its payload counter already updated. A drift prepare, or the prepare
	 * of a later interval cancelled while the current event resumes, has not.
	 */
	is_resume = (CONTAINER_OF(prepare_param, struct lll_event, prepare_param)->prepare_cb ==
		     resume_prepare_cb);
	if (is_resume) {
		/* Resume prepare being cancelled */
		lll->is_resume_prepare = 0U;
	}
#endif /* CONFIG_BT_CTLR_ADV_ISO_SLOT_WINDOW_JITTER */

	/* NOTE: Else clean the top half preparations of the aborted event
	 * currently in preparation pipeline.
	 */
	err = lll_hfclock_off();
	LL_ASSERT_ERR(err >= 0);

	/* Accumulate the latency as event is aborted while being in pipeline */
	if (false) {

#if defined(CONFIG_BT_CTLR_ADV_ISO_SLOT_WINDOW_JITTER)
	} else if (is_resume) {
		/* latency prepare already incremented as this is a resume being aborted. */

#endif /* CONFIG_BT_CTLR_ADV_ISO_SLOT_WINDOW_JITTER */
	} else {
		lll->lazy_prepare = prepare_param->lazy;
		lll->latency_prepare += (lll->lazy_prepare + 1U);
	}

	lll_done(prepare_param->param);
}

static void isr_tx_create(void *param)
{
	isr_tx_common(param, isr_tx_create, isr_done_create);
}

static void isr_tx_normal(void *param)
{
	isr_tx_common(param, isr_tx_normal, lll_isr_done);
}

static void isr_tx_common(void *param,
			  radio_isr_cb_t isr_tx,
			  radio_isr_cb_t isr_done)
{
	struct pdu_bis *pdu = NULL;
	uint8_t data_chan_use = 0;
	struct lll_adv_iso *lll;
	uint8_t access_addr[4];
	uint64_t payload_count;
	uint16_t data_chan_id;
	uint8_t crc_init[3];
	uint8_t is_ctrl;
	uint8_t bis;

#if defined(HAL_RADIO_GPIO_HAVE_PA_PIN)
	uint16_t pa_iss_us = 0U;
#endif /* HAL_RADIO_GPIO_HAVE_PA_PIN */

	if (IS_ENABLED(CONFIG_BT_CTLR_PROFILE_ISR)) {
		lll_prof_latency_capture();
	}

	lll = param;

	/* Sequential or Interleaved BIS subevents decision */
	const bool is_sequential_packing = (lll->bis_spacing >= (lll->sub_interval * lll->nse));

	is_ctrl = 0U;
	if (false) {

#if defined(CONFIG_BT_CTLR_ADV_ISO_SEQUENTIAL)
	} else if (is_sequential_packing) {
		/* Sequential Tx complete flow */
		if (lll->bn_curr < lll->bn) {
			/* transmit the (bn_curr)th Tx PDU of bis_curr */
			lll->bn_curr++; /* post increment */

			bis = lll->bis_curr;

		} else if (lll->irc_curr < lll->irc) {
			/* transmit the (bn_curr)th Tx PDU of bis_curr */
			lll->bn_curr = 1U;
			lll->irc_curr++; /* post increment */

			bis = lll->bis_curr;

		} else if (lll->ptc_curr < lll->ptc) {
			lll->ptc_curr++; /* pre increment */
			/* transmit the (ptc_curr * bn)th Tx PDU */

			bis = lll->bis_curr;

		} else if (lll->bis_curr < lll->num_bis) {
			lll->bis_curr++;
			lll->ptc_curr = 0U;
			lll->irc_curr = 1U;
			/* transmit the (bn_curr)th PDU of bis_curr */
			lll->bn_curr = 1U;

			bis = lll->bis_curr;
		} else {
			is_ctrl = 1U;
		}
#endif /* CONFIG_BT_CTLR_ADV_ISO_SEQUENTIAL */

#if defined(CONFIG_BT_CTLR_ADV_ISO_INTERLEAVED)
	} else if (!is_sequential_packing) {
		/* Interleaved Tx complete flow */
		if (lll->bis_curr < lll->num_bis) {
			lll->bis_curr++;

			bis = lll->bis_curr;
		} else if (lll->bn_curr < lll->bn) {
			lll->bn_curr++;
			lll->bis_curr = 1U;

			bis = lll->bis_curr;
		} else if (lll->irc_curr < lll->irc) {
			lll->irc_curr++;
			lll->bn_curr = 1U;
			lll->bis_curr = 1U;

			bis = lll->bis_curr;
		} else if (lll->ptc_curr < lll->ptc) {
			lll->ptc_curr++;
			lll->bis_curr = 1U;

			bis = lll->bis_curr;
		} else {
			is_ctrl = 1U;
		}
#endif /* CONFIG_BT_CTLR_ADV_ISO_INTERLEAVED */

	} else {
		bis = 0U;

		LL_ASSERT_DBG(false);
	}

	if (!is_ctrl) {
		/* ISO data subevent, nothing to do here */

	} else if (lll->term_ack) {
		/* Transmit the control PDU and close the BIG event
		 *  there after.
		 */
		struct pdu_big_ctrl_term_ind *term;

		pdu = radio_pkt_big_ctrl_get();
		pdu->ll_id = PDU_BIS_LLID_CTRL;
		pdu->cssn = lll->cssn;
		pdu->cstf = 0U;

		pdu->len = offsetof(struct pdu_big_ctrl, ctrl_data) +
			   sizeof(struct pdu_big_ctrl_term_ind);
		pdu->ctrl.opcode = PDU_BIG_CTRL_TYPE_TERM_IND;

		term = (void *)&pdu->ctrl.term_ind;
		term->reason = lll->term_reason;
		term->instant = lll->ctrl_instant;

		/* control subevent to use bis = 0 and se_n = 1 */
		bis = 0U;
		payload_count = lll->payload_count - lll->bn;

	} else if (((lll->chm_req - lll->chm_ack) & CHM_STATE_MASK) ==
		   CHM_STATE_SEND) {
		/* Transmit the control PDU and stop after 6 intervals
		 */
		struct pdu_big_ctrl_chan_map_ind *chm;

		pdu = radio_pkt_big_ctrl_get();
		pdu->ll_id = PDU_BIS_LLID_CTRL;
		pdu->cssn = lll->cssn;
		pdu->cstf = 0U;

		pdu->len = offsetof(struct pdu_big_ctrl, ctrl_data) +
			   sizeof(struct pdu_big_ctrl_chan_map_ind);
		pdu->ctrl.opcode = PDU_BIG_CTRL_TYPE_CHAN_MAP_IND;

		chm = (void *)&pdu->ctrl.chan_map_ind;
		(void)memcpy(chm->chm, lll->chm_chan_map, sizeof(chm->chm));
		chm->instant = lll->ctrl_instant;

		/* control subevent to use bis = 0 and se_n = 1 */
		bis = 0U;
		payload_count = lll->payload_count - lll->bn;

	} else {
		/* All subevents in the ISO interval is done. */
		struct lll_adv_iso_stream *stream;
		uint16_t stream_handle;
		memq_link_t *link;
		uint16_t handle;

		if (IS_ENABLED(CONFIG_BT_CTLR_PROFILE_ISR)) {
			lll_prof_cputime_capture();
		}

		for (uint8_t bis_idx = 0U; bis_idx < lll->num_bis; bis_idx++) {
			stream_handle = lll->stream_handle[bis_idx];
			handle = LL_BIS_ADV_HANDLE_FROM_IDX(stream_handle);
			stream = ull_adv_iso_lll_stream_get(stream_handle);
			LL_ASSERT_DBG(stream);

			do {
				struct node_tx_iso *tx;

				link = memq_peek(stream->memq_tx.head,
						 stream->memq_tx.tail,
						 (void **)&tx);
				if (link) {
					if (tx->payload_count >=
					    lll->payload_count) {
						break;
					}

					memq_dequeue(stream->memq_tx.tail,
						     &stream->memq_tx.head,
						     NULL);

					tx->next = link;
					ull_iso_lll_ack_enqueue(handle, tx);
				}
			} while (link);
		}

		/* Close the BIG event as no more subevents */
		radio_isr_set(isr_done, lll);
		radio_disable();

		return;
	}

	/* Call to ensure packet/event timer accumulates the elapsed time
	 * under single timer use, and/or wait for PHYEND when using PLLEN state.
	 */
	(void)radio_is_tx_done();

	lll_isr_tx_status_reset();

	/* Calculate the Access Address for the BIS event */
	util_bis_aa_le32(bis, lll->seed_access_addr, access_addr);
	data_chan_id = lll_chan_id(access_addr);

	/* Calculate the CRC init value for the BIS event,
	 * preset with the BaseCRCInit value from the BIGInfo data the most
	 * significant 2 octets and the BIS_Number for the specific BIS in the
	 * least significant octet.
	 */
	crc_init[0] = bis;
	(void)memcpy(&crc_init[1], lll->base_crc_init, sizeof(uint16_t));

	radio_aa_set(access_addr);
	radio_crc_configure(PDU_CRC_POLYNOMIAL, sys_get_le24(crc_init));

	/* Get ISO data PDU, not control subevent */
	if (!pdu) {
		uint16_t payload_index;

		if (lll->ptc_curr) {
			/* FIXME: Do not remember why ptc is 4 bits, it should be 5 bits as ptc is a
			 *        running buffer offset related to nse.
			 *        Fix ptc and ptc_curr definitions, until then there is an assertion
			 *        check when ptc is calculated in ptc_calc function.
			 */
			uint8_t ptx_idx = lll->ptc_curr - 1U; /* max. nse 5 bits */
			uint8_t ptx_payload_idx;
			uint16_t ptx_group_mult;
			uint8_t ptx_group_idx;

			/* Calculate group index and multiplier for deriving
			 * pre-transmission payload index.
			 */
			ptx_group_idx = ptx_idx / lll->bn; /* 5 bits */
			ptx_payload_idx = ptx_idx - ptx_group_idx * lll->bn; /* 8 bits */
			ptx_group_mult = (ptx_group_idx + 1U) * lll->pto; /* 9 bits */
			payload_index = ptx_payload_idx + ptx_group_mult * lll->bn; /* 13 bits */

			/* FIXME: memq_peek_n function does not support indices > UINT8_MAX,
			 *        add assertion check to honor this limitation.
			 */
			LL_ASSERT_DBG(payload_index <= UINT8_MAX);
		} else {
			payload_index  = lll->bn_curr - 1U; /* 3 bits */
		}

		payload_count = lll->payload_count + payload_index - lll->bn;

#if !TEST_WITH_DUMMY_PDU
		struct lll_adv_iso_stream *stream;
		uint16_t stream_handle;
		struct node_tx_iso *tx;
		memq_link_t *link;

		stream_handle = lll->stream_handle[lll->bis_curr - 1U];
		stream = ull_adv_iso_lll_stream_get(stream_handle);
		LL_ASSERT_DBG(stream);

		link = memq_peek_n(stream->memq_tx.head, stream->memq_tx.tail,
				   payload_index, (void **)&tx);
		if (!link || (tx->payload_count != payload_count)) {
			payload_index = 0U;
			do {
				link = memq_peek_n(stream->memq_tx.head,
						   stream->memq_tx.tail,
						   payload_index, (void **)&tx);
				payload_index++;
			} while (link &&
				 (tx->payload_count < payload_count));
		}
		if (!link || (tx->payload_count != payload_count)) {
			/* FIXME: Do not transmit on air an empty PDU if this is a Pre-Transmission
			 *        subevent, instead use radio_tmr_start_us() to schedule next valid
			 *        subevent.
			 */
			pdu = radio_pkt_empty_get();
			pdu->ll_id = lll->framing ? PDU_BIS_LLID_FRAMED :
						    PDU_BIS_LLID_START_CONTINUE;
			pdu->len = 0U;
		} else {
			pdu = (void *)tx->pdu;
		}
		pdu->cssn = lll->cssn;
		pdu->cstf = (lll->term_req || !!(lll->chm_req - lll->chm_ack));

#else /* TEST_WITH_DUMMY_PDU */
		pdu = radio_pkt_scratch_get();
		if (lll->bn_curr >= lll->bn && !(lll->ptc_curr % lll->bn)) {
			pdu->ll_id = PDU_BIS_LLID_COMPLETE_END;
		} else {
			pdu->ll_id = PDU_BIS_LLID_START_CONTINUE;
		}
		pdu->len = LL_BIS_OCTETS_TX_MAX;
		pdu->cssn = lll->cssn;
		pdu->cstf = 0U;

		pdu->payload[0] = lll->bn_curr;
		pdu->payload[1] = lll->irc_curr;
		pdu->payload[2] = lll->ptc_curr;
		pdu->payload[3] = lll->bis_curr;

		pdu->payload[4] = payload_count;
		pdu->payload[5] = payload_count >> 8;
		pdu->payload[6] = payload_count >> 16;
		pdu->payload[7] = payload_count >> 24;
		pdu->payload[8] = payload_count >> 32;
#endif /* TEST_WITH_DUMMY_PDU */

		data_chan_use = lll->next_chan_use;
	}
	pdu->rfu = 0U;

	if (!bis) {
		const uint16_t event_counter = payload_count / lll->bn;

		/* Calculate the radio channel to use for ISO event */
		data_chan_use = lll_chan_iso_event(event_counter, data_chan_id,
						   lll->data_chan_map,
						   lll->data_chan_count,
						   &lll->data_chan.prn_s,
						   &lll->data_chan.remap_idx);
	}

	lll_chan_set(data_chan_use);

	/* Encryption */
	if (IS_ENABLED(CONFIG_BT_CTLR_BROADCAST_ISO_ENC) &&
	    pdu->len && lll->enc) {
		lll->ccm_tx.counter = payload_count;

		(void)memcpy(lll->ccm_tx.iv, lll->giv, 4U);
		mem_xor_32(lll->ccm_tx.iv, lll->ccm_tx.iv, access_addr);

		radio_pkt_tx_set(radio_ccm_iso_tx_pkt_set(&lll->ccm_tx,
						RADIO_PKT_CONF_PDU_TYPE_BIS,
						pdu));
	} else {
		radio_pkt_tx_set(pdu);
	}

	/* Control subevent, then complete subevent and close radio use */
	if (!bis) {
		uint8_t pkt_flags;

		pkt_flags = RADIO_PKT_CONF_FLAGS(RADIO_PKT_CONF_PDU_TYPE_BIS,
						 lll->phy,
						 RADIO_PKT_CONF_CTE_DISABLED);
		if (lll->enc) {
			radio_pkt_configure(RADIO_PKT_CONF_LENGTH_8BIT,
					    (sizeof(struct pdu_big_ctrl) + PDU_MIC_SIZE),
					    pkt_flags);
		} else {
			radio_pkt_configure(RADIO_PKT_CONF_LENGTH_8BIT,
					    sizeof(struct pdu_big_ctrl),
					    pkt_flags);
		}

		radio_switch_complete_and_b2b_tx_disable();

		radio_isr_set(isr_done_term, lll);
	} else {
		uint16_t iss_us;

		/* Calculate next subevent start based on previous PDU length */
		iss_us = is_sequential_packing ? lll->sub_interval : lll->bis_spacing;
		iss_us -= PDU_BIS_US(pdu->len, ((pdu->len) ? lll->enc : 0U),
				     lll->phy, lll->phy_flags);

		radio_tmr_tifs_set(iss_us);
		radio_switch_complete_and_b2b_tx(lll->phy, lll->phy_flags,
						 lll->phy, lll->phy_flags);

		radio_isr_set(isr_tx, lll);

#if defined(HAL_RADIO_GPIO_HAVE_PA_PIN)
		/* local variable used later to store iss_us next subevent PA
		 * setup.
		 */
		pa_iss_us = iss_us;
#endif /* HAL_RADIO_GPIO_HAVE_PA_PIN */
	}

	/* assert if radio packet ptr is not set and radio started tx */
	if (IS_ENABLED(CONFIG_BT_CTLR_PROFILE_ISR)) {
		LL_ASSERT_MSG(!radio_is_ready(), "%s: Radio ISR latency: %u", __func__,
			      lll_prof_latency_get());
	} else {
		LL_ASSERT_ERR(!radio_is_ready());
	}

	if (IS_ENABLED(CONFIG_BT_CTLR_PROFILE_ISR)) {
		lll_prof_cputime_capture();
	}

	if (IS_ENABLED(CONFIG_BT_CTLR_PROFILE_ISR) || IS_ENABLED(HAL_RADIO_GPIO_HAVE_PA_PIN)) {
		/* setup capture of PDU end timestamp */
		radio_tmr_end_capture();
	}

#if defined(HAL_RADIO_GPIO_HAVE_PA_PIN)
	if (IS_ENABLED(CONFIG_BT_CTLR_PROFILE_ISR)) {
		/* PA/LNA enable is overwriting packet end used in ISR
		 * profiling, hence back it up for later use.
		 */
		lll_prof_radio_end_backup();
	}

	radio_gpio_pa_setup();
	radio_gpio_pa_lna_enable(radio_tmr_tifs_base_get() +
				 lll->pa_iss_us -
				 (EVENT_CLOCK_JITTER_US << 1U) -
				 radio_tx_chain_delay_get(lll->phy,
							  lll->phy_flags) -
				 HAL_RADIO_GPIO_PA_OFFSET);

	/* Remember to use it for the next subevent PA setup */
	lll->pa_iss_us = pa_iss_us;

#endif /* HAL_RADIO_GPIO_HAVE_PA_PIN */

	/* Calculate ahead the next subevent channel index */
	const uint16_t event_counter = (lll->payload_count / lll->bn) - 1U;

	if (false) {

#if defined(CONFIG_BT_CTLR_ADV_ISO_SEQUENTIAL)
	} else if (is_sequential_packing) {
		next_chan_calc_seq(lll, event_counter, data_chan_id);
#endif /* CONFIG_BT_CTLR_ADV_ISO_SEQUENTIAL */

#if defined(CONFIG_BT_CTLR_ADV_ISO_INTERLEAVED)
	} else if (!is_sequential_packing) {
		next_chan_calc_int(lll, event_counter);
#endif /* CONFIG_BT_CTLR_ADV_ISO_INTERLEAVED */

	} else {
		LL_ASSERT_DBG(false);
	}

	if (IS_ENABLED(CONFIG_BT_CTLR_PROFILE_ISR)) {
		lll_prof_send();
	}
}

#if defined(CONFIG_BT_CTLR_ADV_ISO_SEQUENTIAL)
static void next_chan_calc_seq(struct lll_adv_iso *lll, uint16_t event_counter,
			       uint16_t data_chan_id)
{
	/* Calculate ahead the next subevent channel index */
	if ((lll->bn_curr < lll->bn) ||
	    (lll->irc_curr < lll->irc) ||
	    (lll->ptc_curr < lll->ptc)) {
		/* Calculate the radio channel to use for next subevent */
		lll->next_chan_use =
			lll_chan_iso_subevent(data_chan_id,
					      lll->data_chan_map,
					      lll->data_chan_count,
					      &lll->data_chan.prn_s,
					      &lll->data_chan.remap_idx);
	} else if (lll->bis_curr < lll->num_bis) {
		uint8_t access_addr[4];

		/* Calculate the Access Address for the next BIS subevent */
		util_bis_aa_le32((lll->bis_curr + 1U), lll->seed_access_addr,
				 access_addr);
		data_chan_id = lll_chan_id(access_addr);

		/* Calculate the radio channel to use for next BIS */
		lll->next_chan_use =
			lll_chan_iso_event(event_counter,
					   data_chan_id,
					   lll->data_chan_map,
					   lll->data_chan_count,
					   &lll->data_chan.prn_s,
					   &lll->data_chan.remap_idx);
	}
}
#endif /* CONFIG_BT_CTLR_ADV_ISO_SEQUENTIAL */

#if defined(CONFIG_BT_CTLR_ADV_ISO_INTERLEAVED)
static void next_chan_calc_int(struct lll_adv_iso *lll, uint16_t event_counter)
{
	struct lll_adv_iso_data_chan_interleaved *interleaved_data_chan;

	if ((lll->bis_curr >= lll->num_bis) &&
	    (lll->bn_curr >= lll->bn) &&
	    (lll->irc_curr >= lll->irc) &&
	    (lll->ptc_curr >= lll->ptc)) {
		return;
	}

	if ((lll->bis_curr < lll->num_bis) &&
	    (lll->bn_curr == 1U) &&
	    (lll->irc_curr == 1U) &&
	    (lll->ptc_curr == 0U)) {
		uint8_t access_addr[4];

		/* Calculate the Access Address for the next BIS subevent */
		util_bis_aa_le32((lll->bis_curr + 1U), lll->seed_access_addr,
				 access_addr);

		interleaved_data_chan =
			&lll->interleaved_data_chan[lll->bis_curr];
		interleaved_data_chan->id = lll_chan_id(access_addr);

		/* Calculate the radio channel to use for next BIS */
		lll->next_chan_use =
			lll_chan_iso_event(event_counter,
					   interleaved_data_chan->id,
					   lll->data_chan_map,
					   lll->data_chan_count,
					   &interleaved_data_chan->prn_s,
					   &interleaved_data_chan->remap_idx);
	} else {
		uint8_t bis_idx;

		if (lll->bis_curr >= lll->num_bis) {
			bis_idx = 0U;
		} else {
			bis_idx = lll->bis_curr;
		}

		interleaved_data_chan = &lll->interleaved_data_chan[bis_idx];

		/* Calculate the radio channel to use for next subevent */
		lll->next_chan_use =
			lll_chan_iso_subevent(interleaved_data_chan->id,
					      lll->data_chan_map,
					      lll->data_chan_count,
					      &interleaved_data_chan->prn_s,
					      &interleaved_data_chan->remap_idx);
	}
}

#if defined(CONFIG_BT_CTLR_ADV_ISO_SLOT_WINDOW_JITTER)
/* Advance the channel calculation of each BIS to its last subevent before the subevent with
 * index se_curr of the current BIS, and return the channel of that subevent. The BIS after the
 * current BIS have one subevent less before it.
 */
static uint8_t next_chan_skip_int(struct lll_adv_iso *lll, uint16_t event_counter,
				  uint8_t se_curr)
{
	uint8_t data_chan_use = 0U;

	for (uint8_t bis = 1U; bis <= lll->num_bis; bis++) {
		struct lll_adv_iso_data_chan_interleaved *interleaved_data_chan;
		uint8_t access_addr[4];
		uint8_t chan_use;
		uint8_t se_count;

		se_count = (bis <= lll->bis_curr) ? (se_curr + 1U) : se_curr;
		if (se_count == 0U) {
			continue;
		}

		interleaved_data_chan = &lll->interleaved_data_chan[bis - 1U];

		util_bis_aa_le32(bis, lll->seed_access_addr, access_addr);
		interleaved_data_chan->id = lll_chan_id(access_addr);

		chan_use = lll_chan_iso_event(event_counter, interleaved_data_chan->id,
					      lll->data_chan_map, lll->data_chan_count,
					      &interleaved_data_chan->prn_s,
					      &interleaved_data_chan->remap_idx);

		while (--se_count != 0U) {
			chan_use = lll_chan_iso_subevent(interleaved_data_chan->id,
							 lll->data_chan_map,
							 lll->data_chan_count,
							 &interleaved_data_chan->prn_s,
							 &interleaved_data_chan->remap_idx);
		}

		if (bis == lll->bis_curr) {
			data_chan_use = chan_use;
		}
	}

	return data_chan_use;
}
#endif /* CONFIG_BT_CTLR_ADV_ISO_SLOT_WINDOW_JITTER */
#endif  /* CONFIG_BT_CTLR_ADV_ISO_INTERLEAVED */

static void isr_done_create(void *param)
{
	lll_isr_status_reset();

	ull_done_extra_type_set(EVENT_DONE_EXTRA_TYPE_ADV_ISO_COMPLETE);

	lll_isr_cleanup(param);
}

static void isr_done_term(void *param)
{
	struct lll_adv_iso *lll;
	uint16_t elapsed_event;

	lll_isr_status_reset();

	lll = param;
	LL_ASSERT_DBG(lll->ctrl_expire);

	elapsed_event = lll->latency_event + 1U;
	if (lll->ctrl_expire > elapsed_event) {
		lll->ctrl_expire -= elapsed_event;
	} else {
		lll->ctrl_expire = 0U;

		if (lll->chm_req != lll->chm_ack) {
			struct lll_adv_sync *sync_lll;
			struct lll_adv *adv_lll;

			/* Reset channel map procedure requested */
			lll->chm_ack = lll->chm_req;

			/* Request periodic advertising to update channel map
			 * in the BIGInfo when filling BIG Offset until Thread
			 * context gets to update it using new PDU buffer.
			 */
			adv_lll = lll->adv;
			sync_lll = adv_lll->sync;
			if (sync_lll->iso_chm_done_req ==
			    sync_lll->iso_chm_done_ack) {
				struct node_rx_pdu *rx;

				/* Request ULL to update the channel map in the
				 * BIGInfo struct present in the current PDU of
				 * Periodic Advertising radio events. Channel
				 * Map is updated when filling the BIG offset.
				 */
				sync_lll->iso_chm_done_req++;

				/* Notify Thread context to update channel map
				 * in the BIGInfo struct present in the Periodic
				 * Advertising PDU.
				 */
				rx = ull_pdu_rx_alloc();
				LL_ASSERT_ERR(rx);

				rx->hdr.type = NODE_RX_TYPE_BIG_CHM_COMPLETE;
				rx->rx_ftr.param = lll;

				ull_rx_put_sched(rx->hdr.link, rx);
			}

			/* Use new channel map */
			lll->data_chan_count = lll->chm_chan_count;
			(void)memcpy(lll->data_chan_map, lll->chm_chan_map,
				     sizeof(lll->data_chan_map));
		} else {
			ull_done_extra_type_set(EVENT_DONE_EXTRA_TYPE_ADV_ISO_TERMINATE);
		}
	}

	lll_isr_cleanup(param);
}
