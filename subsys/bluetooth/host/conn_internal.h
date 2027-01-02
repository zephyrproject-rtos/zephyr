/** @file
 *  @brief Internal APIs for Bluetooth connection handling.
 */

/*
 * Copyright (c) 2015 Intel Corporation
 * Copyright (c) 2021 Nordic Semiconductor ASA
 * Copyright (c) 2025 Xiaomi Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stddef.h>
#include <stdint.h>

#include <zephyr/bluetooth/addr.h>
#include <zephyr/bluetooth/buf.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/iso.h>
#include <zephyr/kernel.h>
#include <zephyr/net_buf.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/slist.h>
#include <zephyr/sys/util_macro.h>
#include <zephyr/sys/clock.h>
#include <zephyr/toolchain.h>

#include "hci_cmd_op.h"

typedef enum __packed {
	BT_CONN_DISCONNECTED,         /* Disconnected, conn is completely down */
	BT_CONN_DISCONNECT_COMPLETE,  /* Received disconn comp event, transition to DISCONNECTED */

	BT_CONN_INITIATING,           /* Central connection establishment */
	/** Central scans for a device preceding establishing a connection to it.
	 *
	 * This can happen when:
	 * - The application has explicitly configured the stack to connect to the device,
	 *   but the controller resolving list is too small. The stack therefore first
	 *   scans to be able to retrieve the currently used (private) address, resolving
	 *   the address in the host if needed.
	 * - The stack uses this connection context for automatic connection establishment
	 *   without the use of filter accept list. Instead of immediately starting
	 *   the initiator, it first starts scanning. This allows the application to start
	 *   scanning while automatic connection establishment in ongoing.
	 *   It also allows the stack to use host based privacy for cases where this is needed.
	 */
	BT_CONN_SCAN_BEFORE_INITIATING,

	/** Central initiates a connection to a device in the filter accept list.
	 *
	 * For this type of connection establishment, the controller's initiator is started
	 * immediately. That is, it is assumed that the controller resolving list
	 * holds all entries that are part of the filter accept list if private addresses are used.
	 */
	BT_CONN_INITIATING_FILTER_LIST,

	BT_CONN_ADV_CONNECTABLE,       /* Peripheral connectable advertising */
	BT_CONN_ADV_DIR_CONNECTABLE,   /* Peripheral directed advertising */
	BT_CONN_CONNECTED,            /* Peripheral or Central connected */
	BT_CONN_DISCONNECTING,        /* Peripheral or Central issued disconnection command */
} bt_conn_state_t;

/* bt_conn flags: the flags defined here represent connection parameters */
enum {
	/** The connection context is used for automatic connection establishment
	 *
	 * That is, with @ref bt_conn_le_create_auto().
	 * This flag is set even after the connection has been established so
	 * that the connection can be reestablished once disconnected.
	 * The connection establishment may be performed with or without the filter
	 * accept list.
	 */
	BT_CONN_AUTO_CONNECT,
	BT_CONN_BR_LEGACY_SECURE,             /* 16 digits legacy PIN tracker */
	BT_CONN_BR_BONDABLE,                  /* BR connection is bondable */
	BT_CONN_USER,                         /* user I/O when pairing */
	BT_CONN_BR_PAIRING,                   /* BR connection in pairing context */
	BT_CONN_BR_PAIRED,                    /* BR connection pairing is done */
	BT_CONN_BR_IO_CAPA_INVALID,           /* BR peer sent invalid IO capabilities */
	BT_CONN_BR_NOBOND,                    /* SSP no bond pairing tracker */
	BT_CONN_BR_GENERAL_BONDING,           /* BR general bonding */
	BT_CONN_BR_PAIRING_INITIATOR,         /* local host starts authentication */
	BT_CONN_BR_CREATE_PENDING,            /* Setup includes Create Connection */
	BT_CONN_BR_ACCEPT_PENDING,            /* Setup includes an accepted request */
	BT_CONN_CLEANUP,                      /* Disconnected, pending cleanup */
	BT_CONN_TX_FAILED,                    /* Sending failed, pending disconnect */
	BT_CONN_AUTO_INIT_PROCEDURES_DONE,    /* Auto-initiated procedures have run */
	BT_CONN_PERIPHERAL_PARAM_UPDATE,      /* If periph param update timer fired */
	BT_CONN_PERIPHERAL_PARAM_AUTO_UPDATE, /* If periph param auto update on timer fired */
	BT_CONN_PERIPHERAL_PARAM_SET,         /* If periph param were set from app */
	BT_CONN_PERIPHERAL_PARAM_L2CAP,       /* If should force L2CAP for CPUP */
	BT_CONN_FORCE_PAIR,                   /* Pairing even with existing keys. */
	BT_CONN_LE_NON_PAIRED,                /* Non-paired security model: no SMP, TAK only */
	BT_CONN_LE_TAK_PRESENT,               /* bt_conn.le.tak holds a key for the Central */
	BT_CONN_LE_TAK_ENC_CLAIMED,           /* A TAK is being put to use, no result yet */
	BT_CONN_LE_TAK_ENC_PENDING,           /* ... and an Encryption Change event will follow */
#if defined(CONFIG_BT_GATT_CLIENT)
	BT_CONN_ATT_MTU_EXCHANGED,            /* If ATT MTU has been exchanged. */
#endif /* CONFIG_BT_GATT_CLIENT */

	BT_CONN_LE_FEATURES_EXCHANGED,        /* bt_conn.le.features is valid */
	BT_CONN_AUTO_VERSION_INFO,            /* Auto-initiated LE version done */

	BT_CONN_CTE_RX_ENABLED,               /* CTE receive and sampling is enabled */
	BT_CONN_CTE_RX_PARAMS_SET,            /* CTE parameters are set */
	BT_CONN_CTE_TX_PARAMS_SET,            /* CTE transmission parameters are set */
	BT_CONN_CTE_REQ_ENABLED,              /* CTE request procedure is enabled */
	BT_CONN_CTE_RSP_ENABLED,              /* CTE response procedure is enabled */

	/* Total number of flags - must be at the end of the enum */
	BT_CONN_NUM_FLAGS,
};

struct bt_conn_le {
	bt_addr_le_t dst;

	bt_addr_le_t init_addr;
	bt_addr_le_t resp_addr;

#if defined(CONFIG_BT_GAP_AUTO_UPDATE_CONN_PARAMS)
	/* In the gap that the alignment of interval_us leaves after the
	 * addresses, where it takes no room of its own.
	 */
	uint8_t  conn_param_retry_countdown;
#endif

	uint32_t interval_us;
	uint16_t interval_min;
	uint16_t interval_max;

	uint16_t latency;
	uint16_t timeout;
	uint16_t pending_latency;
	uint16_t pending_timeout;

	/** @brief Remote LE features
	 *
	 * Available after `atomic_test_bit(conn->flags, BT_CONN_LE_FEATURES_EXCHANGED)`.
	 * Signaled by bt_conn_cb.remote_info_available().
	 */
	uint8_t features[8];

	struct bt_keys *keys;

#if defined(CONFIG_BT_TAK) && defined(CONFIG_BT_PERIPHERAL)
	uint8_t tak[BT_CONN_LE_TAK_SIZE];
#endif /* CONFIG_BT_TAK && CONFIG_BT_PERIPHERAL */

#if defined(CONFIG_BT_USER_PHY_UPDATE)
	struct bt_conn_le_phy_info phy;
#endif

#if defined(CONFIG_BT_USER_DATA_LEN_UPDATE)
	struct bt_conn_le_data_len_info data_len;
#endif

#if defined(CONFIG_BT_SUBRATING)
	struct bt_conn_le_subrating_info subrate;
#endif

#if defined(CONFIG_BT_LE_ENCRYPTION_KEY_SCHEDULE)
	/** MIC length in use (BT_HCI_ENC_MIC_LENGTH_*). */
	uint8_t mic_length;
	/** Encryption Key Schedule usage (BT_HCI_KEY_SCHEDULE_*). */
	uint8_t key_schedule;
#endif /* CONFIG_BT_LE_ENCRYPTION_KEY_SCHEDULE */
};

/* For now reserve space for 2 pages of LMP remote features */
#define LMP_MAX_PAGES 2

struct bt_conn_br {
	bt_addr_t		dst;
	uint8_t			remote_io_capa;
	uint8_t			remote_auth;
	uint8_t			local_auth;
	uint8_t			pairing_method;
	/* remote LMP features pages per 8 bytes each */
	uint8_t			features[LMP_MAX_PAGES][8];

	struct bt_keys_link_key	*link_key;

	/* Flush timeout in milliseconds that the Automatic Flush Timeout of the
	 * link was set to, 0 if it was not. Set once, by the first flushable
	 * channel, and kept until the link is disconnected.
	 */
	uint16_t		auto_flush_to;

	/* Whether the L2CAP PDU being sent is automatically flushable. This is
	 * an attribute of that PDU only, taken from its channel.
	 */
	bool			tx_pdu_flushable;

	/* The Connection Complete event of this reason is that of a rejected request */
	uint8_t			reject_reason;

#if defined(CONFIG_BT_POWER_MODE_CONTROL)
	/* For power mode */
	uint8_t mode;
#endif /* CONFIG_BT_POWER_MODE_CONTROL */
};

struct bt_conn_sco {
	/* Reference to ACL Connection */
	struct bt_conn          *acl;

	/* Address of the peer at setup, as the reference can go away at any time */
	bt_addr_t               dst;

	/* Reference to the struct bt_sco_chan */
	struct bt_sco_chan      *chan;

#if defined(CONFIG_BT_VOICE_OVER_HCI)
	/* Queue from which conn will pull data */
	struct k_fifo           tx_queue;
#endif /* CONFIG_BT_VOICE_OVER_HCI */

	uint16_t                pkt_type;
	uint8_t                 dev_class[3];
	uint8_t                 link_type;
	/* Reference to BT_HCI_CODING_FORMAT_* */
	uint8_t                 air_mode;
	/* Transmission interval */
	uint8_t                 interval;
};

struct bt_conn_iso {
#if defined(CONFIG_BT_ISO_UNICAST)
	/* Reference to ACL Connection */
	struct bt_conn          *acl;

	/* Address of the peer at setup, as the reference can go away at any time */
	bt_addr_le_t            dst;
#endif /* CONFIG_BT_ISO_UNICAST */

	/* Reference to the struct bt_iso_chan */
	struct bt_iso_chan      *chan;

#if defined(CONFIG_BT_ISO_RX)
	/* Expected SDU size of current parsing data `conn->rx` */
	uint16_t sdu_len;
#endif /* CONFIG_BT_ISO_RX */

	/** Stored information about the ISO stream */
	struct bt_iso_info info;

#if defined(CONFIG_BT_ISO_TX)
	/** Queue from which conn will pull data */
	struct k_fifo                   txq;
#endif /* CONFIG_BT_ISO_TX */
};

typedef void (*bt_conn_tx_cb_t)(struct bt_conn *conn, void *user_data, int err);

struct bt_conn_tx {
	sys_snode_t node;

	bt_conn_tx_cb_t cb;
	void *user_data;
};

struct bt_conn_rx {
	/* Index into the bt_conn storage array */
	uint8_t  index;

	/** Connection handle */
	uint16_t handle;
};

struct bt_conn {
	uint16_t			handle;
	enum bt_conn_type	type;
	uint8_t			role;

	ATOMIC_DEFINE(flags, BT_CONN_NUM_FLAGS);

	/* Which local identity address this connection uses */
	uint8_t                    id;

#if defined(CONFIG_BT_LE_ENCRYPTION) || defined(CONFIG_BT_CLASSIC)
	bt_security_t		sec_level;
	bt_security_t		required_sec_level;
	uint8_t			encrypt;
#endif /* CONFIG_BT_LE_ENCRYPTION || CONFIG_BT_CLASSIC */

#if defined(CONFIG_BT_DF_CONNECTION_CTE_RX)
	/**
	 * @brief Bitfield with allowed CTE types.
	 *
	 *  Allowed values are defined by @ref bt_df_cte_type, except BT_DF_CTE_TYPE_NONE.
	 */
	uint8_t cte_types;
#endif /* CONFIG_BT_DF_CONNECTION_CTE_RX */

	/* Connection error or reason for disconnect */
	uint8_t			err;

	/* Reason code that disconnect_op sends to the controller */
	uint8_t			disconnect_reason;

	bt_conn_state_t state;

	/* Next buffer should be an ACL/ISO HCI fragment. Kept with the other
	 * single-byte members, where it takes no room of its own.
	 */
	bool			next_is_frag;

	struct net_buf		*rx;

	/* Serializes access to both TX lists. */
	struct k_spinlock	tx_lock;

	/* Pending TX that are awaiting the NCP event. len(tx_pending) == in_ll */
	sys_slist_t		tx_pending;

	/* Holds the number of packets that have been sent to the controller but
	 * not yet ACKd (by receiving an Number of Completed Packets). This
	 * variable can be used for deriving a QoS or waterlevel scheme in order
	 * to maximize throughput/latency.
	 * It's an optimization so we don't chase `tx_pending` all the time.
	 *
	 * Placed here so that deferred_work, which is aligned to eight bytes,
	 * follows without a gap in the common configurations.
	 */
	atomic_t		in_ll;

	/* Completed TX for which we need to call the callback */
	sys_slist_t		tx_complete;
#if defined(CONFIG_BT_CONN_TX)
	struct k_work           tx_complete_work;
#endif /* CONFIG_BT_CONN_TX */

	/* Active L2CAP channels */
	sys_slist_t		channels;

	/* Delayed work deferred tasks:
	 * - Peripheral delayed connection update.
	 * - Initiator connect create cancel.
	 * - Connection cleanup.
	 */
	struct k_work_delayable	deferred_work;

	/* The operation that sends the HCI Disconnect command of this
	 * connection. While the operation is pending it owns a reference to the
	 * connection, see conn_hci_send().
	 */
	struct bt_hci_cmd_op	disconnect_op;

	union {
		struct bt_conn_le	le;
#if defined(CONFIG_BT_CLASSIC)
		struct bt_conn_br	br;
		struct bt_conn_sco	sco;
#endif
#if defined(CONFIG_BT_ISO)
		struct bt_conn_iso	iso;
#endif
	};

#if defined(CONFIG_BT_REMOTE_VERSION)
	struct bt_conn_rv {
		uint8_t  version;
		uint16_t manufacturer;
		uint16_t subversion;
	} rv;
#endif

	/* Callback into the higher-layers (L2CAP / ISO) to return a buffer for
	 * sending `amount` of bytes to HCI. Will only be called when
	 * the state is connected. The higher-layer is responsible for purging
	 * the remaining buffers on disconnect.
	 *
	 * Scheduling from which channel to pull (e.g. for L2CAP) is done at the
	 * upper layer's discretion.
	 *
	 * Details about the returned net_buf when it is not NULL:
	 *   - If the net_buf->len <= *length, then the net_buf has been removed
	 *     from the tx_queue of the connection and the caller is now the
	 *     owner of the only reference to the net_buf. The caller now has to
	 *     invoke get_and_clear_cb to get the callback and user-data for the
	 *     net_buf and is responsible for invoking the callback eventually
	 *     after the Controller gives a Number of Completed Packets Event
	 *     for this PDU or when the connection is disconnected, in which
	 *     case the callback must be invoked with the error code -ESHUTDOWN.
	 *   - Otherwise, the net_buf is still on the tx_queue of the connection,
	 *     and the callback has incremented the reference count to account
	 *     for it having a reference still.
	 *   - The caller must consume *length bytes from the net_buf before
	 *     calling this function again.
	 */
	struct net_buf * (*tx_data_pull)(struct bt_conn *conn,
					 size_t amount,
					 size_t *length);

	/* Get (and clears for ACL conns) callback and user-data for `buf`. */
	void (*get_and_clear_cb)(struct bt_conn *conn, struct net_buf *buf,
				 bt_conn_tx_cb_t *cb, void **ud);

	/* Return true if upper layer has data to send over HCI */
	bool (*has_data)(struct bt_conn *conn);

	/* For ACL: List of data-ready L2 channels. Used by TX processor for
	 * pulling HCI fragments. Channels are only ever removed from this list
	 * when a whole PDU (ie all its frags) have been sent.
	 */
	sys_slist_t		l2cap_data_ready;

	/* Node for putting this connection in a data-ready mode for the bt_dev.
	 * This will be used by the TX processor to then fetch HCI frags from it.
	 */
	sys_snode_t		_conn_ready;

	/* Must be at the end so that everything else in the structure can be
	 * memset to zero without affecting the ref.
	 */
	atomic_t		ref;
};

/* Holds the callback and a user-data field for the upper layer. This callback
 * shall be called when the buffer is ACK'd by the controller (by a Num Complete
 * Packets event) or if the connection dies.
 *
 * Flow control in the spec be crazy, look it up. LL is allowed to choose
 * between sending NCP events always or not at all on disconnect.
 *
 * We pack the struct to make sure it fits in the net_buf user_data field.
 */
struct closure {
	void *cb;
	void *data;
} __packed;

#if defined(CONFIG_BT_CONN_TX_USER_DATA_SIZE)
BUILD_ASSERT(sizeof(struct closure) <= CONFIG_BT_CONN_TX_USER_DATA_SIZE);
#endif

static inline void make_closure(void *storage, void *cb, void *data)
{
	((struct closure *)storage)->cb = cb;
	((struct closure *)storage)->data = data;
}

static inline void *closure_cb(void *storage)
{
	return ((struct closure *)storage)->cb;
}

static inline void *closure_data(void *storage)
{
	return ((struct closure *)storage)->data;
}

#if defined(CONFIG_BT_CLASSIC)
static inline bool bt_conn_is_br(const struct bt_conn *conn)
{
	return conn->type == BT_CONN_TYPE_BR;
}
#else
#define bt_conn_is_br(conn) (false)
#endif

static inline bool bt_conn_is_le(const struct bt_conn *conn)
{
	return conn->type == BT_CONN_TYPE_LE;
}

#if defined(CONFIG_BT_ISO)
static inline bool bt_conn_is_iso(const struct bt_conn *conn)
{
	return conn->type == BT_CONN_TYPE_ISO;
}
#else
#define bt_conn_is_iso(conn) (false)
#endif

#if defined(CONFIG_BT_CLASSIC)
static inline bool bt_conn_is_sco(const struct bt_conn *conn)
{
	return conn->type == BT_CONN_TYPE_SCO;
}
#else
#define bt_conn_is_sco(conn) (false)
#endif

void bt_conn_tx_notify(struct bt_conn *conn, bool wait_for_completion);

void bt_conn_reset_rx_state(struct bt_conn *conn);

/* Process incoming data for a connection */
void bt_conn_recv(struct bt_conn *conn, struct net_buf *buf, uint8_t flags);

/* Check if a connection object with the peer already exists */
bool bt_conn_exists_le(uint8_t id, const bt_addr_le_t *peer);

/* Add a new LE connection */
struct bt_conn *bt_conn_add_le(uint8_t id, const bt_addr_le_t *peer);

int bt_conn_iso_init(void);

/* Cleanup ISO references */
void bt_iso_cleanup_acl(struct bt_conn *iso_conn);

void bt_iso_reset(void);

/* Add a new BR/EDR connection */
struct bt_conn *bt_conn_add_br(const bt_addr_t *peer);

/* The object of the connection with the peer or, if there is none and add is
 * true, a new object for a connection from the peer, in the initiating state.
 * Looked up and added in one step against bt_conn_create_br(), so that only
 * one object is added for a peer. added, if not NULL, tells whether the object
 * is new. NULL if there is none and none was added.
 */
struct bt_conn *bt_conn_br_lookup_or_add_incoming(const bt_addr_t *peer, bool add, bool *added);

/* In connection setup with neither command left: on its way out, between
 * clearing the last flag and the state change in bt_conn_br_setup_cmd_failed()
 */
bool bt_conn_br_setup_abandoned(const struct bt_conn *conn);

/* A command of the connection setup will not get a Connection Complete event.
 * With no command left, the connection goes down with err.
 */
void bt_conn_br_setup_cmd_failed(struct bt_conn *conn, int flag, uint8_t err);

/* Add a new SCO connection */
struct bt_conn *bt_conn_add_sco(const bt_addr_t *peer, int link_type);

/* Cleanup SCO ACL reference */
void bt_sco_cleanup_acl(struct bt_conn *sco_conn);

/* Cleanup SCO references */
void bt_sco_cleanup(struct bt_conn *sco_conn);

/* Look up an existing sco connection by BT address */
struct bt_conn *bt_conn_lookup_addr_sco(const bt_addr_t *peer);

/* Allocate new connection object */
struct bt_conn *bt_conn_new(struct bt_conn *conns, size_t size);

/* Look up an existing connection */
struct bt_conn *bt_conn_lookup_handle(uint16_t handle, enum bt_conn_type type);

/* Invalid connection handle */
#define BT_CONN_HANDLE_INVALID 0xffff

static inline bool bt_conn_is_handle_valid(struct bt_conn *conn)
{
	switch (conn->state) {
	case BT_CONN_CONNECTED:
	case BT_CONN_DISCONNECTING:
	case BT_CONN_DISCONNECT_COMPLETE:
		return true;
	case BT_CONN_INITIATING:
		/* ISO connection handle assigned at connect state */
		if (bt_conn_is_iso(conn)) {
			return true;
		}
	__fallthrough;
	default:
		return false;
	}
}

/* Check if the connection is with the given peer. */
bool bt_conn_is_peer_addr_le(const struct bt_conn *conn, uint8_t id,
			     const bt_addr_le_t *peer);

/* Helpers for identifying & looking up connections based on the index to
 * the connection list. This is useful for O(1) lookups, but can't be used
 * e.g. as the handle since that's assigned to us by the controller.
 */
#define BT_CONN_INDEX_INVALID 0xff
struct bt_conn *bt_conn_lookup_index(uint8_t index);

/* Helpers for identifying & looking up connections based on the index to
 * the SCO connection list.
 */
struct bt_conn *bt_conn_lookup_index_sco(uint8_t index);

/* Look up a connection state. For BT_ADDR_LE_ANY, returns the first connection
 * with the specific state
 */
struct bt_conn *bt_conn_lookup_state_le(uint8_t id, const bt_addr_le_t *peer,
					const bt_conn_state_t state);

/* Set connection object in certain state and perform action related to state */
void bt_conn_set_state(struct bt_conn *conn, bt_conn_state_t state);

/* Sets the state to BT_CONN_DISCONNECTED with err as the error, if it is
 * still from: checked and changed in one step, so that a transition by
 * another thread in between is not undone. from is not BT_CONN_DISCONNECTED.
 * Returns whether it was set.
 */
bool bt_conn_set_disconnected_if(struct bt_conn *conn, bt_conn_state_t from, uint8_t err);

void bt_conn_connected(struct bt_conn *conn);

/* Disconnect a new BR/EDR link that the Host does not accept, and tell the
 * application. The connection is in BT_CONN_INITIATING with its handle set, the
 * caller runs on the Bluetooth workqueue (bt_workq) and keeps its reference.
 */
void bt_conn_br_refuse(struct bt_conn *conn, uint8_t reason);

void bt_conn_br_role_changed(struct bt_conn *conn, uint8_t status);

void bt_conn_br_packet_type_changed(struct bt_conn *conn, uint8_t status, uint16_t packet_type);

int bt_conn_le_conn_update(struct bt_conn *conn,
			   const struct bt_le_conn_param *param);

void bt_conn_notify_remote_info(struct bt_conn *conn);

void bt_conn_notify_le_param_updated(struct bt_conn *conn);

void bt_conn_notify_le_param_rejected(struct bt_conn *conn, uint8_t hci_err);

void bt_conn_notify_le_data_len_updated(struct bt_conn *conn);

void bt_conn_notify_le_phy_updated(struct bt_conn *conn);

bool bt_conn_le_param_req(struct bt_conn *conn, struct bt_le_conn_param *param);

void bt_conn_notify_tx_power_report(struct bt_conn *conn, struct bt_conn_le_tx_power_report report);

void bt_conn_notify_path_loss_threshold_report(struct bt_conn *conn,
					       struct bt_conn_le_path_loss_threshold_report report);

void bt_conn_notify_subrate_change(struct bt_conn *conn, struct bt_conn_le_subrate_changed params);

void bt_conn_notify_conn_rate_change(struct bt_conn *conn, uint8_t status,
				     const struct bt_conn_le_conn_rate_changed *params);

void bt_conn_notify_read_all_remote_feat_complete(struct bt_conn *conn,
					struct bt_conn_le_read_all_remote_feat_complete *params);

void bt_conn_notify_frame_space_update_complete(struct bt_conn *conn,
						struct bt_conn_le_frame_space_updated *params);

void bt_conn_notify_remote_cs_capabilities(struct bt_conn *conn, uint8_t status,
					  struct bt_conn_le_cs_capabilities *params);

void bt_conn_notify_remote_cs_fae_table(struct bt_conn *conn, uint8_t status,
					struct bt_conn_le_cs_fae_table *params);

void bt_conn_notify_cs_config_created(struct bt_conn *conn, uint8_t status,
				      struct bt_conn_le_cs_config *params);

void bt_conn_notify_cs_config_removed(struct bt_conn *conn, uint8_t config_id);

void bt_conn_notify_cs_subevent_result(struct bt_conn *conn,
				       struct bt_conn_le_cs_subevent_result *result);

void bt_conn_notify_cs_security_enable_available(struct bt_conn *conn, uint8_t status);

void bt_conn_notify_cs_procedure_enable_available(struct bt_conn *conn, uint8_t status,
					struct bt_conn_le_cs_procedure_enable_complete *params);

/* If role specific LTK is present */
bool bt_conn_ltk_present(const struct bt_conn *conn);

/* rand and ediv should be in BT order */
int bt_conn_le_start_encryption(struct bt_conn *conn, uint8_t rand[8],
				uint8_t ediv[2], const uint8_t *ltk, size_t len);

/* The connection uses the non-paired security model (Core 7.0 Vol 3 Part C 10.6.2) */
static inline bool bt_conn_le_non_paired(const struct bt_conn *conn)
{
	return IS_ENABLED(CONFIG_BT_TAK) && atomic_test_bit(conn->flags, BT_CONN_LE_NON_PAIRED);
}

/* The link is encrypted with a TAK */
static inline bool bt_conn_le_tak_encrypted(const struct bt_conn *conn)
{
#if defined(CONFIG_BT_TAK)
	return bt_conn_le_non_paired(conn) && conn->encrypt != 0U;
#else
	ARG_UNUSED(conn);

	return false;
#endif /* CONFIG_BT_TAK */
}

#if defined(CONFIG_BT_TAK)
/* The encryption that bt_conn_le_tak_set() started, if there is one, has ended */
void bt_conn_le_tak_enc_done(struct bt_conn *conn);
#else
static inline void bt_conn_le_tak_enc_done(struct bt_conn *conn)
{
	ARG_UNUSED(conn);
}
#endif /* CONFIG_BT_TAK */

/* Peripheral: keep the key that bt_conn_le_tak_set() got until the Long Term Key Request */
int bt_conn_le_tak_store(struct bt_conn *conn, const uint8_t tak[BT_CONN_LE_TAK_SIZE]);

/* Peripheral: move the key for a Long Term Key Request out of the connection. False if there
 * is none.
 */
bool bt_conn_le_tak_take(struct bt_conn *conn, uint8_t ltk[BT_CONN_LE_TAK_SIZE]);

/* Notify higher layers that RPA was resolved */
void bt_conn_identity_resolved(struct bt_conn *conn);

/* Notify higher layers that connection security changed */
void bt_conn_security_changed(struct bt_conn *conn, uint8_t hci_err,
			      enum bt_security_err err);

#if defined(CONFIG_BT_POWER_MODE_CONTROL)
/* Notify higher layers that connection sniff mode changed */
void bt_conn_notify_mode_changed(struct bt_conn *conn, uint8_t mode, uint16_t interval);
#endif /* CONFIG_BT_POWER_MODE_CONTROL */

/* Prepare a PDU to be sent over a connection */
#if defined(CONFIG_NET_BUF_LOG)
struct net_buf *bt_conn_create_pdu_timeout_debug(struct net_buf_pool *pool,
						 size_t reserve,
						 k_timeout_t timeout,
						 const char *func, int line);
#define bt_conn_create_pdu_timeout(_pool, _reserve, _timeout) \
	bt_conn_create_pdu_timeout_debug(_pool, _reserve, _timeout, \
					 __func__, __LINE__)

#define bt_conn_create_pdu(_pool, _reserve) \
	bt_conn_create_pdu_timeout_debug(_pool, _reserve, K_FOREVER, \
					 __func__, __LINE__)
#else
struct net_buf *bt_conn_create_pdu_timeout(struct net_buf_pool *pool,
					   size_t reserve, k_timeout_t timeout);

#define bt_conn_create_pdu(_pool, _reserve) \
	bt_conn_create_pdu_timeout(_pool, _reserve, K_FOREVER)
#endif

/* Initialize connection management */
int bt_conn_init(void);

/* Reset states of connections and set state to BT_CONN_DISCONNECTED. */
void bt_conn_cleanup_all(void);

/* Selects based on connection type right semaphore for ACL packets */
struct k_sem *bt_conn_get_pkts(struct bt_conn *conn);

void bt_conn_tx_processor(void);

/* To be called by upper layers when they want to send something.
 * Functions just like an IRQ.
 *
 * Note: This fn will take and hold a reference to `conn` until the IRQ for that
 * conn is serviced.
 * For the current implementation, that means:
 * - ref the conn when putting on an "conn-ready" slist
 * - unref the conn when popping the conn from the slist
 */
void bt_conn_data_ready(struct bt_conn *conn);

/* CONN TX complete process */
void bt_conn_tx_complete(struct bt_conn *conn, uint16_t count);
