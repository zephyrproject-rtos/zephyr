/*
 * Copyright (c) 2020 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/bluetooth/hci_types.h>

#include "util/util.h"
#include "util/mem.h"
#include "util/memq.h"
#include "util/mayfly.h"
#include "util/dbuf.h"

#include "hal/ccm.h"
#include "hal/radio.h"
#include "hal/ticker.h"

#include "ticker/ticker.h"

#include "pdu_df.h"
#include "lll/pdu_vendor.h"
#include "pdu.h"

#include "lll.h"
#include "lll/lll_vendor.h"
#include "lll_clock.h"
#include "lll_chan.h"
#include "lll_scan.h"
#include "lll/lll_df_types.h"
#include "lll_sync.h"
#include "lll_sync_iso.h"
#include "lll_conn.h"
#include "lll_conn_iso.h"

#include "isoal.h"

#include "ull_tx_queue.h"

#include "ull_scan_types.h"
#include "ull_sync_types.h"
#include "ull_iso_types.h"
#include "ull_cs_types.h"
#include "ull_conn_types.h"
#include "ull_conn_iso_types.h"

#include "ull_internal.h"
#include "ull_scan_internal.h"
#include "ull_sync_internal.h"
#include "ull_iso_internal.h"
#include "ull_sync_iso_internal.h"
#include "ull_conn_internal.h"
#include "ull_conn_iso_internal.h"

#include "ll.h"

#include "bt_crypto.h"

#include "hal/debug.h"

static int init_reset(void);
static struct ll_sync_iso_set *sync_iso_get(uint8_t handle);
static struct ll_sync_iso_set *sync_iso_alloc(uint8_t handle);
static uint8_t sync_iso_handle_get(struct ll_sync_iso_set *sync);
static uint8_t sync_iso_handle_to_index(uint8_t handle);
static struct stream *sync_iso_stream_acquire(void);
static uint16_t sync_iso_stream_handle_get(struct lll_sync_iso_stream *stream);
static void timeout_cleanup(struct ll_sync_iso_set *sync_iso);
static void ticker_cb(uint32_t ticks_at_expire, uint32_t ticks_drift,
		      uint32_t remainder, uint16_t lazy, uint8_t force,
		      void *param);
static void ticker_start_op_cb(uint32_t status, void *param);
static void ticker_update_op_cb(uint32_t status, void *param);
static void ticker_stop_op_cb(uint32_t status, void *param);
static void sync_iso_disable(void *param);
static void disabled_cb(void *param);
static void lll_flush(void *param);
static void stop_ticker(struct ll_sync_iso_set *sync_iso, ticker_op_func fp_op_func);

static memq_link_t link_lll_prepare;
static struct mayfly mfy_lll_prepare = {0U, 0U, &link_lll_prepare, NULL, NULL};

static struct ll_sync_iso_set ll_sync_iso[CONFIG_BT_CTLR_SCAN_SYNC_ISO_SET];
static struct lll_sync_iso_stream
			stream_pool[CONFIG_BT_CTLR_SYNC_ISO_STREAM_COUNT];
static struct ll_iso_rx_test_mode
			test_mode[CONFIG_BT_CTLR_SYNC_ISO_STREAM_COUNT];
static void *stream_free;

#if defined(CONFIG_BT_CTLR_SYNC_ISO_SLOT_WINDOW_JITTER)
static struct ticker_ext normal_ticker_ext[CONFIG_BT_CTLR_SCAN_SYNC_ISO_SET];
static struct ticker_ext resume_ticker_ext[CONFIG_BT_CTLR_SCAN_SYNC_ISO_SET];
static memq_link_t link_lll_resume[CONFIG_BT_CTLR_SCAN_SYNC_ISO_SET];
static struct mayfly mfy_lll_resume[CONFIG_BT_CTLR_SCAN_SYNC_ISO_SET];

static void sync_iso_resume_ticker_start(struct ll_sync_iso_set *sync_iso);
#if !defined(CONFIG_BT_CTLR_JIT_SCHEDULING)
static uint32_t sync_iso_remaining_us_get(const struct lll_sync_iso *lll, uint8_t num_bis);
#endif /* !CONFIG_BT_CTLR_JIT_SCHEDULING */
#endif /* CONFIG_BT_CTLR_SYNC_ISO_SLOT_WINDOW_JITTER */

uint8_t ll_big_sync_create(uint8_t big_handle, uint16_t sync_handle,
			   uint8_t encryption, uint8_t *bcode, uint8_t mse,
			   uint16_t sync_timeout, uint8_t num_bis,
			   uint8_t *bis)
{
	struct ll_sync_iso_set *sync_iso;
	memq_link_t *link_sync_estab;
	memq_link_t *link_sync_lost;
	struct node_rx_pdu *node_rx;
	struct ll_sync_set *sync;
	struct lll_sync_iso *lll;
	int8_t last_index;

	sync = ull_sync_is_enabled_get(sync_handle);
	if (!sync) {
		return BT_HCI_ERR_UNKNOWN_ADV_IDENTIFIER;
	}

	if (sync->iso.sync_iso) {
		return BT_HCI_ERR_CMD_DISALLOWED;
	}

	sync_iso = sync_iso_get(big_handle);
	if (sync_iso) {
		/* BIG handle already in use */
		return BT_HCI_ERR_CMD_DISALLOWED;
	}

	sync_iso = sync_iso_alloc(big_handle);
	if (!sync_iso) {
		return BT_HCI_ERR_INSUFFICIENT_RESOURCES;
	}

	/* TODO: Check remaining parameters */

	/* Check BIS indices */
	last_index = -1;
	for (uint8_t i = 0U; i < num_bis; i++) {
		/* Stream index must be in valid range and in ascending order */
		if (!IN_RANGE(bis[i], 0x01, 0x1F) || (bis[i] <= last_index)) {
			return BT_HCI_ERR_INVALID_PARAM;

		} else if (bis[i] > sync->num_bis) {
			return BT_HCI_ERR_UNSUPP_FEATURE_PARAM_VAL;
		}
		last_index = bis[i];
	}

	/* Check if encryption supported */
	if (!IS_ENABLED(CONFIG_BT_CTLR_BROADCAST_ISO_ENC) &&
	    encryption) {
		return BT_HCI_ERR_CMD_DISALLOWED;
	};

	/* Check if requested encryption matches */
	if (encryption != sync->enc) {
		return BT_HCI_ERR_ENC_MODE_NOT_ACCEPTABLE;
	}

	/* Check if free BISes available */
	if ((num_bis > BT_CTLR_SYNC_ISO_STREAM_MAX) ||
	    (mem_free_count_get(stream_free) < num_bis)) {
		return BT_HCI_ERR_INSUFFICIENT_RESOURCES;
	}

	link_sync_estab = ll_rx_link_alloc();
	if (!link_sync_estab) {
		return BT_HCI_ERR_MEM_CAPACITY_EXCEEDED;
	}

	link_sync_lost = ll_rx_link_alloc();
	if (!link_sync_lost) {
		ll_rx_link_release(link_sync_estab);

		return BT_HCI_ERR_MEM_CAPACITY_EXCEEDED;
	}

	node_rx = ll_rx_alloc();
	if (!node_rx) {
		ll_rx_link_release(link_sync_lost);
		ll_rx_link_release(link_sync_estab);

		return BT_HCI_ERR_MEM_CAPACITY_EXCEEDED;
	}

	/* Initialize the ISO sync ULL context */
	sync_iso->sync = sync;
	sync_iso->is_stop = 0U;
	sync_iso->timeout = sync_timeout;
	sync_iso->timeout_reload = 0U;
	sync_iso->timeout_expire = 0U;
#if defined(CONFIG_BT_CTLR_SYNC_ISO_SLOT_WINDOW_JITTER)
	sync_iso->lazy_oust = 0U;
	sync_iso->ticks_drift_lag = 0;
#endif /* CONFIG_BT_CTLR_SYNC_ISO_SLOT_WINDOW_JITTER */

	/* Setup the periodic sync to establish ISO sync */
	node_rx->hdr.link = link_sync_estab;
	sync->iso.node_rx_estab = node_rx;
	sync_iso->node_rx_lost.rx.hdr.link = link_sync_lost;

	/* Initialize sync LLL context */
	lll = &sync_iso->lll;
	lll->is_lll_stop = 0U;
	lll->lazy_prepare = 0U;
	lll->latency_prepare = 0U;
	lll->latency_event = 0U;
	lll->window_widening_prepare_us = 0U;
	lll->window_widening_event_us = 0U;
	lll->ctrl = 0U;
	lll->cssn_curr = 0U;
	lll->cssn_next = 0U;
	lll->term_reason = 0U;

	if (IS_ENABLED(CONFIG_BT_CTLR_BROADCAST_ISO_ENC) && encryption) {
		const uint8_t BIG1[16] = {0x31, 0x47, 0x49, 0x42, };
		const uint8_t BIG2[4]  = {0x32, 0x47, 0x49, 0x42};
		uint8_t igltk[16];
		int err;

		/* Calculate GLTK */
		err = bt_crypto_h7(BIG1, bcode, igltk);
		LL_ASSERT_DBG(!err);
		err = bt_crypto_h6(igltk, BIG2, sync_iso->gltk);
		LL_ASSERT_DBG(!err);

		lll->enc = 1U;
	} else {
		lll->enc = 0U;
	}

	/* TODO: Implement usage of MSE to limit listening to subevents */

	/* Allocate streams */
	lll->stream_count = num_bis;
	for (uint8_t i = 0U; i < num_bis; i++) {
		struct lll_sync_iso_stream *stream;

		stream = (void *)sync_iso_stream_acquire();
		stream->big_handle = big_handle;
		stream->bis_index = bis[i];
		stream->dp = NULL;
		stream->test_mode = &test_mode[i];
		memset(stream->test_mode, 0, sizeof(struct ll_iso_rx_test_mode));
		lll->stream_handle[i] = sync_iso_stream_handle_get(stream);
	}

	/* Initialize ULL and LLL headers */
	ull_hdr_init(&sync_iso->ull);
	lll_hdr_init(lll, sync_iso);

	/* Enable periodic advertising to establish ISO sync */
	sync->iso.sync_iso = sync_iso;

	return BT_HCI_ERR_SUCCESS;
}

uint8_t ll_big_sync_terminate(uint8_t big_handle, void **rx)
{
	static memq_link_t link;
	static struct mayfly mfy = {0, 0, &link, NULL, lll_flush};

	struct ll_sync_iso_set *sync_iso;
	memq_link_t *link_sync_estab;
	struct node_rx_pdu *node_rx;
	memq_link_t *link_sync_lost;
	struct ll_sync_set *sync;
	struct k_sem sem;
	uint32_t ret;
	int err;

	sync_iso = sync_iso_get(big_handle);
	if (!sync_iso) {
		return BT_HCI_ERR_UNKNOWN_ADV_IDENTIFIER;
	}

	sync = sync_iso->sync;
	if (sync && sync->iso.sync_iso) {
		struct node_rx_sync_iso *se;

		if (sync->iso.sync_iso != sync_iso) {
			return BT_HCI_ERR_CMD_DISALLOWED;
		}
		sync->iso.sync_iso = NULL;

		node_rx = sync->iso.node_rx_estab;
		link_sync_estab = node_rx->hdr.link;
		link_sync_lost = sync_iso->node_rx_lost.rx.hdr.link;

		ll_rx_link_release(link_sync_lost);
		ll_rx_link_release(link_sync_estab);
		ll_rx_release(node_rx);

		node_rx = (void *)&sync_iso->node_rx_lost;
		node_rx->hdr.type = NODE_RX_TYPE_SYNC_ISO;
		node_rx->hdr.handle = big_handle;

		/* NOTE: Since NODE_RX_TYPE_SYNC_ISO is only generated from ULL
		 *       context, pass ULL context as parameter.
		 */
		node_rx->rx_ftr.param = sync_iso;

		/* NOTE: struct node_rx_lost has uint8_t member store the reason.
		 */
		se = (void *)node_rx->pdu;
		se->status = BT_HCI_ERR_OP_CANCELLED_BY_HOST;

		*rx = node_rx;

		return BT_HCI_ERR_SUCCESS;
	}

	err = ull_ticker_stop_with_mark((TICKER_ID_SCAN_SYNC_ISO_BASE +
					 sync_iso_handle_to_index(big_handle)),
					 sync_iso, &sync_iso->lll);
	LL_ASSERT_INFO2(err == 0 || err == -EALREADY, big_handle, err);
	if (err) {
		return BT_HCI_ERR_CMD_DISALLOWED;
	}

	/* Do a blocking mayfly call to LLL context for flushing any outstanding
	 * operations.
	 */
	k_sem_init(&sem, 0, 1);
	sync_iso->flush_sem = &sem;

	mfy.param = &sync_iso->lll;

	ret = mayfly_enqueue(TICKER_USER_ID_THREAD, TICKER_USER_ID_LLL, 0, &mfy);
	LL_ASSERT_ERR(!ret);

	k_sem_take(&sem, K_FOREVER);
	sync_iso->flush_sem = NULL;

	/* Release resources */
	ull_sync_iso_stream_release(sync_iso);

	link_sync_lost = sync_iso->node_rx_lost.rx.hdr.link;
	ll_rx_link_release(link_sync_lost);

	return BT_HCI_ERR_SUCCESS;
}

int ull_sync_iso_init(void)
{
	int err;

	err = init_reset();
	if (err) {
		return err;
	}

#if defined(CONFIG_BT_CTLR_SYNC_ISO_SLOT_WINDOW_JITTER)
	/* Mayfly memq links are owned by the mayfly queue once enqueued,
	 * initialize only at power up as queues persist across HCI reset.
	 */
	for (uint8_t i = 0U; i < CONFIG_BT_CTLR_SCAN_SYNC_ISO_SET; i++) {
		mfy_lll_resume[i]._link = &link_lll_resume[i];
		mfy_lll_resume[i].param = &ll_sync_iso[i].lll;
		mfy_lll_resume[i].fp = lll_sync_iso_resume;
	}
#endif /* CONFIG_BT_CTLR_SYNC_ISO_SLOT_WINDOW_JITTER */

	return 0;
}

int ull_sync_iso_reset(void)
{
	int err;

	err = init_reset();
	if (err) {
		return err;
	}

	return 0;
}

uint8_t ull_sync_iso_lll_index_get(struct lll_sync_iso *lll)
{
	return ARRAY_INDEX(ll_sync_iso, HDR_LLL2ULL(lll));
}

struct ll_sync_iso_set *ull_sync_iso_is_valid_get(struct ll_sync_iso_set *sync_iso)
{
	if (((uint8_t *)sync_iso < (uint8_t *)ll_sync_iso) ||
	    ((uint8_t *)sync_iso > ((uint8_t *)ll_sync_iso +
			       (sizeof(struct ll_sync_iso_set) *
				(CONFIG_BT_CTLR_SCAN_SYNC_ISO_SET - 1))))) {
		return NULL;
	}

	return sync_iso;
}

struct lll_sync_iso *ull_sync_iso_lll_is_valid_get(struct lll_sync_iso *lll)
{
	struct ll_sync_iso_set *sync_iso;

	sync_iso = HDR_LLL2ULL(lll);
	sync_iso = ull_sync_iso_is_valid_get(sync_iso);
	if (sync_iso) {
		return &sync_iso->lll;
	}

	return NULL;
}

struct ll_sync_iso_set *ull_sync_iso_by_stream_get(uint16_t handle)
{
	if (handle >= CONFIG_BT_CTLR_SYNC_ISO_STREAM_COUNT) {
		return NULL;
	}

	return sync_iso_get(stream_pool[handle].big_handle);
}

struct lll_sync_iso_stream *ull_sync_iso_stream_get(uint16_t handle)
{
	struct ll_sync_iso_set *sync_iso;

	/* Get the BIG Sync context and check for not being terminated */
	sync_iso = ull_sync_iso_by_stream_get(handle);
	if (!sync_iso || !sync_iso->sync) {
		return NULL;
	}

	return &stream_pool[handle];
}

struct lll_sync_iso_stream *ull_sync_iso_lll_stream_get(uint16_t handle)
{
	return ull_sync_iso_stream_get(handle);
}

void ull_sync_iso_stream_release(struct ll_sync_iso_set *sync_iso)
{
	struct lll_sync_iso *lll;

	lll = &sync_iso->lll;
	while (lll->stream_count--) {
		struct lll_sync_iso_stream *stream;
		struct ll_iso_datapath *dp;
		uint16_t stream_handle;

		stream_handle = lll->stream_handle[lll->stream_count];
		stream = ull_sync_iso_stream_get(stream_handle);
		LL_ASSERT_DBG(stream);

		dp = stream->dp;
		if (dp) {
			stream->dp = NULL;
			isoal_sink_destroy(dp->sink_hdl);
			ull_iso_datapath_release(dp);
		}

		mem_release(stream, &stream_free);
	}

	sync_iso->sync = NULL;
}

void ull_sync_iso_setup(struct ll_sync_iso_set *sync_iso,
			struct node_rx_pdu *node_rx,
			uint8_t *acad, uint8_t acad_len)
{
	struct lll_sync_iso_stream *stream;
	uint32_t ticks_slot_overhead;
	uint32_t sync_iso_offset_us;
	uint32_t ticks_slot_offset;
	uint32_t ticks_threshold;
	struct lll_sync_iso *lll;
	struct node_rx_ftr *ftr;
	struct pdu_big_info *bi;
	uint32_t ready_delay_us;
	uint32_t ticks_expire;
	uint32_t interval_us;
	uint32_t ticks_diff;
	uint32_t jitter_us;
	uint32_t slot_us;
	uint8_t num_bis;
	uint8_t bi_size;
	uint8_t handle;
	uint8_t index;
	uint32_t ret;
	uint8_t sca;

	while (acad_len) {
		const uint8_t hdr_len = acad[PDU_ADV_DATA_HEADER_LEN_OFFSET];

		if ((hdr_len >= PDU_ADV_DATA_HEADER_TYPE_SIZE) &&
		    (acad[PDU_ADV_DATA_HEADER_TYPE_OFFSET] ==
		     BT_DATA_BIG_INFO)) {
			break;
		}

		if (acad_len < (hdr_len + PDU_ADV_DATA_HEADER_LEN_SIZE)) {
			return;
		}

		acad_len -= hdr_len + PDU_ADV_DATA_HEADER_LEN_SIZE;
		acad += hdr_len + PDU_ADV_DATA_HEADER_LEN_SIZE;
	}

	if ((acad_len < (PDU_BIG_INFO_CLEARTEXT_SIZE +
			 PDU_ADV_DATA_HEADER_SIZE)) ||
	    ((acad[PDU_ADV_DATA_HEADER_LEN_OFFSET] !=
	      (PDU_ADV_DATA_HEADER_TYPE_SIZE + PDU_BIG_INFO_CLEARTEXT_SIZE)) &&
	     (acad[PDU_ADV_DATA_HEADER_LEN_OFFSET] !=
	      (PDU_ADV_DATA_HEADER_TYPE_SIZE + PDU_BIG_INFO_ENCRYPTED_SIZE)))) {
		return;
	}

	bi_size = acad[PDU_ADV_DATA_HEADER_LEN_OFFSET] -
		  PDU_ADV_DATA_HEADER_TYPE_SIZE;
	bi = (void *)&acad[PDU_ADV_DATA_HEADER_DATA_OFFSET];

	lll = &sync_iso->lll;
	(void)memcpy(lll->seed_access_addr, &bi->seed_access_addr,
		     sizeof(lll->seed_access_addr));
	(void)memcpy(lll->base_crc_init, &bi->base_crc_init,
		     sizeof(lll->base_crc_init));

	(void)memcpy(lll->data_chan_map, bi->chm_phy,
		     sizeof(lll->data_chan_map));
	lll->data_chan_map[4] &= 0x1F;
	lll->data_chan_count = util_ones_count_get(lll->data_chan_map,
						   sizeof(lll->data_chan_map));
	if (lll->data_chan_count < CHM_USED_COUNT_MIN) {
		return;
	}

	/* Reset ISO create BIG flag in the periodic advertising context */
	sync_iso->sync->iso.sync_iso = NULL;

	lll->phy = BIT(bi->chm_phy[4] >> 5);

	lll->num_bis = PDU_BIG_INFO_NUM_BIS_GET(bi);
	lll->bn = PDU_BIG_INFO_BN_GET(bi);
	lll->nse = PDU_BIG_INFO_NSE_GET(bi);
	lll->sub_interval = PDU_BIG_INFO_SUB_INTERVAL_GET(bi);
	lll->max_pdu = bi->max_pdu;
	lll->pto = PDU_BIG_INFO_PTO_GET(bi);
	lll->bis_spacing = PDU_BIG_INFO_SPACING_GET(bi);
	lll->irc = PDU_BIG_INFO_IRC_GET(bi);
	if (lll->pto) {
		uint8_t nse;
		uint8_t ptc;

		nse = lll->irc * lll->bn; /* 4 bits * 3 bits, total 7 bits */
		if (nse >= lll->nse) {
			return;
		}

		ptc = lll->nse - nse;

		/* FIXME: Do not remember why ptc is 4 bits, it should be 5 bits as ptc is a
		 *        running buffer offset related to nse.
		 *        Fix ptc and ptc_curr definitions, until then we keep an assertion check
		 *        here.
		 */
		LL_ASSERT_DBG(ptc <= BIT_MASK(4));
		lll->ptc = ptc;
	} else {
		lll->ptc = 0U;
	}
	lll->sdu_interval = PDU_BIG_INFO_SDU_INTERVAL_GET(bi);
	lll->max_sdu = PDU_BIG_INFO_MAX_SDU_GET(bi);

	/* Pick the 39-bit payload count, 1 MSb is framing bit */
	lll->payload_count = (uint64_t)bi->payload_count_framing[0];
	lll->payload_count |= (uint64_t)bi->payload_count_framing[1] << 8;
	lll->payload_count |= (uint64_t)bi->payload_count_framing[2] << 16;
	lll->payload_count |= (uint64_t)bi->payload_count_framing[3] << 24;
	lll->payload_count |= (uint64_t)(bi->payload_count_framing[4] & 0x7f) << 32;
	lll->framing = (bi->payload_count_framing[4] & 0x80) >> 7;

	/* Set establishment event countdown */
	lll->establish_events = CONN_ESTAB_COUNTDOWN;

	if (IS_ENABLED(CONFIG_BT_CTLR_BROADCAST_ISO_ENC) &&
	    lll->enc && (bi_size == PDU_BIG_INFO_ENCRYPTED_SIZE)) {
		const uint8_t BIG3[4]  = {0x33, 0x47, 0x49, 0x42};
		struct ccm *ccm_rx;
		uint8_t gsk[16];
		int err;

		/* Copy the GIV in BIGInfo */
		(void)memcpy(lll->giv, bi->giv, sizeof(lll->giv));

		/* Calculate GSK */
		err = bt_crypto_h8(sync_iso->gltk, bi->gskd, BIG3, gsk);
		LL_ASSERT_DBG(!err);

		/* Prepare the CCM parameters */
		ccm_rx = &lll->ccm_rx;
		ccm_rx->direction = 1U;
		(void)memcpy(&ccm_rx->iv[4], &lll->giv[4], 4U);
		(void)mem_rcopy(ccm_rx->key, gsk, sizeof(ccm_rx->key));

		/* NOTE: counter is filled in LLL */
	} else {
		lll->enc = 0U;
	}

	/* Initialize payload pointers */
	lll->payload_count_max = PDU_BIG_PAYLOAD_COUNT_MAX;
	lll->payload_tail = 0U;
	for (int i = 0; i < CONFIG_BT_CTLR_SYNC_ISO_STREAM_MAX; i++) {
		for (int j = 0; j < lll->payload_count_max; j++) {
			lll->payload[i][j] = NULL;
		}
	}

	lll->iso_interval = PDU_BIG_INFO_ISO_INTERVAL_GET(bi);
	interval_us = lll->iso_interval * PERIODIC_INT_UNIT_US;

	sync_iso->timeout_reload =
		RADIO_SYNC_EVENTS((sync_iso->timeout * 10U * USEC_PER_MSEC),
				  interval_us);

	sca = sync_iso->sync->lll.sca;
	lll->window_widening_periodic_us =
		DIV_ROUND_UP(((lll_clock_ppm_local_get() +
				   lll_clock_ppm_get(sca)) *
				 interval_us), USEC_PER_SEC);
	lll->window_widening_max_us = (interval_us >> 1) - EVENT_IFS_US;
	if (PDU_BIG_INFO_OFFS_UNITS_GET(bi)) {
		lll->window_size_event_us = OFFS_UNIT_300_US;
	} else {
		lll->window_size_event_us = OFFS_UNIT_30_US;
	}

	ftr = &node_rx->rx_ftr;

	ready_delay_us = lll_radio_rx_ready_delay_get(lll->phy, PHY_FLAGS_S8);

	/* Calculate the BIG Offset in microseconds */
	sync_iso_offset_us = ftr->radio_end_us;
	sync_iso_offset_us += PDU_BIG_INFO_OFFS_GET(bi) *
			      lll->window_size_event_us;
	/* Skip to first selected BIS subevent */
	stream = ull_sync_iso_stream_get(lll->stream_handle[0]);
	LL_ASSERT_DBG(stream);

	if (lll->bis_spacing >= (lll->sub_interval * lll->nse)) {
		sync_iso_offset_us += (stream->bis_index - 1U) *
				      lll->sub_interval *
				      ((lll->irc * lll->bn) + lll->ptc);
	} else {
		sync_iso_offset_us += (stream->bis_index - 1U) *
				      lll->bis_spacing;
	}

	sync_iso_offset_us -= EVENT_TICKER_RES_MARGIN_US;
	sync_iso_offset_us -= EVENT_JITTER_US;
	sync_iso_offset_us -= ready_delay_us;

	lll->window_widening_prepare_us = lll->window_widening_periodic_us;
	interval_us -= lll->window_widening_prepare_us;

	/* Number of maximum BISes to sync from the first BIS to sync */
	/* NOTE: When ULL scheduling is implemented for subevents, then update
	 * the time reservation as required.
	 */
	num_bis = lll->num_bis - (stream->bis_index - 1U);

	/* 1. Maximum PDU transmission time in 1M/2M/S8 PHY is 17040 us, or
	 * represented in 15-bits.
	 * 2. NSE in the range 1 to 31 is represented in 5-bits
	 * 3. num_bis in the range 1 to 31 is represented in 5-bits
	 *
	 * Hence, worst case event time can be represented in 25-bits plus
	 * one each bit for added ctrl_spacing and radio event overheads. I.e.
	 * 27-bits required and sufficiently covered by using 32-bit data type
	 * for time_us.
	 */

	if (IS_ENABLED(CONFIG_BT_CTLR_SYNC_ISO_RESERVE_MAX)) {
		uint32_t ctrl_spacing_us;

		/* Maximum time reservation for sequential and interleaved
		 * packing.
		 */
		if (lll->bis_spacing >= (lll->sub_interval * lll->nse)) {
			slot_us = lll->sub_interval * lll->nse * num_bis;
		} else {
			slot_us = lll->bis_spacing * lll->nse * num_bis;
		}

		/* Calculate ISO Receiver BIG control subevent timings */
		ctrl_spacing_us = PDU_BIS_US(sizeof(struct pdu_big_ctrl),
					     lll->enc, lll->phy, PHY_FLAGS_S8);
		slot_us += ctrl_spacing_us;

		jitter_us = 0U;

	} else if (lll->bis_spacing >= (lll->sub_interval * lll->nse)) {
		/* Time reservation omitting PTC subevents in sequential
		 * packing.
		 */
		if (IS_ENABLED(CONFIG_BT_CTLR_SYNC_ISO_SLOT_WINDOW_JITTER)) {
			slot_us = lll->sub_interval * lll->bn;
			jitter_us = lll->sub_interval * lll->bn * (lll->irc - 1U);
		} else {
			slot_us = lll->sub_interval * ((lll->nse * num_bis) - lll->ptc);
			jitter_us = 0U;
		}

	} else {
		/* Time reservation omitting PTC subevents in interleaved
		 * packing.
		 */
		if (IS_ENABLED(CONFIG_BT_CTLR_SYNC_ISO_SLOT_WINDOW_JITTER)) {
			slot_us = lll->bis_spacing * num_bis * lll->bn;
			jitter_us = lll->bis_spacing * num_bis * lll->bn * (lll->irc - 1U);
		} else {
			slot_us = lll->bis_spacing * (lll->nse - lll->ptc) * num_bis;
			jitter_us = 0U;
		}
	}

	/* Add radio ready delay */
	slot_us += ready_delay_us;
	slot_us += lll->window_widening_periodic_us << 1U;
	slot_us += EVENT_JITTER_US << 1U;

	/* Add implementation defined radio event overheads */
	if (IS_ENABLED(CONFIG_BT_CTLR_EVENT_OVERHEAD_RESERVE_MAX)) {
		slot_us += EVENT_OVERHEAD_START_US + EVENT_OVERHEAD_END_US;
	}

	sync_iso->ull.ticks_slot = HAL_TICKER_US_TO_TICKS_CEIL(slot_us);

	ticks_slot_offset = HAL_TICKER_US_TO_TICKS(EVENT_OVERHEAD_XTAL_US);
	if (IS_ENABLED(CONFIG_BT_CTLR_LOW_LAT)) {
		ticks_slot_overhead = ticks_slot_offset;
	} else {
		ticks_slot_overhead = 0U;
	}
	ticks_slot_offset += HAL_TICKER_US_TO_TICKS(EVENT_OVERHEAD_START_US);

	/* Check and skip to next interval if CPU processing introduces latency
	 * that can delay scheduling the first ISO event.
	 */
	ticks_expire = ftr->ticks_anchor - ticks_slot_offset +
		       HAL_TICKER_US_TO_TICKS(sync_iso_offset_us);
	ticks_threshold = ticker_ticks_now_get() +
			  HAL_TICKER_US_TO_TICKS(EVENT_OVERHEAD_START_US);
	ticks_diff = ticker_ticks_diff_get(ticks_expire, ticks_threshold);
	if (ticks_diff & BIT(HAL_TICKER_CNTR_MSBIT)) {
		sync_iso_offset_us += interval_us -
			lll->window_widening_periodic_us;
		lll->window_widening_prepare_us +=
			lll->window_widening_periodic_us;
		lll->payload_count += lll->bn;
	}

	/* setup to use ISO create prepare function until sync established */
	sync_iso->lll_prepare_fp = lll_sync_iso_create_prepare;

	handle = sync_iso_handle_get(sync_iso);
	index = sync_iso_handle_to_index(handle);

#if defined(CONFIG_BT_CTLR_SYNC_ISO_SLOT_WINDOW_JITTER)
#if defined(CONFIG_BT_TICKER_EXT_EXPIRE_INFO)
	normal_ticker_ext[index].expire_info_id = TICKER_NULL;
#endif /* CONFIG_BT_TICKER_EXT_EXPIRE_INFO */
#if !defined(CONFIG_BT_CTLR_JIT_SCHEDULING)
	normal_ticker_ext[index].ticks_slot_window =
		HAL_TICKER_US_TO_TICKS(jitter_us + slot_us);
	/* Tickers with slot window are placed after the whole BIG event */
	if (IS_ENABLED(CONFIG_BT_CTLR_SYNC_ISO_RESERVE_MAX)) {
		normal_ticker_ext[index].ticks_slot_max = 0U;
	} else {
		normal_ticker_ext[index].ticks_slot_max =
			MAX((HAL_TICKER_US_TO_TICKS_CEIL(slot_us +
							 sync_iso_remaining_us_get(lll, num_bis)) +
			     ticks_slot_overhead),
			    normal_ticker_ext[index].ticks_slot_window);
	}
	normal_ticker_ext[index].is_jitter_in_window = 1U;
	normal_ticker_ext[index].is_deadline_in_window = 1U;
#endif /* CONFIG_BT_CTLR_JIT_SCHEDULING */

	ret = ticker_start_ext(
#else /* !CONFIG_BT_CTLR_SYNC_ISO_SLOT_WINDOW_JITTER */
	ret = ticker_start(
#endif /* !CONFIG_BT_CTLR_SYNC_ISO_SLOT_WINDOW_JITTER */
			   TICKER_INSTANCE_ID_CTLR, TICKER_USER_ID_ULL_HIGH,
			   (TICKER_ID_SCAN_SYNC_ISO_BASE + index),
			   ftr->ticks_anchor - ticks_slot_offset,
			   HAL_TICKER_US_TO_TICKS(sync_iso_offset_us),
			   HAL_TICKER_US_TO_TICKS(interval_us),
			   HAL_TICKER_REMAINDER(interval_us),
#if !defined(CONFIG_BT_TICKER_LOW_LAT) && !defined(CONFIG_BT_CTLR_LOW_LAT)
			   TICKER_NULL_OUST_EXPIRE,
#else /* CONFIG_BT_TICKER_LOW_LAT || CONFIG_BT_CTLR_LOW_LAT */
			   TICKER_NULL_LAZY,
#endif /* CONFIG_BT_TICKER_LOW_LAT || CONFIG_BT_CTLR_LOW_LAT */
			   (sync_iso->ull.ticks_slot + ticks_slot_overhead),
			   ticker_cb, sync_iso,
			   ticker_start_op_cb, (void *)__LINE__
#if defined(CONFIG_BT_CTLR_SYNC_ISO_SLOT_WINDOW_JITTER)
			   ,
			   &normal_ticker_ext[index]
#endif /* CONFIG_BT_CTLR_SYNC_ISO_SLOT_WINDOW_JITTER */
			   );
	LL_ASSERT_ERR((ret == TICKER_STATUS_SUCCESS) ||
		      (ret == TICKER_STATUS_BUSY));
}

void ull_sync_iso_estab_done(struct node_rx_event_done *done)
{
	struct ll_sync_iso_set *sync_iso;
	struct node_rx_sync_iso *se;
	struct node_rx_pdu *rx;

	if (done->extra.trx_cnt || done->extra.estab_failed) {
		/* Get reference to ULL context */
		sync_iso = CONTAINER_OF(done->param, struct ll_sync_iso_set, ull);

		/* Switch to normal prepare */
		sync_iso->lll_prepare_fp = lll_sync_iso_prepare;

		/* Prepare BIG Sync Established */
		rx = (void *)sync_iso->sync->iso.node_rx_estab;
		rx->hdr.type = NODE_RX_TYPE_SYNC_ISO;
		rx->hdr.handle = sync_iso_handle_get(sync_iso);
		rx->rx_ftr.param = sync_iso;

		/* status value is stored in the PDU member of the node rx */
		se = (void *)rx->pdu;
		if (done->extra.estab_failed) {
			if (sync_iso->lll.term_reason != BT_HCI_ERR_SUCCESS) {
				se->status = sync_iso->lll.term_reason;
			} else {
				se->status = BT_HCI_ERR_CONN_FAIL_TO_ESTAB;
			}
		} else {
			se->status = BT_HCI_ERR_SUCCESS;
		}

		ll_rx_put_sched(rx->hdr.link, rx);
	}

	ull_sync_iso_done(done);
}

void ull_sync_iso_done(struct node_rx_event_done *done)
{
	struct ll_sync_iso_set *sync_iso;
	uint32_t ticks_drift_minus;
	uint32_t ticks_drift_plus;
	struct lll_sync_iso *lll;
	uint16_t elapsed_event;
	uint16_t latency_event;
	uint16_t lazy;
	uint8_t force;

	/* Get reference to ULL context */
	sync_iso = CONTAINER_OF(done->param, struct ll_sync_iso_set, ull);

	/* Ignore duplicate done events when is_stop set */
	if (sync_iso->is_stop != 0U) {
		return;
	}

	lll = &sync_iso->lll;

	/* Events elapsed used in timeout checks below */
	latency_event = lll->latency_event;

	/* Check for establishmet failure */
	if (done->extra.estab_failed) {
		/* Flag events in LLL pipeline to stop */
		sync_iso->is_stop = 1U;

		/* Stop Sync ISO Ticker directly. Establishment failure has been
		 * notified.
		 */
		stop_ticker(sync_iso, NULL);

		return;
	}

	/* Sync drift compensation and new skip calculation
	 */
	ticks_drift_plus = 0U;
	ticks_drift_minus = 0U;
	if (done->extra.trx_cnt) {
		/* Calculate drift in ticks unit */
		ull_drift_ticks_get(done, &ticks_drift_plus,
				    &ticks_drift_minus);

		/* Reset latency */
		lll->latency_event = 0U;
	}

#if defined(CONFIG_BT_CTLR_SYNC_ISO_SLOT_WINDOW_JITTER)
	/* A yielded event can be done after the next event has been prepared, then the drift
	 * compensation applies to the event thereafter, and the next event measures its drift
	 * from an anchor point that excludes this compensation. Exclude the compensation not
	 * included in the anchor point of this event, to not compensate the drift twice.
	 */
	int32_t ticks_drift = 0;

	if (done->extra.trx_cnt != 0U) {
		ticks_drift = (int32_t)ticks_drift_plus - (int32_t)ticks_drift_minus -
			      sync_iso->ticks_drift_lag;
		if (ticks_drift >= 0) {
			ticks_drift_plus = ticks_drift;
			ticks_drift_minus = 0U;
		} else {
			ticks_drift_plus = 0U;
			ticks_drift_minus = -ticks_drift;
		}
	}

	sync_iso->ticks_drift_lag = (ull_ref_get(&sync_iso->ull) != 0U) ? ticks_drift : 0;
#endif /* CONFIG_BT_CTLR_SYNC_ISO_SLOT_WINDOW_JITTER */

	force = 0U;
	elapsed_event = lll->lazy_prepare + 1U;

	/* Reset supervision countdown */
	if (done->extra.crc_valid) {
		sync_iso->timeout_expire = 0U;
	} else {
		/* if anchor point not sync-ed, start timeout countdown */
		if (!sync_iso->timeout_expire) {
			sync_iso->timeout_expire = sync_iso->timeout_reload;
		}
	}

	/* check timeout */
	if (sync_iso->timeout_expire) {
		if (sync_iso->timeout_expire > elapsed_event) {
			sync_iso->timeout_expire -= elapsed_event;

			/* break skip */
			lll->latency_event = 0U;

			if (sync_iso->timeout_expire <= CONN_ESTAB_COUNTDOWN) {
				force = 1U;
			} else if (latency_event) {
				force = 1U;
			}
		} else {
			timeout_cleanup(sync_iso);

			return;
		}
	}

	/* Channels excluded by the BIG channel map are reported as bad */
	lll_chan_metrics_chan_map_set(lll->data_chan_map);

#if defined(CONFIG_BT_CONN)
	/* Notification uses the PDU Rx pool of connections */
	if (lll_chan_metrics_is_notify()) {
		struct node_rx_pdu *rx;

		rx = ll_pdu_rx_alloc();
		if (rx) {
			(void)lll_chan_metrics_notify_clear();

			/* Prepare the rx packet structure */
			rx->hdr.type = NODE_RX_TYPE_CHAN_METRICS;
			rx->hdr.handle = NODE_RX_HANDLE_INVALID;

			/* enqueue chan metrics structure into queue */
			ll_rx_put_sched(rx->hdr.link, rx);
		}
	}
#endif /* CONFIG_BT_CONN */

	/* check if skip needs update */
	lazy = 0U;
	if (force || (latency_event != lll->latency_event)) {
		lazy = lll->latency_event + 1U;
	}

	/* Update Sync ticker instance */
	if (ticks_drift_plus || ticks_drift_minus || lazy || force) {
		uint8_t handle = sync_iso_handle_get(sync_iso);
		uint32_t ticker_status;

		/* Call to ticker_update can fail under the race
		 * condition where in the periodic sync role is being stopped
		 * but at the same time it is preempted by periodic sync event
		 * that gets into close state. Accept failure when periodic sync
		 * role is being stopped.
		 */
		ticker_status = ticker_update(TICKER_INSTANCE_ID_CTLR,
					      TICKER_USER_ID_ULL_HIGH,
					      (TICKER_ID_SCAN_SYNC_ISO_BASE +
					       sync_iso_handle_to_index(handle)),
					      ticks_drift_plus,
					      ticks_drift_minus, 0U, 0U,
					      lazy, force,
					      ticker_update_op_cb,
					      sync_iso);
		LL_ASSERT_ERR((ticker_status == TICKER_STATUS_SUCCESS) ||
			      (ticker_status == TICKER_STATUS_BUSY) ||
			      ((void *)sync_iso == ull_disable_mark_get()));
	}
}

void ull_sync_iso_done_terminate(struct node_rx_event_done *done)
{
	struct ll_sync_iso_set *sync_iso;
	struct lll_sync_iso *lll;
	struct node_rx_pdu *rx;

	/* Get reference to ULL context */
	sync_iso = CONTAINER_OF(done->param, struct ll_sync_iso_set, ull);
	lll = &sync_iso->lll;

	/* Flag events in LLL pipeline to stop */
	LL_ASSERT_DBG(sync_iso->is_stop == 0U);
	sync_iso->is_stop = 1U;

	/* Populate the Sync Lost which will be enqueued in disabled_cb */
	rx = (void *)&sync_iso->node_rx_lost;
	rx->hdr.handle = sync_iso_handle_get(sync_iso);
	rx->hdr.type = NODE_RX_TYPE_SYNC_ISO_LOST;
	rx->rx_ftr.param = sync_iso;

	*((uint8_t *)rx->pdu) = lll->term_reason;

	/* Stop Sync ISO Ticker */
	stop_ticker(sync_iso, ticker_stop_op_cb);
}

static void disable(uint8_t sync_idx)
{
	struct ll_sync_iso_set *sync_iso;
	int err;

	sync_iso = &ll_sync_iso[sync_idx];

	/* Stop any active resume ticker */
	(void)ticker_stop(TICKER_INSTANCE_ID_CTLR, TICKER_USER_ID_ULL_HIGH,
			  TICKER_ID_SCAN_SYNC_ISO_RESUME_BASE + sync_idx,
			  NULL, NULL);

	err = ull_ticker_stop_with_mark(TICKER_ID_SCAN_SYNC_ISO_BASE +
					sync_idx, sync_iso, &sync_iso->lll);
	LL_ASSERT_INFO2(err == 0 || err == -EALREADY, sync_idx, err);
}

static int init_reset(void)
{
	uint8_t idx;

	/* Disable all active BIGs (uses blocking ull_ticker_stop_with_mark) */
	for (idx = 0U; idx < CONFIG_BT_CTLR_SCAN_SYNC_ISO_SET; idx++) {
		disable(idx);
	}

	mem_init((void *)stream_pool, sizeof(struct lll_sync_iso_stream),
		 CONFIG_BT_CTLR_SYNC_ISO_STREAM_COUNT, &stream_free);

	memset(&ll_sync_iso, 0, sizeof(ll_sync_iso));

	/* Initialize LLL */
	return lll_sync_iso_init();
}

static struct ll_sync_iso_set *sync_iso_get(uint8_t handle)
{
	for (uint8_t idx = 0; idx < CONFIG_BT_CTLR_SCAN_SYNC_ISO_SET; idx++) {
		if (ll_sync_iso[idx].sync && ll_sync_iso[idx].big_handle == handle) {
			return &ll_sync_iso[idx];
		}
	}

	return NULL;
}

static struct ll_sync_iso_set *sync_iso_alloc(uint8_t handle)
{
	for (uint8_t idx = 0; idx < CONFIG_BT_CTLR_SCAN_SYNC_ISO_SET; idx++) {
		if (!ll_sync_iso[idx].sync) {
			ll_sync_iso[idx].big_handle = handle;
			return &ll_sync_iso[idx];
		}
	}

	return NULL;
}

static uint8_t sync_iso_handle_get(struct ll_sync_iso_set *sync)
{
	return sync->big_handle;
}

static uint8_t sync_iso_handle_to_index(uint8_t handle)
{
	return ARRAY_INDEX(ll_sync_iso, sync_iso_get(handle));
}

static struct stream *sync_iso_stream_acquire(void)
{
	return mem_acquire(&stream_free);
}

static uint16_t sync_iso_stream_handle_get(struct lll_sync_iso_stream *stream)
{
	return mem_index_get(stream, stream_pool, sizeof(*stream));
}

static void timeout_cleanup(struct ll_sync_iso_set *sync_iso)
{
	struct node_rx_pdu *rx;

	/* Flag events in LLL pipeline to stop */
	sync_iso->is_stop = 1U;

	/* Populate the Sync Lost which will be enqueued in disabled_cb */
	rx = (void *)&sync_iso->node_rx_lost;
	rx->hdr.handle = sync_iso_handle_get(sync_iso);
	rx->rx_ftr.param = sync_iso;

	if (sync_iso->lll_prepare_fp == lll_sync_iso_prepare) {
		rx->hdr.type = NODE_RX_TYPE_SYNC_ISO_LOST;
		*((uint8_t *)rx->pdu) = BT_HCI_ERR_CONN_TIMEOUT;
	} else {
		rx->hdr.type = NODE_RX_TYPE_SYNC_ISO;
		*((uint8_t *)rx->pdu) = BT_HCI_ERR_CONN_FAIL_TO_ESTAB;
	}

	/* Stop Sync ISO Ticker */
	stop_ticker(sync_iso, ticker_stop_op_cb);
}

#if defined(CONFIG_BT_CTLR_SYNC_ISO_SLOT_WINDOW_JITTER)
static void ticker_resume_cb(uint32_t ticks_at_expire, uint32_t ticks_drift,
			     uint32_t remainder, uint16_t lazy, uint8_t force,
			     void *param)
{
	struct ll_sync_iso_set *sync_iso;
	uint8_t index;
	uint32_t ret;

	ARG_UNUSED(remainder);
	ARG_UNUSED(lazy);
	ARG_UNUSED(force);

	sync_iso = param;
	index = ARRAY_INDEX(ll_sync_iso, sync_iso);

	/* Resume a yielded BIG event at the reserved repetition of the selected BIS */
	sync_iso->lll.ticks_resume = ticks_at_expire;
	ret = mayfly_enqueue(TICKER_USER_ID_ULL_HIGH, TICKER_USER_ID_LLL, 0U,
			     &mfy_lll_resume[index]);
	LL_ASSERT_ERR(!ret);

	/* Reserve a repetition of the selected BIS following the one just reserved */
	sync_iso_resume_ticker_start(sync_iso);
}

static void ticker_op_start_cb(uint32_t status, void *param)
{
	ARG_UNUSED(status);
	ARG_UNUSED(param);

	/* NOTE: The reservation is not placed when it collides with other reservations, say
	 *       an ULL scheduled reception of an AUX_ADV_IND PDU, the BIG event may then be
	 *       preempted and resumed without reserved time.
	 */
}

#if !defined(CONFIG_BT_CTLR_JIT_SCHEDULING)
/* Time of the BIG event, from the first selected BIS up to and including the BIG control
 * subevent, that follows the time reserved for the first repetition of the first selected BIS.
 */
static uint32_t sync_iso_remaining_us_get(const struct lll_sync_iso *lll, uint8_t num_bis)
{
	uint32_t remaining_us;

	if (lll->bis_spacing >= (lll->sub_interval * lll->nse)) {
		/* Sequential packing */
		remaining_us = (lll->bis_spacing * (num_bis - 1U)) +
			       (lll->sub_interval * (lll->nse - lll->bn));
	} else {
		/* Interleaved packing */
		remaining_us = (lll->sub_interval * (lll->nse - 1U)) -
			       (lll->bis_spacing * num_bis * (lll->bn - 1U));
	}

	remaining_us += PDU_BIS_US(sizeof(struct pdu_big_ctrl), lll->enc, lll->phy,
				   PHY_FLAGS_S8);

	return remaining_us;
}
#endif /* !CONFIG_BT_CTLR_JIT_SCHEDULING */

static void sync_iso_resume_ticker_start(struct ll_sync_iso_set *sync_iso)
{
	const struct lll_sync_iso *lll = &sync_iso->lll;
	uint32_t ticks_slot_window;
	uint32_t ticks_offset;
	uint32_t jitter_us;
	uint8_t bis_first;
	uint32_t ret;
	uint8_t index;

	sync_iso->resume_stream++;
	if (sync_iso->resume_stream >= lll->stream_count) {
		return;
	}

	/* Reserve the first repetition of the selected BIS, the remaining repetitions of the
	 * BIS are in the jitter window, same as the BIG ticker. The BIG ticker is anchored at
	 * the first selected BIS.
	 */
	jitter_us = lll->sub_interval * lll->bn * (lll->irc - 1U);
	ticks_slot_window = HAL_TICKER_US_TO_TICKS(jitter_us) + sync_iso->ull.ticks_slot;
	bis_first = stream_pool[lll->stream_handle[0]].bis_index;
	ticks_offset = HAL_TICKER_US_TO_TICKS(lll->bis_spacing *
		(stream_pool[lll->stream_handle[sync_iso->resume_stream]].bis_index - bis_first));

	index = ARRAY_INDEX(ll_sync_iso, sync_iso);
	resume_ticker_ext[index].ticks_slot_window = ticks_slot_window;
	/* Tickers with slot window are placed after the remaining BIG event */
	if (normal_ticker_ext[index].ticks_slot_max == 0U) {
		resume_ticker_ext[index].ticks_slot_max = 0U;
	} else if (normal_ticker_ext[index].ticks_slot_max > (ticks_offset + ticks_slot_window)) {
		resume_ticker_ext[index].ticks_slot_max =
			normal_ticker_ext[index].ticks_slot_max - ticks_offset;
	} else {
		resume_ticker_ext[index].ticks_slot_max = ticks_slot_window;
	}
	resume_ticker_ext[index].is_jitter_in_window = 1U;
	resume_ticker_ext[index].is_deadline_in_window = 1U;
	resume_ticker_ext[index].unforce = 1U;

#if defined(CONFIG_BT_TICKER_EXT_EXPIRE_INFO)
	resume_ticker_ext[index].expire_info_id = TICKER_NULL;
#endif /* CONFIG_BT_TICKER_EXT_EXPIRE_INFO */

	ret = ticker_start_ext(TICKER_INSTANCE_ID_CTLR, TICKER_USER_ID_ULL_HIGH,
			       (TICKER_ID_SCAN_SYNC_ISO_RESUME_BASE + index),
			       sync_iso->ticks_resume_anchor, ticks_offset,
			       TICKER_NULL_PERIOD, TICKER_NULL_REMAINDER,
			       TICKER_NULL_LAZY, sync_iso->ull.ticks_slot,
			       ticker_resume_cb, sync_iso, ticker_op_start_cb,
			       (void *)__LINE__, &resume_ticker_ext[index]);
	LL_ASSERT_ERR((ret == TICKER_STATUS_SUCCESS) ||
		      (ret == TICKER_STATUS_BUSY));
}
#endif /* CONFIG_BT_CTLR_SYNC_ISO_SLOT_WINDOW_JITTER */

static void ticker_cb(uint32_t ticks_at_expire, uint32_t ticks_drift,
		      uint32_t remainder, uint16_t lazy, uint8_t force,
		      void *param)
{
	static struct lll_prepare_param p;
	struct ll_sync_iso_set *sync_iso;
	struct lll_sync_iso *lll;
	uint32_t ret;
	uint8_t ref;

	DEBUG_RADIO_PREPARE_O(1);

	sync_iso = param;
	lll = &sync_iso->lll;

#if defined(CONFIG_BT_CTLR_SYNC_ISO_SLOT_WINDOW_JITTER)
	/* An ousted expiry is prepared too, the LLL resolves the overlap with other Broadcast
	 * ISO events by yielding at subevent boundaries. The lazy of an ousted expiry counts
	 * the ousted event, and the lazy of later expiries count the prepared ousted events,
	 * hence, exclude them from the lazy passed to LLL.
	 */
	if (!IS_ENABLED(CONFIG_BT_TICKER_LOW_LAT) && !IS_ENABLED(CONFIG_BT_CTLR_JIT_SCHEDULING) &&
	    ((lazy & TICKER_LAZY_OUST_EXPIRE_BITMASK) != 0U) && (sync_iso->timeout_reload != 0U)) {
		lazy &= ~TICKER_LAZY_OUST_EXPIRE_BITMASK;
		LL_ASSERT_DBG(lazy > sync_iso->lazy_oust);

		lazy -= sync_iso->lazy_oust + 1U;
		sync_iso->lazy_oust++;
	} else if ((lazy & TICKER_LAZY_OUST_EXPIRE_BITMASK) == 0U) {
		LL_ASSERT_DBG(lazy >= sync_iso->lazy_oust);

		lazy -= sync_iso->lazy_oust;
		sync_iso->lazy_oust = 0U;
	}
#endif /* CONFIG_BT_CTLR_SYNC_ISO_SLOT_WINDOW_JITTER */

	if (!IS_ENABLED(CONFIG_BT_TICKER_LOW_LAT) && !IS_ENABLED(CONFIG_BT_CTLR_JIT_SCHEDULING) &&
	    ((lazy & TICKER_LAZY_OUST_EXPIRE_BITMASK) != 0U)) {
		lazy &= ~TICKER_LAZY_OUST_EXPIRE_BITMASK;

		uint16_t timeout_expire = sync_iso->timeout_expire;

		/* Supervision timeout, if not started already */
		if (timeout_expire == 0U) {
			timeout_expire = sync_iso->timeout_reload;
		}

		/* lazy has been incremented by one when ousted */
		uint16_t elapsed_event = lazy;

		/* Check timeout threshold */
		if (timeout_expire > elapsed_event) {
			timeout_expire -= elapsed_event;
			if (timeout_expire <= CONN_ESTAB_COUNTDOWN) {
				uint8_t handle = sync_iso_handle_get(sync_iso);
				uint8_t index = sync_iso_handle_to_index(handle);
				uint32_t ticker_status;

				/* Call to ticker_update can fail under the race condition where in
				 * the periodic sync role is being stopped but at the same time it
				 * is preempted by periodic sync event that gets into close state.
				 * Accept failure when periodic sync role is being stopped.
				 */
				ticker_status = ticker_update(TICKER_INSTANCE_ID_CTLR,
							      TICKER_USER_ID_ULL_HIGH,
							      (TICKER_ID_SCAN_SYNC_ISO_BASE +
							       index), 0U, 0U, 0U, 0U, 0U, 1U,
							      ticker_update_op_cb, sync_iso);
				LL_ASSERT_ERR((ticker_status == TICKER_STATUS_SUCCESS) ||
					      (ticker_status == TICKER_STATUS_BUSY) ||
					      ((void *)sync_iso == ull_disable_mark_get()));
			}

			DEBUG_RADIO_CLOSE_O(0);
			return;
		}

		/* Timeout elapsed while being ousted, proceed with the prepare so that the
		 * event done handling terminates the synchronization.
		 */
	}

	/* Increment prepare reference count */
	ref = ull_ref_inc(&sync_iso->ull);
	LL_ASSERT_DBG(ref);

	/* Append timing parameters */
	p.ticks_at_expire = ticks_at_expire;
#if defined(CONFIG_BT_CTLR_SYNC_ISO_SLOT_WINDOW_JITTER)
	p.ticks_drift = ticks_drift;
#endif /* CONFIG_BT_CTLR_SYNC_ISO_SLOT_WINDOW_JITTER */
	p.remainder = remainder;
	p.lazy = lazy;
	p.force = force;
	p.param = lll;
	mfy_lll_prepare.fp = sync_iso->lll_prepare_fp;
	mfy_lll_prepare.param = &p;

	/* Kick LLL prepare */
	ret = mayfly_enqueue(TICKER_USER_ID_ULL_HIGH, TICKER_USER_ID_LLL, 0U,
			     &mfy_lll_prepare);
	LL_ASSERT_ERR(!ret);

#if defined(CONFIG_BT_CTLR_SYNC_ISO_SLOT_WINDOW_JITTER)
	if ((lll->stream_count > 1U) &&
	    (lll->bis_spacing >= (lll->sub_interval * lll->nse))) {
		/* The BIG ticker reserves a repetition of the first selected BIS, reserve a
		 * repetition of each successive selected BIS in sequential packing, so that a
		 * preempted BIG event can be resumed for reception.
		 */
		sync_iso->ticks_resume_anchor = ticker_ticks_diff_get(p.ticks_at_expire,
								      ticks_drift);
		sync_iso->resume_stream = 0U;

		sync_iso_resume_ticker_start(sync_iso);
	}
#endif /* CONFIG_BT_CTLR_SYNC_ISO_SLOT_WINDOW_JITTER */

	DEBUG_RADIO_PREPARE_O(1);
}

static void ticker_start_op_cb(uint32_t status, void *param)
{
	ARG_UNUSED(param);

	LL_ASSERT_ERR(status == TICKER_STATUS_SUCCESS);
}

static void ticker_update_op_cb(uint32_t status, void *param)
{
	LL_ASSERT_ERR((status == TICKER_STATUS_SUCCESS) ||
		      (param == ull_disable_mark_get()));
}

static void ticker_stop_op_cb(uint32_t status, void *param)
{
	static memq_link_t link;
	static struct mayfly mfy = {0U, 0U, &link, NULL, sync_iso_disable};
	uint32_t ret;

	LL_ASSERT_ERR(status == TICKER_STATUS_SUCCESS);

	/* Check if any pending LLL events that need to be aborted */
	mfy.param = param;
	ret = mayfly_enqueue(TICKER_USER_ID_ULL_LOW,
			     TICKER_USER_ID_ULL_HIGH, 0U, &mfy);
	LL_ASSERT_ERR(!ret);
}

static void sync_iso_disable(void *param)
{
	struct ll_sync_iso_set *sync_iso;
	struct ull_hdr *hdr;

	/* Check ref count to determine if any pending LLL events in pipeline */
	sync_iso = param;
	hdr = &sync_iso->ull;
	if (ull_ref_get(hdr)) {
		static memq_link_t link;
		static struct mayfly mfy = {0U, 0U, &link, NULL, lll_disable};
		uint32_t ret;

		mfy.param = &sync_iso->lll;

		/* Setup disabled callback to be called when ref count
		 * returns to zero.
		 */
		LL_ASSERT_ERR(!hdr->disabled_cb);
		hdr->disabled_param = mfy.param;
		hdr->disabled_cb = disabled_cb;

		/* Trigger LLL disable */
		ret = mayfly_enqueue(TICKER_USER_ID_ULL_HIGH,
				     TICKER_USER_ID_LLL, 0U, &mfy);
		LL_ASSERT_ERR(!ret);
	} else {
		/* No pending LLL events */
		disabled_cb(&sync_iso->lll);
	}
}

static void lll_flush(void *param)
{
	struct ll_sync_iso_set *sync_iso;
	uint8_t handle;

	/* Get reference to ULL context */
	sync_iso = HDR_LLL2ULL(param);
	handle = sync_iso_handle_get(sync_iso);

	lll_sync_iso_flush(handle, param);

	if (sync_iso->flush_sem) {
		k_sem_give(sync_iso->flush_sem);
	}
}

static void disabled_cb(void *param)
{
	static memq_link_t mfy_link;
	static struct mayfly mfy = {0U, 0U, &mfy_link, NULL, lll_flush};
	struct ll_sync_iso_set *sync_iso;
	struct node_rx_pdu *rx;
	memq_link_t *link;
	uint32_t ret;

	/* Get reference to ULL context */
	sync_iso = HDR_LLL2ULL(param);

	/* Generate BIG sync lost */
	rx = (void *)&sync_iso->node_rx_lost;
	LL_ASSERT_DBG(rx->hdr.link);
	link = rx->hdr.link;
	rx->hdr.link = NULL;

	/* Enqueue the BIG sync lost towards ULL context */
	ll_rx_put_sched(link, rx);

	mfy.param = param;
	ret = mayfly_enqueue(TICKER_USER_ID_ULL_HIGH,
			     TICKER_USER_ID_LLL, 0U, &mfy);
	LL_ASSERT_ERR(!ret);
}

static void stop_ticker(struct ll_sync_iso_set *sync_iso, ticker_op_func fp_op_func)
{

	uint8_t handle;
	uint32_t ret;

	handle = sync_iso_handle_get(sync_iso);

	(void)ticker_stop(TICKER_INSTANCE_ID_CTLR, TICKER_USER_ID_ULL_HIGH,
			  TICKER_ID_SCAN_SYNC_ISO_RESUME_BASE +
			  sync_iso_handle_to_index(handle), NULL, NULL);

	ret = ticker_stop(TICKER_INSTANCE_ID_CTLR, TICKER_USER_ID_ULL_HIGH,
			  TICKER_ID_SCAN_SYNC_ISO_BASE +
			  sync_iso_handle_to_index(handle),
			  fp_op_func, fp_op_func ? (void *)sync_iso : NULL);

	LL_ASSERT_ERR((ret == TICKER_STATUS_SUCCESS) ||
		      (ret == TICKER_STATUS_BUSY));
}
