/*
 * Copyright (c) 2018-2019 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

struct lll_scan {
	struct lll_hdr hdr;

#if defined(CONFIG_BT_CENTRAL)
	/* NOTE: conn context SHALL be after lll_hdr,
	 *       check ull_conn_setup how it access the connection LLL
	 *       context.
	 */
	struct lll_conn *volatile conn;

	uint8_t  adv_addr[BDADDR_SIZE];
	uint32_t conn_win_offset_us;
	uint16_t conn_timeout;

#if defined(CONFIG_BT_CTLR_SCHED_ADVANCED)
	/* Stores prepare parameters for deferred mayfly execution.
	 * This prevents use-after-release issues by ensuring the parameters
	 * remain valid until execution.
	 */
	struct lll_prepare_param prepare_param;
#endif /* CONFIG_BT_CTLR_SCHED_ADVANCED */
#endif /* CONFIG_BT_CENTRAL */

	uint8_t  state:1;
	uint8_t  chan:2;
	uint8_t  filter_policy:2;
	uint8_t  type:1;
	uint8_t  init_addr_type:1;
	uint8_t  is_stop:1;

#if defined(CONFIG_BT_CTLR_ADV_EXT)
	/* Reference to aux context when scanning auxiliary PDU */
	struct lll_scan_aux *lll_aux;

	uint16_t duration_reload;
	uint16_t duration_expire;
#if defined(CONFIG_BT_CTLR_JIT_SCHEDULING)
	uint8_t scan_aux_score;
#endif /* CONFIG_BT_CTLR_JIT_SCHEDULING */
	uint8_t  phy:3;
	uint8_t  is_adv_ind:1;
	uint8_t  is_aux_sched:1;
#if defined(CONFIG_BT_CTLR_SYNC_PERIODIC)
	uint8_t  is_sync:1;
#endif /* CONFIG_BT_CTLR_SYNC_PERIODIC */
#endif /* CONFIG_BT_CTLR_ADV_EXT */

#if defined(CONFIG_BT_CENTRAL)
	uint8_t  adv_addr_type:1;
#endif /* CONFIG_BT_CENTRAL */

#if defined(CONFIG_BT_CTLR_PRIVACY)
	uint8_t  rpa_gen:1;
	/* initiator only */
	uint8_t rl_idx;
#endif /* CONFIG_BT_CTLR_PRIVACY */

	uint8_t  init_addr[BDADDR_SIZE];

	uint16_t interval;
	uint32_t ticks_window;

#if defined(CONFIG_BT_CTLR_TX_PWR_DYNAMIC_CONTROL)
	int8_t tx_pwr_lvl;
#endif /* CONFIG_BT_CTLR_TX_PWR_DYNAMIC_CONTROL */
};

struct lll_scan_aux {
	struct lll_hdr hdr;

	uint8_t chan:6;
	uint8_t state:1;
	uint8_t is_chain_sched:1;

	uint8_t phy:3;

	uint32_t window_size_us;

#if defined(CONFIG_BT_CENTRAL)
	struct node_rx_pdu *node_conn_rx;
#endif /* CONFIG_BT_CENTRAL */
};


/* Define to check if filter is enabled and in addition if it is Extended Scan
 * Filtering.
 */
#define SCAN_FP_FILTER BIT(0)
#define SCAN_FP_EXT    BIT(1)

int lll_scan_init(void);
int lll_scan_reset(void);

void lll_scan_prepare(void *param);

bool lll_scan_isr_rx_check(const struct lll_scan *lll, uint8_t irkmatch_ok,
			   uint8_t devmatch_ok, uint8_t rl_idx);
bool lll_scan_tgta_check(const struct lll_scan *lll, bool init,
			 uint8_t addr_type, const uint8_t *addr,
			 uint8_t rl_idx, bool *dir_report);
bool lll_scan_adva_check(const struct lll_scan *lll, uint8_t addr_type,
			 const uint8_t *addr, uint8_t rl_idx);

/* pdu_end_us, the end of the PDU that is replied to, and conn_win_offset_us,
 * the offset of the free time space for the first connection event, are in the
 * time base of the conn_space_us that the LLL reports to the ULL.
 * conn_win_offset_us is only used with a lll->conn_win_offset_us that is not 0.
 */
void lll_scan_prepare_connect_req(struct lll_scan *lll, struct pdu_adv *pdu_tx,
				  uint8_t phy, uint32_t pdu_end_us,
				  uint32_t conn_win_offset_us,
				  uint8_t adv_tx_addr, const uint8_t *adv_addr,
				  uint8_t init_tx_addr, const uint8_t *init_addr,
				  uint32_t *conn_space_us);

extern uint8_t ull_scan_lll_handle_get(struct lll_scan *lll);
extern struct lll_scan *ull_scan_lll_is_valid_get(struct lll_scan *lll);
extern struct lll_scan_aux *ull_scan_aux_lll_is_valid_get(struct lll_scan_aux *lll);
