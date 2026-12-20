/* hci_core.h - Bluetooth HCI core access */

/*
 * Copyright (c) 2021-2025 Nordic Semiconductor ASA
 * Copyright (c) 2015-2016 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdbool.h>
#include <stdint.h>

#include <zephyr/autoconf.h>
#include <zephyr/bluetooth/addr.h>
#include <zephyr/bluetooth/buf.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/hci_types.h>
#include <zephyr/devicetree.h>
#include <zephyr/kernel.h>
#include <zephyr/net_buf.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/slist.h>
#include <zephyr/sys/util_macro.h>

#include "decision_internal.h"

/* LL connection parameters */
#define LE_CONN_LATENCY		0x0000
#define LE_CONN_TIMEOUT		0x002a

/* The command deadline: how long the HCI command path may go without
 * progress before the Host fails the waiting commands, see
 * cmd_deadline_expired() in hci_core.c.
 */
#define HCI_CMD_TIMEOUT K_SECONDS(10)

#if defined(CONFIG_BT_CLASSIC)
#define LMP_FEAT_PAGES_COUNT	3
#else
#define LMP_FEAT_PAGES_COUNT	1
#endif

/* SCO  settings */
#define BT_VOICE_CVSD_16BIT     0x0060

/* bt_dev flags: the flags defined here represent BT controller state */
enum {
	BT_DEV_ENABLING,    /* Host stack is being enabled */
	BT_DEV_DISABLING,   /* Host stack is being disabled */
	BT_DEV_OPEN,        /* HCI transport is open */
	BT_DEV_CTLR_RX,     /* Controller has sent a packet during bt_enable() */
	BT_DEV_CMD_FAILED,  /* The controller stopped responding to commands */
	BT_DEV_READY,       /* Host stack has completed init */
	BT_DEV_PRESET_ID,
	BT_DEV_HAS_PUB_KEY,

	/** The application either explicitly or implicitly instructed the stack to scan
	 * for advertisers.
	 *
	 * Examples of such cases
	 *  - Explicit scanning, @ref BT_LE_SCAN_USER_EXPLICIT_SCAN.
	 *  - The application instructed the stack to automatically connect if a given device
	 *    is detected.
	 *  - The application wants to connect to a peer device using private addresses, but
	 *    the controller resolving list is too small. The host will fallback to using
	 *    host-based privacy and first scan for the device before it initiates a connection.
	 *  - The application wants to synchronize to a periodic advertiser.
	 *    The host will implicitly start scanning if it is not already doing so.
	 *
	 * The host needs to keep track of this state to ensure it can restart scanning
	 * when a connection is established/lost, explicit scanning is started or stopped etc.
	 * Also, when the scanner and advertiser share the same identity, the scanner may need
	 * to be restarted upon RPA refresh.
	 */
	BT_DEV_SCANNING,

	/**
	 * Scanner is configured with a timeout.
	 */
	BT_DEV_SCAN_LIMITED,

	BT_DEV_INITIATING,

	BT_DEV_RPA_VALID,
	BT_DEV_RPA_TIMEOUT_CHANGED,

	BT_DEV_ID_PENDING,
	BT_DEV_STORE_ID,

#if defined(CONFIG_BT_CLASSIC)
	BT_DEV_ISCAN,
	BT_DEV_PSCAN,
	BT_DEV_INQUIRY,
	BT_DEV_LIMITED_DISCOVERABLE_MODE,
#endif /* CONFIG_BT_CLASSIC */

	/* Total number of flags - must be at the end of the enum */
	BT_DEV_NUM_FLAGS,
};

/* Flags which should not be cleared upon HCI_Reset */
#define BT_DEV_PERSISTENT_FLAGS (BIT(BT_DEV_ENABLING) | \
				 BIT(BT_DEV_DISABLING) | \
				 BIT(BT_DEV_OPEN) | \
				 BIT(BT_DEV_CTLR_RX) | \
				 BIT(BT_DEV_CMD_FAILED) | \
				 BIT(BT_DEV_PRESET_ID))

#if defined(CONFIG_BT_EXT_ADV_LEGACY_SUPPORT)
/* Check the feature bit for extended or legacy advertising commands */
#define BT_DEV_FEAT_LE_EXT_ADV(feat) BT_FEAT_LE_EXT_ADV(feat)
#else
/* Always use extended advertising commands. */
#define BT_DEV_FEAT_LE_EXT_ADV(feat)  1
#endif

enum {
	/* Advertising set has been created in the host. */
	BT_ADV_CREATED,
	/* Advertising parameters has been set in the controller.
	 * This implies that the advertising set has been created in the
	 * controller.
	 */
	BT_ADV_PARAMS_SET,
	/* Advertising data has been set in the controller. */
	BT_ADV_DATA_SET,
	/* Advertising random address has been updated in the controller before
	 * enabling advertising.
	 */
	BT_ADV_RANDOM_ADDR_UPDATED,
	/* Advertising random address pending to be set in the controller. */
	BT_ADV_RANDOM_ADDR_PENDING,
	/* The private random address of the advertiser is valid for this cycle
	 * of the RPA timeout.
	 */
	BT_ADV_RPA_VALID,
	/* Paused for an RPA update. The RPA rotation enables the advertising set again, unless the
	 * set is stopped first.
	 */
	BT_ADV_PAUSED_FOR_RPA_UPDATE,
	/* The advertiser set is limited by a timeout, or number of advertising
	 * events, or both.
	 */
	BT_ADV_LIMITED,
	/* Advertiser set is currently advertising in the controller. */
	BT_ADV_ENABLED,
	/* Advertiser set is connectable */
	BT_ADV_CONNECTABLE,
	/* Advertiser set is scannable */
	BT_ADV_SCANNABLE,
	/* Advertiser set is using extended advertising */
	BT_ADV_EXT_ADV,
	/* Advertiser set has disabled the use of private addresses and is using
	 * the identity address instead.
	 */
	BT_ADV_USE_IDENTITY,
	/* Advertiser has been temporarily disabled. */
	BT_ADV_PAUSED,
	/* Periodic Advertising has been enabled in the controller. */
	BT_PER_ADV_ENABLED,
	/* Periodic Advertising parameters has been set in the controller. */
	BT_PER_ADV_PARAMS_SET,
	/* Periodic Advertising to include AdvDataInfo (ADI) */
	BT_PER_ADV_INCLUDE_ADI,
	/* Constant Tone Extension parameters for Periodic Advertising
	 * has been set in the controller.
	 */
	BT_PER_ADV_CTE_PARAMS_SET,
	/* Constant Tone Extension for Periodic Advertising has been enabled
	 * in the controller.
	 */
	BT_PER_ADV_CTE_ENABLED,

	BT_ADV_NUM_FLAGS,
};

#if defined(CONFIG_BT_PER_ADV_RSP_REASSEMBLY)
/* Maximum size of a reassembled PAwR response for a single response slot.
 * An AUX_SYNC_SUBEVENT_RSP PDU cannot carry an AuxPtr (Core 6.3 Vol 6 Part B,
 * Table 2.9), so a response is at most 254 octets, which matches the 0-254
 * range of Response_Data_Length in LE Set Periodic Advertising Response Data
 * (Core 6.3 Vol 4 Part E, 7.8.126).
 */
#define BT_PER_ADV_RSP_REASSEMBLY_BUF_SIZE 254

/* Reassembly state for fragmented periodic advertising response reports */
struct pawr_rsp_reassembly {
	/* Buffer used to reassemble the fragmented response data */
	struct net_buf_simple buf;

	/* Backing storage for the reassembly buffer */
	uint8_t reassembly_data[BT_PER_ADV_RSP_REASSEMBLY_BUF_SIZE];

	/* Subevent of the response being reassembled */
	uint8_t subevent;

	/* Response slot of the response being reassembled */
	uint8_t response_slot;

	/* True if the current response chain overflowed the reassembly buffer.
	 * The remaining fragments, up to and including the terminating COMPLETE
	 * fragment, are dropped instead of being reported to the application.
	 */
	bool report_truncated;
};
#endif /* CONFIG_BT_PER_ADV_RSP_REASSEMBLY */

struct bt_le_ext_adv {
	/* ID Address used for advertising */
	uint8_t                 id;

	/* Advertising handle */
	uint8_t                 handle;

#if defined(CONFIG_BT_EXT_ADV)
	/* TX Power in use by the controller */
	int8_t                    tx_power;

	/* Advertising Set ID */
	uint8_t                   sid;

	/* Callbacks for the advertising set */
	const struct bt_le_ext_adv_cb *cb;
#endif /* defined(CONFIG_BT_EXT_ADV) */

#if defined(CONFIG_BT_PER_ADV_RSP_REASSEMBLY)
	/* Reassembly state for fragmented periodic advertising response reports */
	struct pawr_rsp_reassembly pawr_rsp_reassembly;
#endif /* CONFIG_BT_PER_ADV_RSP_REASSEMBLY */

	/* Address this set advertises with. Updated by
	 * bt_id_set_adv_random_addr() when a per-set random address is
	 * programmed, and by bt_id_save_adv_addr() for the address types
	 * that are not programmed per-set. bt_le_ext_adv_get_info() hands
	 * out a pointer to it.
	 */
	bt_addr_le_t            adv_addr;

	/* Current target address */
	bt_addr_le_t            target_addr;

#if defined(CONFIG_BT_DECISION_BASED_ADV_FILTERING)
	/* DBAF decision data */
	struct bt_le_decision_state decision;
#endif /* CONFIG_BT_DECISION_BASED_ADV_FILTERING */

	ATOMIC_DEFINE(flags, BT_ADV_NUM_FLAGS);

	/** The options used to set the parameters for this advertising set
	 * @ref bt_le_adv_param
	 *
	 * Before the work item, which is aligned to eight bytes, so that on
	 * 32-bit targets neither of them is followed by padding.
	 */
	uint32_t options;

#if defined(CONFIG_BT_LIM_ADV)
	struct k_work_delayable	lim_adv_timeout_work;
#endif /* CONFIG_BT_LIM_ADV */
};

enum {
	/** Periodic Advertising Sync has been created in the host. */
	BT_PER_ADV_SYNC_CREATED,

	/** Periodic Advertising Sync is established and can be terminated */
	BT_PER_ADV_SYNC_SYNCED,

	/** Periodic Advertising Sync is attempting to create sync */
	BT_PER_ADV_SYNC_SYNCING,

	/** Periodic Advertising Sync is attempting to create sync using
	 *  Advertiser List
	 */
	BT_PER_ADV_SYNC_SYNCING_USE_LIST,

	/** Periodic Advertising Sync established with reporting disabled */
	BT_PER_ADV_SYNC_RECV_DISABLED,

	/** Constant Tone Extension for Periodic Advertising has been enabled
	 * in the Controller.
	 */
	BT_PER_ADV_SYNC_CTE_ENABLED,

	BT_PER_ADV_SYNC_NUM_FLAGS,
};

struct bt_le_per_adv_sync {
	/** Periodic Advertiser Address */
	bt_addr_le_t addr;

	/** Advertiser SID */
	uint8_t sid;

	/** Sync handle */
	uint16_t handle;

	/** Periodic advertising interval (N * 1.25 ms) */
	uint16_t interval;

	/** Periodic advertising advertiser clock accuracy (ppm) */
	uint16_t clock_accuracy;

	/** Advertiser PHY */
	uint8_t phy;

#if defined(CONFIG_BT_DF_CONNECTIONLESS_CTE_RX)
	/**
	 * @brief Bitfield with allowed CTE types.
	 *
	 *  Allowed values are defined by @ref bt_df_cte_type, except BT_DF_CTE_TYPE_NONE.
	 */
	uint8_t cte_types;
#endif /* CONFIG_BT_DF_CONNECTIONLESS_CTE_RX */

#if CONFIG_BT_PER_ADV_SYNC_BUF_SIZE > 0
	/** Reassembly buffer for advertising reports */
	struct net_buf_simple reassembly;

	/** Storage for the reassembly buffer */
	uint8_t reassembly_data[CONFIG_BT_PER_ADV_SYNC_BUF_SIZE];
#endif /* CONFIG_BT_PER_ADV_SYNC_BUF_SIZE > 0 */

	/** True if the following periodic adv reports up to and
	 * including the next complete one should be dropped
	 */
	bool report_truncated;

	/** Changed with the host lock held whenever the object is deleted or used
	 * again, so that a call that has blocked meanwhile can tell.
	 */
	uint32_t gen;

	/** Where the call that creates the sync wants the object, until it is there */
	struct bt_le_per_adv_sync **out_sync;

	/** Flags */
	ATOMIC_DEFINE(flags, BT_PER_ADV_SYNC_NUM_FLAGS);

#if defined(CONFIG_BT_PER_ADV_SYNC_RSP)
	/** Number of subevents */
	uint8_t num_subevents;

	/** Subevent interval (N * 1.25ms) */
	uint8_t subevent_interval;

	/** Response slot delay (N * 1.25ms) */
	uint8_t response_slot_delay;

	/** Response slot spacing (N * 0.125ms) */
	uint8_t response_slot_spacing;
#endif /* CONFIG_BT_PER_ADV_SYNC_RSP */
};

/* A command about a periodic advertising sync, sent with
 * bt_hci_cmd_send_sync_checked() and bt_per_adv_sync_cmd_check(): it is
 * queued only if the sync object is still the sync of generation gen, which
 * the call read when it started (bt_per_adv_sync_gen_get()). The handle of the
 * sync is then written to handle, unless that is NULL.
 *
 * After reading the generation, a call may read the sync without the host lock
 * to check its parameters: if the sync is deleted before the command is queued,
 * the command is refused.
 */
struct bt_per_adv_sync_cmd {
	const struct bt_le_per_adv_sync *sync;
	uint8_t *handle;
	uint32_t gen;
};

int bt_per_adv_sync_cmd_check(const void *data);

/* The generation of an established sync, -EINVAL if it is not established */
int bt_per_adv_sync_gen_get(const struct bt_le_per_adv_sync *sync, uint32_t *gen);

struct bt_dev_le {
	/* LE features */
	uint8_t features[BT_LE_LOCAL_SUPPORTED_FEATURES_SIZE];
	/* LE states */
	uint64_t			states;

#if defined(CONFIG_BT_CONN)
	/* Controller buffer information */
	uint16_t		acl_mtu;
	struct k_sem		acl_pkts;
#endif /* CONFIG_BT_CONN */
#if defined(CONFIG_BT_ISO)
	uint16_t		iso_mtu;
	uint8_t			iso_limit;
	struct k_sem		iso_pkts;
#endif /* CONFIG_BT_ISO */
#if defined(CONFIG_BT_BROADCASTER)
	uint16_t max_adv_data_len;
#endif /* CONFIG_BT_BROADCASTER */

#if defined(CONFIG_BT_SMP)
	/* Size of the controller resolving list */
	uint8_t                    rl_size;
	/* Number of entries in the resolving list. rl_entries > rl_size
	 * means that host-side resolving is used.
	 */
	uint8_t                    rl_entries;
#endif /* CONFIG_BT_SMP */
#if defined(CONFIG_BT_CONN) || defined(CONFIG_BT_ISO)
	/* List of `struct bt_conn` that have either pending data to send, or
	 * something to process (e.g. a disconnection event).
	 *
	 * Each element in this list contains a reference to its `conn` object.
	 */
	sys_slist_t		conn_ready;
#endif /* CONFIG_BT_CONN || CONFIG_BT_ISO */
};

struct bt_dev_br {
	/* Max controller's acceptable ACL packet length */
	uint16_t         mtu;
	struct k_sem     pkts;

	/* Max controller's acceptable SCO packet length */
	uint8_t          sco_mtu;
	struct k_sem     sco_pkts;

	uint16_t         esco_pkt_type;

	/* The flag if the SCO flow control from host to controller is enabled */
	bool             sco_h2c_fc_enabled;

#if defined(CONFIG_BT_HCI_SCO_FLOW_CONTROL)
	/* The flag if the SCO flow control from controller to host is enabled */
	bool             sco_c2h_fc_enabled;
#endif /* CONFIG_BT_HCI_SCO_FLOW_CONTROL */
};

/* The theoretical max for these is 8 and 64, but there's no point
 * in allocating the full memory if we only support a small subset.
 * These values must be updated whenever the host implementation is
 * extended beyond the current values.
 */
#define BT_DEV_VS_FEAT_MAX  1
#define BT_DEV_VS_CMDS_MAX  2

/* The Read Local Supported Commands response is 64 octets, but there's no
 * point in storing all of it when the host only checks a few commands. Each
 * of these gets a bit in bt_dev.supported_commands instead, set by
 * read_supported_commands_complete(). A new entry is needed whenever the
 * host starts checking another command.
 */
enum bt_dev_cmd {
	/* Write Connection Accept Timeout */
	BT_DEV_CMD_WRITE_CONN_ACCEPT_TIMEOUT,
	/* Set Controller To Host Flow Control */
	BT_DEV_CMD_SET_CTL_TO_HOST_FLOW,
	/* Read Encryption Key Size */
	BT_DEV_CMD_READ_ENC_KEY_SIZE,
	/* LE Set Host Channel Classification */
	BT_DEV_CMD_LE_SET_HOST_CHAN_CLASSIF,
	/* LE Rand */
	BT_DEV_CMD_LE_RAND,
	/* LE Read Supported States */
	BT_DEV_CMD_LE_READ_SUPP_STATES,
	/* LE Set Privacy Mode */
	BT_DEV_CMD_LE_SET_PRIVACY_MODE,
	/* LE Read Buffer Size [v2] */
	BT_DEV_CMD_LE_READ_BUFFER_SIZE_V2,
	/* Set Min Encryption Key Size */
	BT_DEV_CMD_SET_MIN_ENCRYPTION_KEY_SIZE,
	/* LE Read All Local Supported Features */
	BT_DEV_CMD_LE_READ_ALL_LOCAL_SUPPORTED_FEATURES,
	/* LE CS Read Local Supported Capabilities [v2] */
	BT_DEV_CMD_LE_CS_READ_LOCAL_SUPPORTED_CAPABILITIES_V2,
	/* LE Set Decision Data */
	BT_DEV_CMD_LE_SET_DECISION_DATA,
	/* LE Set Decision Instructions */
	BT_DEV_CMD_LE_SET_DECISION_INSTRUCTIONS,
	/* LE Enable Encryption [v2], called LE Start Encryption in the Host */
	BT_DEV_CMD_LE_START_ENCRYPTION_V2,
	/* Set Event Mask Page 2 */
	BT_DEV_CMD_SET_EVENT_MASK_PAGE_2,
	/* Read Synchronous Flow Control Enable */
	BT_DEV_CMD_READ_SYNC_FLOW_ENABLE,
	/* Write Synchronous Flow Control Enable */
	BT_DEV_CMD_WRITE_SYNC_FLOW_ENABLE,

	/* Total number of commands - must be at the end */
	BT_DEV_CMD_NUM,
};

/* State tracking for the local Bluetooth controller */
struct bt_dev {
	/* Local Identity Address(es) */
	bt_addr_le_t            id_addr[CONFIG_BT_ID_MAX];
	uint8_t                    id_count;

#if defined(CONFIG_BT_CENTRAL)
	/* Parameters of the connection that is being created */
	struct bt_conn_le_create_param create_param;
#endif /* CONFIG_BT_CENTRAL */

#if !defined(CONFIG_BT_EXT_ADV)
#if defined(CONFIG_BT_BROADCASTER)
	/* Legacy advertiser */
	struct bt_le_ext_adv    adv;
#endif /* CONFIG_BT_BROADCASTER */
#else
#if defined(CONFIG_BT_BROADCASTER)
	/* Pointer to reserved advertising set */
	struct bt_le_ext_adv    *adv;
#endif /* CONFIG_BT_BROADCASTER */
#if defined(CONFIG_BT_CONN) && (CONFIG_BT_EXT_ADV_MAX_ADV_SET > 1)
	/* When supporting multiple concurrent connectable advertising sets,
	 * we need to know the identity of the terminating advertising set to
	 * identify the connection object. If multiple sets share an identity,
	 * we also need to know whether the terminating set is directed or
	 * undirected to select the corresponding connection reservation. The
	 * advertising set is identified by its advertising handle, which is part
	 * of the LE Advertising Set Terminated event which is always sent _after_
	 * the LE Enhanced Connection Complete event. Therefore we need to cache
	 * this event until its advertising set is known.
	 */
	struct bt_dev_cached_conn_complete {
		bool valid;
		/* Reason of a disconnection reported ahead of the advertising set terminated
		 * event, BT_HCI_ERR_SUCCESS if there was none.
		 */
		uint8_t disconnect_reason;
		struct bt_hci_evt_le_enh_conn_complete evt;
	} cached_conn_complete[MIN(CONFIG_BT_MAX_CONN,
				CONFIG_BT_EXT_ADV_MAX_ADV_SET)];
#endif
#endif
	/* Current local Random Address */
	bt_addr_t                  random_addr;
	uint8_t                    adv_conn_id;

	/* Controller version & manufacturer information */
	uint8_t			hci_version;
	uint8_t			lmp_version;
	uint16_t			hci_revision;
	uint16_t			lmp_subversion;
	uint16_t			manufacturer;

	/* LMP features (pages 0, 1, 2) */
	uint8_t			features[LMP_FEAT_PAGES_COUNT][8];

#if defined(CONFIG_BT_HCI_VS)
	/* Vendor HCI support */
	uint8_t                    vs_commands[BT_DEV_VS_CMDS_MAX];
#endif

	struct k_work           init;

	ATOMIC_DEFINE(flags, BT_DEV_NUM_FLAGS);

	/* Supported commands, one bit per enum bt_dev_cmd */
	ATOMIC_DEFINE(supported_commands, BT_DEV_CMD_NUM);

	/* LE controller specific features */
	struct bt_dev_le	le;

#if defined(CONFIG_BT_CLASSIC)
	/* BR/EDR controller specific features */
	struct bt_dev_br	br;
#endif

	/* Number of commands controller can accept */
	struct k_sem		ncmd_sem;

	/* Last sent HCI command, protected by cmd_lock */
	struct net_buf		*sent_cmd;

	/* Queue for incoming HCI events & ACL data */
	sys_slist_t rx_queue;

	/* Queue for outgoing HCI commands, protected by cmd_lock */
	sys_slist_t		cmd_tx_queue;
	struct k_spinlock	cmd_lock;

	/* The command deadline, see cmd_deadline_expired() in hci_core.c */
	struct k_timer		cmd_deadline;

	/* cmd_deadline is running, or it has expired and its handler has not
	 * finished yet. The remaining time of the timer cannot tell the
	 * second case from a stopped timer, as both read zero, and new work
	 * must not restart the deadline in the second case. Protected by
	 * cmd_lock.
	 */
	bool			cmd_deadline_active;

	/* The controller accepts another command: the latest
	 * Num_HCI_Command_Packets that it sent, in any Command Complete or
	 * Command Status event, was not zero. Before the first such event
	 * this is assumed to be true, unless CONFIG_BT_WAIT_NOP makes the
	 * Host wait for that event, see bt_enable(). Protected by cmd_lock.
	 */
	bool			cmd_allowed;

#if defined(CONFIG_BT_CONN)
	/* cmd_op_queue holds the asynchronous commands that wait for a
	 * command buffer, and cmd_done_list those whose completion callback
	 * has not run yet. Both are protected by cmd_lock. They are only
	 * built with CONFIG_BT_CONN, as the only user so far is the HCI
	 * Disconnect of a connection, see conn_hci_send() in conn.c.
	 */
	sys_slist_t		cmd_op_queue;
	sys_slist_t		cmd_done_list;

	/* The completion callbacks run from this one work item rather than
	 * from a work item in each operation, because the kernel still
	 * accesses a work item after its handler has returned, and by then
	 * the operation may have been released.
	 */
	struct k_work		cmd_done_work;

	/* A freed command buffer that is kept for the operations in
	 * cmd_op_queue instead of going back to the pool, and whether the
	 * last buffer that was freed while operations were waiting was kept:
	 * the next one then goes back to the pool. Protected by cmd_lock.
	 */
	struct net_buf		*cmd_op_buf;
	bool			cmd_op_buf_was_kept;
#endif /* CONFIG_BT_CONN */

	const struct device *hci;

#if defined(CONFIG_BT_PRIVACY)
	/* Local Identity Resolving Key */
	uint8_t			irk[CONFIG_BT_ID_MAX][BT_IRK_SIZE];

#if defined(CONFIG_BT_RPA_SHARING)
	/* Only 1 RPA per identity */
	bt_addr_t		rpa[CONFIG_BT_ID_MAX];
#endif

	/* Work used for RPA rotation */
	struct k_work_delayable rpa_update;

	/* The RPA timeout value. */
	uint16_t rpa_timeout;

	/* The RPA timeout rpa_update was last scheduled with. A changed
	 * rpa_timeout only applies from the next scheduling on.
	 */
	uint16_t rpa_update_timeout;
#endif

	/* Local Name */
#if defined(CONFIG_BT_DEVICE_NAME_DYNAMIC)
	char			name[CONFIG_BT_DEVICE_NAME_MAX + 1];
#endif
#if defined(CONFIG_BT_DEVICE_APPEARANCE_DYNAMIC)
	/* Appearance Value */
	uint16_t		appearance;
#endif

	/* The host lock: serializes access to the per-controller host state
	 * between the contexts that mutate it. Statically initialized
	 * (Z_MUTEX_INITIALIZER) so that it is usable before bt_enable(), e.g.
	 * from bt_gatt_service_register().
	 */
	struct k_mutex		lock;
};

extern struct bt_dev bt_dev;

/* Check if the controller supports one of the commands that the host checks */
static inline bool bt_dev_cmd_supported(enum bt_dev_cmd cmd)
{
	return atomic_test_bit(bt_dev.supported_commands, cmd);
}

/* Check if the controller supports LE. Without CONFIG_BT_CLASSIC, hci_init() refuses a
 * controller that does not, so the check is compiled out.
 */
static inline bool bt_dev_le_supported(void)
{
	return !IS_ENABLED(CONFIG_BT_CLASSIC) || BT_FEAT_LE(bt_dev.features);
}

/* Assert that the current thread holds the host lock. k_mutex resets the
 * owner on the final unlock, so the owner check alone is exact.
 */
#define BT_DEV_LOCK_ASSERT()                                                                       \
	__ASSERT(bt_dev.lock.owner == k_current_get(), "host lock not held by %p", k_current_get())

/* Lock/unlock the host lock. k_mutex is recursive, so nested lock/unlock
 * pairs on the same thread are legal (needed e.g. for the
 * bt_att_req_send() -> bt_att_chan_req_send() nesting).
 */
void bt_dev_lock(void);

void bt_dev_unlock(void);

extern const struct bt_conn_auth_cb *bt_auth;
extern sys_slist_t bt_auth_info_cbs;
enum bt_security_err bt_security_err_get(uint8_t hci_err);

/* Submit work to the general purpose Bluetooth workqueue.
 *
 * This is used for the host's internal work items to avoid the shared system
 * workqueue. The work runs in the RX thread context.
 */
int bt_work_submit(struct k_work *work);
int bt_work_schedule(struct k_work_delayable *work, k_timeout_t delay);
int bt_work_reschedule(struct k_work_delayable *work, k_timeout_t delay);

/* Check whether it is executing in the `bt_workq` thread context. */
bool bt_is_work_thread(void);

/* Data type to store state related with command to be updated
 * when command completes successfully.
 */
struct bt_hci_cmd_state_set {
	/* Target memory to be updated */
	atomic_t *target;
	/* Bit number to be updated in target memory */
	int bit;
	/* Value to determine if enable or disable bit */
	bool val;
	/* Generation of the object that the bit belongs to, or NULL. The bit is
	 * updated only if it is still expected_gen.
	 */
	const uint32_t *gen;
	uint32_t expected_gen;
};

/* Set command state related with the command buffer */
void bt_hci_cmd_state_set_init(struct net_buf *buf,
			       struct bt_hci_cmd_state_set *state,
			       atomic_t *target, int bit, bool val);

/* As bt_hci_cmd_send_sync(), for a command about an object that the Host can
 * delete or reuse while the caller waits for a command buffer: check is called
 * with the host lock held right before the command is queued, and the command
 * is queued only if it returns 0. Its error is returned otherwise.
 */
int bt_hci_cmd_send_sync_checked(uint16_t opcode, struct net_buf *buf, struct net_buf **rsp,
				 int (*check)(const void *data), const void *data);

int bt_hci_disconnect(uint16_t handle, uint8_t reason);

/* Finish the teardown of a connection that the controller no longer knows,
 * once the connection is in BT_CONN_DISCONNECT_COMPLETE. This does what the
 * handling of a Disconnection Complete event does.
 */
void bt_hci_conn_lost(struct bt_conn *conn);

bool bt_le_conn_params_valid(const struct bt_le_conn_param *param);
int bt_le_set_data_len(struct bt_conn *conn, uint16_t tx_octets, uint16_t tx_time);
int bt_le_set_default_phy(uint8_t all_phys, uint8_t pref_tx_phy, uint8_t pref_rx_phy);
int bt_le_set_phy(struct bt_conn *conn, uint8_t all_phys,
		  uint8_t pref_tx_phy, uint8_t pref_rx_phy, uint8_t phy_opts);
uint8_t bt_get_phy(uint8_t hci_phy);
/**
 * @brief Convert CTE type value from HCI format to @ref bt_df_cte_type format.
 *
 * @param hci_cte_type   CTE type in an HCI format.
 *
 * @return CTE type (@ref bt_df_cte_type).
 */
int bt_get_df_cte_type(uint8_t hci_cte_type);

int bt_le_create_conn(const struct bt_conn *conn);
int bt_le_create_conn_cancel(void);
int bt_le_create_conn_synced(const struct bt_conn *conn, const struct bt_le_ext_adv *adv,
			     uint8_t subevent);

const bt_addr_le_t *bt_lookup_id_addr(uint8_t id, const bt_addr_le_t *addr);

int bt_send(struct net_buf *buf);

/* Don't require everyone to include keys.h */
struct bt_keys;
void bt_id_add(struct bt_keys *keys);
void bt_id_del(struct bt_keys *keys);

struct bt_keys *bt_id_find_conflict(struct bt_keys *candidate);

int bt_setup_random_id_addr(void);
int bt_setup_public_id_addr(void);

void bt_finalize_init(int err);

void bt_hci_host_num_completed_packets(struct net_buf *buf, enum bt_buf_type type);

/* HCI event handlers */
void bt_hci_pin_code_req(struct net_buf *buf);
void bt_hci_link_key_notify(struct net_buf *buf);
void bt_hci_link_key_req(struct net_buf *buf);
void bt_hci_io_capa_resp(struct net_buf *buf);
void bt_hci_io_capa_req(struct net_buf *buf);
void bt_hci_ssp_complete(struct net_buf *buf);
void bt_hci_user_confirm_req(struct net_buf *buf);
void bt_hci_user_passkey_notify(struct net_buf *buf);
void bt_hci_user_passkey_req(struct net_buf *buf);
void bt_hci_auth_complete(struct net_buf *buf);

/* Common HCI event handlers */
/* Returns a new reference to the connection that the event set up, or NULL */
struct bt_conn *bt_hci_le_enh_conn_complete(struct bt_hci_evt_le_enh_conn_complete *evt,
					    const struct bt_le_ext_adv *ext_adv,
					    uint8_t cached_disconnect_reason);
/* Takes the connection down after a Disconnection Complete event, and releases
 * the reference
 */
void bt_hci_conn_disconnected(struct bt_conn *conn, uint8_t reason);

/* Scan HCI event handlers */
void bt_hci_le_adv_report(struct net_buf *buf);
void bt_hci_le_direct_adv_report(struct net_buf *buf);
void bt_hci_le_scan_timeout(struct net_buf *buf);
void bt_hci_le_adv_ext_report(struct net_buf *buf);
void bt_hci_le_per_adv_sync_established(struct net_buf *buf);
void bt_hci_le_per_adv_sync_established_v2(struct net_buf *buf);
void bt_hci_le_per_adv_report(struct net_buf *buf);
void bt_hci_le_per_adv_report_v2(struct net_buf *buf);
void bt_hci_le_per_adv_sync_lost(struct net_buf *buf);
void bt_hci_le_biginfo_adv_report(struct net_buf *buf);
void bt_hci_le_df_connectionless_iq_report(struct net_buf *buf);
void bt_hci_le_vs_df_connectionless_iq_report(struct net_buf *buf);
void bt_hci_le_past_received(struct net_buf *buf);
void bt_hci_le_past_received_v2(struct net_buf *buf);

/* CS HCI event handlers */
void bt_hci_le_cs_read_remote_supported_capabilities_complete(struct net_buf *buf);
void bt_hci_le_cs_read_remote_supported_capabilities_complete_v2(struct net_buf *buf);
void bt_hci_le_cs_read_remote_fae_table_complete(struct net_buf *buf);
void bt_hci_le_cs_config_complete_event(struct net_buf *buf);
void bt_hci_le_cs_security_enable_complete(struct net_buf *buf);
void bt_hci_le_cs_procedure_enable_complete(struct net_buf *buf);
void bt_hci_le_cs_subevent_result(struct net_buf *buf);
void bt_hci_le_cs_subevent_result_continue(struct net_buf *buf);
void bt_hci_le_cs_test_end_complete(struct net_buf *buf);

/* Adv HCI event handlers */
void bt_hci_le_adv_set_terminated(struct net_buf *buf);
void bt_hci_le_scan_req_received(struct net_buf *buf);

/* BR/EDR HCI event handlers */
void bt_hci_conn_req(struct net_buf *buf);
void bt_hci_conn_complete(struct net_buf *buf);


void bt_hci_inquiry_complete(struct net_buf *buf);
void bt_hci_inquiry_result_with_rssi(struct net_buf *buf);
void bt_hci_extended_inquiry_result(struct net_buf *buf);
void bt_hci_remote_name_request_complete(struct net_buf *buf);

void bt_hci_read_remote_features_complete(struct net_buf *buf);
void bt_hci_read_remote_ext_features_complete(struct net_buf *buf);
void bt_hci_role_change(struct net_buf *buf);
void bt_hci_conn_pkt_type_changed(struct net_buf *buf);
void bt_hci_max_slots_change(struct net_buf *buf);
#if defined(CONFIG_BT_POWER_MODE_CONTROL)
void bt_hci_link_mode_change(struct net_buf *buf);
#endif /* CONFIG_BT_POWER_MODE_CONTROL */
void bt_hci_synchronous_conn_complete(struct net_buf *buf);

void bt_hci_le_df_connection_iq_report(struct net_buf *buf);
void bt_hci_le_vs_df_connection_iq_report(struct net_buf *buf);
void bt_hci_le_df_cte_req_failed(struct net_buf *buf);

void bt_hci_le_per_adv_subevent_data_request(struct net_buf *buf);
void bt_hci_le_per_adv_response_report(struct net_buf *buf);

int bt_hci_read_remote_version(struct bt_conn *conn);
int bt_hci_le_read_remote_features(struct bt_conn *conn);
int bt_hci_le_read_max_data_len(uint16_t *tx_octets, uint16_t *tx_time);

bool bt_drv_quirk_no_auto_dle(void);

static inline bool bt_drv_quirk_no_adv_term_on_dir_timeout(void)
{
	/* A build-time constant, so the code it guards is left out of builds without the quirk */
	return DT_ENUM_HAS_VALUE(DT_CHOSEN(zephyr_bt_hci), bt_hci_quirks,
				 no_adv_term_on_dir_timeout);
}

void bt_tx_irq_raise(void);
