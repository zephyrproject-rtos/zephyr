/*
 * Copyright (c) 2018-2019 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define IS_ACL_HANDLE(_handle) ((_handle) < CONFIG_BT_MAX_CONN)

enum llcp {
	LLCP_NONE,
	LLCP_CONN_UPD,
	LLCP_CHAN_MAP,

	/*
	 * LLCP_TERMINATE,
	 * LLCP_FEATURE_EXCHANGE,
	 * LLCP_VERSION_EXCHANGE,
	 */

#if defined(CONFIG_BT_CTLR_LE_ENC)
	LLCP_ENCRYPTION,
#endif /* CONFIG_BT_CTLR_LE_ENC */

	LLCP_CONNECTION_PARAM_REQ,

#if defined(CONFIG_BT_CTLR_LE_PING)
	LLCP_PING,
#endif /* CONFIG_BT_CTLR_LE_PING */

#if defined(CONFIG_BT_CTLR_PHY)
	LLCP_PHY_UPD,
#endif /* CONFIG_BT_CTLR_PHY */
};

/*
 * to reduce length and unreadability of the ll_conn struct the
 * structures inside it have been defined first
 */
struct llcp_struct {
	/* Local Request */
	struct {
		sys_slist_t pend_proc_list;
		uint8_t state;
		/* Procedure Response Timeout timer expire value */
		uint16_t prt_expire;
		uint8_t pause;
	} local;

	/* Remote Request */
	struct {
		sys_slist_t pend_proc_list;
		uint8_t state;
		/* Procedure Response Timeout timer expire value */
		uint16_t prt_expire;
		uint8_t pause;
		uint8_t collision;
		uint8_t incompat;
		uint8_t reject_opcode;
#if defined(CONFIG_BT_CTLR_DF_CONN_CTE_RSP) || defined(CONFIG_BT_CTLR_DF_CONN_CTE_REQ)
		uint8_t paused_cmd;
#endif /* CONFIG_BT_CTLR_DF_CONN_CTE_RSP || CONFIG_BT_CTLR_DF_CONN_CTE_REQ */
	} remote;

	/* Procedure Response Timeout timer reload value */
	uint16_t prt_reload;

	/* Prepare parameters */
	struct {
		uint32_t ticks_at_expire; /* Vendor specific tick units */
		uint32_t remainder;       /* Vendor specific remainder fraction of a tick unit */
		uint16_t lazy;            /* Previous skipped radio event count */
	} prep;

	/* Version Exchange Procedure State */
	struct {
		uint8_t sent;
		uint8_t valid;
		struct pdu_data_llctrl_version_ind cached;
	} vex;

	/*
	 * As of today only 36 feature bits are in use,
	 * so some optimisation is possible
	 * we also need to keep track of the features of the
	 * other node, so that we can send a proper
	 * reply over HCI to the host
	 * see BT Core spec 5.2 Vol 6, Part B, sec. 5.1.4
	 */
	struct {
		uint8_t valid;
		/*
		 * Stores features supported by peer device. The content of the member may be
		 * verified when feature exchange procedure has completed, valid member is set to 1.
		 */
		uint64_t features_peer;
		/*
		 * Stores features common for two connected devices. Before feature exchange
		 * procedure is completed, the member stores information about all features
		 * supported by local device. After completion of the procedure, the feature set
		 * may be limited to features that are common.
		 */
		uint64_t features_used;

#if defined(CONFIG_BT_CTLR_FRAME_SPACE_UPDATE)
		/* Frame Space Update is feature bit 65, beyond the 64-bit feature set exchanged
		 * by the Feature Exchange procedure. Set when the peer responds LL_UNKNOWN_RSP to
		 * LL_FRAME_SPACE_REQ.
		 */
		uint8_t fsu_unsupported:1;
#endif /* CONFIG_BT_CTLR_FRAME_SPACE_UPDATE */

#if defined(CONFIG_BT_CTLR_SHORTER_CONNECTION_INTERVALS)
		/* Shorter Connection Intervals is feature bit 72, beyond the 64-bit feature set
		 * exchanged by the Feature Exchange procedure. Set when the peer responds
		 * LL_UNKNOWN_RSP to LL_CONNECTION_RATE_REQ or LL_CONNECTION_RATE_IND.
		 */
		uint8_t sci_unsupported:1;
#endif /* CONFIG_BT_CTLR_SHORTER_CONNECTION_INTERVALS */
	} fex;

	/* Minimum used channels procedure state */
	struct {
		uint8_t phys;
		uint8_t min_used_chans;
	} muc;

	/* TODO: we'll need the next few structs eventually,
	 * Thomas and Szymon please comment on names etc.
	 */
	struct {
		uint16_t *pdu_win_offset;
		uint32_t ticks_anchor;
	} conn_upd;

#if defined(CONFIG_BT_CTLR_DF_CONN_CTE_REQ)
	/* @brief Constant Tone Extension configuration for CTE request control procedure. */
	struct llcp_df_req_cfg {
		/* Procedure may be active periodically, active state must be stored.
		 * If procedure is active, request parameters update may not be issued.
		 */
		volatile uint8_t is_enabled;
		uint8_t cte_type;
		/* Minimum requested CTE length in 8us units */
		uint8_t min_cte_len;
		uint16_t req_interval;
		uint16_t req_expire;
	} cte_req;
#endif /* CONFIG_BT_CTLR_DF_CONN_CTE_REQ */

#if defined(CONFIG_BT_CTLR_DF_CONN_CTE_RSP)
	struct llcp_df_rsp_cfg {
		uint8_t is_enabled:1;
		uint8_t is_active:1;
		uint8_t cte_types;
		uint8_t max_cte_len;
		void *disable_param;
		void (*disable_cb)(void *param);
	} cte_rsp;
#endif /* CONFIG_BT_CTLR_DF_CONN_CTE_RSP */

	struct {
		uint8_t terminate_ack;
	} cis;

#if defined(CONFIG_BT_CTLR_CHANNEL_SOUNDING)
	struct ll_conn_cs_data cs;
#endif /* CONFIG_BT_CTLR_CHANNEL_SOUNDING */

	uint8_t tx_buffer_alloc;
	uint8_t tx_q_pause_data_mask;

	struct node_rx_pdu *rx_node_release;
	struct node_tx *tx_node_release;

}; /* struct llcp_struct */

#if defined(CONFIG_BT_CTLR_SYNC_TRANSFER_RECEIVER)
struct past_params {
	uint8_t  mode;
	uint8_t  cte_type;
	uint16_t skip;
	uint16_t timeout;
}; /* struct past_params */
#endif /* CONFIG_BT_CTLR_SYNC_TRANSFER_RECEIVER */

struct ll_conn {
	struct ull_hdr  ull;
	struct lll_conn lll;

	union {
		struct {
#if defined(CONFIG_BT_CTLR_CONN_META)
			uint8_t  is_must_expire:1;
#endif /* CONFIG_BT_CTLR_CONN_META */
		} common;
#if defined(CONFIG_BT_PERIPHERAL)
		struct {
#if defined(CONFIG_BT_CTLR_CONN_META)
			uint8_t  is_must_expire:1;
#endif /* CONFIG_BT_CTLR_CONN_META */
			uint8_t  latency_cancel:1;
			uint8_t  sca:3;
			uint8_t  drift_skip;
#if defined(CONFIG_BT_CTLR_CONN_INTERVAL_SHORT)
			uint8_t  ww_comp;
			uint32_t ww_comp_us;
#endif /* CONFIG_BT_CTLR_CONN_INTERVAL_SHORT */
			uint16_t latency_bust;
			uint32_t force;
			uint32_t ticks_to_offset;
		} periph;
#endif /* CONFIG_BT_PERIPHERAL */

#if defined(CONFIG_BT_CENTRAL)
		struct {
#if defined(CONFIG_BT_CTLR_CONN_META)
			uint8_t  is_must_expire:1;
#endif /* CONFIG_BT_CTLR_CONN_META */
		} central;
#endif /* CONFIG_BT_CENTRAL */
	};

	struct ull_tx_q tx_q;
	struct llcp_struct llcp;

	/* ULL tracked connection event counter. Under LLL Prepare deferred cases this member
	 * accumulates the connection event count, necessary for LLCP instant use in ULL.
	 */
	uint16_t event_counter;

	/* Cancel the prepare in the instant a Connection Update takes place */
	uint8_t cancel_prepare:1;

	/*
	 * TODO: all the following comes from the legacy LL llcp structure
	 * and/or needs to be properly integrated in the control procedures
	 */

#if defined(CONFIG_BT_CTLR_LE_ENC)
	/* Pause Rx data PDU's */
	uint8_t pause_rx_data:1;
#endif /* CONFIG_BT_CTLR_LE_ENC */

	/* Terminate Procedure reason and event memory per connection */
	struct {
		uint8_t reason_final;
		/* node rx type with dummy uint8_t to ensure room for terminate
		 * reason.
		 * HCI will reference the value using the pdu member of
		 * struct node_rx_pdu.
		 *
		 */
		struct {
			struct node_rx_pdu rx;
			uint8_t dummy_reason;
		} node_rx;
	} llcp_terminate;

#if defined(CONFIG_BT_CTLR_LE_PING)
	uint16_t appto_reload;
	uint16_t appto_expire;
	uint16_t apto_reload;
	uint16_t apto_expire;
#endif /* CONFIG_BT_CTLR_LE_PING */

	uint16_t connect_expire;
	uint16_t supervision_timeout;
	uint16_t supervision_expire;
	uint32_t connect_accept_to;

#if defined(CONFIG_BT_CTLR_PHY)
	uint8_t phy_pref_tx:4;
	uint8_t phy_pref_rx:4;
#endif /* CONFIG_BT_CTLR_PHY */

#if defined(CONFIG_BT_CTLR_DATA_LENGTH)
	uint16_t default_tx_octets;

#if defined(CONFIG_BT_CTLR_PHY)
	uint16_t default_tx_time;
#endif /* CONFIG_BT_CTLR_PHY */
#endif /* CONFIG_BT_CTLR_DATA_LENGTH */

#if defined(CONFIG_BT_CTLR_SYNC_TRANSFER_RECEIVER)
	struct past_params past;
#endif /* CONFIG_BT_CTLR_SYNC_TRANSFER_RECEIVER */

#if defined(CONFIG_BT_CTLR_CHECK_SAME_PEER_CONN)
	uint8_t own_id_addr_type:1;
	uint8_t peer_id_addr_type:1;
	uint8_t own_id_addr[BDADDR_SIZE];
	uint8_t peer_id_addr[BDADDR_SIZE];
#endif /* CONFIG_BT_CTLR_CHECK_SAME_PEER_CONN */

#if defined(CONFIG_BT_CTLR_LLID_DATA_START_EMPTY)
	/* Detect empty L2CAP start frame */
	uint8_t  start_empty:1;
#endif /* CONFIG_BT_CTLR_LLID_DATA_START_EMPTY */

#if defined(CONFIG_BT_CTLR_SUBRATING)
	struct {
		/* Active subrate parameters (Core Spec Vol 6, Part B, 4.5.1) */
		uint16_t factor;               /* connSubrateFactor */
		uint16_t base_event;           /* connSubrateBaseEvent */
		uint16_t continuation_number;  /* connContinuationNumber */
		uint16_t peripheral_latency;   /* connPeripheralLatency, subrated events */
		/* Continuation events still to be honoured after a non-empty
		 * PDU (the connContinuationNumber countdown). Working state for
		 * the LLL event scheduler, not negotiated.
		 */
		uint16_t cont_num_left;
		/* Host-provided acceptable parameters for peripheral-initiated
		 * requests, used by a Central to negotiate (5.1.20).
		 */
		uint16_t acc_factor_min;
		uint16_t acc_factor_max;
		uint16_t acc_max_latency;
		uint16_t acc_continuation_number;
		uint16_t acc_supervision_timeout;
	} subrate;
#endif /* CONFIG_BT_CTLR_SUBRATING */
}; /* struct ll_conn */

struct node_rx_cc {
	uint8_t  status;
	uint8_t  role;
	uint8_t  peer_addr_type;
	uint8_t  peer_addr[BDADDR_SIZE];
#if defined(CONFIG_BT_CTLR_PRIVACY)
	uint8_t  peer_rpa[BDADDR_SIZE];
	uint8_t  local_rpa[BDADDR_SIZE];
#endif /* CONFIG_BT_CTLR_PRIVACY */
	uint16_t interval;
	uint16_t latency;
	uint16_t timeout;
	uint8_t  sca;
};

struct node_rx_cu {
	uint8_t  status;
	uint16_t interval;
	uint16_t latency;
	uint16_t timeout;
};

struct node_rx_cs {
	uint8_t  csa;
};

/* Maximum number of CS steps reported in a single subevent result. */
#define NODE_RX_CS_MAX_STEPS 15U

/* Maximum step data payload per subevent result node. Each step carries:
 * 1 byte mode + 1 byte channel + 1 byte data_length + up to ~12 bytes of
 * per-step data (mode-1 or mode-2 with one antenna path).
 * Capped to fit within HCI meta event size limits (uint8_t melen).
 */
#define NODE_RX_CS_STEP_DATA_MAX (NODE_RX_CS_MAX_STEPS * 15U)

struct node_rx_csound {
	uint8_t  status;
	uint8_t  config_id;
	uint8_t  action;
	uint8_t  state;
	/* Fields below are only valid for NODE_RX_TYPE_CS_SUBEVENT_RESULT */
	uint16_t start_acl_conn_event;
	uint16_t procedure_counter;
	uint16_t frequency_compensation;
	int8_t   reference_power_level;
	uint8_t  procedure_done_status;
	uint8_t  subevent_done_status;
	uint8_t  num_antenna_paths;
	uint8_t  abort_reason;
	uint8_t  continued;
	uint8_t  num_steps_reported;
	uint8_t  step_data_len;
	uint8_t  step_data[NODE_RX_CS_STEP_DATA_MAX];
};

struct node_rx_pu {
	uint8_t status;
	uint8_t tx;
	uint8_t rx;
};

struct node_rx_sca {
	uint8_t status;
	uint8_t sca;
};

struct node_rx_path_loss {
	uint8_t current_path_loss;
	uint8_t zone_entered;
};

struct node_rx_conn_rate_change {
	uint8_t  status;
	uint16_t interval;
	uint16_t subrate_factor;
	uint16_t peripheral_latency;
	uint16_t continuation_number;
	uint16_t supervision_timeout;
};

struct node_rx_subrate_change {
	uint8_t  status;
	uint16_t subrate_factor;
	uint16_t peripheral_latency;
	uint16_t continuation_number;
	uint16_t supervision_timeout;
};
