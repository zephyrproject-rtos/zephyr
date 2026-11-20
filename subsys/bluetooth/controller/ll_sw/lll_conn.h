/*
 * Copyright (c) 2018-2019 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#if defined(CONFIG_BT_CTLR_CONN_META)
#include "lll_conn_meta.h"
#endif /* CONFIG_BT_CTLR_CONN_META */

#define LLL_CONN_RSSI_SAMPLE_COUNT 10
#define LLL_CONN_RSSI_THRESHOLD    4

#define LLL_CONN_MIC_NONE 0
#define LLL_CONN_MIC_PASS 1
#define LLL_CONN_MIC_FAIL 2


struct path_loss_params {
	uint16_t min_time_spent;
	uint8_t  enabled;
	uint8_t  high_threshold;
	uint8_t  high_hysteresis;
	uint8_t  low_threshold;
	uint8_t  low_hysteresis;
} __packed;

struct path_loss_state {
	uint16_t conn_handle;
	uint16_t min_time_counter;
	uint8_t  new_zone;
} __packed;

struct lll_tx {
	uint16_t handle;
	void *node;
};

struct node_tx {
	union {
		void        *next;
		memq_link_t *link;
	};

#if defined(CONFIG_BT_CTLR_TX_PDU_META)
	union {
		lll_tx_pdu_meta_t tx_pdu_meta __aligned(4); /* force alignment of union */
		struct {
			uint8_t _pdu_offset[LLL_TX_PDU_META_PDU_OFFSET];
			uint8_t pdu[0];
		};
	};
#else /* !CONFIG_BT_CTLR_TX_PDU_META */
	uint8_t pdu[];
#endif /* !CONFIG_BT_CTLR_TX_PDU_META */
};

/* As for node rx: keep pdu[] 2-byte aligned */
BUILD_ASSERT((offsetof(struct node_tx, pdu) % 2U) == 0U, "pdu[] must be 2-byte aligned");
#if defined(CONFIG_BT_CTLR_TX_PDU_META)
BUILD_ASSERT(LLL_TX_PDU_META_PDU_OFFSET <= sizeof(lll_tx_pdu_meta_t),
	     "pdu[] must start within the TX PDU metadata");
#endif /* CONFIG_BT_CTLR_TX_PDU_META */

#if defined(CONFIG_BT_CTLR_DATA_LENGTH)
struct data_pdu_length {
	uint16_t max_tx_octets;
	uint16_t max_rx_octets;
	uint16_t max_tx_time;
	uint16_t max_rx_time;
};
#endif /* CONFIG_BT_CTLR_DATA_LENGTH */

/* Number of PHYs a frame space is maintained for: LE 1M, LE 2M and LE Coded */
#define FSU_PHY_COUNT 3U

/* Frame spaces in microseconds used on a PHY */
struct lll_conn_fsu {
	uint16_t ifs_acl_cp_us;
	uint16_t ifs_acl_pc_us;
};

struct lll_conn {
	struct lll_hdr hdr;

	uint8_t access_addr[4];
	uint8_t crc_init[3];

	uint16_t tifs_tx_us;
	uint16_t tifs_rx_us;
	uint16_t tifs_hcto_us;
	uint16_t tifs_cis_us;

	uint16_t handle;
	uint16_t interval;

#if defined(CONFIG_BT_CTLR_SHORTER_CONNECTION_INTERVALS)
	/* Non-zero when interval is in CONN_SCI_INT_UNIT_US units, i.e. applied by the
	 * Connection Rate Update procedure.
	 */
	uint8_t interval_sci:1;
#endif /* CONFIG_BT_CTLR_SHORTER_CONNECTION_INTERVALS */

	uint16_t latency;
	uint16_t latency_prepare;
	uint16_t lazy_prepare;
	uint16_t latency_event;
	uint16_t event_counter;

	uint8_t data_chan_map[PDU_CHANNEL_MAP_SIZE];
	uint8_t data_chan_count:6;
	uint8_t data_chan_sel:1;
	uint8_t role:1;

#if defined(CONFIG_BT_CTLR_CONN_INTERVAL_SHORT)
	/* Channel map to use from the instant, applied in LLL as low latency connection events
	 * are prepared in ULL ahead of the instant by more than one connection interval.
	 */
	uint8_t data_chan_map_upd[PDU_CHANNEL_MAP_SIZE];
	uint8_t data_chan_count_upd;
	uint8_t data_chan_map_req;
	uint8_t data_chan_map_ack;
	uint16_t data_chan_map_instant;
#endif /* CONFIG_BT_CTLR_CONN_INTERVAL_SHORT */

	union {
		struct {
			uint8_t data_chan_hop;
			uint8_t data_chan_use;
		};

		uint16_t data_chan_id;
	};

	union {
		struct {
			uint8_t initiated:1;
			uint8_t cancelled:1;
			uint8_t forced:1;

#if defined(CONFIG_BT_CTLR_CHAN_METRICS_EVENT)
			uint8_t chan_curr;
#endif /* CONFIG_BT_CTLR_CHAN_METRICS_EVENT */
		};

		struct {
			uint8_t initiated:1;
			uint8_t cancelled:1;
			uint8_t forced:1;

#if defined(CONFIG_BT_CTLR_CHAN_METRICS_EVENT)
			uint8_t chan_curr;
#endif /* CONFIG_BT_CTLR_CHAN_METRICS_EVENT */
		} central;

#if defined(CONFIG_BT_PERIPHERAL)
		struct {
			uint8_t initiated:1;
			uint8_t cancelled:1;
			uint8_t forced:1;
			uint8_t latency_enabled:1;

#if defined(CONFIG_BT_CTLR_PHY)
			uint8_t phy_rx_event:3;
#endif /* CONFIG_BT_CTLR_PHY */

#if defined(CONFIG_BT_CTLR_CHAN_METRICS_EVENT)
			uint8_t chan_curr;
			uint8_t chan_prev;
#endif /* CONFIG_BT_CTLR_CHAN_METRICS_EVENT */

			uint32_t window_widening_periodic_us;
			uint32_t window_widening_max_us;
			uint32_t window_widening_prepare_us;
			uint32_t window_widening_event_us;
			uint32_t window_size_prepare_us;
			uint32_t window_size_event_us;

#if defined(CONFIG_BT_CTLR_CONN_INTERVAL_SHORT)
			/* Window widening compensated by the drift compensation applied to
			 * the ticker, removed from the event at window_widening_comp_event
			 * which is the first one prepared after the ticker compensation.
			 */
			uint32_t window_widening_comp_us;
			uint16_t window_widening_comp_event;
			uint8_t window_widening_comp_req;
			uint8_t window_widening_comp_ack;

			/* Ticker interval is reduced by window_widening_periodic_us, rounded up
			 * to microseconds, the receive window start is delayed by the excess over
			 * window_widening_periodic_ns accumulated.
			 */
			uint32_t window_widening_periodic_ns;
			uint32_t window_widening_delay_us;
#endif /* CONFIG_BT_CTLR_CONN_INTERVAL_SHORT */
		} periph;
#endif /* CONFIG_BT_PERIPHERAL */
	};

#if defined(CONFIG_BT_CTLR_DATA_LENGTH)
	struct {
		struct data_pdu_length local;
		struct data_pdu_length remote;
		struct data_pdu_length eff;
#if defined(CONFIG_BT_CTLR_PHY)
		uint16_t default_tx_time;
#endif
		uint16_t default_tx_octets;
		uint8_t update;
	} dle;
#endif /* CONFIG_BT_CTLR_DATA_LENGTH */

#if defined(CONFIG_BT_CTLR_FRAME_SPACE_UPDATE)
	struct {
		/* Indexed by the PHY bit position, PHY_1M at 0, PHY_2M at 1 and PHY_CODED at 2 */
		struct lll_conn_fsu phy[FSU_PHY_COUNT];
	} fsu;
#endif /* CONFIG_BT_CTLR_FRAME_SPACE_UPDATE */

#if defined(CONFIG_BT_CTLR_PHY)
	uint8_t phy_tx:3;
	uint8_t phy_flags:1;
	uint8_t phy_tx_time:3;
	uint8_t phy_rx:3;
#endif /* CONFIG_BT_CTLR_PHY */

	MEMQ_DECLARE(tx);
	memq_link_t link_tx;
	memq_link_t *link_tx_free;
	uint8_t  packet_tx_head_len;
	uint8_t  packet_tx_head_offset;

	uint8_t sn:1;
	uint8_t nesn:1;
	uint8_t empty:1;

#if defined(CONFIG_BT_CTLR_LE_ENC)
	uint8_t enc_rx:1;
	uint8_t enc_tx:1;

	struct ccm ccm_rx;
	struct ccm ccm_tx;
#endif /* CONFIG_BT_CTLR_LE_ENC */

#if defined(CONFIG_BT_CTLR_SLOT_RESERVATION_UPDATE)
#if defined(CONFIG_BT_CTLR_DATA_LENGTH) || defined(CONFIG_BT_CTLR_PHY)
	uint8_t evt_len_upd:1;
	uint8_t evt_len_upd_delayed:1;
#endif /* CONFIG_BT_CTLR_DATA_LENGTH || CONFIG_BT_CTLR_PHY */
#endif /* CONFIG_BT_CTLR_SLOT_RESERVATION_UPDATE */

#if defined(CONFIG_BT_CTLR_CONN_RSSI)
	uint8_t  rssi_latest;
#if defined(CONFIG_BT_CTLR_CONN_RSSI_EVENT)
	uint8_t  rssi_reported;
	uint8_t  rssi_sample_count;
#endif /* CONFIG_BT_CTLR_CONN_RSSI_EVENT */
#endif /* CONFIG_BT_CTLR_CONN_RSSI */
#if defined(CONFIG_BT_CTLR_LE_PATH_LOSS_MONITORING)
	struct path_loss_params pl_params;
	struct path_loss_state	pl_state;
	uint8_t pl_current_zone;
#endif /* CONFIG_BT_CTLR_LE_PATH_LOSS_MONITORING */

#if defined(CONFIG_BT_CTLR_CONN_META)
	struct lll_conn_meta conn_meta;
#endif /* CONFIG_BT_CTLR_CONN_META */

#if defined(CONFIG_BT_CTLR_TX_PWR_DYNAMIC_CONTROL)
	int8_t tx_pwr_lvl;
#endif

#if defined(CONFIG_BT_CTLR_DF_CONN_CTE_RX)
	struct lll_df_conn_rx_cfg df_rx_cfg;
#endif /* CONFIG_BT_CTLR_DF_CONN_CTE_RX */
#if defined(CONFIG_BT_CTLR_DF_CONN_CTE_TX)
	struct lll_df_conn_tx_cfg df_tx_cfg;
#endif /* CONFIG_BT_CTLR_DF_CONN_CTE_TX */
};

/* Connection interval value at or above which the interval is in CONN_INT_UNIT_US units,
 * below which it is a low latency connection interval in CONN_LOW_LAT_INT_UNIT_US units.
 */
#define CONN_INT_LOW_LAT_THRESHOLD 6U

static inline bool lll_conn_interval_is_sci(const struct lll_conn *lll)
{
#if defined(CONFIG_BT_CTLR_SHORTER_CONNECTION_INTERVALS)
	return lll->interval_sci != 0U;
#else /* !CONFIG_BT_CTLR_SHORTER_CONNECTION_INTERVALS */
	ARG_UNUSED(lll);

	return false;
#endif /* !CONFIG_BT_CTLR_SHORTER_CONNECTION_INTERVALS */
}

static inline bool lll_conn_interval_is_low_lat(const struct lll_conn *lll)
{
	return !lll_conn_interval_is_sci(lll) && (lll->interval < CONN_INT_LOW_LAT_THRESHOLD);
}

/* Connection interval in microseconds, for legacy, low latency and shorter connection
 * interval units.
 */
static inline uint32_t lll_conn_interval_us(const struct lll_conn *lll)
{
	if (lll_conn_interval_is_sci(lll)) {
		return (uint32_t)lll->interval * CONN_SCI_INT_UNIT_US;
	}

	if (lll->interval >= CONN_INT_LOW_LAT_THRESHOLD) {
		return (uint32_t)lll->interval * CONN_INT_UNIT_US;
	}

	return ((uint32_t)lll->interval + 1U) * CONN_LOW_LAT_INT_UNIT_US;
}

int lll_conn_init(void);
int lll_conn_reset(void);
void lll_conn_flush(uint16_t handle, struct lll_conn *lll);

void lll_conn_prepare_reset(void);
void lll_conn_chan_map_update(struct lll_conn *lll, uint16_t event_counter);
int lll_conn_central_is_abort_cb(void *next, void *curr,
				 lll_prepare_cb_t *resume_cb);
int lll_conn_peripheral_is_abort_cb(void *next, void *curr,
				    lll_prepare_cb_t *resume_cb);
void lll_conn_abort_cb(struct lll_prepare_param *prepare_param, void *param);
void lll_conn_isr_rx(void *param);
void lll_conn_isr_tx(void *param);
void lll_conn_rx_pkt_set(struct lll_conn *lll);
void lll_conn_tx_pkt_set(struct lll_conn *lll, struct pdu_data *pdu_data_tx);
void lll_conn_pdu_tx_prep(struct lll_conn *lll, struct pdu_data **pdu_data_tx);
uint8_t lll_conn_force_md_cnt_set(uint8_t force_md_cnt);

extern struct lll_conn *ull_conn_lll_get(uint16_t handle);
extern struct lll_conn *ull_conn_lll_is_valid_get(struct lll_conn *lll);
extern void ull_conn_lll_tx_demux_sched(struct lll_conn *lll);
extern void ull_conn_lll_ack_enqueue(uint16_t handle, struct node_tx *tx);
extern uint16_t ull_conn_lll_max_tx_octets_get(struct lll_conn *lll);

/* Vendor initializer for the connection meta member, called after the native members are set.
 * Writes memory only: radio resources are acquired after the connection request.
 */
void lll_conn_meta_init(struct lll_conn *lll);
