/*
 * Copyright (c) 2020-2021 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

struct lll_sync_iso_stream {
	uint8_t big_handle;
	uint8_t bis_index;
	struct ll_iso_rx_test_mode *test_mode;
	struct ll_iso_datapath *dp;
};

struct lll_sync_iso_data_chan {
	uint16_t prn_s;
	uint16_t remap_idx;
};

struct lll_sync_iso_data_chan_interleaved {
	uint16_t prn_s;
	uint16_t remap_idx;
	uint16_t id;
};

struct lll_sync_iso {
	struct lll_hdr hdr;

	uint8_t seed_access_addr[4];
	uint8_t base_crc_init[2];

	uint16_t iso_interval;

	uint16_t lazy_prepare;
	uint16_t latency_prepare;
	uint16_t latency_event;

	union {
		struct lll_sync_iso_data_chan data_chan;

#if defined(CONFIG_BT_CTLR_SYNC_ISO_INTERLEAVED)
		struct lll_sync_iso_data_chan_interleaved
			interleaved_data_chan[BT_CTLR_SYNC_ISO_STREAM_MAX];
#endif /* CONFIG_BT_CTLR_SYNC_ISO_INTERLEAVED */
	};
	uint8_t  next_chan_use;
	uint8_t  ctrl_chan_use;

	/* Counter used by LLL abort of event when in unreserved time space to
	 * provide near fair scheduling of overlapping multiple Sync ISO sets.
	 */
	uint8_t abort_count;

	uint64_t payload_count:39;
	uint64_t framing:1;
	uint64_t enc:1;
	uint64_t ctrl:1;
	uint64_t cssn_curr:3;
	uint64_t cssn_next:3;

	uint8_t data_chan_map[PDU_CHANNEL_MAP_SIZE];
	uint8_t data_chan_count:6;
	uint8_t num_bis:5;
	uint8_t bn:3;
	uint8_t nse:5;
	uint8_t phy:3;

	uint32_t sub_interval:20;
	uint32_t max_pdu:8;
	uint32_t pto:4;

	uint32_t bis_spacing:20;
	uint32_t max_sdu:8;
	uint32_t irc:4;

	uint32_t sdu_interval:20;
	uint32_t irc_curr:4;
	uint32_t ptc_curr:4;
	uint32_t ptc:4;

	uint8_t bn_curr:3;
	uint8_t bis_curr:5;

	uint8_t stream_curr:5;
	uint8_t establish_events:3;

	/* Encryption */
	uint8_t giv[8];
	struct ccm ccm_rx;

	uint8_t chm_chan_map[PDU_CHANNEL_MAP_SIZE];
	uint8_t chm_chan_count:6;

	uint8_t term_reason;

	uint16_t ctrl_instant;

	uint8_t stream_count;
	uint16_t stream_handle[BT_CTLR_SYNC_ISO_STREAM_MAX];

	struct node_rx_pdu *payload[BT_CTLR_SYNC_ISO_STREAM_MAX]
				   [PDU_BIG_PAYLOAD_COUNT_MAX];
	uint8_t payload_count_max;
	uint8_t payload_tail;

	uint8_t trx_cnt;
	uint8_t crc_ok_anchor:1;

	/* Flag to stop events in LLL pipeline */
	uint8_t is_lll_stop:1;

#if defined(CONFIG_BT_CTLR_SYNC_ISO_SLOT_WINDOW_JITTER)
	uint8_t is_lll_resume:1;

	/* Set by the current event that yields to this ready event */
	uint8_t is_yield_to:1;

	/* Placed in the pipeline as a yielded event that preempts at its next subevent */
	uint8_t is_yielded:1;

	/* HF clock was running when the event was prepared */
	uint8_t is_hfclock_ready:1;

	/* Resume at the deadline when the event yields again, the deadline was reached
	 * before the event yielded.
	 */
	uint8_t is_resume_due:1;

	/* Anchor without drift of the current event, and the ticks to resume at */
	uint32_t ticks_anchor;
	uint32_t ticks_resume;

	uint32_t ticks_start;
	uint32_t ready_us;
	uint32_t aa_us;

	/* Next subevent to receive and its radio start ticks, used to
	 * yield the radio while idle and to resume at this subevent.
	 */
	uint32_t ticks_se_next;
	uint8_t se_next;

	/* Channel selection state at subevent chan_se, used to resume at a later subevent
	 * of the same BIS without repeating the channel selection from the BIS event start.
	 * Zero chan_se when not valid.
	 */
	struct lll_sync_iso_data_chan data_chan_se;
	uint8_t chan_se;
	uint8_t chan_se_use;

	/* Radio start ticks of the first subevent of the current event */
	uint32_t ticks_se_first;
#endif /* CONFIG_BT_CTLR_SYNC_ISO_SLOT_WINDOW_JITTER */

	/* Last scheduled subevent and its access address sync */
	uint32_t aa_se;
	uint8_t se;

#if defined(CONFIG_BT_CTLR_CHAN_METRICS_EVENT)
	/* Channel of the subevent being received */
	uint8_t chan_curr;
#endif /* CONFIG_BT_CTLR_CHAN_METRICS_EVENT */

#if defined(CONFIG_BT_CTLR_SYNC_ISO_SE_B2B_RX)
	/* Subevent whose radio enable is pre-armed back-to-back */
	uint8_t se_b2b;
#endif /* CONFIG_BT_CTLR_SYNC_ISO_SE_B2B_RX */

	uint32_t window_widening_periodic_us;
	uint32_t window_widening_max_us;
	uint32_t window_widening_prepare_us;
	uint32_t window_widening_event_us;
	uint32_t window_size_event_us;
};

int lll_sync_iso_init(void);
int lll_sync_iso_reset(void);
void lll_sync_iso_create_prepare(void *param);
void lll_sync_iso_prepare(void *param);
void lll_sync_iso_flush(uint8_t handle, struct lll_sync_iso *lll);
bool lll_sync_iso_is_defer_lossless(void *param, uint32_t ticks_duration);
bool lll_sync_iso_is_pending_lossless(const struct lll_event *e, uint32_t ticks_now,
				      uint32_t ticks_duration);
bool lll_sync_iso_is_pending_lossy(uint32_t ticks_duration);
bool lll_sync_iso_is_defer_overflow(const struct lll_event *e);
bool lll_sync_iso_is_pending_optional(const struct lll_event *e, uint32_t ticks_now);
void lll_sync_iso_resume(void *param);

extern uint8_t ull_sync_iso_lll_index_get(struct lll_sync_iso *lll);
extern struct lll_sync_iso *ull_sync_iso_lll_is_valid_get(struct lll_sync_iso *lll);
extern struct lll_sync_iso_stream *ull_sync_iso_lll_stream_get(uint16_t handle);
extern void ll_iso_rx_put(memq_link_t *link, void *rx);
extern void ll_rx_sched(void);
