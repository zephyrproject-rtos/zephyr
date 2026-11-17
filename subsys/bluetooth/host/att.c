/* att.c - Attribute protocol handling */

/*
 * Copyright (c) 2015-2016 Intel Corporation
 * Copyright (c) 2025 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/autoconf.h>
#include <zephyr/bluetooth/addr.h>
#include <zephyr/bluetooth/att.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/hci.h>
#include <zephyr/bluetooth/hci_types.h>
#include <zephyr/bluetooth/l2cap.h>
#include <zephyr/bluetooth/uuid.h>
#include <zephyr/kernel.h>
#include <zephyr/kernel/thread.h>
#include <zephyr/logging/log.h>
#include <zephyr/net_buf.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/__assert.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/slist.h>
#include <zephyr/sys/util.h>
#include <zephyr/sys/util_macro.h>
#include <zephyr/sys/clock.h>
#include <zephyr/toolchain.h>
#include <sys/types.h>

#include "att_internal.h"
#include "buf_waiter.h"
#include "common/bt_str.h"
#include "conn_internal.h"
#include "gatt_internal.h"
#include "hci_core.h"
#include "l2cap_internal.h"
#include "smp.h"

#define LOG_LEVEL CONFIG_BT_ATT_LOG_LEVEL
LOG_MODULE_REGISTER(bt_att);

#define ATT_CHAN(_ch) CONTAINER_OF(_ch, struct bt_att_chan, chan.chan)
#define ATT_REQ(_node) CONTAINER_OF(_node, struct bt_att_req, node)

#define ATT_CMD_MASK				0x40

#if defined(CONFIG_BT_EATT)
#define ATT_CHAN_MAX				(CONFIG_BT_EATT_MAX + 1)
#else
#define ATT_CHAN_MAX				1
#endif /* CONFIG_BT_EATT */

/* Maximum number of ATT bearers of all connections together */
#define ATT_CHAN_COUNT				(CONFIG_BT_MAX_CONN * ATT_CHAN_MAX)

typedef enum __packed {
		ATT_COMMAND,
		ATT_REQUEST,
		ATT_RESPONSE,
		ATT_NOTIFICATION,
		ATT_CONFIRMATION,
		ATT_INDICATION,
		ATT_UNKNOWN,
} att_type_t;

static att_type_t att_op_get_type(uint8_t op);

#if CONFIG_BT_ATT_PREPARE_COUNT > 0
struct bt_attr_data {
	uint16_t handle;
	uint16_t offset;
#if defined(CONFIG_BT_GATT_DEFERRED_RSP)
	/* Arrival order, from bt_att.prep_seq */
	uint32_t seq;
#endif /* CONFIG_BT_GATT_DEFERRED_RSP */
};

/* Pool for incoming ATT packets */
NET_BUF_POOL_DEFINE(prep_pool, CONFIG_BT_ATT_PREPARE_COUNT, BT_ATT_BUF_SIZE,
		    sizeof(struct bt_attr_data), NULL);

/* Maximum number of prep_pool buffers a single connection may hold in its
 * prepare queue. The pool is shared by all connections, so without this limit
 * a peer that never executes or cancels its queued writes would block the
 * prepare writes of every other peer for as long as it stays connected.
 */
#if CONFIG_BT_ATT_PREPARE_COUNT_PER_CONN > 0
#define PREP_QUEUE_MAX CONFIG_BT_ATT_PREPARE_COUNT_PER_CONN
#else
#define PREP_QUEUE_MAX MAX(1, CONFIG_BT_ATT_PREPARE_COUNT / CONFIG_BT_MAX_CONN)
#endif
#endif /* CONFIG_BT_ATT_PREPARE_COUNT */

K_MEM_SLAB_DEFINE_STATIC_TYPE(req_slab, struct bt_att_req,
			      CONFIG_BT_ATT_TX_COUNT);

enum {
	ATT_CONNECTED,
	ATT_ENHANCED,
	ATT_PENDING_SENT,
	ATT_OUT_OF_SYNC_SENT,
	ATT_BR,
	/* A BR/EDR bearer that bt_att_br_connect() requested */
	ATT_BR_INITIATOR,
	ATT_MTU_REQ_SENT,
	ATT_MTU_EXCHANGE_DONE,
	/* An indication was received, and no buffer has been allocated yet for
	 * its confirmation
	 */
	ATT_CONFIRM_WAITING,

	/* Total number of flags - must be at the end of the enum */
	ATT_NUM_FLAGS,
};

struct bt_att_tx_meta_data;
typedef void (*bt_att_tx_cb_t)(struct bt_conn *conn,
			       struct bt_att_tx_meta_data *user_data);

struct bt_att_tx_meta_data {
	int err;
	struct bt_att_chan *att_chan;
	bt_gatt_complete_func_t func;
	void *user_data;
	uint16_t attr_count;
	uint8_t opcode;
	enum bt_att_chan_opt chan_opt;
	/* Accounts for a notification held back during the MTU exchange */
	struct bt_att_req *held;
};

#if defined(CONFIG_BT_GATT_READ_MULTIPLE) || defined(CONFIG_BT_GATT_READ_MULT_VAR_LEN)
#define ATT_READ_MULT_SUPPORT
#endif

#if defined(CONFIG_BT_GATT_DEFERRED_RSP)
/* The request a bearer is serving while its response is deferred */
struct bt_att_defer {
	/* Id of the request awaiting its response */
	uint32_t id;
	uint16_t handle;
	uint16_t offset;
	/* Response of the request, in the buffer that the bearer secured for it */
	struct net_buf *rsp;
	/* The response holds an Error Response to send. */
	bool failed;
	/* A response is recorded in `rsp` and waits for `cont_work`. */
	bool responded;
	/* A request is deferred and its response has not been sent yet. */
	bool serving;
	uint8_t op;
	/* Continues the request once it responds, on the RX work queue. */
	struct k_work cont_work;
#if CONFIG_BT_ATT_PREPARE_COUNT > 0
	/* Value of a deferred Prepare Write Request, in its prep_pool buffer until accepted */
	struct net_buf *prep;
	/* Values of a deferred Execute Write Request that are left to write. */
	sys_slist_t exec;
#endif /* CONFIG_BT_ATT_PREPARE_COUNT > 0 */
#if defined(ATT_READ_MULT_SUPPORT)
	/* Read Multiple handles left to read, copied out of the request PDU. */
	struct net_buf *handles;
#endif /* ATT_READ_MULT_SUPPORT */
};

/* At most one request per bearer that can exist at once is deferred. */
#define ATT_DEFER_MAX (CONFIG_BT_MAX_CONN * ATT_CHAN_MAX)
#endif /* CONFIG_BT_GATT_DEFERRED_RSP */

/* Number of buffers of att_rsp_pool that a connection has for its responses. A
 * deferred request holds the buffer of its response until the application
 * responds, and every bearer of the connection can have such a request, so the
 * connection then has one buffer per bearer.
 */
#if defined(CONFIG_BT_GATT_DEFERRED_RSP)
#define ATT_RSP_SLOT_BUF_COUNT ATT_CHAN_MAX
#else
#define ATT_RSP_SLOT_BUF_COUNT 1
#endif /* CONFIG_BT_GATT_DEFERRED_RSP */

#define ATT_RSP_BUF_COUNT (CONFIG_BT_MAX_CONN * ATT_RSP_SLOT_BUF_COUNT)

/* Flags of struct att_rsp_slot */
enum {
	/* The buffer of a response on the unenhanced bearer has been freed, and
	 * att_rsp_work_handler() has not handled it yet
	 */
	ATT_RSP_SLOT_UATT_SENT,

	ATT_RSP_SLOT_NUM_FLAGS,
};

/* Response buffer state of one connection. It is kept outside the connection's
 * struct bt_att, because struct bt_att can be freed while the lower layers still
 * hold a response of the connection.
 */
struct att_rsp_slot {
	/* Connection that uses the slot, or NULL if the slot is free */
	atomic_ptr_t att;
	/* Unenhanced bearer of the connection, or NULL if it has none */
	atomic_ptr_t uatt_chan;
	/* Number of buffers of att_rsp_pool that hold a response of the slot */
	atomic_t bufs_away;
	ATOMIC_DEFINE(flags, ATT_RSP_SLOT_NUM_FLAGS);
	/* Submitted to bt_workq when the buffer of a response on the unenhanced
	 * bearer is freed
	 */
	struct k_work work;
};

/* ATT channel specific data */
struct bt_att_chan {
	/* Connection this channel is associated with */
	struct bt_att		*att;
	union {
		struct bt_l2cap_le_chan	chan;
#if defined(CONFIG_BT_ATT_BR)
		struct bt_l2cap_br_chan	br_chan;
#endif /* CONFIG_BT_ATT_BR */
	};
	ATOMIC_DEFINE(flags, ATT_NUM_FLAGS);
	struct bt_att_req	*req;
#if defined(CONFIG_BT_GATT_DEFERRED_RSP)
	struct bt_att_defer	defer;
#endif /* CONFIG_BT_GATT_DEFERRED_RSP */
	struct k_fifo		tx_queue;
	struct k_work_delayable	timeout_work;
	sys_snode_t		node;
	/* Buffer allocated for the response to the request that is being
	 * processed, see att_chan_rsp_buf_secure()
	 */
	struct net_buf		*rsp_buf;
#if defined(CONFIG_BT_ATT_BR)
	/* Owners of a BR/EDR channel: the L2CAP layer and, while connecting, the caller */
	atomic_t		br_refs;
	/* Index of the BR/EDR connection, L2CAP clears the conn before releasing */
	uint8_t			br_conn_index;
#endif /* CONFIG_BT_ATT_BR */
};

#if defined(CONFIG_BT_ATT_BR)
/* BR/EDR connections with an ATT bearer, set before the bearer is published
 * to L2CAP so that an incoming and an outgoing channel cannot both be created.
 */
static ATOMIC_DEFINE(att_br_bearers, CONFIG_BT_MAX_CONN);

/* Connects the channel of bt_att_br_connect() on the Bluetooth workqueue. The
 * work item is not part of the channel, since the handler frees the channel
 * when the connection fails and the workqueue still uses the work item after
 * the handler returns. One per connection is enough, as att_br_bearers allows
 * one BR/EDR bearer per connection.
 */
struct att_br_connect {
	struct k_work work;
	struct bt_att_chan *chan;
	/* Referenced */
	struct bt_conn *conn;
};

static void att_br_connect_work(struct k_work *work);

static struct att_br_connect att_br_connects[CONFIG_BT_MAX_CONN] = {
	[0 ...(CONFIG_BT_MAX_CONN - 1)] = {.work = Z_WORK_INITIALIZER(att_br_connect_work)},
};

static sys_slist_t att_br_cbs = SYS_SLIST_STATIC_INIT(&att_br_cbs);

static void att_br_notify_connected(struct bt_conn *conn, int err)
{
	struct bt_att_br_cb *cb;

	SYS_SLIST_FOR_EACH_CONTAINER(&att_br_cbs, cb, _node) {
		if (cb->connected != NULL) {
			cb->connected(conn, err);
		}
	}
}

static void att_br_notify_disconnected(struct bt_conn *conn)
{
	struct bt_att_br_cb *cb;

	SYS_SLIST_FOR_EACH_CONTAINER(&att_br_cbs, cb, _node) {
		if (cb->disconnected != NULL) {
			cb->disconnected(conn);
		}
	}
}
#endif /* CONFIG_BT_ATT_BR */

static bool bt_att_is_enhanced(struct bt_att_chan *chan)
{
	/* Optimization. */
	if (!IS_ENABLED(CONFIG_BT_EATT)) {
		return false;
	}

	return atomic_test_bit(chan->flags, ATT_ENHANCED);
}

static bool att_chan_is_br(const struct bt_att_chan *chan)
{
	return IS_ENABLED(CONFIG_BT_ATT_BR) && atomic_test_bit(chan->flags, ATT_BR);
}

/* Accessors for the L2CAP channel backing an ATT bearer */
static struct bt_l2cap_chan *att_chan_get_l2cap(struct bt_att_chan *chan)
{
	return &chan->chan.chan;
}

static struct bt_conn *att_chan_get_conn(struct bt_att_chan *att_chan)
{
	return att_chan->chan.chan.conn;
}

static uint16_t att_chan_get_tx_cid(const struct bt_att_chan *chan)
{
#if defined(CONFIG_BT_ATT_BR)
	if (att_chan_is_br(chan)) {
		return chan->br_chan.tx.cid;
	}
#endif /* CONFIG_BT_ATT_BR */

	return chan->chan.tx.cid;
}

static uint16_t att_chan_get_rx_mtu(const struct bt_att_chan *chan)
{
#if defined(CONFIG_BT_ATT_BR)
	if (att_chan_is_br(chan)) {
		return chan->br_chan.rx.mtu;
	}
#endif /* CONFIG_BT_ATT_BR */

	return chan->chan.rx.mtu;
}

static uint16_t att_chan_get_tx_mtu(const struct bt_att_chan *chan)
{
#if defined(CONFIG_BT_ATT_BR)
	if (att_chan_is_br(chan)) {
		return chan->br_chan.tx.mtu;
	}
#endif /* CONFIG_BT_ATT_BR */

	return chan->chan.tx.mtu;
}

static void att_chan_set_rx_mtu(struct bt_att_chan *chan, uint16_t mtu)
{
#if defined(CONFIG_BT_ATT_BR)
	if (att_chan_is_br(chan)) {
		chan->br_chan.rx.mtu = mtu;
		return;
	}
#endif /* CONFIG_BT_ATT_BR */

	chan->chan.rx.mtu = mtu;
}

static void att_chan_set_tx_mtu(struct bt_att_chan *chan, uint16_t mtu)
{
#if defined(CONFIG_BT_ATT_BR)
	if (att_chan_is_br(chan)) {
		chan->br_chan.tx.mtu = mtu;
		return;
	}
#endif /* CONFIG_BT_ATT_BR */

	chan->chan.tx.mtu = mtu;
}

/* Tear down the bearer after a protocol error or a transaction timeout */
static int att_chan_disconnect_bearer(struct bt_att_chan *chan)
{
#if defined(CONFIG_BT_ATT_BR)
	if (att_chan_is_br(chan)) {
		/* The BR/EDR ACL may be used by other profiles, close only the ATT bearer */
		return bt_l2cap_chan_disconnect(att_chan_get_l2cap(chan));
	}
#endif /* CONFIG_BT_ATT_BR */

	return bt_conn_disconnect(att_chan_get_conn(chan), BT_HCI_ERR_REMOTE_USER_TERM_CONN);
}

/* Send a PDU on an Unenhanced ATT bearer */
static int att_chan_send_uatt(struct bt_att_chan *chan, struct net_buf *buf)
{
#if defined(CONFIG_BT_ATT_BR)
	if (att_chan_is_br(chan)) {
		return bt_l2cap_br_chan_send_cb(att_chan_get_l2cap(chan), buf, NULL, NULL);
	}
#endif /* CONFIG_BT_ATT_BR */

	return bt_l2cap_send_pdu(&chan->chan, buf, NULL, NULL);
}

static uint16_t bt_att_mtu(struct bt_att_chan *chan)
{
	/* Core v5.3 Vol 3 Part F 3.4.2:
	 *
	 *         The server and client shall set ATT_MTU to the minimum of the
	 *         Client Rx MTU and the Server Rx MTU.
	 */
	return MIN(att_chan_get_rx_mtu(chan), att_chan_get_tx_mtu(chan));
}

/* ATT connection specific data */
struct bt_att {
	struct bt_conn		*conn;
	/* Shared request queue */
	sys_slist_t		reqs;
	struct k_fifo		tx_queue;
#if CONFIG_BT_ATT_PREPARE_COUNT > 0
	sys_slist_t		prep_queue;
#if defined(CONFIG_BT_GATT_DEFERRED_RSP)
	/* Counts the prepared values in arrival order. att_prep_queue_insert()
	 * compares with serial-number arithmetic, so it needs no reset, and a wrap does not
	 * reorder the queue while a deferred value waits for fewer than 2^31 later ones.
	 */
	uint32_t		prep_seq;
#endif /* CONFIG_BT_GATT_DEFERRED_RSP */
#endif
	/* Contains bt_att_chan instance(s) */
	sys_slist_t		chans;
	/* Entry of att_rsp_slots that the connection uses */
	struct att_rsp_slot	*rsp_slot;
#if defined(CONFIG_BT_EATT)
	struct {
		struct k_work_delayable connection_work;
		uint8_t chans_to_connect;

		uint16_t prev_conn_rsp_result;
		uint16_t prev_conn_req_result;
		uint8_t prev_conn_req_missing_chans;
	} eatt;
#endif /* CONFIG_BT_EATT */
};

K_MEM_SLAB_DEFINE_STATIC_TYPE(att_slab, struct bt_att,
			      CONFIG_BT_MAX_CONN);
K_MEM_SLAB_DEFINE_STATIC_TYPE(chan_slab, struct bt_att_chan, ATT_CHAN_COUNT);
static struct bt_att_req cancel;

/* Meta data of the buffers of att_pool, followed by those of att_rsp_pool */
static struct bt_att_tx_meta_data tx_meta_data_storage[CONFIG_BT_ATT_TX_COUNT + ATT_RSP_BUF_COUNT];

static struct bt_att_tx_meta_data *att_get_tx_meta_data(const struct net_buf *buf);
static void att_on_sent_cb(struct bt_att_tx_meta_data *meta);

#if defined(CONFIG_BT_ATT_ERR_TO_STR)
const char *bt_att_err_to_str(uint8_t att_err)
{
	/* To mapping tables are used to avoid a big gap with NULL-entries. */
	#define ATT_ERR(err) [err] = #err
	#define ATT_ERR_SECOND(err) [err - BT_ATT_ERR_WRITE_REQ_REJECTED] = #err

	const char * const first_mapping_table[] = {
		ATT_ERR(BT_ATT_ERR_SUCCESS),
		ATT_ERR(BT_ATT_ERR_INVALID_HANDLE),
		ATT_ERR(BT_ATT_ERR_READ_NOT_PERMITTED),
		ATT_ERR(BT_ATT_ERR_WRITE_NOT_PERMITTED),
		ATT_ERR(BT_ATT_ERR_INVALID_PDU),
		ATT_ERR(BT_ATT_ERR_AUTHENTICATION),
		ATT_ERR(BT_ATT_ERR_NOT_SUPPORTED),
		ATT_ERR(BT_ATT_ERR_INVALID_OFFSET),
		ATT_ERR(BT_ATT_ERR_AUTHORIZATION),
		ATT_ERR(BT_ATT_ERR_PREPARE_QUEUE_FULL),
		ATT_ERR(BT_ATT_ERR_ATTRIBUTE_NOT_FOUND),
		ATT_ERR(BT_ATT_ERR_ATTRIBUTE_NOT_LONG),
		ATT_ERR(BT_ATT_ERR_ENCRYPTION_KEY_SIZE),
		ATT_ERR(BT_ATT_ERR_INVALID_ATTRIBUTE_LEN),
		ATT_ERR(BT_ATT_ERR_UNLIKELY),
		ATT_ERR(BT_ATT_ERR_INSUFFICIENT_ENCRYPTION),
		ATT_ERR(BT_ATT_ERR_UNSUPPORTED_GROUP_TYPE),
		ATT_ERR(BT_ATT_ERR_INSUFFICIENT_RESOURCES),
		ATT_ERR(BT_ATT_ERR_DB_OUT_OF_SYNC),
		ATT_ERR(BT_ATT_ERR_VALUE_NOT_ALLOWED),
		ATT_ERR(BT_ATT_ERR_MIC_LEN_TOO_SHORT),
	};

	const char * const second_mapping_table[] = {
		ATT_ERR_SECOND(BT_ATT_ERR_WRITE_REQ_REJECTED),
		ATT_ERR_SECOND(BT_ATT_ERR_CCC_IMPROPER_CONF),
		ATT_ERR_SECOND(BT_ATT_ERR_PROCEDURE_IN_PROGRESS),
		ATT_ERR_SECOND(BT_ATT_ERR_OUT_OF_RANGE),
	};


	if (att_err < ARRAY_SIZE(first_mapping_table) && first_mapping_table[att_err]) {
		return first_mapping_table[att_err];
	} else if (att_err >= BT_ATT_ERR_WRITE_REQ_REJECTED) {
		const uint8_t second_index = att_err - BT_ATT_ERR_WRITE_REQ_REJECTED;

		if (second_index < ARRAY_SIZE(second_mapping_table) &&
		    second_mapping_table[second_index]) {
			return second_mapping_table[second_index];
		}
	}

	return "(unknown)";

	#undef ATT_ERR
	#undef ATT_ERR_SECOND
}
#endif /* CONFIG_BT_ATT_ERR_TO_STR */

/* Waiters of the bearers that must send a confirmation and found att_pool empty */
static BT_BUF_WAIT_LIST_DEFINE(att_pool_waiters);

static void att_tx_destroy_work_handler(struct k_work *work);
static K_WORK_DEFINE(att_tx_destroy_work, att_tx_destroy_work_handler);
static struct k_spinlock tx_destroy_queue_lock;
static sys_slist_t tx_destroy_queue = SYS_SLIST_STATIC_INIT(&tx_destroy_queue);

static void att_tx_destroy_work_handler(struct k_work *work)
{
	struct net_buf *buf;
	struct bt_att_tx_meta_data *p_meta;
	struct bt_att_tx_meta_data meta;
	sys_snode_t *buf_node;
	k_spinlock_key_t key;
	bool resubmit;

	key = k_spin_lock(&tx_destroy_queue_lock);
	buf_node = sys_slist_get(&tx_destroy_queue);
	/* If there are more items in the queue, those likely have
	 * been there before this handler started running and
	 * coalesced into a single work submission, so we need to
	 * resubmit.
	 */
	resubmit = !sys_slist_is_empty(&tx_destroy_queue);
	k_spin_unlock(&tx_destroy_queue_lock, key);

	/* Spurious wakeups can occur in with some thread interleavings. */
	if (buf_node == NULL) {
		return;
	}

	buf = CONTAINER_OF(buf_node, struct net_buf, node);
	p_meta = att_get_tx_meta_data(buf);

	LOG_DBG("%p", buf);

	/* Destroy the buffer first, as the callback may attempt to allocate a
	 * new one for another operation.
	 */
	meta = *p_meta;

	/* Clear the meta storage. This might help catch illegal
	 * "use-after-free"s. An initial memset is not necessary, as the
	 * metadata storage array is `static`.
	 */
	memset(p_meta, 0x00, sizeof(*p_meta));

	if (meta.held != NULL) {
		bt_att_req_free(meta.held);
	}

	/* After this point, p_meta doesn't belong to us. The user data will
	 * be memset to 0 on allocation.
	 */
	if (IS_ENABLED(CONFIG_BT_GATT_CLIENT)) {
		bt_buf_wait_list_buf_destroy(&att_pool_waiters, buf);
	} else {
		net_buf_destroy(buf);
	}

	/* ATT opcode 0 is invalid. If we get here, that means the buffer got
	 * destroyed before it was ready to be sent. Hopefully nobody sets the
	 * opcode and then destroys the buffer without sending it. :'(
	 */
	if (meta.opcode != 0) {
		att_on_sent_cb(&meta);
	}

	/* We resubmit this work instead of looping to allow other work on
	 * the work queue to run.
	 */
	if (resubmit) {
		int err = k_work_submit_to_queue(NULL, work);

		if (err < 0) {
			LOG_ERR("Failed to re-submit %s: %d", __func__, err);
			k_oops();
		}
	}
}

static void att_cfm_buf_release(const struct net_buf *buf);

static void att_tx_destroy(struct net_buf *buf)
{
	int err;
	k_spinlock_key_t key;

	att_cfm_buf_release(buf);

	/* We need to invoke att_on_sent_cb, which may block. We
	 * don't want to block in a net buf destroy callback, so we
	 * defer to a sensible workqueue.
	 *
	 * We use the system work queue to preserve earlier
	 * behavior. The tx_processor used to run on the system work
	 * queue, and it could end up here: tx_processor ->
	 * bt_hci_send -> net_buf_unref.
	 *
	 * A possible alternative is tx_notify_workqueue_get() since
	 * this workqueue is processing similar "completion" events.
	 */
	key = k_spin_lock(&tx_destroy_queue_lock);
	sys_slist_append(&tx_destroy_queue, &buf->node);
	k_spin_unlock(&tx_destroy_queue_lock, key);

	err = k_work_submit(&att_tx_destroy_work);
	if (err < 0) {
		LOG_ERR("Failed to submit att_tx_destroy_work: %d", err);
		k_oops();
	}
	/* Continues in att_tx_destroy_work_handler() */
}

NET_BUF_POOL_DEFINE(att_pool, CONFIG_BT_ATT_TX_COUNT,
		    BT_L2CAP_SDU_BUF_SIZE(BT_ATT_BUF_SIZE),
		    CONFIG_BT_CONN_TX_USER_DATA_SIZE, att_tx_destroy);

/* Declared before the pool, because the callback uses the pool to find the meta
 * data of a buffer
 */
static void att_rsp_destroy(struct net_buf *buf);

/* ATT_RSP_SLOT_BUF_COUNT response buffers per connection, so that the server
 * can respond to a request also when the application's threads have taken all
 * buffers of att_pool. Each slot uses at most that many of these buffers at a
 * time, so a slot that uses fewer can always get one.
 */
NET_BUF_POOL_FIXED_DEFINE(att_rsp_pool, ATT_RSP_BUF_COUNT,
			  BT_L2CAP_SDU_BUF_SIZE(BT_ATT_BUF_SIZE), CONFIG_BT_CONN_TX_USER_DATA_SIZE,
			  att_rsp_destroy);

static struct att_rsp_slot att_rsp_slots[CONFIG_BT_MAX_CONN];

/* Slot that uses each buffer of att_rsp_pool, indexed by net_buf_id() */
static struct att_rsp_slot *att_rsp_buf_slots[ATT_RSP_BUF_COUNT];

/* Buffers of att_rsp_pool that hold a response on the unenhanced bearer, indexed
 * by net_buf_id()
 */
static ATOMIC_DEFINE(att_rsp_buf_is_uatt, ATT_RSP_BUF_COUNT);

static struct bt_att_tx_meta_data *att_get_tx_meta_data(const struct net_buf *buf)
{
	const struct net_buf_pool *pool = net_buf_pool_get(buf->pool_id);

	/* Metadata lifetime is implicitly tied to the buffer lifetime.
	 * Treat it as part of the buffer itself.
	 */
	if (pool == &att_rsp_pool) {
		return &tx_meta_data_storage[CONFIG_BT_ATT_TX_COUNT + net_buf_id(buf)];
	}

	__ASSERT_NO_MSG(pool == &att_pool);

	return &tx_meta_data_storage[net_buf_id(buf)];
}

/* Destroy callback of att_rsp_pool. It runs in the context that drops the last
 * reference to the buffer, which can be the ISR of the HCI driver. It frees the
 * buffer at once, not later on the system workqueue as att_tx_destroy() does for
 * att_pool, so that the connection can use its buffer again immediately. It
 * uses only the slot, which is static, because the connection and the bearer
 * may have been freed already.
 */
static void att_rsp_destroy(struct net_buf *buf)
{
	const int id = net_buf_id(buf);
	struct att_rsp_slot *slot = att_rsp_buf_slots[id];
	struct bt_att_tx_meta_data *meta = att_get_tx_meta_data(buf);
	/* chan_send() sets the opcode. It is 0 for a buffer that was freed
	 * without having been sent, like that of a request that gets no
	 * response.
	 */
	const bool is_sent = meta->opcode != 0;
	const bool is_uatt_rsp = atomic_test_bit(att_rsp_buf_is_uatt, id);
	__maybe_unused int err;

	(void)memset(meta, 0, sizeof(*meta));

	/* Return the buffer to the pool before the slot counts it as free, so
	 * that the buffer is in the pool when the slot allocates again
	 */
	net_buf_destroy(buf);
	(void)atomic_dec(&slot->bufs_away);

	if (is_uatt_rsp && is_sent) {
		atomic_set_bit(slot->flags, ATT_RSP_SLOT_UATT_SENT);
		err = bt_work_submit(&slot->work);
		__ASSERT(err >= 0, "Response buffer work not submitted (err %d)", err);
	}
}

static int bt_att_chan_send(struct bt_att_chan *chan, struct net_buf *buf);

static void att_chan_mtu_updated(struct bt_att_chan *updated_chan);
static void bt_att_disconnected(struct bt_l2cap_chan *chan);
static const struct bt_l2cap_chan_ops att_chan_ops;

static struct net_buf *att_create_rsp_pdu(struct bt_att_chan *chan, uint8_t op);
static void att_rsp_pdu_put_back(struct bt_att_chan *chan, struct net_buf **rsp);

static void att_disconnect(struct bt_att_chan *chan)
{
	int err;

	/* In rare circumstances we are "forced" to disconnect the ATT bearer and the ACL.
	 * Examples of when this is right course of action is when there is an ATT timeout, we
	 * receive an unexpected response from the server, or the response from the server is
	 * invalid
	 */

	LOG_DBG("ATT disconnecting device %s", bt_conn_dst_str(chan->att->conn));

	bt_att_disconnected(att_chan_get_l2cap(chan));

	err = att_chan_disconnect_bearer(chan);
	if (err) {
		LOG_ERR("Disconnecting failed (err %d)", err);
	}
}

/* In case of success the ownership of the buffer is transferred to the stack
 * which takes care of releasing it when it completes transmitting to the
 * controller.
 *
 * In case bt_l2cap_send_cb fails the buffer state and ownership are retained
 * so the buffer can be safely pushed back to the queue to be processed later.
 */
static int chan_send(struct bt_att_chan *chan, struct net_buf *buf)
{
	struct bt_att_hdr *hdr;
	struct net_buf_simple_state state;
	int err;
	struct bt_att_tx_meta_data *data = att_get_tx_meta_data(buf);
	struct bt_att_chan *prev_chan = data->att_chan;

	hdr = (void *)buf->data;

	LOG_DBG("code 0x%02x", hdr->code);

	if (!atomic_test_bit(chan->flags, ATT_CONNECTED)) {
		LOG_ERR("ATT channel not connected");
		return -EINVAL;
	}

	if (hdr->code == BT_ATT_OP_MTU_REQ &&
	    (att_chan_is_br(chan) ||
	     (IS_ENABLED(CONFIG_BT_EATT) && att_chan_get_tx_cid(chan) != BT_L2CAP_CID_ATT))) {
		/* The Exchange MTU sub-procedure shall only be supported on
		 * the LE Fixed Channel Unenhanced ATT bearer
		 */
		return -ENOTSUP;
	}

	__ASSERT_NO_MSG(buf->len >= sizeof(struct bt_att_hdr));
	data->opcode = buf->data[0];
	data->err = 0;

	if (IS_ENABLED(CONFIG_BT_EATT) && bt_att_is_enhanced(chan)) {
		/* Check if sent is pending already, if it does it cannot be
		 * modified so the operation will need to be queued.
		 */
		if (atomic_test_bit(chan->flags, ATT_PENDING_SENT)) {
			return -EAGAIN;
		}

		/* Check if the channel is ready to send in case of a request */
		if (att_op_get_type(hdr->code) == ATT_REQUEST &&
		    !atomic_test_bit(att_chan_get_l2cap(chan)->status, BT_L2CAP_STATUS_OUT)) {
			return -EAGAIN;
		}

		atomic_set_bit(chan->flags, ATT_PENDING_SENT);
		data->att_chan = chan;

		/* bt_l2cap_chan_send does actually return the number of bytes
		 * that could be sent immediately.
		 */
		err = bt_l2cap_chan_send(att_chan_get_l2cap(chan), buf);
		if (err < 0) {
			data->att_chan = prev_chan;
			atomic_clear_bit(chan->flags, ATT_PENDING_SENT);
			data->err = err;

			return err;
		} else {
			/* On success, the almighty scheduler might already have
			 * run the destroy cb on the buffer. In that case, buf
			 * and its metadata are dangling pointers.
			 */
			buf = NULL;
			data = NULL;
		}

		return 0;
	}

	net_buf_simple_save(&buf->b, &state);

	data->att_chan = chan;

	err = att_chan_send_uatt(chan, buf);
	if (err) {
		if (err == -ENOBUFS) {
			LOG_ERR("Ran out of TX buffers or contexts.");
		}
		/* In case of an error has occurred restore the buffer state */
		net_buf_simple_restore(&buf->b, &state);
		data->att_chan = prev_chan;
		data->err = err;
	}

	return err;
}

static bool att_chan_matches_chan_opt(struct bt_att_chan *chan, enum bt_att_chan_opt chan_opt)
{
	__ASSERT_NO_MSG(chan_opt <= BT_ATT_CHAN_OPT_ENHANCED_ONLY);

	if (chan_opt == BT_ATT_CHAN_OPT_NONE) {
		return true;
	}

	if (bt_att_is_enhanced(chan)) {
		return (chan_opt & BT_ATT_CHAN_OPT_ENHANCED_ONLY);
	} else {
		return (chan_opt & BT_ATT_CHAN_OPT_UNENHANCED_ONLY);
	}
}

/* L2CAP refuses an SDU that exceeds the peer's MTU of an EATT bearer, so such
 * a PDU is left for a bearer it fits instead of blocking this one.
 */
static bool att_chan_can_carry(struct bt_att_chan *chan, struct net_buf *buf)
{
	return !bt_att_is_enhanced(chan) || buf->len <= att_chan_get_tx_mtu(chan);
}

/* Core 7.0 | Vol 3, Part F 3.4.2.2, item 5:
 * Once the MTU Exchange Request has been sent, the initiating device shall not
 * send an Attribute Protocol Indication or Notification until after the MTU
 * Exchange Response has been received.
 *
 * A notification stays queued until then, and the PDUs behind it pass it.
 */
static bool att_chan_holds(struct bt_att_chan *chan, struct net_buf *buf)
{
	return atomic_test_bit(chan->flags, ATT_MTU_REQ_SENT) &&
	       !atomic_test_bit(chan->flags, ATT_MTU_EXCHANGE_DONE) &&
	       att_op_get_type(buf->data[0]) == ATT_NOTIFICATION;
}

static struct net_buf *get_first_buf_matching_chan(struct k_fifo *fifo, struct bt_att_chan *chan)
{
	if (IS_ENABLED(CONFIG_BT_EATT) || atomic_test_bit(chan->flags, ATT_MTU_REQ_SENT)) {
		struct k_fifo skipped;
		struct net_buf *buf;
		struct net_buf *ret = NULL;
		struct bt_att_tx_meta_data *meta;

		k_fifo_init(&skipped);

		while ((buf = k_fifo_get(fifo, K_NO_WAIT))) {
			meta = att_get_tx_meta_data(buf);
			if (ret == NULL && !att_chan_holds(chan, buf) &&
			    att_chan_matches_chan_opt(chan, meta->chan_opt) &&
			    att_chan_can_carry(chan, buf)) {
				ret = buf;
			} else {
				k_fifo_put(&skipped, buf);
			}
		}

		__ASSERT_NO_MSG(k_fifo_is_empty(fifo));

		while ((buf = k_fifo_get(&skipped, K_NO_WAIT))) {
			k_fifo_put(fifo, buf);
		}

		__ASSERT_NO_MSG(k_fifo_is_empty(&skipped));

		return ret;
	} else {
		return k_fifo_get(fifo, K_NO_WAIT);
	}
}

static struct bt_att_req *get_first_req_matching_chan(sys_slist_t *reqs, struct bt_att_chan *chan)
{
	if (IS_ENABLED(CONFIG_BT_EATT)) {
		sys_snode_t *curr, *prev = NULL;
		struct bt_att_tx_meta_data *meta = NULL;

		SYS_SLIST_FOR_EACH_NODE(reqs, curr) {
			struct net_buf *buf = ATT_REQ(curr)->buf;

			/* bt_att_chan_req_send() refuses a request that exceeds
			 * the ATT_MTU of the bearer, so such a request is left
			 * for a bearer it fits instead of blocking this one.
			 */
			meta = att_get_tx_meta_data(buf);
			if (att_chan_matches_chan_opt(chan, meta->chan_opt) &&
			    net_buf_frags_len(buf) <= bt_att_mtu(chan)) {
				break;
			}

			prev = curr;
		}

		if (curr) {
			sys_slist_remove(reqs, prev, curr);

			return ATT_REQ(curr);
		}

		return NULL;
	}

	sys_snode_t *node = sys_slist_get(reqs);

	if (node) {
		return ATT_REQ(node);
	} else {
		return NULL;
	}
}

static int process_queue(struct bt_att_chan *chan, struct k_fifo *queue)
{
	struct net_buf *buf;
	int err;

	buf = get_first_buf_matching_chan(queue, chan);
	if (buf) {
		err = bt_att_chan_send(chan, buf);
		if (err) {
			/* Push it back if it could not be send */
			k_queue_prepend(&queue->_queue, net_buf_take(&buf));
			return err;
		}

		return 0;
	}

	return -ENOENT;
}

/* Send requests without taking tx_sem */
static int bt_att_chan_req_send(struct bt_att_chan *chan, struct bt_att_req *req)
{
	struct net_buf *buf;
	uint8_t op;
	int err;

	if (bt_att_mtu(chan) < net_buf_frags_len(req->buf)) {
		return -EMSGSIZE;
	}

	LOG_DBG("chan %p req %p len %zu", chan, req, net_buf_frags_len(req->buf));

	chan->req = req;

	/* Release since bt_l2cap_send_cb takes ownership of the buffer */
	buf = net_buf_take(&req->buf);
	op = buf->data[0];

	/* This lock makes sure the value of `bt_att_mtu(chan)` does not
	 * change; the scheduler lock keeps the RX-path request handling,
	 * which does not take the host lock, from preempting a preemptible
	 * caller.
	 */
	bt_dev_lock();
	k_sched_lock();
	if (op == BT_ATT_OP_MTU_REQ) {
		atomic_set_bit(chan->flags, ATT_MTU_REQ_SENT);
	}

	err = bt_att_chan_send(chan, buf);
	if (err) {
		/* We still have the ownership of the buffer */
		req->buf = buf;
		chan->req = NULL;
		atomic_clear_bit(chan->flags, ATT_MTU_REQ_SENT);
	} else {
		bt_gatt_req_set_mtu(req, bt_att_mtu(chan));
	}
	k_sched_unlock();
	bt_dev_unlock();

	return err;
}

static void bt_att_sent(struct bt_l2cap_chan *ch)
{
	struct bt_att_chan *chan = ATT_CHAN(ch);
	struct bt_att *att;
	int err;

	LOG_DBG("chan %p", chan);

	/* Under the locks of bt_att_send(). Waiting for them can outlast the
	 * bearer: disconnection clears its connection before freeing it, and
	 * detaching clears chan->att.
	 */
	bt_dev_lock();
	k_sched_lock();

	if (ch->conn == NULL || chan->att == NULL) {
		LOG_DBG("Ignore sent on detached ATT chan");
		goto unlock;
	}

	att = chan->att;

	atomic_clear_bit(chan->flags, ATT_PENDING_SENT);

	/* Process pending requests first since they require a response they
	 * can only be processed one at time while if other queues were
	 * processed before they may always contain a buffer starving the
	 * request queue.
	 */
	if (!chan->req) {
		struct bt_att_req *req = get_first_req_matching_chan(&att->reqs, chan);

		if (req != NULL) {
			err = bt_att_chan_req_send(chan, req);
			if (err == 0) {
				goto unlock;
			}

			/* Prepend back to the list as it could not be sent */
			sys_slist_prepend(&att->reqs, &req->node);
		}
	}

	/* Process channel queue */
	err = process_queue(chan, &chan->tx_queue);
	if (!err) {
		goto unlock;
	}

	/* Process global queue */
	(void)process_queue(chan, &att->tx_queue);

unlock:
	k_sched_unlock();
	bt_dev_unlock();
}

static void chan_rebegin_att_timeout(struct bt_att_tx_meta_data *user_data)
{
	struct bt_att_tx_meta_data *data = user_data;
	struct bt_att_chan *chan = data->att_chan;

	LOG_DBG("chan %p chan->req %p", chan, chan->req);

	if (!atomic_test_bit(chan->flags, ATT_CONNECTED)) {
		LOG_ERR("ATT channel not connected");
		return;
	}

	/* Start timeout work. Only if we are sure that the request is really
	 * in-flight.
	 */
	if (chan->req) {
		bt_work_reschedule(&chan->timeout_work, BT_ATT_TIMEOUT);
	}
}

static void chan_req_notif_sent(struct bt_att_tx_meta_data *user_data)
{
	struct bt_att_tx_meta_data *data = user_data;
	struct bt_att_chan *chan = data->att_chan;
	struct bt_conn *conn = chan->att->conn;
	bt_gatt_complete_func_t func = data->func;
	uint16_t attr_count = data->attr_count;
	void *ud = data->user_data;

	LOG_DBG("chan %p CID 0x%04X", chan, att_chan_get_tx_cid(chan));

	if (!atomic_test_bit(chan->flags, ATT_CONNECTED)) {
		LOG_ERR("ATT channel not connected");
		return;
	}

	if (func) {
		for (uint16_t i = 0; i < attr_count; i++) {
			func(conn, ud);
		}
	}
}

static void att_on_sent_cb(struct bt_att_tx_meta_data *meta)
{
	const att_type_t op_type = att_op_get_type(meta->opcode);

	LOG_DBG("opcode 0x%x", meta->opcode);

	if (!meta->att_chan ||
	    !meta->att_chan->att ||
	    !meta->att_chan->att->conn) {
		LOG_DBG("Bearer not connected, dropping ATT cb");
		return;
	}

	if (meta->err) {
		LOG_ERR("Got err %d, not calling ATT cb", meta->err);
		return;
	}

	if (!bt_att_is_enhanced(meta->att_chan)) {
		struct bt_att_chan *att_chan = meta->att_chan;
		struct bt_conn *conn = att_chan->att->conn;
		struct bt_l2cap_chan *l2cap_chan = att_chan_get_l2cap(att_chan);

		ARG_UNUSED(conn);
		LOG_DBG("UATT bearer, calling bt_att_sent: conn %p chan %p", conn, l2cap_chan);

		/* For EATT, `bt_att_sent` is assigned to the `.sent` L2 callback.
		 * L2CAP will then call it once the SDU has finished sending.
		 *
		 * For UATT, this won't happen, as static LE l2cap channels don't have
		 * SDUs. Call it manually instead.
		 */
		bt_att_sent(l2cap_chan);

		/* The bearer may have gone while bt_att_sent() waited */
		if (l2cap_chan->conn == NULL || att_chan->att == NULL) {
			LOG_DBG("Bearer detached, dropping ATT cb");
			return;
		}
	}

	switch (op_type) {
	case ATT_RESPONSE:
		return;
	case ATT_CONFIRMATION:
		return;
	case ATT_REQUEST:
	case ATT_INDICATION:
		chan_rebegin_att_timeout(meta);
		return;
	case ATT_COMMAND:
	case ATT_NOTIFICATION:
		chan_req_notif_sent(meta);
		return;
	default:
		__ASSERT(false, "Unknown op type 0x%02X", op_type);
		return;
	}
}

/* Allocate the buffer of a PDU. This does not use the bearer, so the
 * allocation can wait without keeping the bearer from being freed.
 */
static struct net_buf *att_pdu_alloc(uint8_t op)
{
	k_tid_t current_thread = k_current_get();
	struct net_buf *buf;
	k_timeout_t timeout;

	if (current_thread == k_work_queue_thread_get(&k_sys_work_q)) {
		/* No blocking in the sysqueue. */
		timeout = K_NO_WAIT;
	} else if (bt_is_work_thread()) {
		/* The RX thread handles the ATT responses, blocking it
		 * would cause a deadlock.
		 */
		timeout = K_NO_WAIT;
	} else {
		timeout = K_FOREVER;
	}

	/* This will reserve headspace for lower layers */
	buf = bt_l2cap_create_pdu_timeout(&att_pool, 0, timeout);
	if (!buf) {
		LOG_DBG("Unable to allocate buffer for op 0x%02x", op);
		return NULL;
	}

	return buf;
}

/* Bind a buffer from att_pdu_alloc() to the bearer and add the ATT header */
static void att_pdu_init(struct bt_att_chan *chan, struct net_buf *buf, uint8_t op)
{
	struct bt_att_hdr *hdr;
	struct bt_att_tx_meta_data *data;

	/* If we got a buf from `att_pool`, then the metadata slot at its index
	 * is officially ours to use.
	 */
	data = att_get_tx_meta_data(buf);

	if (IS_ENABLED(CONFIG_BT_EATT)) {
		net_buf_reserve(buf, BT_L2CAP_SDU_BUF_SIZE(0));
	}

	data->att_chan = chan;

	hdr = net_buf_add(buf, sizeof(*hdr));
	hdr->code = op;
}

static struct net_buf *bt_att_chan_create_pdu(struct bt_att_chan *chan, uint8_t op, size_t len)
{
	struct net_buf *buf;

	if (len + sizeof(op) > bt_att_mtu(chan)) {
		LOG_WRN("ATT MTU exceeded, max %u, wanted %zu", bt_att_mtu(chan), len + sizeof(op));
		return NULL;
	}

	buf = att_pdu_alloc(op);
	if (buf == NULL) {
		return NULL;
	}

	att_pdu_init(chan, buf, op);

	return buf;
}

static int bt_att_chan_send(struct bt_att_chan *chan, struct net_buf *buf)
{
	LOG_DBG("chan %p flags %lu code 0x%02x", chan, atomic_get(chan->flags),
		((struct bt_att_hdr *)buf->data)->code);

	if (IS_ENABLED(CONFIG_BT_EATT) &&
	    !att_chan_matches_chan_opt(chan, att_get_tx_meta_data(buf)->chan_opt)) {
		return -EINVAL;
	}

	return chan_send(chan, buf);
}

static void att_send_process(struct bt_att *att)
{
	struct bt_att_chan *chan, *tmp, *prev = NULL;
	int err = 0;

	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&att->chans, chan, tmp, node) {
		if (err == -ENOENT && prev &&
		    (bt_att_is_enhanced(chan) == bt_att_is_enhanced(prev)) &&
		    (att_chan_get_tx_mtu(chan) <= att_chan_get_tx_mtu(prev))) {
			/* If there was nothing to send for the previous channel and the current
			 * channel has the same "enhancedness" and no larger MTU, there will be
			 * nothing to send for this channel either.
			 */
			continue;
		}

		err = process_queue(chan, &att->tx_queue);
		if (!err) {
			/* Success */
			return;
		}

		prev = chan;
	}
}

static void bt_att_chan_send_rsp(struct bt_att_chan *chan, struct net_buf *buf)
{
	int err;

	err = chan_send(chan, buf);
	if (err != 0 && !atomic_test_bit(chan->flags, ATT_CONNECTED)) {
		/* Nothing sends the PDUs queued on a detached bearer */
		net_buf_unref(buf);
	} else if (err != 0) {
		/* Responses need to be sent back using the same channel */
		k_fifo_put(&chan->tx_queue, net_buf_take(&buf));
	}
}

/* Initialize a response or confirmation PDU in the buffer allocated for it */
static void att_rsp_pdu_init(struct bt_att_chan *chan, struct net_buf *buf, uint8_t op)
{
	size_t headroom = BT_L2CAP_BUF_SIZE(0);
	struct bt_att_hdr *hdr;

	if (bt_att_is_enhanced(chan)) {
		headroom += BT_L2CAP_SDU_HDR_SIZE;
	}

	net_buf_reserve(buf, headroom);

	att_get_tx_meta_data(buf)->att_chan = chan;

	hdr = net_buf_add(buf, sizeof(*hdr));
	hdr->code = op;
}

/* Returns true for a PDU that the server must respond to: a request, or a PDU
 * with an unknown opcode, which the server rejects with an Error Response
 */
static bool att_op_needs_rsp(uint8_t op)
{
	const att_type_t type = att_op_get_type(op);

	return type == ATT_REQUEST || type == ATT_UNKNOWN;
}

static void send_err_rsp(struct bt_att_chan *chan, uint8_t req, uint16_t handle,
			 uint8_t err)
{
	struct bt_att_error_rsp *rsp;
	struct net_buf *buf;

	/* Ignore opcode 0x00 */
	if (!req) {
		return;
	}

	/* A response buffer is allocated only for a request. Another PDU gets
	 * an Error Response only if att_pool has a free buffer: for example, a
	 * response or a notification while the GATT client is disabled.
	 */
	if (att_op_needs_rsp(req)) {
		buf = att_create_rsp_pdu(chan, BT_ATT_OP_ERROR_RSP);
	} else {
		buf = bt_att_chan_create_pdu(chan, BT_ATT_OP_ERROR_RSP, sizeof(*rsp));
	}

	if (!buf) {
		LOG_ERR("Unable to create err rsp PDU");
		return;
	}

	rsp = net_buf_add(buf, sizeof(*rsp));
	rsp->request = req;
	rsp->handle = sys_cpu_to_le16(handle);
	rsp->error = err;

	bt_att_chan_send_rsp(chan, buf);
}

#if defined(CONFIG_BT_GATT_DEFERRED_RSP)
#if defined(ATT_READ_MULT_SUPPORT)
/* Read Multiple handles left to read while the request is deferred. They are never sent. */
NET_BUF_POOL_FIXED_DEFINE(att_defer_req_pool, ATT_DEFER_MAX, BT_ATT_BUF_SIZE, 0, NULL);
#endif /* ATT_READ_MULT_SUPPORT */

/* Turns an assembled response into an Error Response in place. */
static void att_err_into(struct net_buf *buf, uint8_t req, uint16_t handle, uint8_t err)
{
	struct bt_att_error_rsp *rsp;

	net_buf_drop(&buf->frags);

	/* Keep the opcode byte, drop whatever value was collected */
	buf->len = sizeof(struct bt_att_hdr);
	((struct bt_att_hdr *)buf->data)->code = BT_ATT_OP_ERROR_RSP;

	rsp = net_buf_add(buf, sizeof(*rsp));
	rsp->request = req;
	rsp->handle = sys_cpu_to_le16(handle);
	rsp->error = err;
}

static struct bt_att_chan *att_defer_find(struct bt_att *att, uint32_t id)
{
	struct bt_att_chan *chan;

	SYS_SLIST_FOR_EACH_CONTAINER(&att->chans, chan, node) {
		if (chan->defer.id == id) {
			return chan;
		}
	}

	return NULL;
}

static uint8_t att_defer_rsp_op(uint8_t op)
{
	switch (op) {
	case BT_ATT_OP_READ_REQ:
		return BT_ATT_OP_READ_RSP;
	case BT_ATT_OP_READ_BLOB_REQ:
		return BT_ATT_OP_READ_BLOB_RSP;
	case BT_ATT_OP_READ_TYPE_REQ:
		return BT_ATT_OP_READ_TYPE_RSP;
	case BT_ATT_OP_READ_MULT_REQ:
		return BT_ATT_OP_READ_MULT_RSP;
	case BT_ATT_OP_READ_MULT_VL_REQ:
		return BT_ATT_OP_READ_MULT_VL_RSP;
	case BT_ATT_OP_WRITE_REQ:
		return BT_ATT_OP_WRITE_RSP;
	case BT_ATT_OP_PREPARE_WRITE_REQ:
		return BT_ATT_OP_PREPARE_WRITE_RSP;
	case BT_ATT_OP_EXEC_WRITE_REQ:
		return BT_ATT_OP_EXEC_WRITE_RSP;
	default:
		return 0U;
	}
}

#if defined(ATT_READ_MULT_SUPPORT)
static bool att_defer_op_is_mult(uint8_t op)
{
	return (op == BT_ATT_OP_READ_MULT_REQ) || (op == BT_ATT_OP_READ_MULT_VL_REQ);
}
#endif /* ATT_READ_MULT_SUPPORT */

static uint16_t att_defer_max_len(struct bt_att_chan *chan, uint8_t op)
{
	if (op == BT_ATT_OP_READ_TYPE_REQ) {
		/* A single Attribute Data: opcode, list length, handle and
		 * value, where the list length also caps the value at 253.
		 * Core v7.0 Vol 3 Part F 3.4.4.2.
		 */
		return (uint16_t)MIN(bt_att_mtu(chan) - sizeof(struct bt_att_hdr) -
					     sizeof(struct bt_att_read_type_rsp) -
					     sizeof(struct bt_att_data),
				     UINT8_MAX - sizeof(struct bt_att_data));
	}

	/* Read and Read Blob Responses carry the value after the opcode */
	return (uint16_t)(bt_att_mtu(chan) - sizeof(struct bt_att_hdr));
}

static int att_defer_fill(struct bt_att_chan *chan, struct net_buf *buf, uint8_t rsp_op,
			  uint8_t att_err, const void *data, uint16_t len)
{
	switch (rsp_op) {
	case BT_ATT_OP_ERROR_RSP: {
		att_err_into(buf, chan->defer.op, chan->defer.handle, att_err);

		return 0;
	}
	case BT_ATT_OP_READ_RSP:
	case BT_ATT_OP_READ_BLOB_RSP:
		len = MIN(len, att_defer_max_len(chan, chan->defer.op));
		if (len > 0U) {
			(void)net_buf_add_mem(buf, data, len);
		}

		return 0;
	case BT_ATT_OP_READ_TYPE_RSP: {
		struct bt_att_read_type_rsp *rsp;
		struct bt_att_data *item;

		len = MIN(len, att_defer_max_len(chan, chan->defer.op));
		rsp = net_buf_add(buf, sizeof(*rsp));
		rsp->len = (uint8_t)(len + sizeof(*item));
		item = net_buf_add(buf, sizeof(*item));
		item->handle = sys_cpu_to_le16(chan->defer.handle);
		if (len > 0U) {
			(void)net_buf_add_mem(buf, data, len);
		}

		return 0;
	}
	case BT_ATT_OP_WRITE_RSP:
	case BT_ATT_OP_EXEC_WRITE_RSP:
		return 0;
#if CONFIG_BT_ATT_PREPARE_COUNT > 0
	case BT_ATT_OP_PREPARE_WRITE_RSP: {
		struct bt_att_prepare_write_rsp *rsp;
		struct net_buf *entry = chan->defer.prep;

		if (entry == NULL) {
			return -EINVAL;
		}

		rsp = net_buf_add(buf, sizeof(*rsp));
		rsp->handle = sys_cpu_to_le16(chan->defer.handle);
		rsp->offset = sys_cpu_to_le16(chan->defer.offset);
		(void)net_buf_add_mem(buf, entry->data, entry->len);

		return 0;
	}
#endif /* CONFIG_BT_ATT_PREPARE_COUNT > 0 */
	default:
		return -EINVAL;
	}
}

/* Stops serving a deferred request and frees what it holds besides the
 * response. Runs under the host lock.
 */
static void att_defer_end(struct bt_att_chan *chan)
{
	chan->defer.rsp = NULL;
	chan->defer.failed = false;
	chan->defer.responded = false;
	chan->defer.id = BT_GATT_DEFERRED_REQ_ID_NONE;

#if CONFIG_BT_ATT_PREPARE_COUNT > 0
	net_buf_drop(&chan->defer.prep);

	net_buf_slist_purge(&chan->defer.exec);
#endif /* CONFIG_BT_ATT_PREPARE_COUNT > 0 */

#if defined(ATT_READ_MULT_SUPPORT)
	net_buf_drop(&chan->defer.handles);
#endif /* ATT_READ_MULT_SUPPORT */

	chan->defer.serving = false;
}

/* Sends the response of a deferred request and stops serving it. */
static void att_defer_send(struct bt_att_chan *chan)
{
	struct net_buf *rsp;

	bt_dev_lock();
	rsp = chan->defer.rsp;
	att_defer_end(chan);
	bt_att_chan_send_rsp(chan, rsp);
	bt_dev_unlock();
}

/* Drops the deferred request of a bearer that is not to respond any more. */
static void att_defer_drop(struct bt_att_chan *chan)
{
#if CONFIG_BT_ATT_PREPARE_COUNT > 0
	struct bt_conn *conn = att_chan_get_conn(chan);
	bool exec_failed;
#endif /* CONFIG_BT_ATT_PREPARE_COUNT > 0 */

	if (!bt_is_work_thread()) {
		struct k_work_sync sync;

		/* From bt_disable(): wait for a continuation running on the workqueue */
		(void)k_work_cancel_sync(&chan->defer.cont_work, &sync);
	}

	bt_dev_lock();
	(void)k_work_cancel(&chan->defer.cont_work);
	net_buf_drop(&chan->defer.rsp);

#if CONFIG_BT_ATT_PREPARE_COUNT > 0
	/* A lost connection is not reported, see bt_gatt_cb.execute_write_ended */
	exec_failed = chan->defer.serving && (chan->defer.op == BT_ATT_OP_EXEC_WRITE_REQ) &&
		      (conn->state == BT_CONN_CONNECTED);
#endif /* CONFIG_BT_ATT_PREPARE_COUNT > 0 */

	att_defer_end(chan);
	bt_dev_unlock();

#if CONFIG_BT_ATT_PREPARE_COUNT > 0
	if (exec_failed) {
		/* No response is sent, so there is no ATT error to pass */
		bt_gatt_execute_write_ended(conn, BT_GATT_EXECUTE_WRITE_FAILED, 0U);
	}
#endif /* CONFIG_BT_ATT_PREPARE_COUNT > 0 */
}
#endif /* CONFIG_BT_GATT_DEFERRED_RSP */

static uint8_t att_mtu_req(struct bt_att_chan *chan, struct net_buf *buf)
{
	struct bt_att_exchange_mtu_req *req;
	struct bt_att_exchange_mtu_rsp *rsp;
	struct net_buf *pdu;
	uint16_t mtu_client, mtu_server;

	/* Exchange MTU sub-procedure shall only be supported on the
	 * LE Fixed Channel Unenhanced ATT bearer. On BR/EDR the MTU is
	 * negotiated by L2CAP configuration (Core v6.2 Vol 3 Part G 4.3.1).
	 */
	if (bt_att_is_enhanced(chan) || att_chan_is_br(chan)) {
		return BT_ATT_ERR_NOT_SUPPORTED;
	}

	req = (void *)buf->data;

	mtu_client = sys_le16_to_cpu(req->mtu);

	LOG_DBG("Client MTU %u", mtu_client);

	/* Check if MTU is valid */
	if (mtu_client < BT_ATT_DEFAULT_LE_MTU) {
		return BT_ATT_ERR_INVALID_PDU;
	}

	pdu = att_create_rsp_pdu(chan, BT_ATT_OP_MTU_RSP);
	if (!pdu) {
		return BT_ATT_ERR_UNLIKELY;
	}

	mtu_server = BT_LOCAL_ATT_MTU_UATT;

	LOG_DBG("Server MTU %u", mtu_server);

	rsp = net_buf_add(pdu, sizeof(*rsp));
	rsp->mtu = sys_cpu_to_le16(mtu_server);

	bt_att_chan_send_rsp(chan, pdu);

	/* The ATT_EXCHANGE_MTU_REQ/RSP is just an alternative way of
	 * communicating the L2CAP MTU.
	 */
	att_chan_set_rx_mtu(chan, mtu_server);
	att_chan_set_tx_mtu(chan, mtu_client);

	LOG_DBG("Negotiated MTU %u", bt_att_mtu(chan));

#if defined(CONFIG_BT_GATT_CLIENT)
	/* Mark the MTU Exchange as complete.
	 * This will skip sending ATT Exchange MTU from our side.
	 *
	 * Core 5.3 | Vol 3, Part F 3.4.2.2:
	 * If MTU is exchanged in one direction, that is sufficient for both directions.
	 */
	/* A simultaneous local request may still be queued or awaiting its response. */
	if (!atomic_test_and_set_bit(chan->att->conn->flags, BT_CONN_ATT_MTU_EXCHANGED)) {
		atomic_set_bit(chan->flags, ATT_MTU_EXCHANGE_DONE);
	}
#endif /* CONFIG_BT_GATT_CLIENT */

	att_chan_mtu_updated(chan);

	return 0;
}

static void att_req_send_process(struct bt_att *att)
{
	struct bt_att_req *req = NULL;
	struct bt_att_chan *chan, *tmp, *prev = NULL;

	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&att->chans, chan, tmp, node) {
		/* If there is an ongoing transaction, do not use the channel */
		if (chan->req) {
			continue;
		}

		if (!req && prev && (bt_att_is_enhanced(chan) == bt_att_is_enhanced(prev)) &&
		    (bt_att_mtu(chan) <= bt_att_mtu(prev))) {
			/* If there was nothing to send for the previous channel and the current
			 * channel has the same "enhancedness" and no larger ATT_MTU, there will
			 * be nothing to send for this channel either.
			 */
			continue;
		}

		prev = chan;

		/* Pull next request from the list */
		req = get_first_req_matching_chan(&att->reqs, chan);
		if (!req) {
			continue;
		}

		if (bt_att_chan_req_send(chan, req) == 0) {
			return;
		}

		/* Prepend back to the list as it could not be sent */
		sys_slist_prepend(&att->reqs, &req->node);
	}
}

static void att_chan_req_complete(struct bt_att_chan *chan)
{
	struct bt_att_req *req = chan->req;
	bool mtu_req_sent = atomic_test_and_clear_bit(chan->flags, ATT_MTU_REQ_SENT);

	if (mtu_req_sent) {
		atomic_set_bit(chan->flags, ATT_MTU_EXCHANGE_DONE);
	}

	chan->req = NULL;
	if (req != &cancel) {
		bt_att_req_free(req);
	}

	/* Process pending requests */
	att_req_send_process(chan->att);

	if (mtu_req_sent) {
		/* Send the notifications held back during the MTU exchange.
		 * Start on this bearer, whose bt_att_sent() takes the rest:
		 * another bearer cannot carry those restricted to this one.
		 */
		bt_dev_lock();
		k_sched_lock();
		(void)process_queue(chan, &chan->att->tx_queue);
		k_sched_unlock();
		bt_dev_unlock();
	}
}

static uint8_t att_handle_rsp(struct bt_att_chan *chan, void *pdu, uint16_t len,
			      int err)
{
	bt_att_func_t func = NULL;
	void *params;

	LOG_DBG("chan %p err %d len %u: %s", chan, err, len, bt_hex(pdu, len));

	/* Cancel timeout if ongoing */
	k_work_cancel_delayable(&chan->timeout_work);

	if (!chan->req) {
		LOG_WRN("No pending ATT request");
		att_disconnect(chan);
		return 0; /* Returning a non-0 value would attempt to send an error response */
	}

	/* Check if request has been cancelled */
	if (chan->req == &cancel) {
		goto process;
	}

	/* Reset func so it can be reused by the callback */
	func = chan->req->func;
	chan->req->func = NULL;
	params = chan->req->user_data;

process:
	att_chan_req_complete(chan);

	if (func) {
		func(chan->att->conn, err, pdu, len, params);
	}

	return 0;
}

#if defined(CONFIG_BT_GATT_CLIENT)
static uint8_t att_mtu_rsp(struct bt_att_chan *chan, struct net_buf *buf)
{
	struct bt_att_exchange_mtu_rsp *rsp;
	uint16_t mtu;

	rsp = (void *)buf->data;

	/* Never requested on BR/EDR, where L2CAP configuration sets the
	 * ATT_MTU (Core v6.2 Vol 3 Part G 4.3.1).
	 */
	if (att_chan_is_br(chan)) {
		return att_handle_rsp(chan, NULL, 0, BT_ATT_ERR_INVALID_PDU);
	}

	mtu = sys_le16_to_cpu(rsp->mtu);

	LOG_DBG("Server MTU %u", mtu);

	/* Check if MTU is valid */
	if (mtu < BT_ATT_DEFAULT_LE_MTU) {
		return att_handle_rsp(chan, NULL, 0, BT_ATT_ERR_INVALID_PDU);
	}

	/* The following must equal the value we sent in the req. We assume this
	 * is a rsp to `gatt_exchange_mtu_encode`.
	 */
	att_chan_set_rx_mtu(chan, BT_LOCAL_ATT_MTU_UATT);
	/* The ATT_EXCHANGE_MTU_REQ/RSP is just an alternative way of
	 * communicating the L2CAP MTU.
	 */

	att_chan_set_tx_mtu(chan, mtu);

	LOG_DBG("Negotiated MTU %u", bt_att_mtu(chan));

	if (atomic_test_bit(chan->flags, ATT_MTU_REQ_SENT)) {
		atomic_set_bit(chan->flags, ATT_MTU_EXCHANGE_DONE);
	}
	att_chan_mtu_updated(chan);

	return att_handle_rsp(chan, rsp, buf->len, 0);
}
#endif /* CONFIG_BT_GATT_CLIENT */

static bool range_is_valid(uint16_t start, uint16_t end, uint16_t *err)
{
	/* Handle 0 is invalid */
	if (!start || !end) {
		if (err) {
			*err = 0U;
		}
		return false;
	}

	/* Check if range is valid */
	if (start > end) {
		if (err) {
			*err = start;
		}
		return false;
	}

	return true;
}

struct find_info_data {
	struct bt_att_chan *chan;
	struct net_buf *buf;
	struct bt_att_find_info_rsp *rsp;
	union {
		struct bt_att_info_16 *info16;
		struct bt_att_info_128 *info128;
	};
};

static uint8_t find_info_cb(const struct bt_gatt_attr *attr, uint16_t handle,
			    void *user_data)
{
	struct find_info_data *data = user_data;
	struct bt_att_chan *chan = data->chan;

	LOG_DBG("handle 0x%04x", handle);

	/* Initialize rsp at first entry */
	if (!data->rsp) {
		data->rsp = net_buf_add(data->buf, sizeof(*data->rsp));
		data->rsp->format = (attr->uuid->type == BT_UUID_TYPE_16) ?
				    BT_ATT_INFO_16 : BT_ATT_INFO_128;
	}

	switch (data->rsp->format) {
	case BT_ATT_INFO_16:
		if (attr->uuid->type != BT_UUID_TYPE_16) {
			return BT_GATT_ITER_STOP;
		}

		/* Fast forward to next item position */
		data->info16 = net_buf_add(data->buf, sizeof(*data->info16));
		data->info16->handle = sys_cpu_to_le16(handle);
		data->info16->uuid = sys_cpu_to_le16(BT_UUID_16(attr->uuid)->val);

		if (bt_att_mtu(chan) - data->buf->len >
		    sizeof(*data->info16)) {
			return BT_GATT_ITER_CONTINUE;
		}

		break;
	case BT_ATT_INFO_128:
		if (attr->uuid->type != BT_UUID_TYPE_128) {
			return BT_GATT_ITER_STOP;
		}

		/* Fast forward to next item position */
		data->info128 = net_buf_add(data->buf, sizeof(*data->info128));
		data->info128->handle = sys_cpu_to_le16(handle);
		memcpy(data->info128->uuid, BT_UUID_128(attr->uuid)->val,
		       sizeof(data->info128->uuid));

		if (bt_att_mtu(chan) - data->buf->len >
		    sizeof(*data->info128)) {
			return BT_GATT_ITER_CONTINUE;
		}
	}

	return BT_GATT_ITER_STOP;
}

static uint8_t att_find_info_rsp(struct bt_att_chan *chan, uint16_t start_handle,
			      uint16_t end_handle)
{
	struct find_info_data data;

	(void)memset(&data, 0, sizeof(data));

	data.buf = att_create_rsp_pdu(chan, BT_ATT_OP_FIND_INFO_RSP);
	if (!data.buf) {
		return BT_ATT_ERR_INSUFFICIENT_RESOURCES;
	}

	data.chan = chan;
	bt_gatt_foreach_attr(start_handle, end_handle, find_info_cb, &data);

	if (!data.rsp) {
		att_rsp_pdu_put_back(chan, &data.buf);
		/* Respond since handle is set */
		send_err_rsp(chan, BT_ATT_OP_FIND_INFO_REQ, start_handle,
			     BT_ATT_ERR_ATTRIBUTE_NOT_FOUND);
		return 0;
	}

	bt_att_chan_send_rsp(chan, data.buf);

	return 0;
}

static uint8_t att_find_info_req(struct bt_att_chan *chan, struct net_buf *buf)
{
	struct bt_att_find_info_req *req;
	uint16_t start_handle, end_handle, err_handle;

	req = (void *)buf->data;

	start_handle = sys_le16_to_cpu(req->start_handle);
	end_handle = sys_le16_to_cpu(req->end_handle);

	LOG_DBG("start_handle 0x%04x end_handle 0x%04x", start_handle, end_handle);

	if (!range_is_valid(start_handle, end_handle, &err_handle)) {
		send_err_rsp(chan, BT_ATT_OP_FIND_INFO_REQ, err_handle,
			     BT_ATT_ERR_INVALID_HANDLE);
		return 0;
	}

	return att_find_info_rsp(chan, start_handle, end_handle);
}

struct find_type_data {
	struct bt_att_chan *chan;
	struct net_buf *buf;
	struct bt_att_handle_group *group;
	const void *value;
	uint8_t value_len;
	uint8_t err;
};

static uint8_t find_type_cb(const struct bt_gatt_attr *attr, uint16_t handle,
			    void *user_data)
{
	struct find_type_data *data = user_data;
	struct bt_att_chan *chan = data->chan;
	struct bt_conn *conn = att_chan_get_conn(chan);
	int read;
	uint8_t uuid[16];
	struct net_buf *frag;
	size_t len;

	/* Skip secondary services */
	if (!bt_uuid_cmp(attr->uuid, BT_UUID_GATT_SECONDARY)) {
		goto skip;
	}

	/* Update group end_handle if not a primary service */
	if (bt_uuid_cmp(attr->uuid, BT_UUID_GATT_PRIMARY)) {
		if (data->group &&
		    handle > sys_le16_to_cpu(data->group->end_handle)) {
			data->group->end_handle = sys_cpu_to_le16(handle);
		}
		return BT_GATT_ITER_CONTINUE;
	}

	LOG_DBG("handle 0x%04x", handle);

	/* stop if there is no space left */
	if (bt_att_mtu(chan) - net_buf_frags_len(data->buf) <
	    sizeof(*data->group)) {
		return BT_GATT_ITER_STOP;
	}

	frag = net_buf_frag_last(data->buf);

	len = MIN(bt_att_mtu(chan) - net_buf_frags_len(data->buf),
		  net_buf_tailroom(frag));
	if (!len) {
		/* att_pool: every buffer of att_rsp_pool is the response buffer of a slot */
		frag = net_buf_alloc(&att_pool, K_NO_WAIT);
		/* If not buffer can be allocated immediately stop */
		if (!frag) {
			return BT_GATT_ITER_STOP;
		}

		net_buf_frag_add(data->buf, frag);
	}

	/* Read attribute value and store in the buffer */
	read = attr->read(conn, attr, uuid, sizeof(uuid), 0);
	if (read < 0) {
		/*
		 * Since we don't know if it is the service with requested UUID,
		 * we cannot respond with an error to this request.
		 */
		goto skip;
	}

	/* Check if data matches */
	if (read != data->value_len) {
		/* Use bt_uuid_cmp() to compare UUIDs of different form. */
		struct bt_uuid_128 ref_uuid;
		struct bt_uuid_128 recvd_uuid;

		if (!bt_uuid_create(&recvd_uuid.uuid, data->value, data->value_len)) {
			LOG_WRN("Unable to create UUID: size %u", data->value_len);
			goto skip;
		}
		if (!bt_uuid_create(&ref_uuid.uuid, uuid, read)) {
			LOG_WRN("Unable to create UUID: size %d", read);
			goto skip;
		}
		if (bt_uuid_cmp(&recvd_uuid.uuid, &ref_uuid.uuid)) {
			goto skip;
		}
	} else if (memcmp(data->value, uuid, read)) {
		goto skip;
	}

	/* If service has been found, error should be cleared */
	data->err = 0x00;

	/* Fast forward to next item position */
	data->group = net_buf_add(frag, sizeof(*data->group));
	data->group->start_handle = sys_cpu_to_le16(handle);
	data->group->end_handle = sys_cpu_to_le16(handle);

	/* continue to find the end_handle */
	return BT_GATT_ITER_CONTINUE;

skip:
	data->group = NULL;
	return BT_GATT_ITER_CONTINUE;
}

static uint8_t att_find_type_rsp(struct bt_att_chan *chan, uint16_t start_handle,
			      uint16_t end_handle, const void *value,
			      uint8_t value_len)
{
	struct find_type_data data;

	(void)memset(&data, 0, sizeof(data));

	data.buf = att_create_rsp_pdu(chan, BT_ATT_OP_FIND_TYPE_RSP);
	if (!data.buf) {
		return BT_ATT_ERR_INSUFFICIENT_RESOURCES;
	}

	data.chan = chan;
	data.group = NULL;
	data.value = value;
	data.value_len = value_len;

	/* Pre-set error in case no service will be found */
	data.err = BT_ATT_ERR_ATTRIBUTE_NOT_FOUND;

	bt_gatt_foreach_attr(start_handle, end_handle, find_type_cb, &data);

	/* If error has not been cleared, no service has been found */
	if (data.err) {
		att_rsp_pdu_put_back(chan, &data.buf);
		/* Respond since handle is set */
		send_err_rsp(chan, BT_ATT_OP_FIND_TYPE_REQ, start_handle,
			     data.err);
		return 0;
	}

	bt_att_chan_send_rsp(chan, data.buf);

	return 0;
}

static uint8_t att_find_type_req(struct bt_att_chan *chan, struct net_buf *buf)
{
	struct bt_att_find_type_req *req;
	uint16_t start_handle, end_handle, err_handle, type;
	uint8_t *value;

	req = net_buf_pull_mem(buf, sizeof(*req));

	start_handle = sys_le16_to_cpu(req->start_handle);
	end_handle = sys_le16_to_cpu(req->end_handle);
	type = sys_le16_to_cpu(req->type);
	value = buf->data;

	LOG_DBG("start_handle 0x%04x end_handle 0x%04x type %u", start_handle, end_handle, type);

	if (!range_is_valid(start_handle, end_handle, &err_handle)) {
		send_err_rsp(chan, BT_ATT_OP_FIND_TYPE_REQ, err_handle,
			     BT_ATT_ERR_INVALID_HANDLE);
		return 0;
	}

	/* The Attribute Protocol Find By Type Value Request shall be used with
	 * the Attribute Type parameter set to the UUID for "Primary Service"
	 * and the Attribute Value set to the 16-bit Bluetooth UUID or 128-bit
	 * UUID for the specific primary service.
	 */
	if (bt_uuid_cmp(BT_UUID_DECLARE_16(type), BT_UUID_GATT_PRIMARY)) {
		send_err_rsp(chan, BT_ATT_OP_FIND_TYPE_REQ, start_handle,
			     BT_ATT_ERR_ATTRIBUTE_NOT_FOUND);
		return 0;
	}

	return att_find_type_rsp(chan, start_handle, end_handle, value,
				 buf->len);
}

static uint8_t err_to_att(int err)
{
	LOG_DBG("%d", err);

	if (err < 0 && err >= -0xff) {
		return -err;
	}

	return BT_ATT_ERR_UNLIKELY;
}

#if defined(CONFIG_BT_GATT_DEFERRED_RSP)
/* Defers a request, or the next value of one that is deferred already. The
 * response of a new request is a non-NULL `rsp`, and otherwise it is created in
 * the buffer that the bearer secured for the request, see
 * att_chan_rsp_buf_secure(). The request holds that buffer until its response
 * is sent, so a request whose buffer is one of att_pool is not deferred.
 * Returns an ATT error, or 0.
 */
static uint8_t att_defer_begin(struct bt_att_chan *chan, uint8_t op, uint16_t handle,
			       uint16_t offset, struct net_buf *rsp, uint32_t *id)
{
	static uint32_t last_id;
	struct net_buf *buf = NULL;

	if (!chan->defer.serving) {
		buf = (rsp != NULL) ? rsp : att_create_rsp_pdu(chan, att_defer_rsp_op(op));
		if (buf == NULL) {
			return BT_ATT_ERR_INSUFFICIENT_RESOURCES;
		}

		/* The application decides how long the request holds the
		 * buffer, and the buffers of att_pool are what the other
		 * connections and the application's own threads send from
		 */
		if (net_buf_pool_get(buf->pool_id) != &att_rsp_pool) {
			if (rsp == NULL) {
				/* The Error Response is sent in it */
				att_rsp_pdu_put_back(chan, &buf);
			}

			return BT_ATT_ERR_INSUFFICIENT_RESOURCES;
		}
	}

	bt_dev_lock();

	/* Wrapping is fine: 2^32 - 1 newer ids are handed out before one is reused */
	last_id++;
	if (last_id == BT_GATT_DEFERRED_REQ_ID_NONE) {
		last_id = 1U;
	}

	if (!chan->defer.serving) {
		chan->defer.serving = true;
		chan->defer.rsp = buf;
	}

	chan->defer.id = last_id;
	chan->defer.op = op;
	chan->defer.handle = handle;
	chan->defer.offset = offset;
	chan->defer.failed = false;
	chan->defer.responded = false;

	*id = last_id;

	bt_dev_unlock();

	return 0U;
}

/* Settles a deferred request once its callback has returned: an error returned
 * without a response becomes the response. It continues on cont_work either way.
 */
static void att_defer_called(struct bt_att_chan *chan, int err)
{
	int ret;

	bt_dev_lock();

	if ((err != 0) && !chan->defer.responded) {
		att_err_into(chan->defer.rsp, chan->defer.op, chan->defer.handle, err_to_att(err));
		chan->defer.failed = true;
		chan->defer.responded = true;
		ret = bt_work_submit(&chan->defer.cont_work);
		if (ret < 0) {
			LOG_ERR("Could not submit cont_work (err %d)", ret);
		}
	}

	bt_dev_unlock();
}

static void att_read_deferred(struct bt_att_chan *chan, uint8_t op, uint16_t handle,
			      const struct bt_gatt_attr *attr, uint16_t offset)
{
	bt_gatt_deferred_attr_read_func_t read = bt_gatt_attr_deferred_read(attr);
	uint8_t att_err;
	uint32_t id;
	int err;

	att_err = att_defer_begin(chan, op, handle, offset, NULL, &id);
	if (att_err != 0U) {
		send_err_rsp(chan, op, handle, att_err);
		return;
	}

	err = read(att_chan_get_conn(chan), id, attr, offset, att_defer_max_len(chan, op));
	att_defer_called(chan, err);
}
#endif /* CONFIG_BT_GATT_DEFERRED_RSP */

struct read_type_data {
	struct bt_att_chan *chan;
	struct bt_uuid *uuid;
	struct net_buf *buf;
	struct bt_att_read_type_rsp *rsp;
	struct bt_att_data *item;
	uint8_t err;
	bool deferred;
};

typedef bool (*attr_read_cb)(struct net_buf *buf, ssize_t read,
			     void *user_data);

static bool attr_read_type_cb(struct net_buf *frag, ssize_t read,
			      void *user_data)
{
	struct read_type_data *data = user_data;

	if (!data->rsp->len) {
		/* Set len to be the first item found */
		data->rsp->len = read + sizeof(*data->item);
	} else if (data->rsp->len != read + sizeof(*data->item)) {
		/* All items should have the same size */
		frag->len -= sizeof(*data->item);
		data->item = NULL;
		return false;
	}

	return true;
}

static ssize_t att_chan_read(struct bt_att_chan *chan,
			     const struct bt_gatt_attr *attr,
			     struct net_buf *buf, uint16_t offset,
			     attr_read_cb cb, void *user_data)
{
	struct bt_conn *conn = att_chan_get_conn(chan);
	ssize_t read;
	struct net_buf *frag;
	size_t len, total = 0;

	if (bt_att_mtu(chan) <= net_buf_frags_len(buf)) {
		return 0;
	}

	frag = net_buf_frag_last(buf);

	/* Create necessary fragments if MTU is bigger than what a buffer can
	 * hold.
	 */
	do {
		len = MIN(bt_att_mtu(chan) - net_buf_frags_len(buf),
			  net_buf_tailroom(frag));
		if (!len) {
			/* att_pool: every buffer of att_rsp_pool is the response
			 * buffer of a slot
			 */
			frag = net_buf_alloc(&att_pool, K_NO_WAIT);
			/* If not buffer can be allocated immediately return */
			if (!frag) {
				return total;
			}

			net_buf_frag_add(buf, frag);

			len = MIN(bt_att_mtu(chan) - net_buf_frags_len(buf),
				  net_buf_tailroom(frag));
		}

		read = attr->read(conn, attr, frag->data + frag->len, len,
				  offset);
		if (read < 0) {
			if (total) {
				return total;
			}

			return read;
		}

		if (cb && !cb(frag, read, user_data)) {
			break;
		}

		net_buf_add(frag, read);
		total += read;
		offset += read;
	} while (bt_att_mtu(chan) > net_buf_frags_len(buf) && read == len);

	return total;
}

static uint8_t read_type_cb(const struct bt_gatt_attr *attr, uint16_t handle,
			    void *user_data)
{
	struct read_type_data *data = user_data;
	struct bt_att_chan *chan = data->chan;
	struct bt_conn *conn = att_chan_get_conn(chan);
	ssize_t read;

	/* Skip if doesn't match */
	if (bt_uuid_cmp(attr->uuid, data->uuid)) {
		return BT_GATT_ITER_CONTINUE;
	}

	LOG_DBG("handle 0x%04x", handle);

	/*
	 * If an attribute in the set of requested attributes would cause an
	 * Error Response then this attribute cannot be included in a
	 * Read By Type Response and the attributes before this attribute
	 * shall be returned
	 *
	 * If the first attribute in the set of requested attributes would
	 * cause an Error Response then no other attributes in the requested
	 * attributes can be considered.
	 */
	data->err = bt_gatt_check_perm(conn, attr, BT_GATT_PERM_READ_MASK);
	if (data->err) {
		if (data->rsp->len) {
			data->err = 0x00;
		}
		return BT_GATT_ITER_STOP;
	}

	/* Check the attribute authorization logic */
	if (!bt_gatt_attr_read_authorize(conn, attr)) {
		data->err = BT_ATT_ERR_AUTHORIZATION;
		return BT_GATT_ITER_STOP;
	}

	/*
	 * If any attribute is founded in handle range it means that error
	 * should be changed from pre-set: attr not found error to no error.
	 */
	data->err = 0x00;

	if (bt_gatt_attr_deferred_read(attr) != NULL) {
		if (data->rsp->len == 0U) {
			/* The whole response is deferred */
			data->deferred = true;
#if defined(CONFIG_BT_GATT_DEFERRED_RSP)
			/* Asked from the walk, which keeps its service registered */
			att_rsp_pdu_put_back(chan, &data->buf);
			att_read_deferred(chan, BT_ATT_OP_READ_TYPE_REQ, handle, attr, 0);
#endif /* CONFIG_BT_GATT_DEFERRED_RSP */
		}

		/* Otherwise the attributes found so far are returned and the
		 * client reads this one with a new request.
		 */
		return BT_GATT_ITER_STOP;
	}

	/* Fast forward to next item position */
	data->item = net_buf_add(net_buf_frag_last(data->buf),
				 sizeof(*data->item));
	data->item->handle = sys_cpu_to_le16(handle);

	read = att_chan_read(chan, attr, data->buf, 0, attr_read_type_cb, data);
	if (read < 0) {
		data->err = err_to_att(read);
		return BT_GATT_ITER_STOP;
	}

	if (!data->item) {
		return BT_GATT_ITER_STOP;
	}

	/* continue only if there are still space for more items */
	return bt_att_mtu(chan) - net_buf_frags_len(data->buf) >
	       data->rsp->len ? BT_GATT_ITER_CONTINUE : BT_GATT_ITER_STOP;
}

static uint8_t att_read_type_rsp(struct bt_att_chan *chan, struct bt_uuid *uuid,
			      uint16_t start_handle, uint16_t end_handle)
{
	struct read_type_data data;

	(void)memset(&data, 0, sizeof(data));

	data.buf = att_create_rsp_pdu(chan, BT_ATT_OP_READ_TYPE_RSP);
	if (!data.buf) {
		return BT_ATT_ERR_INSUFFICIENT_RESOURCES;
	}

	data.chan = chan;
	data.uuid = uuid;
	data.rsp = net_buf_add(data.buf, sizeof(*data.rsp));
	data.rsp->len = 0U;

	/* Pre-set error if no attr will be found in handle */
	data.err = BT_ATT_ERR_ATTRIBUTE_NOT_FOUND;

	bt_gatt_foreach_attr(start_handle, end_handle, read_type_cb, &data);

#if defined(CONFIG_BT_GATT_DEFERRED_RSP)
	if (data.deferred) {
		/* read_type_cb() has asked the attribute. The request holds the buffer. */
		return 0;
	}
#endif /* CONFIG_BT_GATT_DEFERRED_RSP */

	if (data.err) {
		att_rsp_pdu_put_back(chan, &data.buf);
		/* Response here since handle is set */
		send_err_rsp(chan, BT_ATT_OP_READ_TYPE_REQ, start_handle,
			     data.err);
		return 0;
	}

	bt_att_chan_send_rsp(chan, data.buf);

	return 0;
}

static uint8_t att_read_type_req(struct bt_att_chan *chan, struct net_buf *buf)
{
	struct bt_att_read_type_req *req;
	uint16_t start_handle, end_handle, err_handle;
	union {
		struct bt_uuid uuid;
		struct bt_uuid_16 u16;
		struct bt_uuid_128 u128;
	} u;
	uint8_t uuid_len = buf->len - sizeof(*req);

	/* Type can only be UUID16 or UUID128 */
	if (uuid_len != 2 && uuid_len != 16) {
		return BT_ATT_ERR_INVALID_PDU;
	}

	req = net_buf_pull_mem(buf, sizeof(*req));

	start_handle = sys_le16_to_cpu(req->start_handle);
	end_handle = sys_le16_to_cpu(req->end_handle);
	if (!bt_uuid_create(&u.uuid, req->uuid, uuid_len)) {
		return BT_ATT_ERR_UNLIKELY;
	}

	LOG_DBG("start_handle 0x%04x end_handle 0x%04x type %s", start_handle, end_handle,
		bt_uuid_str(&u.uuid));

	if (!range_is_valid(start_handle, end_handle, &err_handle)) {
		send_err_rsp(chan, BT_ATT_OP_READ_TYPE_REQ, err_handle,
			     BT_ATT_ERR_INVALID_HANDLE);
		return 0;
	}

	/* If a client that has indicated support for robust caching (by setting the Robust
	 * Caching bit in the Client Supported Features characteristic) is change-unaware
	 * then the server shall send an ATT_ERROR_RSP PDU with the Error Code
	 * parameter set to Database Out Of Sync (0x12) when either of the following happen:
	 * • That client requests an operation at any Attribute Handle or list of Attribute
	 *   Handles by sending an ATT request.
	 * • That client sends an ATT_READ_BY_TYPE_REQ PDU with Attribute Type
	 *   other than «Include» or «Characteristic» and an Attribute Handle range
	 *   other than 0x0001 to 0xFFFF.
	 * (Core Specification 5.4 Vol 3. Part G. 2.5.2.1 Robust Caching).
	 */
	if (!bt_gatt_change_aware(att_chan_get_conn(chan), true)) {
		if (bt_uuid_cmp(&u.uuid, BT_UUID_GATT_INCLUDE) != 0 &&
		    bt_uuid_cmp(&u.uuid, BT_UUID_GATT_CHRC) != 0 &&
		    (start_handle != BT_ATT_FIRST_ATTRIBUTE_HANDLE ||
		     end_handle != BT_ATT_LAST_ATTRIBUTE_HANDLE)) {
			if (!atomic_test_and_set_bit(chan->flags, ATT_OUT_OF_SYNC_SENT)) {
				return BT_ATT_ERR_DB_OUT_OF_SYNC;
			} else {
				return 0;
			}
		}
	}

	return att_read_type_rsp(chan, &u.uuid, start_handle, end_handle);
}

struct read_data {
	struct bt_att_chan *chan;
	uint16_t offset;
	struct net_buf *buf;
	uint8_t err;
	bool deferred;
#if defined(CONFIG_BT_GATT_DEFERRED_RSP)
	/* The request a deferred attribute is asked for */
	uint8_t op;
	/* Read Multiple, see read_mult_cb() */
	bt_gatt_attr_func_t read_value;
	struct net_buf *handles;
	bool wait;
#endif /* CONFIG_BT_GATT_DEFERRED_RSP */
};

static uint8_t read_cb(const struct bt_gatt_attr *attr, uint16_t handle,
		       void *user_data)
{
	struct read_data *data = user_data;
	struct bt_att_chan *chan = data->chan;
	struct bt_conn *conn = att_chan_get_conn(chan);
	int ret;

	LOG_DBG("handle 0x%04x", handle);

	/*
	 * If any attribute is founded in handle range it means that error
	 * should be changed from pre-set: invalid handle error to no error.
	 */
	data->err = 0x00;

	/* Check attribute permissions */
	data->err = bt_gatt_check_perm(conn, attr, BT_GATT_PERM_READ_MASK);
	if (data->err) {
		return BT_GATT_ITER_STOP;
	}

	/* Check the attribute authorization logic */
	if (!bt_gatt_attr_read_authorize(conn, attr)) {
		data->err = BT_ATT_ERR_AUTHORIZATION;
		return BT_GATT_ITER_STOP;
	}

	if (bt_gatt_attr_deferred_read(attr) != NULL) {
		data->deferred = true;
#if defined(CONFIG_BT_GATT_DEFERRED_RSP)
		if ((data->op == BT_ATT_OP_READ_REQ) || (data->op == BT_ATT_OP_READ_BLOB_REQ)) {
			/* Asked from the walk, which keeps its service registered */
			att_rsp_pdu_put_back(chan, &data->buf);
			att_read_deferred(chan, data->op, handle, attr, data->offset);
		}
#endif /* CONFIG_BT_GATT_DEFERRED_RSP */
		return BT_GATT_ITER_STOP;
	}

	/* Read attribute value and store in the buffer */
	ret = att_chan_read(chan, attr, data->buf, data->offset, NULL, NULL);
	if (ret < 0) {
		data->err = err_to_att(ret);
		return BT_GATT_ITER_STOP;
	}

	return BT_GATT_ITER_CONTINUE;
}

static uint8_t att_read_rsp(struct bt_att_chan *chan, uint8_t op, uint8_t rsp,
			 uint16_t handle, uint16_t offset)
{
	struct read_data data;

	if (!bt_gatt_change_aware(chan->att->conn, true)) {
		if (!atomic_test_and_set_bit(chan->flags, ATT_OUT_OF_SYNC_SENT)) {
			return BT_ATT_ERR_DB_OUT_OF_SYNC;
		} else {
			return 0;
		}
	}

	if (!handle) {
		return BT_ATT_ERR_INVALID_HANDLE;
	}

	(void)memset(&data, 0, sizeof(data));

	data.buf = att_create_rsp_pdu(chan, rsp);
	if (!data.buf) {
		return BT_ATT_ERR_INSUFFICIENT_RESOURCES;
	}

	data.chan = chan;
	data.offset = offset;
#if defined(CONFIG_BT_GATT_DEFERRED_RSP)
	data.op = op;
#endif /* CONFIG_BT_GATT_DEFERRED_RSP */

	/* Pre-set error if no attr will be found in handle */
	data.err = BT_ATT_ERR_INVALID_HANDLE;

	bt_gatt_foreach_attr(handle, handle, read_cb, &data);

#if defined(CONFIG_BT_GATT_DEFERRED_RSP)
	if (data.deferred) {
		/* read_cb() has asked the attribute. The request holds the buffer. */
		return 0;
	}
#endif /* CONFIG_BT_GATT_DEFERRED_RSP */

	/* In case of error discard data and respond with an error */
	if (data.err) {
		att_rsp_pdu_put_back(chan, &data.buf);
		/* Respond here since handle is set */
		send_err_rsp(chan, op, handle, data.err);
		return 0;
	}

	bt_att_chan_send_rsp(chan, data.buf);

	return 0;
}

static uint8_t att_read_req(struct bt_att_chan *chan, struct net_buf *buf)
{
	struct bt_att_read_req *req;
	uint16_t handle;

	req = (void *)buf->data;

	handle = sys_le16_to_cpu(req->handle);

	LOG_DBG("handle 0x%04x", handle);

	return att_read_rsp(chan, BT_ATT_OP_READ_REQ, BT_ATT_OP_READ_RSP,
			    handle, 0);
}

static uint8_t att_read_blob_req(struct bt_att_chan *chan, struct net_buf *buf)
{
	struct bt_att_read_blob_req *req;
	uint16_t handle, offset;

	req = (void *)buf->data;

	handle = sys_le16_to_cpu(req->handle);
	offset = sys_le16_to_cpu(req->offset);

	LOG_DBG("handle 0x%04x offset %u", handle, offset);

	return att_read_rsp(chan, BT_ATT_OP_READ_BLOB_REQ,
			    BT_ATT_OP_READ_BLOB_RSP, handle, offset);
}

#if defined(CONFIG_BT_GATT_READ_MULT_VAR_LEN)
static uint8_t read_vl_cb(const struct bt_gatt_attr *attr, uint16_t handle,
			  void *user_data)
{
	struct read_data *data = user_data;
	struct bt_att_chan *chan = data->chan;
	struct bt_conn *conn = att_chan_get_conn(chan);
	struct bt_att_read_mult_vl_rsp *rsp;
	int read;

	LOG_DBG("handle 0x%04x", handle);

	/*
	 * If any attribute is founded in handle range it means that error
	 * should be changed from pre-set: invalid handle error to no error.
	 */
	data->err = 0x00;

	/* Check attribute permissions */
	data->err = bt_gatt_check_perm(conn, attr, BT_GATT_PERM_READ_MASK);
	if (data->err) {
		return BT_GATT_ITER_STOP;
	}

	/* Check the attribute authorization logic */
	if (!bt_gatt_attr_read_authorize(conn, attr)) {
		data->err = BT_ATT_ERR_AUTHORIZATION;
		return BT_GATT_ITER_STOP;
	}

	if (bt_gatt_attr_deferred_read(attr) != NULL) {
		data->deferred = true;
		return BT_GATT_ITER_STOP;
	}

	/* The Length Value Tuple List may be truncated within the first two
	 * octets of a tuple due to the size limits of the current ATT_MTU.
	 */
	if (bt_att_mtu(chan) - data->buf->len < 2) {
		return BT_GATT_ITER_STOP;
	}

	rsp = net_buf_add(data->buf, sizeof(*rsp));

	read = att_chan_read(chan, attr, data->buf, data->offset, NULL, NULL);
	if (read < 0) {
		data->err = err_to_att(read);
		return BT_GATT_ITER_STOP;
	}

	rsp->len = read;

	return BT_GATT_ITER_CONTINUE;
}
#endif /* CONFIG_BT_GATT_READ_MULT_VAR_LEN */

#if defined(ATT_READ_MULT_SUPPORT)
#if defined(CONFIG_BT_GATT_DEFERRED_RSP)
/* Whether the response has room for another value. A variable length one goes
 * in as soon as its length does, truncated to nothing if need be, which is how
 * the non-deferred path truncates as well.
 */
static bool att_read_mult_fits(struct bt_att_chan *chan, uint8_t op, struct net_buf *rsp)
{
	uint16_t least = 1U;

#if defined(CONFIG_BT_GATT_READ_MULT_VAR_LEN)
	if (op == BT_ATT_OP_READ_MULT_VL_REQ) {
		least = sizeof(struct bt_att_read_mult_vl_rsp);
	}
#endif /* CONFIG_BT_GATT_READ_MULT_VAR_LEN */

	return bt_att_mtu(chan) >= (net_buf_frags_len(rsp) + least);
}

/* Largest value the response still has room for, 0 when it only has room for
 * the length of a variable length one
 */
static uint16_t att_read_mult_room(struct bt_att_chan *chan, uint8_t op, struct net_buf *rsp)
{
	uint16_t used = (uint16_t)net_buf_frags_len(rsp);

#if defined(CONFIG_BT_GATT_READ_MULT_VAR_LEN)
	if (op == BT_ATT_OP_READ_MULT_VL_REQ) {
		/* Every value is preceded by its length */
		used += (uint16_t)sizeof(struct bt_att_read_mult_vl_rsp);
	}
#endif /* CONFIG_BT_GATT_READ_MULT_VAR_LEN */

	return (bt_att_mtu(chan) > used) ? (bt_att_mtu(chan) - used) : 0U;
}

/* Adds one value to the response, truncated to the room there is for it */
static void att_read_mult_add(struct bt_att_chan *chan, uint8_t op, struct net_buf *rsp,
			      const void *data, uint16_t len)
{
	struct net_buf *frag = net_buf_frag_last(rsp);

	len = MIN(len, att_read_mult_room(chan, op, rsp));

#if defined(CONFIG_BT_GATT_READ_MULT_VAR_LEN)
	if (op == BT_ATT_OP_READ_MULT_VL_REQ) {
		struct bt_att_read_mult_vl_rsp *tuple = net_buf_add(frag, sizeof(*tuple));

		tuple->len = sys_cpu_to_le16(len);
	}
#endif /* CONFIG_BT_GATT_READ_MULT_VAR_LEN */

	if (len > 0U) {
		(void)net_buf_add_mem(frag, data, len);
	}
}

/* Asks a deferred attribute for its value. Returns an ATT error, or 0
 * with *wait set when the request waits for the response.
 */
static uint8_t att_read_mult_ask(struct bt_att_chan *chan, uint8_t op, uint16_t handle,
				 const struct bt_gatt_attr *attr, struct net_buf *rsp,
				 struct net_buf *handles, bool *wait)
{
	bt_gatt_deferred_attr_read_func_t read = bt_gatt_attr_deferred_read(attr);
	uint16_t max_len;
	uint8_t att_err;
	bool first;
	uint32_t id;
	int err;

	if (!att_read_mult_fits(chan, op, rsp)) {
		/* Not an error: the response is full, so the value is left out
		 * the way read_cb() leaves out a non-deferred one
		 */
		return 0U;
	}

	max_len = att_read_mult_room(chan, op, rsp);
	if (max_len == 0U) {
		/* Not an error: only the length of a variable length value
		 * fits, which read_vl_cb() writes as 0 without reading the
		 * attribute, so the method is not called either
		 */
		att_read_mult_add(chan, op, rsp, NULL, 0U);

		return 0U;
	}

	first = !chan->defer.serving;

	if (first) {
		/* The request PDU is released once the request is deferred */
		chan->defer.handles = net_buf_alloc(&att_defer_req_pool, K_NO_WAIT);
		if ((chan->defer.handles == NULL) ||
		    (net_buf_tailroom(chan->defer.handles) < handles->len)) {
			net_buf_drop(&chan->defer.handles);

			return BT_ATT_ERR_INSUFFICIENT_RESOURCES;
		}

		(void)net_buf_add_mem(chan->defer.handles, handles->data, handles->len);
	}

	/* Last, as rsp is no longer ours once it succeeds */
	att_err = att_defer_begin(chan, op, handle, 0U, rsp, &id);
	if (att_err != 0U) {
		if (first) {
			net_buf_drop(&chan->defer.handles);
		}

		return att_err;
	}

	err = read(att_chan_get_conn(chan), id, attr, 0U, max_len);
	/* An error becomes the response, see att_defer_called() */
	att_defer_called(chan, err);
	*wait = true;

	return 0U;
}

/* Reads one value of a Read Multiple request with read_value. A deferred
 * attribute is asked from the walk, which keeps its service registered.
 */
static uint8_t read_mult_cb(const struct bt_gatt_attr *attr, uint16_t handle, void *user_data)
{
	struct read_data *data = user_data;
	uint8_t ret;

	ret = data->read_value(attr, handle, user_data);
	if ((data->err == 0U) && data->deferred) {
		data->err = att_read_mult_ask(data->chan, data->op, handle, attr, data->buf,
					      data->handles, &data->wait);
	}

	return ret;
}
#endif /* CONFIG_BT_GATT_DEFERRED_RSP */

/* Reads the handles left in `handles` into `rsp` and sends it. Returns an ATT
 * error for *err_handle, or 0 once the response is sent or the request waits
 * for a deferred value.
 */
static uint8_t att_read_mult_run(struct bt_att_chan *chan, uint8_t op, struct net_buf *rsp,
				 struct net_buf *handles, uint16_t *err_handle)
{
	bt_gatt_attr_func_t read_value = read_cb;
	struct read_data data;
	uint16_t handle;

#if defined(CONFIG_BT_GATT_READ_MULT_VAR_LEN)
	if (op == BT_ATT_OP_READ_MULT_VL_REQ) {
		read_value = read_vl_cb;
	}
#endif /* CONFIG_BT_GATT_READ_MULT_VAR_LEN */

	while (handles->len >= sizeof(uint16_t)) {
		handle = net_buf_pull_le16(handles);

		LOG_DBG("handle 0x%04x ", handle);

		(void)memset(&data, 0, sizeof(data));
		data.chan = chan;
		data.buf = rsp;
#if defined(CONFIG_BT_GATT_DEFERRED_RSP)
		data.op = op;
		data.read_value = read_value;
		data.handles = handles;
#endif /* CONFIG_BT_GATT_DEFERRED_RSP */

		/* An Error Response shall be sent by the server in response to
		 * the Read Multiple Request [....] if a read operation is not
		 * permitted on any of the Characteristic Values.
		 *
		 * If handle is not valid then return invalid handle error.
		 * If handle is found error will be cleared by read_cb.
		 */
		data.err = BT_ATT_ERR_INVALID_HANDLE;

#if defined(CONFIG_BT_GATT_DEFERRED_RSP)
		bt_gatt_foreach_attr(handle, handle, read_mult_cb, &data);
		if ((data.err == 0U) && data.wait) {
			return 0U;
		}
#else
		bt_gatt_foreach_attr(handle, handle, read_value, &data);
#endif /* CONFIG_BT_GATT_DEFERRED_RSP */

		/* Stop reading in case of error */
		if (data.err != 0U) {
			*err_handle = handle;

			return data.err;
		}
	}

#if defined(CONFIG_BT_GATT_DEFERRED_RSP)
	if (chan->defer.serving) {
		att_defer_send(chan);

		return 0U;
	}
#endif /* CONFIG_BT_GATT_DEFERRED_RSP */

	bt_att_chan_send_rsp(chan, rsp);

	return 0U;
}

#if defined(CONFIG_BT_GATT_DEFERRED_RSP)
/* Records one Read Multiple value, or the error that fails the request, and
 * returns 0 once it is recorded. Runs under the host lock.
 */
static int att_read_mult_record_rsp(struct bt_att_chan *chan, uint32_t id, uint8_t att_err,
				    const void *data, uint16_t len)
{
	struct net_buf *rsp;

	if (chan->defer.id != id) {
		return -EINVAL;
	}

	rsp = chan->defer.rsp;

	if (att_err == 0U) {
		att_read_mult_add(chan, chan->defer.op, rsp, data, len);
		chan->defer.responded = true;
	} else {
		/* An error for any of the handles fails the whole request. */
		att_err_into(rsp, chan->defer.op, chan->defer.handle, att_err);
		chan->defer.failed = true;
		chan->defer.responded = true;
	}

	return 0;
}

/* Reads the rest of a Read Multiple request after a value responded */
static void att_read_mult_cont(struct bt_att_chan *chan)
{
	uint16_t err_handle = 0U;
	uint8_t err;

	err = att_read_mult_run(chan, chan->defer.op, chan->defer.rsp, chan->defer.handles,
				&err_handle);
	if (err != 0U) {
		att_err_into(chan->defer.rsp, chan->defer.op, err_handle, err);
		att_defer_send(chan);
	}
}
#endif /* CONFIG_BT_GATT_DEFERRED_RSP */

static uint8_t att_read_mult_rsp(struct bt_att_chan *chan, uint8_t op, uint8_t rsp_op,
				 struct net_buf *buf)
{
	uint16_t err_handle = 0U;
	struct net_buf *rsp;
	uint8_t err;

	if (!bt_gatt_change_aware(chan->att->conn, true)) {
		if (!atomic_test_and_set_bit(chan->flags, ATT_OUT_OF_SYNC_SENT)) {
			return BT_ATT_ERR_DB_OUT_OF_SYNC;
		} else {
			return 0;
		}
	}

	rsp = att_create_rsp_pdu(chan, rsp_op);
	if (rsp == NULL) {
		return BT_ATT_ERR_INSUFFICIENT_RESOURCES;
	}

	err = att_read_mult_run(chan, op, rsp, buf, &err_handle);
	if (err != 0U) {
		att_rsp_pdu_put_back(chan, &rsp);
		/* Sent here with its handle: returning it would send it with 0 */
		send_err_rsp(chan, op, err_handle, err);
	}

	return 0;
}
#endif /* ATT_READ_MULT_SUPPORT */

#if defined(CONFIG_BT_GATT_READ_MULTIPLE)
static uint8_t att_read_mult_req(struct bt_att_chan *chan, struct net_buf *buf)
{
	return att_read_mult_rsp(chan, BT_ATT_OP_READ_MULT_REQ, BT_ATT_OP_READ_MULT_RSP, buf);
}
#endif /* CONFIG_BT_GATT_READ_MULTIPLE */

#if defined(CONFIG_BT_GATT_READ_MULT_VAR_LEN)
static uint8_t att_read_mult_vl_req(struct bt_att_chan *chan, struct net_buf *buf)
{
	return att_read_mult_rsp(chan, BT_ATT_OP_READ_MULT_VL_REQ, BT_ATT_OP_READ_MULT_VL_RSP,
				 buf);
}
#endif /* CONFIG_BT_GATT_READ_MULT_VAR_LEN */

struct read_group_data {
	struct bt_att_chan *chan;
	struct bt_uuid *uuid;
	struct net_buf *buf;
	struct bt_att_read_group_rsp *rsp;
	struct bt_att_group_data *group;
};

static bool attr_read_group_cb(struct net_buf *frag, ssize_t read,
			       void *user_data)
{
	struct read_group_data *data = user_data;

	if (!data->rsp->len) {
		/* Set len to be the first group found */
		data->rsp->len = read + sizeof(*data->group);
	} else if (data->rsp->len != read + sizeof(*data->group)) {
		/* All groups entries should have the same size */
		data->buf->len -= sizeof(*data->group);
		data->group = NULL;
		return false;
	}

	return true;
}

static uint8_t read_group_cb(const struct bt_gatt_attr *attr, uint16_t handle,
			     void *user_data)
{
	struct read_group_data *data = user_data;
	struct bt_att_chan *chan = data->chan;
	int read;

	/* Update group end_handle if attribute is not a service */
	if (bt_uuid_cmp(attr->uuid, BT_UUID_GATT_PRIMARY) &&
	    bt_uuid_cmp(attr->uuid, BT_UUID_GATT_SECONDARY)) {
		if (data->group &&
		    handle > sys_le16_to_cpu(data->group->end_handle)) {
			data->group->end_handle = sys_cpu_to_le16(handle);
		}
		return BT_GATT_ITER_CONTINUE;
	}

	/* If Group Type don't match skip */
	if (bt_uuid_cmp(attr->uuid, data->uuid)) {
		data->group = NULL;
		return BT_GATT_ITER_CONTINUE;
	}

	LOG_DBG("handle 0x%04x", handle);

	/* Stop if there is no space left */
	if (data->rsp->len &&
	    bt_att_mtu(chan) - data->buf->len < data->rsp->len) {
		return BT_GATT_ITER_STOP;
	}

	/* Fast forward to next group position */
	data->group = net_buf_add(data->buf, sizeof(*data->group));

	/* Initialize group handle range */
	data->group->start_handle = sys_cpu_to_le16(handle);
	data->group->end_handle = sys_cpu_to_le16(handle);

	/* Read attribute value and store in the buffer */
	read = att_chan_read(chan, attr, data->buf, 0, attr_read_group_cb,
			     data);
	if (read < 0) {
		/* TODO: Handle read errors */
		return BT_GATT_ITER_STOP;
	}

	if (!data->group) {
		return BT_GATT_ITER_STOP;
	}

	/* continue only if there are still space for more items */
	return BT_GATT_ITER_CONTINUE;
}

static uint8_t att_read_group_rsp(struct bt_att_chan *chan, struct bt_uuid *uuid,
			       uint16_t start_handle, uint16_t end_handle)
{
	struct read_group_data data;

	(void)memset(&data, 0, sizeof(data));

	data.buf = att_create_rsp_pdu(chan, BT_ATT_OP_READ_GROUP_RSP);
	if (!data.buf) {
		return BT_ATT_ERR_INSUFFICIENT_RESOURCES;
	}

	data.chan = chan;
	data.uuid = uuid;
	data.rsp = net_buf_add(data.buf, sizeof(*data.rsp));
	data.rsp->len = 0U;
	data.group = NULL;

	bt_gatt_foreach_attr(start_handle, end_handle, read_group_cb, &data);

	if (!data.rsp->len) {
		att_rsp_pdu_put_back(chan, &data.buf);
		/* Respond here since handle is set */
		send_err_rsp(chan, BT_ATT_OP_READ_GROUP_REQ, start_handle,
			     BT_ATT_ERR_ATTRIBUTE_NOT_FOUND);
		return 0;
	}

	bt_att_chan_send_rsp(chan, data.buf);

	return 0;
}

static uint8_t att_read_group_req(struct bt_att_chan *chan, struct net_buf *buf)
{
	struct bt_att_read_group_req *req;
	uint16_t start_handle, end_handle, err_handle;
	union {
		struct bt_uuid uuid;
		struct bt_uuid_16 u16;
		struct bt_uuid_128 u128;
	} u;
	uint8_t uuid_len = buf->len - sizeof(*req);

	/* Type can only be UUID16 or UUID128 */
	if (uuid_len != 2 && uuid_len != 16) {
		return BT_ATT_ERR_INVALID_PDU;
	}

	req = net_buf_pull_mem(buf, sizeof(*req));

	start_handle = sys_le16_to_cpu(req->start_handle);
	end_handle = sys_le16_to_cpu(req->end_handle);

	if (!bt_uuid_create(&u.uuid, req->uuid, uuid_len)) {
		return BT_ATT_ERR_UNLIKELY;
	}

	LOG_DBG("start_handle 0x%04x end_handle 0x%04x type %s", start_handle, end_handle,
		bt_uuid_str(&u.uuid));

	if (!range_is_valid(start_handle, end_handle, &err_handle)) {
		send_err_rsp(chan, BT_ATT_OP_READ_GROUP_REQ, err_handle,
			     BT_ATT_ERR_INVALID_HANDLE);
		return 0;
	}

	/* Core v4.2, Vol 3, sec 2.5.3 Attribute Grouping:
	 * Not all of the grouping attributes can be used in the ATT
	 * Read By Group Type Request. The "Primary Service" and "Secondary
	 * Service" grouping types may be used in the Read By Group Type
	 * Request. The "Characteristic" grouping type shall not be used in
	 * the ATT Read By Group Type Request.
	 */
	if (bt_uuid_cmp(&u.uuid, BT_UUID_GATT_PRIMARY) &&
	    bt_uuid_cmp(&u.uuid, BT_UUID_GATT_SECONDARY)) {
		send_err_rsp(chan, BT_ATT_OP_READ_GROUP_REQ, start_handle,
			     BT_ATT_ERR_UNSUPPORTED_GROUP_TYPE);
		return 0;
	}

	return att_read_group_rsp(chan, &u.uuid, start_handle, end_handle);
}

#if defined(CONFIG_BT_GATT_DEFERRED_RSP)
static uint8_t att_write_deferred(struct bt_att_chan *chan, uint8_t op, uint16_t handle,
				  const struct bt_gatt_attr *attr, const void *value,
				  uint16_t len, uint16_t offset,
				  enum bt_gatt_attr_write_flag flags, bool *deferred)
{
	bt_gatt_deferred_attr_write_func_t write = bt_gatt_attr_deferred_write(attr);
	uint8_t att_err;
	uint32_t id;
	int err;

	if (deferred == NULL) {
		err = write(att_chan_get_conn(chan), BT_GATT_DEFERRED_REQ_ID_NONE, attr, value, len,
			    offset, flags);

		return (err != 0) ? err_to_att(err) : 0U;
	}

	att_err = att_defer_begin(chan, op, handle, offset, NULL, &id);
	if (att_err != 0U) {
		return att_err;
	}

	/* The response is sent from cont_work, the error one included */
	err = write(att_chan_get_conn(chan), id, attr, value, len, offset, flags);
	att_defer_called(chan, err);
	*deferred = true;

	return 0U;
}
#endif /* CONFIG_BT_GATT_DEFERRED_RSP */

struct write_data {
	struct bt_conn *conn;
	uint8_t op;
	const void *value;
	uint16_t len;
	uint16_t offset;
	uint8_t err;
#if defined(CONFIG_BT_GATT_DEFERRED_RSP)
	struct bt_att_chan *chan;
	/* See att_write_deferred() */
	bool *deferred;
#endif /* CONFIG_BT_GATT_DEFERRED_RSP */
};

static uint8_t write_cb(const struct bt_gatt_attr *attr, uint16_t handle,
			void *user_data)
{
	struct write_data *data = user_data;
	int write;
	uint8_t flags = 0U;

	LOG_DBG("handle 0x%04x offset %u", handle, data->offset);

	/* Check attribute permissions */
	data->err = bt_gatt_check_write_perm(data->conn, attr, data->op);
	if (data->err) {
		return BT_GATT_ITER_STOP;
	}

	/* Check the attribute authorization logic */
	if (!bt_gatt_attr_write_authorize(data->conn, attr)) {
		data->err = BT_ATT_ERR_AUTHORIZATION;
		return BT_GATT_ITER_STOP;
	}

	/* Set command flag if not a request */
	if (data->op == BT_ATT_OP_WRITE_CMD) {
		flags |= BT_GATT_WRITE_FLAG_CMD;
	} else if (data->op == BT_ATT_OP_EXEC_WRITE_REQ) {
		flags |= BT_GATT_WRITE_FLAG_EXECUTE;
	} else {
		__ASSERT(data->op == BT_ATT_OP_WRITE_REQ, "Invalid data->op: %u", data->op);
	}

	if (data->op == BT_ATT_OP_WRITE_CMD) {
		/* A Write Command has no response, so it is served at once */
		bt_gatt_deferred_attr_write_cmd_func_t write_cmd;

		write_cmd = bt_gatt_attr_deferred_write_cmd(attr);
		if (write_cmd != NULL) {
			write_cmd(data->conn, attr, data->value, data->len);
			data->err = 0U;

			return BT_GATT_ITER_STOP;
		}
	} else if (bt_gatt_attr_deferred_write(attr) != NULL) {
#if defined(CONFIG_BT_GATT_DEFERRED_RSP)
		/* Asked from the walk, which keeps its service registered */
		data->err = att_write_deferred(data->chan, data->op, handle, attr, data->value,
					       data->len, data->offset,
					       (enum bt_gatt_attr_write_flag)flags, data->deferred);
#endif /* CONFIG_BT_GATT_DEFERRED_RSP */

		return BT_GATT_ITER_STOP;
	}

	/* Write attribute value */
	write = attr->write(data->conn, attr, data->value, data->len,
			    data->offset, flags);
	if (write < 0 || write != data->len) {
		data->err = err_to_att(write);
		return BT_GATT_ITER_STOP;
	}

	data->err = 0U;

	return BT_GATT_ITER_CONTINUE;
}

static bool is_gatt_request(uint8_t op)
{
	switch (op) {
	case BT_ATT_OP_WRITE_CMD:
		return false;
	default:
		return true;
	}
}

#if defined(CONFIG_BT_GATT_DEFERRED_RSP) && (CONFIG_BT_ATT_PREPARE_COUNT > 0)
/* Defers a Prepare Write Request and asks the application whether to queue its
 * value. Everything else about it is the same as for a non-deferred one.
 */
static uint8_t att_prepare_deferred(struct bt_att_chan *chan, uint16_t handle,
				    const struct bt_gatt_attr *attr, const void *value,
				    uint16_t len, uint16_t offset)
{
	bt_gatt_deferred_attr_authorize_prepare_func_t authorize;
	uint8_t att_err;
	uint32_t id;
	int err;

	authorize = bt_gatt_attr_deferred_authorize_prepare(attr);

	att_err = att_defer_begin(chan, BT_ATT_OP_PREPARE_WRITE_REQ, handle, offset, NULL, &id);
	if (att_err != 0U) {
		return att_err;
	}

	/* The response is sent from cont_work, the error one included */
	err = authorize(att_chan_get_conn(chan), id, attr, value, len, offset);
	att_defer_called(chan, err);

	return 0U;
}
#endif /* CONFIG_BT_GATT_DEFERRED_RSP && CONFIG_BT_ATT_PREPARE_COUNT > 0 */

static uint8_t perform_write(struct bt_att_chan *chan, uint8_t op, uint16_t handle,
			     uint16_t offset, const void *value, uint16_t len,
			     bool *deferred)
{
	struct write_data data;

	if (!bt_gatt_change_aware(chan->att->conn, is_gatt_request(op))) {
		if (!atomic_test_and_set_bit(chan->flags, ATT_OUT_OF_SYNC_SENT)) {
			return BT_ATT_ERR_DB_OUT_OF_SYNC;
		} else {
			return 0;
		}
	}

	if (!handle) {
		return BT_ATT_ERR_INVALID_HANDLE;
	}

	(void)memset(&data, 0, sizeof(data));

	data.conn = chan->att->conn;
	data.op = op;
#if defined(CONFIG_BT_GATT_DEFERRED_RSP)
	data.chan = chan;
	data.deferred = deferred;
#endif /* CONFIG_BT_GATT_DEFERRED_RSP */
	data.offset = offset;
	data.value = value;
	data.len = len;
	data.err = BT_ATT_ERR_INVALID_HANDLE;

	bt_gatt_foreach_attr(handle, handle, write_cb, &data);

	return data.err;
}

static uint8_t att_write_req(struct bt_att_chan *chan, struct net_buf *buf)
{
	uint16_t handle;
	uint8_t err;
	bool deferred = false;

	handle = net_buf_pull_le16(buf);

	LOG_DBG("handle 0x%04x", handle);

	err = perform_write(chan, BT_ATT_OP_WRITE_REQ, handle, 0, buf->data, buf->len,
			    &deferred);
	if (deferred) {
		/* The response is sent once the application responds */
		return 0;
	}

	if (err == 0) {
		buf = att_create_rsp_pdu(chan, BT_ATT_OP_WRITE_RSP);
		if (buf == NULL) {
			LOG_ERR("Unable to create rsp PDU");
			return BT_ATT_ERR_INSUFFICIENT_RESOURCES;
		}
		bt_att_chan_send_rsp(chan, buf);
	} else {
		send_err_rsp(chan, BT_ATT_OP_WRITE_REQ, handle, err);
	}

	return 0;
}

#if CONFIG_BT_ATT_PREPARE_COUNT > 0
/* The prepared values a connection holds: its queue, the values its bearers hold for the
 * application to accept, and what its deferred Execute Write Requests have left to write
 */
static size_t att_prep_queue_len(struct bt_att *att)
{
	size_t len = sys_slist_len(&att->prep_queue);
#if defined(CONFIG_BT_GATT_DEFERRED_RSP)
	struct bt_att_chan *chan;

	/* bt_eatt_connect() adds and frees bearers on other threads */
	bt_dev_lock();
	SYS_SLIST_FOR_EACH_CONTAINER(&att->chans, chan, node) {
		len += sys_slist_len(&chan->defer.exec);
		if (chan->defer.prep != NULL) {
			len++;
		}
	}
	bt_dev_unlock();
#endif /* CONFIG_BT_GATT_DEFERRED_RSP */

	return len;
}

struct prep_data {
	struct bt_att *att;
	struct bt_conn *conn;
	struct net_buf *buf;
	const void *value;
	uint16_t len;
	uint16_t offset;
	uint8_t err;
	bool deferred;
#if defined(CONFIG_BT_GATT_DEFERRED_RSP)
	struct bt_att_chan *chan;
#endif /* CONFIG_BT_GATT_DEFERRED_RSP */
};

static uint8_t prep_write_cb(const struct bt_gatt_attr *attr, uint16_t handle,
			     void *user_data)
{
	struct prep_data *data = user_data;
	struct bt_attr_data *attr_data;
	int write;

	LOG_DBG("handle 0x%04x offset %u", handle, data->offset);

	/* Check attribute permissions */
	data->err = bt_gatt_check_perm(data->conn, attr,
				       BT_GATT_PERM_WRITE_MASK);
	if (data->err) {
		return BT_GATT_ITER_STOP;
	}

	/* Check the attribute authorization logic */
	if (!bt_gatt_attr_write_authorize(data->conn, attr)) {
		data->err = BT_ATT_ERR_AUTHORIZATION;
		return BT_GATT_ITER_STOP;
	}

	if (att_prep_queue_len(data->att) >= (size_t)PREP_QUEUE_MAX) {
		LOG_WRN_RATELIMIT("Per-connection prepare queue limit (%d) reached for %s",
				  PREP_QUEUE_MAX, bt_conn_dst_str(data->conn));
		data->err = BT_ATT_ERR_PREPARE_QUEUE_FULL;
		return BT_GATT_ITER_STOP;
	}

	/* Copy data into the outstanding queue */
	data->buf = net_buf_alloc(&prep_pool, K_NO_WAIT);
	if (!data->buf) {
		data->err = BT_ATT_ERR_PREPARE_QUEUE_FULL;
		return BT_GATT_ITER_STOP;
	}

	/* Check if attribute requires handler to accept the data */
	if (!(attr->perm & BT_GATT_PERM_PREPARE_WRITE)) {
		goto append;
	}

	if (bt_gatt_attr_deferred_authorize_prepare(attr) != NULL) {
		/* Held by the bearer until accepted, once the buffer is filled */
		data->deferred = true;
		goto append;
	}

	/* A deferred attribute without the method that decides on the value */
	if (IS_ENABLED(CONFIG_BT_GATT_DEFERRED_RSP) && (attr->write == NULL)) {
		net_buf_drop(&data->buf);
		data->err = BT_ATT_ERR_WRITE_NOT_PERMITTED;
		return BT_GATT_ITER_STOP;
	}

	/* Write attribute value to check if device is authorized */
	write = attr->write(data->conn, attr, data->value, data->len,
			    data->offset, BT_GATT_WRITE_FLAG_PREPARE);
	if (write != 0) {
		net_buf_drop(&data->buf);
		data->err = err_to_att(write);
		return BT_GATT_ITER_STOP;
	}

append:
	attr_data = net_buf_user_data(data->buf);
	attr_data->handle = handle;
	attr_data->offset = data->offset;
#if defined(CONFIG_BT_GATT_DEFERRED_RSP)
	/* Numbered on arrival, on the RX thread, so the order is the one the
	 * client sent even for a deferred value queued later on acceptance.
	 */
	attr_data->seq = data->att->prep_seq;
	/* Wrapping is fine, see att_prep_queue_insert() */
	data->att->prep_seq++;
#endif /* CONFIG_BT_GATT_DEFERRED_RSP */

	net_buf_add_mem(data->buf, data->value, data->len);

	data->err = 0U;

#if defined(CONFIG_BT_GATT_DEFERRED_RSP)
	if (data->deferred) {
		/* The queue is shared by every bearer, so an Execute Write on
		 * another one would apply a value the application has not
		 * accepted yet. cont_work queues it once it has.
		 */
		data->chan->defer.prep = net_buf_take(&data->buf);

		/* Asked from the walk, which keeps its service registered */
		data->err = att_prepare_deferred(data->chan, handle, attr, data->value, data->len,
						 data->offset);
		if (data->err != 0U) {
			net_buf_drop(&data->chan->defer.prep);
		}
	}
#endif /* CONFIG_BT_GATT_DEFERRED_RSP */

	return BT_GATT_ITER_CONTINUE;
}

static uint8_t att_prep_write_rsp(struct bt_att_chan *chan, uint16_t handle,
			       uint16_t offset, const void *value, uint16_t len)
{
	struct prep_data data;
	struct bt_att_prepare_write_rsp *rsp;

	if (!bt_gatt_change_aware(chan->att->conn, true)) {
		if (!atomic_test_and_set_bit(chan->flags, ATT_OUT_OF_SYNC_SENT)) {
			return BT_ATT_ERR_DB_OUT_OF_SYNC;
		} else {
			return 0;
		}
	}

	if (!handle) {
		return BT_ATT_ERR_INVALID_HANDLE;
	}

	(void)memset(&data, 0, sizeof(data));

	data.att = chan->att;
	data.conn = chan->att->conn;
#if defined(CONFIG_BT_GATT_DEFERRED_RSP)
	data.chan = chan;
#endif /* CONFIG_BT_GATT_DEFERRED_RSP */
	data.offset = offset;
	data.value = value;
	data.len = len;
	data.err = BT_ATT_ERR_INVALID_HANDLE;

	bt_gatt_foreach_attr(handle, handle, prep_write_cb, &data);

	if (data.err) {
		/* Respond here since handle is set */
		send_err_rsp(chan, BT_ATT_OP_PREPARE_WRITE_REQ, handle,
			     data.err);
		return 0;
	}

	LOG_DBG("buf %p handle 0x%04x offset %u", data.buf, handle, offset);

#if defined(CONFIG_BT_GATT_DEFERRED_RSP)
	if (data.deferred) {
		/* prep_write_cb() has asked the attribute */
		return 0;
	}
#endif /* CONFIG_BT_GATT_DEFERRED_RSP */

	/* Store buffer in the outstanding queue */
	net_buf_slist_put(&chan->att->prep_queue, net_buf_take(&data.buf));

	/* Generate response */
	data.buf = att_create_rsp_pdu(chan, BT_ATT_OP_PREPARE_WRITE_RSP);
	if (!data.buf) {
		return BT_ATT_ERR_INSUFFICIENT_RESOURCES;
	}

	rsp = net_buf_add(data.buf, sizeof(*rsp));
	rsp->handle = sys_cpu_to_le16(handle);
	rsp->offset = sys_cpu_to_le16(offset);
	net_buf_add(data.buf, len);
	memcpy(rsp->value, value, len);

	bt_att_chan_send_rsp(chan, data.buf);

	return 0;
}

static uint8_t att_prepare_write_req(struct bt_att_chan *chan, struct net_buf *buf)
{
	struct bt_att_prepare_write_req *req;
	uint16_t handle, offset;

	req = net_buf_pull_mem(buf, sizeof(*req));

	handle = sys_le16_to_cpu(req->handle);
	offset = sys_le16_to_cpu(req->offset);

	LOG_DBG("handle 0x%04x offset %u", handle, offset);

	return att_prep_write_rsp(chan, handle, offset, buf->data, buf->len);
}

static uint8_t exec_write_reassemble(uint16_t handle, uint16_t offset,
				     sys_slist_t *list,
				     struct net_buf_simple *buf)
{
	struct net_buf *entry, *next;
	sys_snode_t *prev;

	prev = NULL;
	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(list, entry, next, node) {
		struct bt_attr_data *tmp_data = net_buf_user_data(entry);

		LOG_DBG("entry %p handle 0x%04x, offset %u", entry, tmp_data->handle,
			tmp_data->offset);

		if (tmp_data->handle == handle) {
			if (tmp_data->offset == 0) {
				/* Multiple writes to the same handle can occur
				 * in a prepare write queue. If the offset is 0,
				 * that should mean that it's a new write to the
				 * same handle, and we break to process the
				 * first write.
				 */

				LOG_DBG("tmp_data->offset == 0");
				break;
			}

			if (tmp_data->offset != buf->len + offset) {
				/* We require that the offset is increasing
				 * properly to avoid badly reassembled buffers
				 */

				LOG_DBG("Bad offset %u (%u, %u)", tmp_data->offset, buf->len,
					offset);

				return BT_ATT_ERR_INVALID_OFFSET;
			}

			if (buf->len + entry->len > buf->size) {
				return BT_ATT_ERR_INVALID_ATTRIBUTE_LEN;
			}

			net_buf_simple_add_mem(buf, entry->data, entry->len);
			sys_slist_remove(list, prev, &entry->node);
			net_buf_unref(entry);
		} else {
			prev = &entry->node;
		}
	}

	return BT_ATT_ERR_SUCCESS;
}

#if defined(CONFIG_BT_GATT_DEFERRED_RSP)
/* Puts an accepted prepared value in the queue at its arrival place, so
 * the queue stays in the order the client sent (Core v7.0 Vol 3 Part F
 * 3.4.6.3), whatever order the application accepted the values in.
 */
static void att_prep_queue_insert(struct bt_att *att, struct net_buf *buf)
{
	uint32_t seq = ((struct bt_attr_data *)net_buf_user_data(buf))->seq;
	sys_snode_t *prev = NULL;
	struct net_buf *entry;

	SYS_SLIST_FOR_EACH_CONTAINER(&att->prep_queue, entry, node) {
		uint32_t entry_seq = ((struct bt_attr_data *)net_buf_user_data(entry))->seq;

		/* Serial-number arithmetic, so the order is kept across a wrap
		 * of prep_seq without depending on when the queue is cleared.
		 */
		if ((int32_t)(entry_seq - seq) > 0) {
			break;
		}
		prev = &entry->node;
	}

	sys_slist_insert(&att->prep_queue, prev, &net_buf_take(&buf)->node);
}
#endif /* CONFIG_BT_GATT_DEFERRED_RSP */

#if defined(CONFIG_BT_GATT_DEFERRED_RSP)
/* Reports through its data whether the attribute has a deferred write. */
static uint8_t att_prep_handle_is_deferred_cb(const struct bt_gatt_attr *attr, uint16_t handle,
					      void *user_data)
{
	bool *deferred = user_data;

	ARG_UNUSED(handle);

	*deferred = (bt_gatt_attr_deferred_write(attr) != NULL);

	return BT_GATT_ITER_STOP;
}

/* True when every attribute the prepare queue writes to is deferred. Only then
 * may the Execute Write wait for a value: a non-deferred attribute would hold
 * its new value meanwhile, and the request is atomic (Core v7.0 Vol 3 Part F 3.4.6.3).
 */
static bool att_exec_write_all_deferred(struct bt_att *att)
{
	struct net_buf *entry;

	SYS_SLIST_FOR_EACH_CONTAINER(&att->prep_queue, entry, node) {
		struct bt_attr_data *data = net_buf_user_data(entry);
		bool deferred = false;

		bt_gatt_foreach_attr(data->handle, data->handle,
				     att_prep_handle_is_deferred_cb, &deferred);
		if (!deferred) {
			return false;
		}
	}

	return true;
}
#endif /* CONFIG_BT_GATT_DEFERRED_RSP */

/* Writes the prepared values left in `queue`, in the order they were received.
 * Returns an ATT error for *err_handle, or 0 with *wait set when a value is
 * deferred and the request waits for its response.
 */
static uint8_t att_exec_write_run(struct bt_att_chan *chan, sys_slist_t *queue,
				  uint16_t *err_handle, bool *wait, bool allow_defer)
{
	struct net_buf *buf;

	/* The following code will iterate on all prepare writes in the
	 * prep_queue, and reassemble those that share the same handle.
	 * Once a handle has been reassembled, it is sent to the upper layers,
	 * and the next handle is processed
	 */
	while (!sys_slist_is_empty(queue)) {
		struct bt_attr_data *data;
		bool deferred = false;
		uint16_t handle;
		uint8_t err;

		NET_BUF_SIMPLE_DEFINE_STATIC(reassembled_data,
					     MIN(BT_ATT_MAX_ATTRIBUTE_LEN,
						 CONFIG_BT_ATT_PREPARE_COUNT * BT_ATT_BUF_SIZE));

		buf = net_buf_slist_get(queue);
		data = net_buf_user_data(buf);
		handle = data->handle;

		LOG_DBG("buf %p handle 0x%04x offset %u", buf, handle, data->offset);

		net_buf_simple_reset(&reassembled_data);

		if (buf->len > net_buf_simple_tailroom(&reassembled_data)) {
			err = BT_ATT_ERR_INVALID_ATTRIBUTE_LEN;
		} else {
			(void)net_buf_simple_add_mem(&reassembled_data, buf->data, buf->len);

			err = exec_write_reassemble(handle, data->offset, queue, &reassembled_data);
		}

		if (err == BT_ATT_ERR_SUCCESS) {
			err = perform_write(chan, BT_ATT_OP_EXEC_WRITE_REQ, handle, data->offset,
					    reassembled_data.data, reassembled_data.len,
					    allow_defer ? &deferred : NULL);
		}

		net_buf_unref(buf);
		if (err != BT_ATT_ERR_SUCCESS) {
			*err_handle = handle;
			return err;
		}

#if defined(CONFIG_BT_GATT_DEFERRED_RSP)
		if (deferred) {
			if (queue != &chan->defer.exec) {
				/* Taken off the queue the bearers share until done */
				chan->defer.exec = *queue;
				sys_slist_init(queue);
			}

			*wait = true;
			return 0U;
		}
#endif /* CONFIG_BT_GATT_DEFERRED_RSP */
	}

	return 0U;
}

static uint8_t att_exec_write_rsp(struct bt_att_chan *chan, uint8_t flags)
{
	bool prepared = !sys_slist_is_empty(&chan->att->prep_queue);
	uint16_t handle = 0U;
	struct net_buf *buf;
	bool wait = false;
	uint8_t err;

	if (flags != BT_ATT_FLAG_EXEC) {
		/* Core v7.0 Vol 3 Part F 3.4.6.3: the prepared values are
		 * discarded, the queue is cleared and the response is sent.
		 */
		net_buf_slist_purge(&chan->att->prep_queue);
		if (prepared) {
			bt_gatt_execute_write_ended(att_chan_get_conn(chan),
						    BT_GATT_EXECUTE_WRITE_CANCELLED, 0U);
		}
		goto rsp;
	}

#if defined(CONFIG_BT_GATT_DEFERRED_RSP)
	err = att_exec_write_run(chan, &chan->att->prep_queue, &handle, &wait,
				 att_exec_write_all_deferred(chan->att));
#else
	err = att_exec_write_run(chan, &chan->att->prep_queue, &handle, &wait, false);
#endif /* CONFIG_BT_GATT_DEFERRED_RSP */
	if (err != BT_ATT_ERR_SUCCESS) {
		/* Core v7.0 Vol 3 Part F 3.4.6.3: the queue is cleared
		 * and only an Error Response is sent.
		 */
		net_buf_slist_purge(&chan->att->prep_queue);
		bt_gatt_execute_write_ended(att_chan_get_conn(chan),
					    BT_GATT_EXECUTE_WRITE_FAILED, err);
		send_err_rsp(chan, BT_ATT_OP_EXEC_WRITE_REQ, handle, err);
		return 0;
	}

	if (wait) {
		/* The response is sent once the last value is written */
		return 0;
	}

	if (prepared) {
		bt_gatt_execute_write_ended(att_chan_get_conn(chan), BT_GATT_EXECUTE_WRITE_WRITTEN,
					    0U);
	}

rsp:
	/* Generate response */
	buf = att_create_rsp_pdu(chan, BT_ATT_OP_EXEC_WRITE_RSP);
	if (!buf) {
		return BT_ATT_ERR_UNLIKELY;
	}

	bt_att_chan_send_rsp(chan, buf);

	return 0;
}

#if defined(CONFIG_BT_GATT_DEFERRED_RSP)
/* Ends a deferred Execute Write, discarding the values left */
static void att_defer_exec_ended(struct bt_att_chan *chan,
				 enum bt_gatt_execute_write_outcome outcome, uint8_t att_err)
{
	bt_dev_lock();
	net_buf_slist_purge(&chan->defer.exec);
	bt_dev_unlock();

	bt_gatt_execute_write_ended(att_chan_get_conn(chan), outcome, att_err);
}

/* The ATT error of the Error Response built for a failed request */
static uint8_t att_defer_rsp_err(const struct bt_att_chan *chan)
{
	const struct bt_att_error_rsp *rsp;

	rsp = (const void *)(chan->defer.rsp->data + sizeof(struct bt_att_hdr));

	return rsp->error;
}

/* Writes the rest of an Execute Write request after a value responded */
static void att_exec_write_cont(struct bt_att_chan *chan)
{
	uint16_t handle = 0U;
	bool wait = false;
	uint8_t err;

	err = att_exec_write_run(chan, &chan->defer.exec, &handle, &wait, true);
	if ((err == BT_ATT_ERR_SUCCESS) && wait) {
		return;
	}

	if (err != BT_ATT_ERR_SUCCESS) {
		/* Core v7.0 Vol 3 Part F 3.4.6.3: the queue is cleared and only
		 * an Error Response is sent.
		 */
		att_err_into(chan->defer.rsp, BT_ATT_OP_EXEC_WRITE_REQ, handle, err);
		att_defer_exec_ended(chan, BT_GATT_EXECUTE_WRITE_FAILED, err);
	} else {
		att_defer_exec_ended(chan, BT_GATT_EXECUTE_WRITE_WRITTEN, 0U);
	}

	att_defer_send(chan);
}
#endif /* CONFIG_BT_GATT_DEFERRED_RSP */

static uint8_t att_exec_write_req(struct bt_att_chan *chan, struct net_buf *buf)
{
	struct bt_att_exec_write_req *req;

	req = (void *)buf->data;

	LOG_DBG("flags 0x%02x", req->flags);

	return att_exec_write_rsp(chan, req->flags);
}
#endif /* CONFIG_BT_ATT_PREPARE_COUNT > 0 */

static uint8_t att_write_cmd(struct bt_att_chan *chan, struct net_buf *buf)
{
	uint16_t handle;

	handle = net_buf_pull_le16(buf);

	LOG_DBG("handle 0x%04x", handle);

	if (perform_write(chan, BT_ATT_OP_WRITE_CMD, handle, 0, buf->data, buf->len, NULL) != 0) {
		/* Nothing we can do here, as this is a write command */
	}

	return 0;
}

#if defined(CONFIG_BT_GATT_CLIENT)
#if defined(CONFIG_BT_ATT_RETRY_ON_SEC_ERR)
static int att_change_security(struct bt_conn *conn, uint8_t err)
{
	bt_security_t sec;

	switch (err) {
	case BT_ATT_ERR_INSUFFICIENT_ENCRYPTION:
		if (conn->sec_level >= BT_SECURITY_L2) {
			return -EALREADY;
		}
		sec = BT_SECURITY_L2;
		break;
	case BT_ATT_ERR_AUTHENTICATION:
		if (conn->sec_level < BT_SECURITY_L2) {
			/* BLUETOOTH SPECIFICATION Version 4.2 [Vol 3, Part C]
			 * page 375:
			 *
			 * If an LTK is not available, the service request
			 * shall be rejected with the error code 'Insufficient
			 * Authentication'.
			 * Note: When the link is not encrypted, the error code
			 * "Insufficient Authentication" does not indicate that
			 * MITM protection is required.
			 */
			sec = BT_SECURITY_L2;
		} else if (conn->sec_level < BT_SECURITY_L3) {
			/* BLUETOOTH SPECIFICATION Version 4.2 [Vol 3, Part C]
			 * page 375:
			 *
			 * If an authenticated pairing is required but only an
			 * unauthenticated pairing has occurred and the link is
			 * currently encrypted, the service request shall be
			 * rejected with the error code 'Insufficient
			 * Authentication'.
			 * Note: When unauthenticated pairing has occurred and
			 * the link is currently encrypted, the error code
			 * 'Insufficient Authentication' indicates that MITM
			 * protection is required.
			 */
			sec = BT_SECURITY_L3;
		} else if (conn->sec_level < BT_SECURITY_L4) {
			/* BLUETOOTH SPECIFICATION Version 4.2 [Vol 3, Part C]
			 * page 375:
			 *
			 * If LE Secure Connections authenticated pairing is
			 * required but LE legacy pairing has occurred and the
			 * link is currently encrypted, the service request
			 * shall be rejected with the error code ''Insufficient
			 * Authentication'.
			 */
			sec = BT_SECURITY_L4;
		} else {
			return -EALREADY;
		}
		break;
	default:
		return -EINVAL;
	}

	return bt_conn_set_security(conn, sec);
}
#endif /* CONFIG_BT_ATT_RETRY_ON_SEC_ERR */

static uint8_t att_error_rsp(struct bt_att_chan *chan, struct net_buf *buf)
{
	struct bt_att_error_rsp *rsp;
	uint8_t err;

	rsp = (void *)buf->data;

	LOG_DBG("request 0x%02x handle 0x%04x error 0x%02x", rsp->request,
		sys_le16_to_cpu(rsp->handle), rsp->error);

	/* Don't retry if there is no req pending or it has been cancelled.
	 *
	 * BLUETOOTH SPECIFICATION Version 5.2 [Vol 3, Part F]
	 * page 1423:
	 *
	 * If an error code is received in the ATT_ERROR_RSP PDU that is not
	 * understood by the client, for example an error code that was reserved
	 * for future use that is now being used in a future version of the
	 * specification, then the ATT_ERROR_RSP PDU shall still be considered to
	 * state that the given request cannot be performed for an unknown reason.
	 */
	if (chan->req == NULL || chan->req->func == NULL || rsp->error == 0U) {
		err = BT_ATT_ERR_UNLIKELY;
		goto done;
	}

	err = rsp->error;

#if defined(CONFIG_BT_ATT_RETRY_ON_SEC_ERR)
	int ret;

	/* Check if error can be handled by elevating security. */
	ret = att_change_security(att_chan_get_conn(chan), err);
	if (ret == 0 || ret == -EBUSY) {
		/* ATT timeout work is normally cancelled in att_handle_rsp.
		 * However retrying is special case, so the timeout shall
		 * be cancelled here.
		 */
		k_work_cancel_delayable(&chan->timeout_work);

		chan->req->retrying = true;
		return 0;
	}
#endif /* CONFIG_BT_ATT_RETRY_ON_SEC_ERR */

done:
	return att_handle_rsp(chan, NULL, 0, err);
}

static uint8_t att_handle_find_info_rsp(struct bt_att_chan *chan,
				     struct net_buf *buf)
{
	LOG_DBG("");

	return att_handle_rsp(chan, buf->data, buf->len, 0);
}

static uint8_t att_handle_find_type_rsp(struct bt_att_chan *chan,
				     struct net_buf *buf)
{
	LOG_DBG("");

	return att_handle_rsp(chan, buf->data, buf->len, 0);
}

static uint8_t att_handle_read_type_rsp(struct bt_att_chan *chan,
				     struct net_buf *buf)
{
	LOG_DBG("");

	return att_handle_rsp(chan, buf->data, buf->len, 0);
}

static uint8_t att_handle_read_rsp(struct bt_att_chan *chan,
				struct net_buf *buf)
{
	LOG_DBG("");

	return att_handle_rsp(chan, buf->data, buf->len, 0);
}

static uint8_t att_handle_read_blob_rsp(struct bt_att_chan *chan,
				     struct net_buf *buf)
{
	LOG_DBG("");

	return att_handle_rsp(chan, buf->data, buf->len, 0);
}

#if defined(CONFIG_BT_GATT_READ_MULTIPLE)
static uint8_t att_handle_read_mult_rsp(struct bt_att_chan *chan,
				     struct net_buf *buf)
{
	LOG_DBG("");

	return att_handle_rsp(chan, buf->data, buf->len, 0);
}

#endif /* CONFIG_BT_GATT_READ_MULTIPLE */

#if defined(CONFIG_BT_GATT_READ_MULT_VAR_LEN)
static uint8_t att_handle_read_mult_vl_rsp(struct bt_att_chan *chan,
					struct net_buf *buf)
{
	LOG_DBG("");

	return att_handle_rsp(chan, buf->data, buf->len, 0);
}
#endif /* CONFIG_BT_GATT_READ_MULT_VAR_LEN */

static uint8_t att_handle_read_group_rsp(struct bt_att_chan *chan,
				      struct net_buf *buf)
{
	LOG_DBG("");

	return att_handle_rsp(chan, buf->data, buf->len, 0);
}

static uint8_t att_handle_write_rsp(struct bt_att_chan *chan,
				 struct net_buf *buf)
{
	LOG_DBG("");

	return att_handle_rsp(chan, buf->data, buf->len, 0);
}

static uint8_t att_handle_prepare_write_rsp(struct bt_att_chan *chan,
					 struct net_buf *buf)
{
	LOG_DBG("");

	return att_handle_rsp(chan, buf->data, buf->len, 0);
}

static uint8_t att_handle_exec_write_rsp(struct bt_att_chan *chan,
				      struct net_buf *buf)
{
	LOG_DBG("");

	return att_handle_rsp(chan, buf->data, buf->len, 0);
}

static uint8_t att_notify(struct bt_att_chan *chan, struct net_buf *buf)
{
	uint16_t handle;

	handle = net_buf_pull_le16(buf);

	LOG_DBG("chan %p handle 0x%04x", chan, handle);

	bt_gatt_notification(chan->att->conn, handle, buf->data, buf->len);

	return 0;
}

/* Confirmation state of one bearer. It is static, because the work item of the
 * waiter can run after the bearer has been freed.
 */
struct att_cfm_slot {
	/* Bearer that uses the slot, or NULL if the slot is free */
	atomic_ptr_t chan;
	struct bt_buf_waiter waiter;
};

static struct att_cfm_slot att_cfm_slots[ATT_CHAN_COUNT];

/* For each buffer of att_pool that holds a confirmation, the slot of the bearer
 * that sends it, indexed by net_buf_id(). The confirmation counts as not sent
 * until att_tx_destroy() clears the entry, which does not use the bearer.
 */
static struct att_cfm_slot *att_cfm_buf_slots[CONFIG_BT_ATT_TX_COUNT];
static struct k_spinlock att_cfm_lock;

static void att_cfm_buf_release(const struct net_buf *buf)
{
	k_spinlock_key_t key = k_spin_lock(&att_cfm_lock);

	att_cfm_buf_slots[net_buf_id(buf)] = NULL;
	k_spin_unlock(&att_cfm_lock, key);
}

static struct att_cfm_slot *att_chan_cfm_slot(const struct bt_att_chan *chan)
{
	ARRAY_FOR_EACH_PTR(att_cfm_slots, slot) {
		if (atomic_ptr_get(&slot->chan) == chan) {
			return slot;
		}
	}

	return NULL;
}

/* Claim a slot for a new bearer. A confirmation of the bearer that used the
 * slot before can still be in a buffer. Its entries in att_cfm_buf_slots are
 * cleared, so that the new bearer does not owe that confirmation.
 */
static void att_cfm_slot_claim(struct bt_att_chan *chan)
{
	ARRAY_FOR_EACH_PTR(att_cfm_slots, slot) {
		if (atomic_ptr_cas(&slot->chan, NULL, chan)) {
			k_spinlock_key_t key = k_spin_lock(&att_cfm_lock);

			ARRAY_FOR_EACH(att_cfm_buf_slots, i) {
				if (att_cfm_buf_slots[i] == slot) {
					att_cfm_buf_slots[i] = NULL;
				}
			}

			k_spin_unlock(&att_cfm_lock, key);
			return;
		}
	}

	__ASSERT(false, "No confirmation slot for chan %p", chan);
}

static void att_cfm_slot_release(struct bt_att_chan *chan)
{
	ARRAY_FOR_EACH_PTR(att_cfm_slots, slot) {
		(void)atomic_ptr_cas(&slot->chan, chan, NULL);
	}
}

/* Returns true from the reception of an indication until the buffer of its
 * confirmation is freed
 */
static bool att_chan_confirm_owed(struct bt_att_chan *chan, const struct att_cfm_slot *slot)
{
	k_spinlock_key_t key = k_spin_lock(&att_cfm_lock);
	bool is_owed = atomic_test_bit(chan->flags, ATT_CONFIRM_WAITING);

	ARRAY_FOR_EACH(att_cfm_buf_slots, i) {
		if (att_cfm_buf_slots[i] == slot) {
			is_owed = true;
		}
	}

	k_spin_unlock(&att_cfm_lock, key);

	return is_owed;
}

/* Send the confirmation that the bearer owes, if a buffer is available.
 * Otherwise the waiter of the bearer's slot waits for a buffer of att_pool, and
 * att_cfm_work_handler() calls this function again.
 */
static void att_chan_confirm_send(struct bt_att_chan *chan, struct att_cfm_slot *slot)
{
	k_spinlock_key_t key;
	struct net_buf *buf;

	buf = bt_buf_waiter_alloc(&att_pool_waiters, &slot->waiter, &att_pool);
	if (buf == NULL) {
		LOG_DBG("chan %p waits for a buffer for its confirmation", chan);
		return;
	}

	key = k_spin_lock(&att_cfm_lock);
	att_cfm_buf_slots[net_buf_id(buf)] = slot;
	atomic_clear_bit(chan->flags, ATT_CONFIRM_WAITING);
	k_spin_unlock(&att_cfm_lock, key);

	att_rsp_pdu_init(chan, buf, BT_ATT_OP_CONFIRM);
	bt_att_chan_send_rsp(chan, buf);
}

static void att_cfm_work_handler(struct k_work *work)
{
	struct bt_buf_waiter *waiter = CONTAINER_OF(work, struct bt_buf_waiter, work);
	struct att_cfm_slot *slot = CONTAINER_OF(waiter, struct att_cfm_slot, waiter);
	struct bt_att_chan *chan;

	/* att_chan_free() removes the bearer from the slot while it holds the
	 * host lock (bt_dev_lock()), before it frees the bearer. So the bearer
	 * cannot be freed while this handler holds the lock. If the slot
	 * belongs to a new bearer, att_chan_detach() has already freed any
	 * buffer that was given to the waiter for the old bearer.
	 */
	bt_dev_lock();

	chan = atomic_ptr_get(&slot->chan);
	if (chan != NULL && atomic_test_bit(chan->flags, ATT_CONNECTED) &&
	    atomic_test_bit(chan->flags, ATT_CONFIRM_WAITING)) {
		att_chan_confirm_send(chan, slot);
	}

	bt_dev_unlock();
}

static void att_cfm_slots_init(void)
{
	ARRAY_FOR_EACH_PTR(att_cfm_slots, slot) {
		bt_buf_waiter_init(&slot->waiter, att_cfm_work_handler);
	}
}

static void att_chan_confirm_cancel(struct bt_att_chan *chan)
{
	struct att_cfm_slot *slot = att_chan_cfm_slot(chan);

	if (slot != NULL) {
		bt_buf_waiter_cancel(&att_pool_waiters, &slot->waiter);
	}
}

static uint8_t att_indicate(struct bt_att_chan *chan, struct net_buf *buf)
{
	struct att_cfm_slot *slot = att_chan_cfm_slot(chan);
	uint16_t handle;

	__ASSERT_NO_MSG(slot != NULL);

	if (att_chan_confirm_owed(chan, slot)) {
		/* Core v6.3 Vol 3 Part F 3.3.2: the peer must not send another
		 * indication on the bearer before it has received the
		 * confirmation, and the confirmation has not been sent yet
		 */
		LOG_WRN("Indication from %s before the previous one was confirmed, disconnecting",
			bt_conn_dst_str(chan->att->conn));
		att_disconnect(chan);
		return 0;
	}

	handle = net_buf_pull_le16(buf);

	LOG_DBG("chan %p handle 0x%04x", chan, handle);

	bt_gatt_notification(chan->att->conn, handle, buf->data, buf->len);

	atomic_set_bit(chan->flags, ATT_CONFIRM_WAITING);
	att_chan_confirm_send(chan, slot);

	return 0;
}

static uint8_t att_notify_mult(struct bt_att_chan *chan, struct net_buf *buf)
{
	LOG_DBG("chan %p", chan);

	bt_gatt_mult_notification(chan->att->conn, buf->data, buf->len);

	return 0;
}
#else
static void att_cfm_buf_release(const struct net_buf *buf)
{
	ARG_UNUSED(buf);
}

static void att_cfm_slot_claim(struct bt_att_chan *chan)
{
	ARG_UNUSED(chan);
}

static void att_cfm_slot_release(struct bt_att_chan *chan)
{
	ARG_UNUSED(chan);
}

static void att_cfm_slots_init(void)
{
}

static void att_chan_confirm_cancel(struct bt_att_chan *chan)
{
	ARG_UNUSED(chan);
}
#endif /* CONFIG_BT_GATT_CLIENT */

static uint8_t att_confirm(struct bt_att_chan *chan, struct net_buf *buf)
{
	LOG_DBG("");

	return att_handle_rsp(chan, buf->data, buf->len, 0);
}

static const struct att_handler {
	uint8_t       op;
	uint8_t       expect_len;
	att_type_t type;
	uint8_t       (*func)(struct bt_att_chan *chan, struct net_buf *buf);
} handlers[] = {
	{ BT_ATT_OP_MTU_REQ,
		sizeof(struct bt_att_exchange_mtu_req),
		ATT_REQUEST,
		att_mtu_req },
	{ BT_ATT_OP_FIND_INFO_REQ,
		sizeof(struct bt_att_find_info_req),
		ATT_REQUEST,
		att_find_info_req },
	{ BT_ATT_OP_FIND_TYPE_REQ,
		sizeof(struct bt_att_find_type_req),
		ATT_REQUEST,
		att_find_type_req },
	{ BT_ATT_OP_READ_TYPE_REQ,
		sizeof(struct bt_att_read_type_req),
		ATT_REQUEST,
		att_read_type_req },
	{ BT_ATT_OP_READ_REQ,
		sizeof(struct bt_att_read_req),
		ATT_REQUEST,
		att_read_req },
	{ BT_ATT_OP_READ_BLOB_REQ,
		sizeof(struct bt_att_read_blob_req),
		ATT_REQUEST,
		att_read_blob_req },
#if defined(CONFIG_BT_GATT_READ_MULTIPLE)
	{ BT_ATT_OP_READ_MULT_REQ,
		BT_ATT_READ_MULT_MIN_LEN_REQ,
		ATT_REQUEST,
		att_read_mult_req },
#endif /* CONFIG_BT_GATT_READ_MULTIPLE */
#if defined(CONFIG_BT_GATT_READ_MULT_VAR_LEN)
	{ BT_ATT_OP_READ_MULT_VL_REQ,
		BT_ATT_READ_MULT_MIN_LEN_REQ,
		ATT_REQUEST,
		att_read_mult_vl_req },
#endif /* CONFIG_BT_GATT_READ_MULT_VAR_LEN */
	{ BT_ATT_OP_READ_GROUP_REQ,
		sizeof(struct bt_att_read_group_req),
		ATT_REQUEST,
		att_read_group_req },
	{ BT_ATT_OP_WRITE_REQ,
		sizeof(struct bt_att_write_req),
		ATT_REQUEST,
		att_write_req },
#if CONFIG_BT_ATT_PREPARE_COUNT > 0
	{ BT_ATT_OP_PREPARE_WRITE_REQ,
		sizeof(struct bt_att_prepare_write_req),
		ATT_REQUEST,
		att_prepare_write_req },
	{ BT_ATT_OP_EXEC_WRITE_REQ,
		sizeof(struct bt_att_exec_write_req),
		ATT_REQUEST,
		att_exec_write_req },
#endif /* CONFIG_BT_ATT_PREPARE_COUNT > 0 */
	{ BT_ATT_OP_CONFIRM,
		0,
		ATT_CONFIRMATION,
		att_confirm },
	{ BT_ATT_OP_WRITE_CMD,
		sizeof(struct bt_att_write_cmd),
		ATT_COMMAND,
		att_write_cmd },
#if defined(CONFIG_BT_GATT_CLIENT)
	{ BT_ATT_OP_ERROR_RSP,
		sizeof(struct bt_att_error_rsp),
		ATT_RESPONSE,
		att_error_rsp },
	{ BT_ATT_OP_MTU_RSP,
		sizeof(struct bt_att_exchange_mtu_rsp),
		ATT_RESPONSE,
		att_mtu_rsp },
	{ BT_ATT_OP_FIND_INFO_RSP,
		sizeof(struct bt_att_find_info_rsp),
		ATT_RESPONSE,
		att_handle_find_info_rsp },
	{ BT_ATT_OP_FIND_TYPE_RSP,
		sizeof(struct bt_att_handle_group),
		ATT_RESPONSE,
		att_handle_find_type_rsp },
	{ BT_ATT_OP_READ_TYPE_RSP,
		sizeof(struct bt_att_read_type_rsp),
		ATT_RESPONSE,
		att_handle_read_type_rsp },
	{ BT_ATT_OP_READ_RSP,
		0,
		ATT_RESPONSE,
		att_handle_read_rsp },
	{ BT_ATT_OP_READ_BLOB_RSP,
		0,
		ATT_RESPONSE,
		att_handle_read_blob_rsp },
#if defined(CONFIG_BT_GATT_READ_MULTIPLE)
	{ BT_ATT_OP_READ_MULT_RSP,
		0,
		ATT_RESPONSE,
		att_handle_read_mult_rsp },
#endif /* CONFIG_BT_GATT_READ_MULTIPLE */
#if defined(CONFIG_BT_GATT_READ_MULT_VAR_LEN)
	{ BT_ATT_OP_READ_MULT_VL_RSP,
		sizeof(struct bt_att_read_mult_vl_rsp),
		ATT_RESPONSE,
		att_handle_read_mult_vl_rsp },
#endif /* CONFIG_BT_GATT_READ_MULT_VAR_LEN */
	{ BT_ATT_OP_READ_GROUP_RSP,
		sizeof(struct bt_att_read_group_rsp),
		ATT_RESPONSE,
		att_handle_read_group_rsp },
	{ BT_ATT_OP_WRITE_RSP,
		0,
		ATT_RESPONSE,
		att_handle_write_rsp },
	{ BT_ATT_OP_PREPARE_WRITE_RSP,
		sizeof(struct bt_att_prepare_write_rsp),
		ATT_RESPONSE,
		att_handle_prepare_write_rsp },
	{ BT_ATT_OP_EXEC_WRITE_RSP,
		0,
		ATT_RESPONSE,
		att_handle_exec_write_rsp },
	{ BT_ATT_OP_NOTIFY,
		sizeof(struct bt_att_notify),
		ATT_NOTIFICATION,
		att_notify },
	{ BT_ATT_OP_INDICATE,
		sizeof(struct bt_att_indicate),
		ATT_INDICATION,
		att_indicate },
	{ BT_ATT_OP_NOTIFY_MULT,
		sizeof(struct bt_att_notify_mult),
		ATT_NOTIFICATION,
		att_notify_mult },
#endif /* CONFIG_BT_GATT_CLIENT */
};

static att_type_t att_op_get_type(uint8_t op)
{
	switch (op) {
	case BT_ATT_OP_MTU_REQ:
	case BT_ATT_OP_FIND_INFO_REQ:
	case BT_ATT_OP_FIND_TYPE_REQ:
	case BT_ATT_OP_READ_TYPE_REQ:
	case BT_ATT_OP_READ_REQ:
	case BT_ATT_OP_READ_BLOB_REQ:
	case BT_ATT_OP_READ_MULT_REQ:
	case BT_ATT_OP_READ_MULT_VL_REQ:
	case BT_ATT_OP_READ_GROUP_REQ:
	case BT_ATT_OP_WRITE_REQ:
	case BT_ATT_OP_PREPARE_WRITE_REQ:
	case BT_ATT_OP_EXEC_WRITE_REQ:
		return ATT_REQUEST;
	case BT_ATT_OP_CONFIRM:
		return ATT_CONFIRMATION;
	case BT_ATT_OP_WRITE_CMD:
		return ATT_COMMAND;
	case BT_ATT_OP_ERROR_RSP:
	case BT_ATT_OP_MTU_RSP:
	case BT_ATT_OP_FIND_INFO_RSP:
	case BT_ATT_OP_FIND_TYPE_RSP:
	case BT_ATT_OP_READ_TYPE_RSP:
	case BT_ATT_OP_READ_RSP:
	case BT_ATT_OP_READ_BLOB_RSP:
	case BT_ATT_OP_READ_MULT_RSP:
	case BT_ATT_OP_READ_MULT_VL_RSP:
	case BT_ATT_OP_READ_GROUP_RSP:
	case BT_ATT_OP_WRITE_RSP:
	case BT_ATT_OP_PREPARE_WRITE_RSP:
	case BT_ATT_OP_EXEC_WRITE_RSP:
		return ATT_RESPONSE;
	case BT_ATT_OP_NOTIFY:
	case BT_ATT_OP_NOTIFY_MULT:
		return ATT_NOTIFICATION;
	case BT_ATT_OP_INDICATE:
		return ATT_INDICATION;
	}

	if (op & ATT_CMD_MASK) {
		return ATT_COMMAND;
	}

	return ATT_UNKNOWN;
}

/* Largest ATT PDU accepted on a bearer. A PDU is at most ATT_MTU octets long,
 * which is at most the local Rx MTU that the bearer may negotiate. L2CAP Basic
 * mode on the unenhanced LE bearer does not enforce any MTU, so this is also
 * the bound on what is copied out of a received PDU into the ATT buffers.
 */
static uint16_t att_chan_max_rx_pdu(struct bt_att_chan *att_chan)
{
	if (bt_att_is_enhanced(att_chan) || att_chan_is_br(att_chan)) {
		return att_chan_get_rx_mtu(att_chan);
	}

	return BT_LOCAL_ATT_MTU_UATT;
}

/* Count one more buffer of att_rsp_pool as holding a response of the slot.
 * Returns false if the slot has no buffer left.
 */
static bool att_rsp_slot_buf_take(struct att_rsp_slot *slot)
{
	atomic_val_t away;

	do {
		away = atomic_get(&slot->bufs_away);
		if (away == ATT_RSP_SLOT_BUF_COUNT) {
			return false;
		}
	} while (!atomic_cas(&slot->bufs_away, away, away + 1));

	return true;
}

/* Allocate the buffer for the response to a request before the request is
 * processed, so that every processed request gets a response. The buffer is
 * one of the connection's buffers of att_rsp_pool if one is free, and otherwise
 * a buffer of att_pool. Returns false if neither is available.
 */
static bool att_chan_rsp_buf_secure(struct bt_att_chan *chan)
{
	struct att_rsp_slot *slot = chan->att->rsp_slot;
	struct net_buf *buf;

	if (att_rsp_slot_buf_take(slot)) {
		/* att_rsp_pool has ATT_RSP_SLOT_BUF_COUNT buffers per slot, and
		 * this slot used fewer
		 */
		buf = net_buf_alloc(&att_rsp_pool, K_NO_WAIT);
		__ASSERT_NO_MSG(buf != NULL);
		att_rsp_buf_slots[net_buf_id(buf)] = slot;
		atomic_set_bit_to(att_rsp_buf_is_uatt, net_buf_id(buf), !bt_att_is_enhanced(chan));
	} else {
		/* The buffers of earlier responses have not been freed yet */
		buf = net_buf_alloc(&att_pool, K_NO_WAIT);
		if (buf == NULL) {
			return false;
		}
	}

	chan->rsp_buf = buf;

	return true;
}

/* Return the buffer of a response that a handler drops to send an Error Response
 * instead, which is then sent in the same buffer. Unreferencing the buffer would
 * not make a buffer of att_pool available again at once, see att_tx_destroy().
 */
static void att_rsp_pdu_put_back(struct bt_att_chan *chan, struct net_buf **rsp)
{
	struct net_buf *buf = net_buf_take(rsp);

	net_buf_drop(&buf->frags);
	net_buf_reset(buf);
	chan->rsp_buf = buf;
}

static int bt_att_recv(struct bt_l2cap_chan *chan, struct net_buf *buf)
{
	struct bt_att_chan *att_chan = ATT_CHAN(chan);
	struct bt_conn *conn = att_chan_get_conn(att_chan);
	struct bt_att_hdr *hdr;
	const struct att_handler *handler;
	uint8_t err;
	size_t i;

	if (buf->len < sizeof(*hdr)) {
		LOG_ERR("Too small ATT PDU received");
		return 0;
	}

	hdr = net_buf_pull_mem(buf, sizeof(*hdr));
	LOG_DBG("Received ATT chan %p code 0x%02x len %zu", att_chan, hdr->code,
		net_buf_frags_len(buf));

	if (conn->state != BT_CONN_CONNECTED) {
		LOG_DBG("not connected: conn %p state %u", conn, conn->state);
		return 0;
	}

	if (!att_chan->att) {
		LOG_DBG("Ignore recv on detached ATT chan");
		return 0;
	}

#if defined(CONFIG_BT_GATT_DEFERRED_RSP)
	/* Enforced before the handler lookup, so that a request whose handler
	 * is compiled out (e.g. Prepare Write with CONFIG_BT_ATT_PREPARE_COUNT
	 * 0) is still rejected instead of taking the no-handler path below.
	 */
	if ((att_op_get_type(hdr->code) == ATT_REQUEST) && att_chan->defer.serving) {
		/* A client may only have one outstanding request per bearer */
		LOG_WRN("Request 0x%02x while 0x%02x is deferred", hdr->code, att_chan->defer.op);
		if (IS_ENABLED(CONFIG_BT_EATT) && bt_att_is_enhanced(att_chan)) {
			/* Only this bearer is closed, the others stay */
			att_defer_drop(att_chan);
			if (bt_l2cap_chan_disconnect(att_chan_get_l2cap(att_chan)) != 0) {
				att_disconnect(att_chan);
			}
		} else {
			att_disconnect(att_chan);
		}

		return 0;
	}
#endif /* CONFIG_BT_GATT_DEFERRED_RSP */

	if (att_op_needs_rsp(hdr->code) && !att_chan_rsp_buf_secure(att_chan)) {
		/* The buffer of the previous response has not been freed and
		 * att_pool is empty. Rather than process the request and leave
		 * it without a response, this implementation does not process
		 * the request and disconnects.
		 */
		LOG_WRN("No buffer for a response to %s, disconnecting", bt_conn_dst_str(conn));
		att_disconnect(att_chan);
		return 0;
	}

	for (i = 0, handler = NULL; i < ARRAY_SIZE(handlers); i++) {
		if (hdr->code == handlers[i].op) {
			handler = &handlers[i];
			break;
		}
	}

	if (!handler) {
		LOG_WRN("Unhandled ATT code 0x%02x", hdr->code);
		if (att_op_get_type(hdr->code) != ATT_COMMAND &&
		    att_op_get_type(hdr->code) != ATT_INDICATION) {
			send_err_rsp(att_chan, hdr->code, 0,
				     BT_ATT_ERR_NOT_SUPPORTED);
		}
		goto out;
	}

	if (buf->len < handler->expect_len) {
		LOG_ERR("Invalid len %u for code 0x%02x", buf->len, hdr->code);
		err = BT_ATT_ERR_INVALID_PDU;
	} else if (buf->len + sizeof(*hdr) > att_chan_max_rx_pdu(att_chan)) {
		LOG_WRN("Too long ATT PDU (%zu) received for code 0x%02x",
			buf->len + sizeof(*hdr), hdr->code);
		err = BT_ATT_ERR_INVALID_PDU;
	} else {
		err = handler->func(att_chan, buf);
	}

	if (handler->type == ATT_REQUEST && err) {
		LOG_DBG("ATT error 0x%02x", err);
		send_err_rsp(att_chan, hdr->code, 0, err);
	}

out:
	/* Free the response buffer if the handler did not use it */
	net_buf_drop(&att_chan->rsp_buf);

	return 0;
}

/* Runs when the buffer of att_rsp_pool that held a response on the unenhanced
 * bearer has been freed, see att_rsp_destroy(). It lets the bearer send its next
 * queued PDU, as att_on_sent_cb() does for the PDUs in buffers of att_pool.
 */
static void att_rsp_work_handler(struct k_work *work)
{
	struct att_rsp_slot *slot = CONTAINER_OF(work, struct att_rsp_slot, work);
	struct bt_att_chan *chan;

	/* att_chan_free() clears the pointer while it holds the host lock
	 * (bt_dev_lock()), before it frees the bearer. So the bearer cannot be
	 * freed while this handler holds the lock.
	 */
	bt_dev_lock();

	chan = atomic_ptr_get(&slot->uatt_chan);
	if (atomic_test_and_clear_bit(slot->flags, ATT_RSP_SLOT_UATT_SENT) && chan != NULL &&
	    atomic_test_bit(chan->flags, ATT_CONNECTED)) {
		bt_att_sent(att_chan_get_l2cap(chan));
	}

	bt_dev_unlock();
}

/* Get the Unenhanced ATT bearer: the LE fixed channel or the BR/EDR channel */
static struct bt_att_chan *att_get_uatt_chan(struct bt_conn *conn)
{
	struct bt_l2cap_chan *chan;

	if (IS_ENABLED(CONFIG_BT_ATT_BR) && bt_conn_is_br(conn)) {
		struct bt_att_chan *found = NULL;

		/* Application threads get here too, while the Bluetooth
		 * workqueue adds and removes channels under the host lock
		 */
		bt_dev_lock();

		SYS_SLIST_FOR_EACH_CONTAINER(&conn->channels, chan, node) {
			if (chan->ops == &att_chan_ops) {
				found = ATT_CHAN(chan);
				break;
			}
		}

		bt_dev_unlock();

		return found;
	}

	chan = bt_l2cap_le_lookup_rx_cid(conn, BT_L2CAP_CID_ATT);
	if (chan == NULL) {
		return NULL;
	}

	return ATT_CHAN(chan);
}

/* Disconnect processing frees a bearer only after L2CAP has taken it off the
 * connection and att_chan_detach() off the ATT context, both under the host
 * lock, and the ATT context only after its last bearer. A thread other than
 * the RX workqueue holds the host lock from calling this until it is done with
 * the returned context, so that neither can be freed meanwhile.
 */
static struct bt_att *att_get(struct bt_conn *conn)
{
	struct bt_att_chan *att_chan;

	if (conn->state != BT_CONN_CONNECTED) {
		LOG_WRN("Not connected");
		return NULL;
	}

	att_chan = att_get_uatt_chan(conn);
	if (att_chan == NULL) {
		if (bt_conn_is_br(conn)) {
			/* The ATT bearer is optional on BR/EDR */
			LOG_DBG("No ATT channel on BR/EDR conn %p", conn);
		} else {
			LOG_ERR("Unable to find ATT channel");
		}

		return NULL;
	}

	if (!atomic_test_bit(att_chan->flags, ATT_CONNECTED)) {
		LOG_ERR("ATT channel not connected");
		return NULL;
	}

	return att_chan->att;
}

/* Find a bearer that the PDU fits in. Called with the host lock held, see
 * att_get().
 */
static struct bt_att_chan *att_pdu_chan(struct bt_conn *conn, uint8_t op, size_t len)
{
	struct bt_att *att;
	struct bt_att_chan *chan, *tmp;

	att = att_get(conn);
	if (att == NULL) {
		return NULL;
	}

	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&att->chans, chan, tmp, node) {
		if (len + sizeof(op) <= bt_att_mtu(chan)) {
			return chan;
		}
	}

	LOG_WRN("No ATT channel for MTU %zu", len + sizeof(op));

	return NULL;
}

/* Called with the host lock held, see att_get(). */
static bool att_notification_needs_slot(struct bt_conn *conn, uint8_t op)
{
	struct bt_att_chan *chan;

	if (!IS_ENABLED(CONFIG_BT_GATT_CLIENT) || att_op_get_type(op) != ATT_NOTIFICATION) {
		return false;
	}

	chan = att_get_uatt_chan(conn);
	if (chan == NULL || att_chan_is_br(chan) ||
	    atomic_test_bit(chan->flags, ATT_MTU_EXCHANGE_DONE)) {
		return false;
	}

	if (op == BT_ATT_OP_NOTIFY_MULT) {
		/* A batch can be accepted now and flushed during a later exchange. */
		return true;
	}

	return atomic_test_bit(chan->flags, ATT_MTU_REQ_SENT);
}

struct net_buf *bt_att_create_pdu(struct bt_conn *conn, uint8_t op, size_t len)
{
	struct bt_att_chan *chan;
	struct bt_att_req *held = NULL;
	struct net_buf *buf;
	bool needs_slot;

	/* This allocator should _not_ be used for RSPs. */

	/* Look for a bearer first, so as not to wait for a buffer that
	 * nothing can send
	 */
	bt_dev_lock();
	chan = att_pdu_chan(conn, op, len);
	needs_slot = chan != NULL && att_notification_needs_slot(conn, op);
	bt_dev_unlock();

	if (chan == NULL) {
		return NULL;
	}

	/* Reserve the slot before the buffer so a notification held during an
	 * MTU exchange leaves room for the RX path to respond to the peer.
	 */
	if (needs_slot) {
		held = bt_att_req_alloc(BT_ATT_TIMEOUT);
		if (held == NULL) {
			LOG_DBG("No slot to hold a notification during the MTU exchange");
			return NULL;
		}
	}

	/* The allocation may wait, so it is done without the host lock */
	buf = att_pdu_alloc(op);
	if (buf == NULL) {
		if (held != NULL) {
			bt_att_req_free(held);
		}

		return NULL;
	}

	/* The bearer, the exchange or the connection may have gone while the
	 * allocations waited
	 */
	bt_dev_lock();

	chan = att_pdu_chan(conn, op, len);
	if (chan != NULL) {
		att_pdu_init(chan, buf, op);

		if (held != NULL && !att_notification_needs_slot(conn, op)) {
			bt_att_req_free(held);
			held = NULL;
		}

		att_get_tx_meta_data(buf)->held = held;
	}

	bt_dev_unlock();

	if (chan == NULL) {
		net_buf_unref(buf);
		if (held != NULL) {
			bt_att_req_free(held);
		}

		return NULL;
	}

	return buf;
}

static struct net_buf *att_create_rsp_pdu(struct bt_att_chan *chan, uint8_t op)
{
	struct net_buf *buf;

	/* bt_att_recv() allocated the buffer before it called the handler. The
	 * buffer is missing only if the bearer has been detached since then.
	 */
	buf = net_buf_take(&chan->rsp_buf);
	if (buf == NULL) {
		LOG_DBG("No response buffer for op 0x%02x", op);
		return NULL;
	}

	att_rsp_pdu_init(chan, buf, op);

	return buf;
}

#if defined(CONFIG_BT_GATT_DEFERRED_RSP)
/* Records the response of a single-value request. Runs under the host lock. */
static int att_defer_record_rsp(struct bt_att_chan *chan, uint32_t id, uint8_t att_err,
				const void *data, uint16_t len)
{
	uint8_t rsp_op;

	if (chan->defer.id != id) {
		return -EINVAL;
	}

	rsp_op = (att_err != 0U) ? BT_ATT_OP_ERROR_RSP : att_defer_rsp_op(chan->defer.op);
	if (att_defer_fill(chan, chan->defer.rsp, rsp_op, att_err, data, len) != 0) {
		/* The response cannot be built: fail the request instead */
		att_err_into(chan->defer.rsp, chan->defer.op, chan->defer.handle,
			     BT_ATT_ERR_UNLIKELY);
		att_err = BT_ATT_ERR_UNLIKELY;
	}

	chan->defer.failed = (att_err != 0U);
	chan->defer.responded = true;

	return 0;
}

/* Continues a deferred request with the response recorded for it */
static void att_defer_cont_work_handler(struct k_work *work)
{
	struct bt_att_chan *chan = CONTAINER_OF(work, struct bt_att_chan, defer.cont_work);
	uint8_t op;
	bool failed;

	bt_dev_lock();

	if (!chan->defer.responded) {
		/* Dropped with its bearer */
		bt_dev_unlock();

		return;
	}

	/* The response is taken up here, so a second one is refused. */
	op = chan->defer.op;
	failed = chan->defer.failed;
	chan->defer.responded = false;
	chan->defer.id = BT_GATT_DEFERRED_REQ_ID_NONE;

	bt_dev_unlock();

	if (failed) {
#if CONFIG_BT_ATT_PREPARE_COUNT > 0
		/* A rejected value of an Execute Write discards the values left */
		if (op == BT_ATT_OP_EXEC_WRITE_REQ) {
			att_defer_exec_ended(chan, BT_GATT_EXECUTE_WRITE_FAILED,
					     att_defer_rsp_err(chan));
		}
#endif /* CONFIG_BT_ATT_PREPARE_COUNT > 0 */

		att_defer_send(chan);

		return;
	}

#if CONFIG_BT_ATT_PREPARE_COUNT > 0
	if (chan->defer.prep != NULL) {
		/* Accepted: queue the value at its arrival place */
		att_prep_queue_insert(chan->att, net_buf_take(&chan->defer.prep));
	}

	if (op == BT_ATT_OP_EXEC_WRITE_REQ) {
		att_exec_write_cont(chan);

		return;
	}
#endif /* CONFIG_BT_ATT_PREPARE_COUNT > 0 */

#if defined(ATT_READ_MULT_SUPPORT)
	if (att_defer_op_is_mult(op)) {
		att_read_mult_cont(chan);

		return;
	}
#endif /* ATT_READ_MULT_SUPPORT */

	att_defer_send(chan);
}

struct defer_find_data {
	uint32_t id;
	struct bt_att_chan *chan;
};

static void att_defer_find_cb(struct bt_conn *conn, void *data)
{
	struct defer_find_data *find = data;
	struct bt_att_chan *uatt;

	if ((find->chan != NULL) || (conn->state != BT_CONN_CONNECTED)) {
		return;
	}

	/* Not att_get(): it logs an error for a bearer that is not connected yet */
	uatt = att_get_uatt_chan(conn);
	if ((uatt != NULL) && atomic_test_bit(uatt->flags, ATT_CONNECTED)) {
		find->chan = att_defer_find(uatt->att, find->id);
	}
}

/* Finds the bearer waiting on a deferred request id, on any connection */
static struct bt_att_chan *att_defer_lookup(uint32_t id)
{
	struct defer_find_data find = { .id = id, .chan = NULL };

	if (id == BT_GATT_DEFERRED_REQ_ID_NONE) {
		return NULL;
	}

	bt_conn_foreach(BT_CONN_TYPE_LE | BT_CONN_TYPE_BR, att_defer_find_cb, &find);

	return find.chan;
}

/* Records the response of a deferred request and continues it on cont_work. */
static int att_defer_rsp(uint32_t id, uint8_t att_err, const void *data, uint16_t len)
{
	struct bt_att_chan *chan;
	int err;
	int ret;

	if ((data == NULL) && (len != 0U)) {
		return -EINVAL;
	}

	bt_dev_lock();

	chan = att_defer_lookup(id);
	if (chan == NULL) {
		bt_dev_unlock();

		return -EINVAL;
	}

	if (chan->defer.responded) {
		bt_dev_unlock();

		return -EINVAL;
	}

#if defined(ATT_READ_MULT_SUPPORT)
	if (att_defer_op_is_mult(chan->defer.op)) {
		err = att_read_mult_record_rsp(chan, id, att_err, data, len);
	} else {
		err = att_defer_record_rsp(chan, id, att_err, data, len);
	}
#else
	err = att_defer_record_rsp(chan, id, att_err, data, len);
#endif /* ATT_READ_MULT_SUPPORT */

	if (err == 0) {
		ret = bt_work_submit(&chan->defer.cont_work);
		if (ret < 0) {
			LOG_ERR("Could not submit cont_work (err %d)", ret);
		}
	}

	bt_dev_unlock();

	return err;
}

int bt_att_rsp(uint32_t id, const void *data, uint16_t len)
{
	return att_defer_rsp(id, 0U, data, len);
}

int bt_att_rsp_error(uint32_t id, uint8_t att_err)
{
	if (att_err == 0U) {
		return -EINVAL;
	}

	return att_defer_rsp(id, att_err, NULL, 0U);
}
#endif /* CONFIG_BT_GATT_DEFERRED_RSP */

static void att_reset(struct bt_att *att)
{
#if CONFIG_BT_ATT_PREPARE_COUNT > 0
	/* Discard queued buffers */
	net_buf_slist_purge(&att->prep_queue);
#endif /* CONFIG_BT_ATT_PREPARE_COUNT > 0 */

#if defined(CONFIG_BT_EATT)
	struct k_work_sync sync;

	(void)k_work_cancel_delayable_sync(&att->eatt.connection_work, &sync);
#endif /* CONFIG_BT_EATT */

	net_buf_fifo_purge(&att->tx_queue);

	/* Notify pending requests */
	while (!sys_slist_is_empty(&att->reqs)) {
		struct bt_att_req *req;
		sys_snode_t *node;

		node = sys_slist_get_not_empty(&att->reqs);
		req = CONTAINER_OF(node, struct bt_att_req, node);
		if (req->func) {
			req->func(att->conn, -ECONNRESET, NULL, 0,
				  req->user_data);
		}

		bt_att_req_free(req);
	}

	/* FIXME: `att->conn` is not reference counted. Consider using `bt_conn_ref`
	 * and `bt_conn_unref` to follow convention.
	 */
	att->conn = NULL;
	(void)atomic_ptr_clear(&att->rsp_slot->att);
	k_mem_slab_free(&att_slab, (void *)att);
}

static void att_chan_detach(struct bt_att_chan *chan)
{
	LOG_DBG("chan %p", chan);

	/* Lookups on other threads walk the bearers under the host lock */
	bt_dev_lock();
	sys_slist_find_and_remove(&chan->att->chans, &chan->node);
	bt_dev_unlock();

	/* Release pending buffers */
	net_buf_fifo_purge(&chan->tx_queue);

	/* Nothing held back is sent on a bearer that is going away */
	atomic_clear_bit(chan->flags, ATT_MTU_REQ_SENT);

	if (chan->req) {
		/* Notify outstanding request */
		att_handle_rsp(chan, NULL, 0, -ECONNRESET);
	}

#if defined(CONFIG_BT_GATT_DEFERRED_RSP)
	/* A deferred response cannot be sent on this bearer any more */
	att_defer_drop(chan);
#endif /* CONFIG_BT_GATT_DEFERRED_RSP */

	bt_dev_lock();
	chan->att = NULL;
	atomic_clear_bit(chan->flags, ATT_CONNECTED);
	bt_dev_unlock();

	/* Free the response buffer and the queued PDUs. A request handler on
	 * another thread may still hold the response buffer (see
	 * bt_att_recv()) or queue its response (see bt_att_chan_send_rsp()).
	 */
	net_buf_drop(&chan->rsp_buf);
	net_buf_fifo_purge(&chan->tx_queue);
	att_chan_confirm_cancel(chan);
}

static void att_timeout(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct bt_att_chan *chan = CONTAINER_OF(dwork, struct bt_att_chan, timeout_work);

	LOG_ERR("ATT Timeout for device %s. Disconnecting...",
		bt_conn_dst_str(chan->att->conn));

	/* BLUETOOTH SPECIFICATION Version 4.2 [Vol 3, Part F] page 480:
	 *
	 * A transaction not completed within 30 seconds shall time out. Such a
	 * transaction shall be considered to have failed and the local higher
	 * layers shall be informed of this failure. No more attribute protocol
	 * requests, commands, indications or notifications shall be sent to the
	 * target device on this ATT Bearer.
	 */

	/* The timeout state is local and can block new ATT operations, but does not affect the
	 * remote side. Disconnecting the GATT connection upon ATT timeout simplifies error handling
	 * for developers. This reduces rare failure conditions to a common one, allowing developers
	 * to handle unexpected disconnections without needing special cases for ATT timeouts.
	 */
	att_disconnect(chan);
}

static struct bt_att_chan *att_get_fixed_chan(struct bt_conn *conn)
{
	struct bt_l2cap_chan *chan;

	chan = bt_l2cap_le_lookup_tx_cid(conn, BT_L2CAP_CID_ATT);
	__ASSERT(chan, "No ATT channel found");

	return ATT_CHAN(chan);
}

static void att_chan_attach(struct bt_att *att, struct bt_att_chan *chan)
{
	LOG_DBG("att %p chan %p flags %lu", att, chan, atomic_get(chan->flags));

	/* Lookups on other threads walk the bearers under the host lock */
	bt_dev_lock();

	if (sys_slist_is_empty(&att->chans)) {
		/* Init general queues when attaching the first channel */
		k_fifo_init(&att->tx_queue);
#if CONFIG_BT_ATT_PREPARE_COUNT > 0
		sys_slist_init(&att->prep_queue);
#endif
	}

	sys_slist_prepend(&att->chans, &chan->node);

	bt_dev_unlock();
}

static void bt_att_connected(struct bt_l2cap_chan *chan)
{
	struct bt_att_chan *att_chan = ATT_CHAN(chan);

	LOG_DBG("chan %p cid 0x%04x", chan, att_chan_get_tx_cid(att_chan));

	atomic_set_bit(att_chan->flags, ATT_CONNECTED);

	att_chan_mtu_updated(att_chan);

	k_work_init_delayable(&att_chan->timeout_work, att_timeout);

#if defined(CONFIG_BT_GATT_DEFERRED_RSP)
	k_work_init(&att_chan->defer.cont_work, att_defer_cont_work_handler);
#endif /* CONFIG_BT_GATT_DEFERRED_RSP */

	bt_gatt_connected(att_chan_get_conn(att_chan));

#if defined(CONFIG_BT_ATT_BR)
	if (att_chan_is_br(att_chan)) {
		att_br_notify_connected(att_chan_get_conn(att_chan), 0);
	}
#endif /* CONFIG_BT_ATT_BR */
}

static void bt_att_disconnected(struct bt_l2cap_chan *chan)
{
	struct bt_att_chan *att_chan = ATT_CHAN(chan);
	struct bt_att *att = att_chan->att;
	bool connected;

	LOG_DBG("chan %p cid 0x%04x", chan, att_chan_get_tx_cid(att_chan));

	if (!att_chan->att) {
		LOG_DBG("Ignore disconnect on detached ATT chan");
		return;
	}

	connected = atomic_test_bit(att_chan->flags, ATT_CONNECTED);

	att_chan_detach(att_chan);

	/* Don't reset if there are still channels to be used */
	if (!sys_slist_is_empty(&att->chans)) {
		return;
	}

	att_reset(att);

	/* A BR/EDR channel is also released when its L2CAP connection fails */
	if (connected || !att_chan_is_br(att_chan)) {
		bt_gatt_disconnected(att_chan_get_conn(att_chan));
	}

#if defined(CONFIG_BT_ATT_BR)
	if (att_chan_is_br(att_chan)) {
		if (connected) {
			att_br_notify_disconnected(att_chan_get_conn(att_chan));
		} else if (atomic_test_bit(att_chan->flags, ATT_BR_INITIATOR)) {
			struct bt_conn *conn = att_chan_get_conn(att_chan);

			/* Either the ACL went down while the channel connected, or,
			 * as L2CAP does not tell which, the peer refused the channel
			 * or did not answer, or the link could not be secured.
			 */
			att_br_notify_connected(conn, (conn->state == BT_CONN_CONNECTED) ?
							      -ECONNREFUSED : -ENOTCONN);
		} else {
			/* A channel the peer connected went away before connected():
			 * the application neither asked for it nor heard of it.
			 */
		}
	}
#endif /* CONFIG_BT_ATT_BR */
}

#if defined(CONFIG_BT_SMP)
#if defined(CONFIG_BT_ATT_RETRY_ON_SEC_ERR)
static uint8_t att_req_retry(struct bt_att_chan *att_chan)
{
	struct bt_att_req *req = att_chan->req;
	struct net_buf *buf;

	/* Resend buffer */
	if (!req->encode) {
		/* This request does not support resending */
		return BT_ATT_ERR_AUTHENTICATION;
	}

	/* Nothing can be sent on a connection that is going, and bt_unpair() may have handed
	 * back what the encoder uses
	 */
	if (att_chan_get_conn(att_chan)->state != BT_CONN_CONNECTED) {
		return BT_ATT_ERR_UNLIKELY;
	}

	buf = bt_att_chan_create_pdu(att_chan, req->att_op, req->len);
	if (!buf) {
		LOG_ERR("Unable to create retry PDU (%u)", req->att_op);
		return BT_ATT_ERR_UNLIKELY;
	}

	if (req->encode(buf, req->len, req->user_data)) {
		net_buf_unref(buf);
		return BT_ATT_ERR_UNLIKELY;
	}

	if (chan_send(att_chan, buf)) {
		net_buf_unref(buf);
		return BT_ATT_ERR_UNLIKELY;
	}

	return BT_ATT_ERR_SUCCESS;
}
#endif /* CONFIG_BT_ATT_RETRY_ON_SEC_ERR */

static void bt_att_encrypt_change(struct bt_l2cap_chan *chan,
				  uint8_t hci_status)
{
	struct bt_att_chan *att_chan = ATT_CHAN(chan);
	struct bt_conn *conn = att_chan_get_conn(att_chan);

	LOG_DBG("chan %p conn %p handle %u sec_level 0x%02x status 0x%02x %s", chan, conn,
		conn->handle, conn->sec_level, hci_status, bt_hci_err_to_str(hci_status));

	if (!att_chan->att) {
		LOG_DBG("Ignore encrypt change on detached ATT chan");
		return;
	}

	/*
	 * If status (HCI status of security procedure) is non-zero, notify
	 * outstanding request about security failure.
	 */
	if (hci_status) {
#if defined(CONFIG_BT_ATT_RETRY_ON_SEC_ERR)
		if (att_chan->req && att_chan->req->retrying) {
			att_handle_rsp(att_chan, NULL, 0,
				       BT_ATT_ERR_AUTHENTICATION);
		}
#endif /* CONFIG_BT_ATT_RETRY_ON_SEC_ERR */

		return;
	}

	bt_gatt_encrypt_change(conn);

	if (conn->sec_level == BT_SECURITY_L1) {
		return;
	}

#if defined(CONFIG_BT_ATT_RETRY_ON_SEC_ERR)
	uint8_t err;

	if (!(att_chan->req && att_chan->req->retrying)) {
		return;
	}

	LOG_DBG("Retrying");

	err = att_req_retry(att_chan);
	if (err) {
		LOG_DBG("Retry failed (%d)", err);
		att_handle_rsp(att_chan, NULL, 0, err);
	}
#endif /* CONFIG_BT_ATT_RETRY_ON_SEC_ERR */
}
#endif /* CONFIG_BT_SMP */

static void bt_att_status(struct bt_l2cap_chan *ch, atomic_t *status)
{
	struct bt_att_chan *chan = ATT_CHAN(ch);
	struct bt_att_req *req;

	LOG_DBG("chan %p status %p", ch, status);

	if (!atomic_test_bit(status, BT_L2CAP_STATUS_OUT)) {
		return;
	}

	if (!chan->att) {
		LOG_DBG("Ignore status on detached ATT chan");
		return;
	}

	/* If there is a request pending don't attempt to send */
	if (chan->req) {
		return;
	}

	/* Pull next request from the list */
	req = get_first_req_matching_chan(&chan->att->reqs, chan);
	if (req == NULL) {
		return;
	}

	if (bt_att_chan_req_send(chan, req) == 0) {
		return;
	}

	/* Prepend back to the list as it could not be sent */
	sys_slist_prepend(&chan->att->reqs, &req->node);
}

static void att_chan_free(struct bt_att_chan *chan)
{
	/* Remove the bearer from the slots while holding the host lock
	 * (bt_dev_lock()). The work handlers of the slots hold the lock while
	 * they use the bearer, so after this they cannot find it.
	 */
	bt_dev_lock();

	ARRAY_FOR_EACH_PTR(att_rsp_slots, slot) {
		(void)atomic_ptr_cas(&slot->uatt_chan, chan, NULL);
	}

	att_cfm_slot_release(chan);
	bt_dev_unlock();

	/* Drop any pending/in-flight ATT TX metadata still referencing this
	 * channel, so the deferred att_on_sent_cb()/bt_att_sent() work cannot
	 * dereference the channel after it is freed here. Bluetooth uses a
	 * cooperative system workqueue, so this runs serialized with
	 * att_tx_destroy_work_handler() and aligned pointer writes are atomic.
	 */
	ARRAY_FOR_EACH(tx_meta_data_storage, i) {
		if (tx_meta_data_storage[i].att_chan == chan) {
			tx_meta_data_storage[i].att_chan = NULL;
		}
	}

#if defined(CONFIG_BT_ATT_BR)
	if (att_chan_is_br(chan)) {
		atomic_clear_bit(att_br_bearers, chan->br_conn_index);
	}
#endif /* CONFIG_BT_ATT_BR */

	k_mem_slab_free(&chan_slab, (void *)chan);
}

static void bt_att_released(struct bt_l2cap_chan *ch)
{
	struct bt_att_chan *chan = ATT_CHAN(ch);

	LOG_DBG("chan %p", chan);

#if defined(CONFIG_BT_ATT_BR)
	if (att_chan_is_br(chan)) {
		if (atomic_dec(&chan->br_refs) > 1) {
			/* Still referenced by bt_att_br_chan_connect() */
			return;
		}

		if (chan->att != NULL) {
			/* L2CAP released the channel without disconnected(),
			 * e.g. when no CID was left for an incoming connection,
			 * so the bearer is still attached.
			 */
			struct bt_att *att = chan->att;

			att_chan_detach(chan);
			att_reset(att);
		}
	}
#endif /* CONFIG_BT_ATT_BR */

	att_chan_free(chan);
}

#if defined(CONFIG_BT_EATT)
static void bt_att_reconfigured(struct bt_l2cap_chan *l2cap_chan)
{
	struct bt_att_chan *att_chan = ATT_CHAN(l2cap_chan);

	LOG_DBG("chan %p", att_chan);

	att_chan_mtu_updated(att_chan);
}
#endif /* CONFIG_BT_EATT */

static const struct bt_l2cap_chan_ops att_chan_ops = {
	.connected = bt_att_connected,
	.disconnected = bt_att_disconnected,
	.recv = bt_att_recv,
	.sent = bt_att_sent,
	.status = bt_att_status,
#if defined(CONFIG_BT_SMP)
	.encrypt_change = bt_att_encrypt_change,
#endif /* CONFIG_BT_SMP */
	.released = bt_att_released,
#if defined(CONFIG_BT_EATT)
	.reconfigured = bt_att_reconfigured,
#endif /* CONFIG_BT_EATT */
};


static struct bt_att_chan *att_chan_new(struct bt_att *att, atomic_val_t flags)
{
	int quota = 0;
	struct bt_att_chan *chan;

	SYS_SLIST_FOR_EACH_CONTAINER(&att->chans, chan, node) {
		if (chan->att == att) {
			quota++;
		}

		if (quota == ATT_CHAN_MAX) {
			LOG_DBG("Maximum number of channels reached: %d", quota);
			return NULL;
		}
	}

	if (k_mem_slab_alloc(&chan_slab, (void **)&chan, K_NO_WAIT)) {
		LOG_WRN("No available ATT channel for conn %p", att->conn);
		return NULL;
	}

	(void)memset(chan, 0, sizeof(*chan));
	att_chan_get_l2cap(chan)->ops = &att_chan_ops;
	k_fifo_init(&chan->tx_queue);
	atomic_set(chan->flags, flags);
	chan->att = att;
	att_chan_attach(att, chan);
	att_cfm_slot_claim(chan);

	if (!bt_att_is_enhanced(chan)) {
		atomic_ptr_set(&att->rsp_slot->uatt_chan, chan);
	}

	if (bt_att_is_enhanced(chan)) {
		/* EATT: The MTU will be sent in the ECRED conn req/rsp PDU. The
		 * TX MTU is received on L2CAP-level.
		 */
		att_chan_set_rx_mtu(chan, BT_LOCAL_ATT_MTU_EATT);
	} else if (att_chan_is_br(chan)) {
		/* BR/EDR: ATT_MTU is the minimum of the MTUs negotiated by
		 * L2CAP configuration (Core v6.2 Vol 3 Part G 5.1.1).
		 */
		att_chan_set_rx_mtu(chan, BT_LOCAL_ATT_MTU_UATT);
	} else {
		/* UATT: L2CAP Basic is not able to communicate the L2CAP MTU
		 * without help. ATT has to manage the MTU. The initial MTU is
		 * defined by spec.
		 */
		att_chan_set_tx_mtu(chan, BT_ATT_DEFAULT_LE_MTU);
		att_chan_set_rx_mtu(chan, BT_ATT_DEFAULT_LE_MTU);
	}

	return chan;
}

#if defined(CONFIG_BT_EATT)
size_t bt_eatt_count(struct bt_conn *conn)
{
	struct bt_att *att;
	struct bt_att_chan *chan;
	size_t eatt_count = 0;

	if (!conn) {
		return 0;
	}

	bt_dev_lock();

	att = att_get(conn);
	if (att == NULL) {
		bt_dev_unlock();
		return 0;
	}

	SYS_SLIST_FOR_EACH_CONTAINER(&att->chans, chan, node) {
		if (bt_att_is_enhanced(chan) &&
		    atomic_test_bit(chan->flags, ATT_CONNECTED)) {
			eatt_count++;
		}
	}

	bt_dev_unlock();

	return eatt_count;
}

static void att_enhanced_connection_work_handler(struct k_work *work)
{
	const struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	const struct bt_att *att = CONTAINER_OF(dwork, struct bt_att, eatt.connection_work);
	const int err = bt_eatt_connect(att->conn, att->eatt.chans_to_connect);

	if (err == -ENOMEM) {
		LOG_DBG("Failed to connect %d EATT channels, central has probably "
		       "already established some.",
		       att->eatt.chans_to_connect);
	} else if (err < 0) {
		LOG_WRN("Failed to connect %d EATT channels (err: %d)", att->eatt.chans_to_connect,
			err);
	}

}
#endif /* CONFIG_BT_EATT */

/* Claim a slot for a new connection. There is one slot per connection, so one
 * is always free. Buffers of a free slot can still be in use, because the
 * lower layers may still hold responses of the connection that used the slot
 * before. A slot whose buffers are all free is therefore taken first.
 */
static struct att_rsp_slot *att_rsp_slot_claim(struct bt_att *att)
{
	ARRAY_FOR_EACH_PTR(att_rsp_slots, slot) {
		if (atomic_get(&slot->bufs_away) == 0 && atomic_ptr_cas(&slot->att, NULL, att)) {
			return slot;
		}
	}

	ARRAY_FOR_EACH_PTR(att_rsp_slots, slot) {
		if (atomic_ptr_cas(&slot->att, NULL, att)) {
			return slot;
		}
	}

	return NULL;
}

static struct bt_att *att_new(struct bt_conn *conn)
{
	struct bt_att *att;

	if (k_mem_slab_alloc(&att_slab, (void **)&att, K_NO_WAIT)) {
		LOG_ERR("No available ATT context for conn %p", conn);
		return NULL;
	}

	(void)memset(att, 0, sizeof(*att));
	att->conn = conn;
	sys_slist_init(&att->reqs);
	sys_slist_init(&att->chans);
	att->rsp_slot = att_rsp_slot_claim(att);
	__ASSERT_NO_MSG(att->rsp_slot != NULL);
	atomic_clear_bit(att->rsp_slot->flags, ATT_RSP_SLOT_UATT_SENT);

#if defined(CONFIG_BT_EATT)
	k_work_init_delayable(&att->eatt.connection_work,
			      att_enhanced_connection_work_handler);
#endif /* CONFIG_BT_EATT */

	return att;
}

static int bt_att_accept(struct bt_conn *conn, struct bt_l2cap_chan **ch)
{
	struct bt_att *att;
	struct bt_att_chan *chan;

	LOG_DBG("conn %p handle %u", conn, conn->handle);

	att = att_new(conn);
	if (att == NULL) {
		return -ENOMEM;
	}

	chan = att_chan_new(att, 0);
	if (!chan) {
		(void)atomic_ptr_clear(&att->rsp_slot->att);
		k_mem_slab_free(&att_slab, (void *)att);
		return -ENOMEM;
	}

	*ch = att_chan_get_l2cap(chan);

	return 0;
}

/* The L2CAP channel section is sorted lexicographically. Make sure that ATT fixed channel will be
 * placed as the last one to ensure that SMP channel is properly initialized before bt_att_connected
 * tries to send security request.
 */
BT_L2CAP_FIXED_CHANNEL_DEFINE(z_att_fixed_chan) = {
	.cid = BT_L2CAP_CID_ATT,
	.accept = bt_att_accept,
};

#if defined(CONFIG_BT_ATT_BR)
static int att_br_chan_new(struct bt_conn *conn, atomic_val_t refs, struct bt_att_chan **chan)
{
	uint8_t index = bt_conn_index(conn);
	struct bt_att *att;

	if (atomic_test_and_set_bit(att_br_bearers, index)) {
		return -EALREADY;
	}

	att = att_new(conn);
	if (att == NULL) {
		atomic_clear_bit(att_br_bearers, index);
		return -ENOMEM;
	}

	*chan = att_chan_new(att, BIT(ATT_BR));
	if (*chan == NULL) {
		(void)atomic_ptr_clear(&att->rsp_slot->att);
		k_mem_slab_free(&att_slab, (void *)att);
		atomic_clear_bit(att_br_bearers, index);
		return -ENOMEM;
	}

	(void)atomic_set(&(*chan)->br_refs, refs);
	(*chan)->br_conn_index = index;

	return 0;
}

int bt_att_br_chan_alloc(struct bt_conn *conn, struct bt_l2cap_chan **ch)
{
	struct bt_att_chan *chan;
	int err;

	err = att_br_chan_new(conn, 1, &chan);
	if (err != 0) {
		return err;
	}

	*ch = att_chan_get_l2cap(chan);

	return 0;
}

/* Free a channel that L2CAP does not have */
static void att_br_chan_drop(struct bt_att_chan *chan)
{
	struct bt_att *att = chan->att;

	if (att != NULL) {
		att_chan_detach(chan);
		att_reset(att);
	}

	att_chan_free(chan);
}

static void att_br_connect_work(struct k_work *work)
{
	struct att_br_connect *connect = CONTAINER_OF(work, struct att_br_connect, work);
	struct bt_att_chan *chan = connect->chan;
	struct bt_conn *conn = connect->conn;
	int err;

	connect->chan = NULL;
	connect->conn = NULL;

	/* On the Bluetooth workqueue the ACL cannot go down meanwhile */
	if (conn->state != BT_CONN_CONNECTED) {
		att_br_chan_drop(chan);
		att_br_notify_connected(conn, -ENOTCONN);
		bt_conn_unref(conn);
		return;
	}

	err = bt_l2cap_chan_connect(conn, att_chan_get_l2cap(chan), BT_ATT_PSM);
	if ((err != 0) && (chan->att != NULL)) {
		/* L2CAP did not take the channel, so it will not release it */
		att_br_chan_drop(chan);
		att_br_notify_connected(conn, err);
		bt_conn_unref(conn);
		return;
	}

	/* A failure that L2CAP has reported with disconnected() was notified */
	if (atomic_dec(&chan->br_refs) == 1) {
		/* L2CAP has released the channel already */
		att_chan_free(chan);
	}

	bt_conn_unref(conn);
}

int bt_att_br_chan_connect(struct bt_conn *conn)
{
	struct att_br_connect *connect;
	struct bt_att_chan *chan;
	int err;

	LOG_DBG("conn %p", conn);

	/* Hold a reference so the channel outlives a synchronous L2CAP failure */
	err = att_br_chan_new(conn, 2, &chan);
	if (err != 0) {
		return err;
	}

	chan->br_chan.required_sec_level = BT_SECURITY_L2;
	atomic_set_bit(chan->flags, ATT_BR_INITIATOR);

	/* Connect on the Bluetooth workqueue, which also handles the ACL
	 * disconnection, rather than on the thread of the caller, which the
	 * disconnection could otherwise preempt inside L2CAP. The bit of the
	 * connection in att_br_bearers, set above, keeps the slot to this
	 * channel until the handler has taken it.
	 */
	connect = &att_br_connects[chan->br_conn_index];
	connect->conn = bt_conn_ref(conn);
	if (connect->conn == NULL) {
		att_br_chan_drop(chan);
		return -ENOTCONN;
	}

	connect->chan = chan;
	err = bt_work_submit(&connect->work);
	if (err < 0) {
		connect->chan = NULL;
		bt_conn_drop(&connect->conn);
		att_br_chan_drop(chan);
		return err;
	}

	return 0;
}

int bt_att_br_cb_register(struct bt_att_br_cb *cb)
{
	if (cb == NULL) {
		return -EINVAL;
	}

	if (sys_slist_find(&att_br_cbs, &cb->_node, NULL)) {
		return -EEXIST;
	}

	sys_slist_append(&att_br_cbs, &cb->_node);

	return 0;
}

/* The lookup and the use of the channel are under the host lock, which the
 * removal of the channel holds, as these are called from application threads.
 */
bool bt_att_br_chan_connected(struct bt_conn *conn)
{
	struct bt_att_chan *chan;
	bool connected;

	bt_dev_lock();

	chan = att_get_uatt_chan(conn);
	connected = (chan != NULL) && atomic_test_bit(chan->flags, ATT_CONNECTED);

	bt_dev_unlock();

	return connected;
}

int bt_att_br_chan_disconnect(struct bt_conn *conn)
{
	struct bt_att_chan *chan;
	int err;

	bt_dev_lock();

	chan = att_get_uatt_chan(conn);
	if (chan == NULL) {
		/* bt_att_br_connect() has not given the channel to L2CAP yet */
		err = atomic_test_bit(att_br_bearers, bt_conn_index(conn)) ? -EBUSY : -ENOTCONN;
	} else {
		/* Does not wait: the request is allocated without blocking */
		err = bt_l2cap_chan_disconnect(att_chan_get_l2cap(chan));
	}

	bt_dev_unlock();

	return err;
}
#endif /* CONFIG_BT_ATT_BR */

#if defined(CONFIG_BT_EATT)
static k_timeout_t credit_based_connection_delay(struct bt_conn *conn)
{
	/*
	 * 5.3 Vol 3, Part G, Section 5.4 L2CAP COLLISION MITIGATION
	 * ... In this situation, the Central may retry
	 * immediately but the Peripheral shall wait a minimum of 100 ms before retrying;
	 * on LE connections, the Peripheral shall wait at least 2 *
	 * (connPeripheralLatency + 1) * connInterval if that is longer.
	 */

	if (IS_ENABLED(CONFIG_BT_CENTRAL) && conn->role == BT_CONN_ROLE_CENTRAL) {
		return K_NO_WAIT;
	} else if (IS_ENABLED(CONFIG_BT_PERIPHERAL)) {
		uint8_t random;
		int err;

		err = bt_rand(&random, sizeof(random));
		if (err) {
			random = 0;
		}

		const uint8_t rand_delay = random & 0x7; /* Small random delay for IOP */
		/* The maximum value of (latency + 1) * 2 multiplied with the
		 * maximum connection interval has a maximum value of
		 * 4000000000 which can be stored in 32-bits, so this won't
		 * result in an overflow
		 */
		const uint32_t calculated_delay_us =
			2 * (conn->le.latency + 1) * conn->le.interval_us;
		const uint32_t calculated_delay_ms = calculated_delay_us / USEC_PER_MSEC;

		return K_MSEC(MAX(100, calculated_delay_ms + rand_delay));
	}

	/* Must be either central or peripheral */
	__ASSERT_NO_MSG(false);
	CODE_UNREACHABLE;
}

static int att_schedule_eatt_connect(struct bt_conn *conn, uint8_t chans_to_connect)
{
	struct bt_att *att = att_get(conn);

	if (!att) {
		return -ENOTCONN;
	}

	att->eatt.chans_to_connect = chans_to_connect;

	return bt_work_reschedule(&att->eatt.connection_work, credit_based_connection_delay(conn));
}

static void handle_potential_collision(struct bt_att *att)
{
	__ASSERT_NO_MSG(att);

	int err;
	size_t to_connect = att->eatt.prev_conn_req_missing_chans;

	if (att->eatt.prev_conn_rsp_result == BT_L2CAP_LE_ERR_NO_RESOURCES &&
	    att->eatt.prev_conn_req_result == BT_L2CAP_LE_ERR_NO_RESOURCES) {
		LOG_DBG("Credit based connection request collision detected");

		/* Reset to not keep retrying on repeated failures */
		att->eatt.prev_conn_rsp_result = 0;
		att->eatt.prev_conn_req_result = 0;
		att->eatt.prev_conn_req_missing_chans = 0;

		if (to_connect == 0) {
			return;
		}

		err = att_schedule_eatt_connect(att->conn, to_connect);
		if (err < 0) {
			LOG_ERR("Failed to schedule EATT connection retry (err: %d)", err);
		}
	}
}

static void ecred_connect_req_cb(struct bt_conn *conn, uint16_t result, uint16_t psm)
{
	struct bt_att *att = att_get(conn);

	if (!att) {
		return;
	}

	if (psm != BT_EATT_PSM) {
		/* Collision mitigation is only a requirement on the EATT PSM */
		return;
	}

	att->eatt.prev_conn_rsp_result = result;

	handle_potential_collision(att);
}

static void ecred_connect_rsp_cb(struct bt_conn *conn, uint16_t result,
				 uint8_t attempted_to_connect, uint8_t succeeded_to_connect,
				 uint16_t psm)
{
	struct bt_att *att = att_get(conn);

	if (!att) {
		return;
	}

	if (psm != BT_EATT_PSM) {
		/* Collision mitigation is only a requirement on the EATT PSM */
		return;
	}

	att->eatt.prev_conn_req_result = result;
	att->eatt.prev_conn_req_missing_chans =
		attempted_to_connect - succeeded_to_connect;

	handle_potential_collision(att);
}

/* Allocate up to @p count bearers and give them to L2CAP with the request
 * @p buf, which is consumed. Called with the host lock held, so that the ATT
 * context is not freed meanwhile and a bearer is never attached to it without
 * L2CAP having it as well. Returns the number of bearers, or a negative error.
 */
static int eatt_chans_connect(struct bt_conn *conn, size_t count, struct net_buf *buf)
{
	struct bt_l2cap_chan *chan[BT_L2CAP_ECRED_CHAN_MAX_PER_REQ + 1] = {};
	struct bt_att_chan *att_chan;
	struct bt_att *att;
	size_t i;
	int err;

	att = att_get(conn);
	if (att == NULL) {
		net_buf_unref(buf);
		return -ENOTCONN;
	}

	for (i = 0U; i < count; i++) {
		att_chan = att_chan_new(att, BIT(ATT_ENHANCED));
		if (att_chan == NULL) {
			break;
		}

		chan[i] = att_chan_get_l2cap(att_chan);
	}

	if (i == 0U) {
		net_buf_unref(buf);
		return 0;
	}

	err = bt_l2cap_ecred_chan_connect_req(conn, chan, BT_EATT_PSM, buf);
	if (err < 0) {
		/* L2CAP has none of them */
		while (i > 0U) {
			i--;
			att_chan_detach(ATT_CHAN(chan[i]));
			att_chan_free(ATT_CHAN(chan[i]));
		}

		return err;
	}

	return (int)i;
}

int bt_eatt_connect(struct bt_conn *conn, size_t num_channels)
{
	struct net_buf *buf;
	bool requested = false;
	size_t count;
	int ret;

	/* EATT is LE only, although a BR/EDR connection can have an ATT bearer */
	if ((conn == NULL) || !bt_conn_is_le(conn)) {
		return -EINVAL;
	}

	/* Check the encryption level for EATT */
	if (bt_conn_get_security(conn) < BT_SECURITY_L2) {
		/* Vol 3, Part G, Section 5.3.2 Channel Requirements states:
		 * The channel shall be encrypted.
		 */
		return -EPERM;
	}

	if (num_channels > CONFIG_BT_EATT_MAX || num_channels == 0) {
		return -EINVAL;
	}

	/* One request at a time. The allocation of the request may wait, so it
	 * comes first, without the host lock.
	 */
	while (num_channels > 0U) {
		count = MIN(num_channels, BT_L2CAP_ECRED_CHAN_MAX_PER_REQ);

		buf = bt_l2cap_ecred_conn_req_alloc(count);
		if (buf == NULL) {
			return -ENOMEM;
		}

		bt_dev_lock();
		ret = eatt_chans_connect(conn, count, buf);
		bt_dev_unlock();

		if (ret < 0) {
			return ret;
		}

		if (ret == 0) {
			/* No bearer left */
			return requested ? 0 : -ENOMEM;
		}

		requested = true;

		if ((size_t)ret < count) {
			/* No bearer left for another request */
			break;
		}

		num_channels -= count;
	}

	return 0;
}

#if defined(CONFIG_BT_EATT_AUTO_CONNECT)
static void eatt_auto_connect(struct bt_conn *conn, bt_security_t level,
			      enum bt_security_err err)
{
	int eatt_err;

	if (!bt_conn_is_le(conn) || (err != 0) || level < BT_SECURITY_L2 ||
	    !bt_att_fixed_chan_only(conn)) {
		return;
	}

	eatt_err = att_schedule_eatt_connect(conn, CONFIG_BT_EATT_MAX);
	if (eatt_err < 0) {
		LOG_WRN("Automatic creation of EATT bearers failed on "
			"connection %s with error %d", bt_conn_dst_str(conn), eatt_err);
	}
}

BT_CONN_CB_DEFINE(conn_callbacks) = {
	.security_changed = eatt_auto_connect,
};

#endif /* CONFIG_BT_EATT_AUTO_CONNECT */

int bt_eatt_disconnect(struct bt_conn *conn)
{
	struct bt_att_chan *chan;
	struct bt_att *att;
	int err = -ENOTCONN;

	if ((conn == NULL) || !bt_conn_is_le(conn)) {
		return -EINVAL;
	}

	att = att_get(conn);
	if (att == NULL) {
		return -ENOTCONN;
	}

	SYS_SLIST_FOR_EACH_CONTAINER(&att->chans, chan, node) {
		if (bt_att_is_enhanced(chan)) {
			err = bt_l2cap_chan_disconnect(att_chan_get_l2cap(chan));
		}
	}

	return err;
}

#if defined(CONFIG_BT_TESTING)
int bt_eatt_disconnect_one(struct bt_conn *conn)
{
	struct bt_att *att;
	struct bt_att_chan *chan;

	if ((conn == NULL) || !bt_conn_is_le(conn)) {
		return -EINVAL;
	}

	att = att_get(conn);
	if (att == NULL) {
		return -ENOTCONN;
	}

	SYS_SLIST_FOR_EACH_CONTAINER(&att->chans, chan, node) {
		if (bt_att_is_enhanced(chan)) {
			return bt_l2cap_chan_disconnect(att_chan_get_l2cap(chan));
		}
	}

	return -ENOTCONN;
}

int bt_eatt_reconfigure(struct bt_conn *conn, uint16_t mtu)
{
	struct bt_att_chan *att_chan;
	struct bt_att *att;
	struct bt_l2cap_chan *chans[CONFIG_BT_EATT_MAX + 1] = {};
	size_t offset = 0;
	size_t i = 0;
	int err;

	if (!bt_conn_is_le(conn)) {
		return -EINVAL;
	}

	att = att_get(conn);
	if (att == NULL) {
		return -ENOTCONN;
	}

	SYS_SLIST_FOR_EACH_CONTAINER(&att->chans, att_chan, node) {
		if (bt_att_is_enhanced(att_chan)) {
			chans[i] = att_chan_get_l2cap(att_chan);
			i++;
		}
	}

	while (offset < i) {
		/* bt_l2cap_ecred_chan_reconfigure() uses the first BT_L2CAP_ECRED_CHAN_MAX_PER_REQ
		 * elements of the array or until a null-terminator is reached.
		 */
		err = bt_l2cap_ecred_chan_reconfigure(&chans[offset], mtu);
		if (err < 0) {
			return err;
		}

		offset += BT_L2CAP_ECRED_CHAN_MAX_PER_REQ;
	}

	return 0;
}
#endif /* CONFIG_BT_TESTING */
#endif /* CONFIG_BT_EATT */

static int bt_eatt_accept(struct bt_conn *conn, struct bt_l2cap_server *server,
			  struct bt_l2cap_chan **chan)
{
	struct bt_att_chan *att_chan = att_get_fixed_chan(conn);
	struct bt_att *att = att_chan->att;

	LOG_DBG("conn %p handle %u", conn, conn->handle);

	att_chan = att_chan_new(att, BIT(ATT_ENHANCED));
	if (att_chan) {
		*chan = att_chan_get_l2cap(att_chan);
		return 0;
	}

	return -ENOMEM;
}

static void bt_eatt_init(void)
{
	int err;
	static struct bt_l2cap_server eatt_l2cap = {
		.psm = BT_EATT_PSM,
		.sec_level = BT_SECURITY_L2,
		.accept = bt_eatt_accept,
	};

	LOG_DBG("");

	err = bt_l2cap_server_register(&eatt_l2cap);
	if (err < 0 && err != -EALREADY) {
		LOG_ERR("EATT Server registration failed %d", err);
	}

#if defined(CONFIG_BT_EATT)
	static const struct bt_l2cap_ecred_cb cb = {
		.ecred_conn_rsp = ecred_connect_rsp_cb,
		.ecred_conn_req = ecred_connect_req_cb,
	};

	bt_l2cap_register_ecred_cb(&cb);
#endif /* CONFIG_BT_EATT */
}

void bt_att_init(void)
{
	/* Initialize the work items of the slots only once. bt_disable() leaves
	 * bt_workq running, so the work items can still be in use after it.
	 */
	static bool is_rsp_slots_init_done;

	if (!is_rsp_slots_init_done) {
		ARRAY_FOR_EACH_PTR(att_rsp_slots, slot) {
			k_work_init(&slot->work, att_rsp_work_handler);
		}

		att_cfm_slots_init();

		is_rsp_slots_init_done = true;
	}

	bt_gatt_init();

	if (IS_ENABLED(CONFIG_BT_EATT)) {
		bt_eatt_init();
	}

#if CONFIG_BT_ATT_PREPARE_COUNT > 0
	if (CONFIG_BT_ATT_PREPARE_COUNT > PREP_QUEUE_MAX * CONFIG_BT_MAX_CONN) {
		LOG_WRN("%d of %d prepare write buffers are unusable (limit %d per connection)",
			CONFIG_BT_ATT_PREPARE_COUNT - PREP_QUEUE_MAX * CONFIG_BT_MAX_CONN,
			CONFIG_BT_ATT_PREPARE_COUNT, PREP_QUEUE_MAX);
	}
#endif /* CONFIG_BT_ATT_PREPARE_COUNT > 0 */

#if defined(CONFIG_BT_ATT_BR)
	bt_att_br_init();
#endif /* CONFIG_BT_ATT_BR */
}

uint16_t bt_att_get_mtu(struct bt_conn *conn)
{
	struct bt_att_chan *chan, *tmp;
	struct bt_att *att;
	uint16_t mtu = 0;

	bt_dev_lock();

	att = att_get(conn);
	if (att == NULL) {
		bt_dev_unlock();
		return 0;
	}

	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&att->chans, chan, tmp, node) {
		if (bt_att_mtu(chan) > mtu) {
			mtu = bt_att_mtu(chan);
		}
	}

	bt_dev_unlock();

	return mtu;
}

uint16_t bt_att_get_uatt_mtu(struct bt_conn *conn)
{
	struct bt_att_chan *chan, *tmp;
	struct bt_att *att;
	uint16_t mtu;

	bt_dev_lock();

	att = att_get(conn);
	if (att == NULL) {
		bt_dev_unlock();
		return 0;
	}

	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&att->chans, chan, tmp, node) {
		if (!bt_att_is_enhanced(chan)) {
			mtu = bt_att_mtu(chan);
			bt_dev_unlock();
			return mtu;
		}
	}

	bt_dev_unlock();

	LOG_WRN("No UATT channel found in %p", conn);

	return 0;
}

int bt_att_get_max_notify_size(struct bt_conn *conn, enum bt_att_chan_opt chan_opt)
{
	/* Opcode (1 octet) + attribute handle (2 octets) */
	const uint16_t att_ntf_hdr_size = sizeof(struct bt_att_hdr) + sizeof(struct bt_att_notify);
	struct bt_att_chan *chan, *tmp;
	struct bt_att *att;
	uint16_t mtu = 0;

	if (conn == NULL) {
		return -EINVAL;
	}

	if (!bt_conn_is_le(conn) && !(IS_ENABLED(CONFIG_BT_ATT_BR) && bt_conn_is_br(conn))) {
		LOG_DBG("conn %p is not an ACL with an ATT bearer", conn);
		return -EINVAL;
	}

	if (conn->state != BT_CONN_CONNECTED) {
		LOG_DBG("conn %p is not connected (%d)", conn, conn->state);
		return -ENOTCONN;
	}

	if ((!IS_ENABLED(CONFIG_BT_EATT) && (chan_opt & BT_ATT_CHAN_OPT_ENHANCED_ONLY) != 0) ||
	    !(chan_opt == BT_ATT_CHAN_OPT_NONE || chan_opt == BT_ATT_CHAN_OPT_UNENHANCED_ONLY ||
	      chan_opt == BT_ATT_CHAN_OPT_ENHANCED_ONLY)) {
		LOG_DBG("Invalid channel options %d for conn %p", chan_opt, conn);
		return -EINVAL;
	}

	bt_dev_lock();

	att = att_get(conn);
	if (att == NULL) {
		bt_dev_unlock();
		LOG_DBG("Could not get ATT for conn %p", conn);
		return -ENOTCONN;
	}

	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&att->chans, chan, tmp, node) {
		if (att_chan_matches_chan_opt(chan, chan_opt) && (bt_att_mtu(chan) > mtu)) {
			mtu = bt_att_mtu(chan);
		}
	}

	bt_dev_unlock();

	if (mtu > att_ntf_hdr_size) {
		return MIN((int)(mtu - att_ntf_hdr_size), BT_ATT_MAX_ATTRIBUTE_LEN);
	}

	return 0;
}

static void att_chan_mtu_updated(struct bt_att_chan *updated_chan)
{
	struct bt_att *att = updated_chan->att;
	struct bt_att_chan *chan, *tmp;
	uint16_t max_tx = 0, max_rx = 0;

	/* Get maximum MTU's of other channels */
	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&att->chans, chan, tmp, node) {
		if (chan == updated_chan) {
			continue;
		}
		max_tx = MAX(max_tx, att_chan_get_tx_mtu(chan));
		max_rx = MAX(max_rx, att_chan_get_rx_mtu(chan));
	}

	/* If either maximum MTU has changed */
	if ((att_chan_get_tx_mtu(updated_chan) > max_tx) ||
	    (att_chan_get_rx_mtu(updated_chan) > max_rx)) {
		max_tx = MAX(max_tx, att_chan_get_tx_mtu(updated_chan));
		max_rx = MAX(max_rx, att_chan_get_rx_mtu(updated_chan));
		bt_gatt_att_max_mtu_changed(att->conn, max_tx, max_rx);
	}
}

struct bt_att_req *bt_att_req_alloc(k_timeout_t timeout)
{
	struct bt_att_req *req = NULL;
	k_tid_t current_thread = k_current_get();

	if (bt_is_work_thread() || current_thread == k_work_queue_thread_get(&k_sys_work_q)) {
		/* bt_att_req are released by the RX thread, which handles the
		 * ATT responses. An application that queues an ATT request from
		 * a callback of the Bluetooth stack runs on that thread, so a
		 * blocking allocation would cause a deadlock.
		 *
		 * Likewise, the system work queue is used for
		 * tx_processor(), which is needed to send currently
		 * pending requests. Blocking here in a situation where
		 * all the request holding a bt_att_req have yet to go
		 * through the tx_processor() would cause a deadlock.
		 */
		LOG_DBG("Timeout discarded. No blocking on BT RX WQ or SYS WQ threads.");
		timeout = K_NO_WAIT;
	}

	/* Reserve space for request */
	if (k_mem_slab_alloc(&req_slab, (void **)&req, timeout)) {
		LOG_DBG("No space for req");
		return NULL;
	}

	LOG_DBG("req %p", req);

	memset(req, 0, sizeof(*req));

	return req;
}

void bt_att_req_free(struct bt_att_req *req)
{
	LOG_DBG("req %p", req);

	net_buf_drop(&req->buf);

	k_mem_slab_free(&req_slab, (void *)req);
}

int bt_att_send(struct bt_conn *conn, struct net_buf *buf)
{
	struct bt_att *att;

	__ASSERT_NO_MSG(conn);
	__ASSERT_NO_MSG(buf);

	/* Disconnect processing frees the ATT context on the RX workqueue
	 * without the host lock. Take the host lock before the lookup so that
	 * L2CAP does not wait for it later, and keep the RX workqueue out with
	 * the scheduler lock.
	 */
	bt_dev_lock();
	k_sched_lock();

	att = att_get(conn);
	if (!att) {
		k_sched_unlock();
		bt_dev_unlock();
		net_buf_unref(buf);
		return -ENOTCONN;
	}

	/* A single notification may have been allocated before the request
	 * went out. It already owns a buffer, so it cannot wait for a slot.
	 */
	if (buf->data[0] == BT_ATT_OP_NOTIFY && att_notification_needs_slot(conn, buf->data[0])) {
		struct bt_att_tx_meta_data *meta = att_get_tx_meta_data(buf);

		if (meta->held == NULL) {
			meta->held = bt_att_req_alloc(K_NO_WAIT);
			if (meta->held == NULL) {
				k_sched_unlock();
				bt_dev_unlock();
				net_buf_unref(buf);
				return -ENOMEM;
			}
		}
	}

	k_fifo_put(&att->tx_queue, net_buf_take(&buf));
	att_send_process(att);

	k_sched_unlock();
	bt_dev_unlock();

	return 0;
}

int bt_att_req_send(struct bt_conn *conn, struct bt_att_req *req)
{
	struct bt_att *att;

	LOG_DBG("conn %p req %p", conn, req);

	__ASSERT_NO_MSG(conn);
	__ASSERT_NO_MSG(req);

	/* att_handle_rsp() processes the request queue on the RX workqueue
	 * without the host lock, relying on cooperative scheduling: hold the
	 * scheduler lock as well so that it cannot preempt a preemptible
	 * caller mid-update.
	 */
	bt_dev_lock();
	k_sched_lock();

	att = att_get(conn);
	if (!att) {
		k_sched_unlock();
		bt_dev_unlock();
		return -ENOTCONN;
	}

	sys_slist_append(&att->reqs, &req->node);
	att_req_send_process(att);

	k_sched_unlock();
	bt_dev_unlock();

	return 0;
}

static bool bt_att_chan_req_cancel(struct bt_att_chan *chan,
				   struct bt_att_req *req)
{
	if (chan->req != req) {
		return false;
	}

#if defined(CONFIG_BT_ATT_RETRY_ON_SEC_ERR)
	/* A request waiting for a security retry has already had its error
	 * response consumed and its timeout stopped, so neither a response
	 * nor a timeout is left to clear the placeholder: release the bearer
	 * now and let the next queued request use it.
	 */
	if (req->retrying) {
		att_chan_req_complete(chan);

		return true;
	}
#endif /* CONFIG_BT_ATT_RETRY_ON_SEC_ERR */

	/* Held notifications still need to leave a buffer for incoming responses.
	 * Detach the caller now and release the slot on response or disconnect
	 * (including an ATT timeout).
	 */
	if (atomic_test_bit(chan->flags, ATT_MTU_REQ_SENT)) {
		req->func = NULL;
		req->user_data = NULL;
		return true;
	}

	chan->req = &cancel;

	bt_att_req_free(req);

	return true;
}

void bt_att_req_cancel(struct bt_conn *conn, struct bt_att_req *req)
{
	struct bt_att *att;
	struct bt_att_chan *chan, *tmp;

	LOG_DBG("req %p", req);

	if (!conn || !req) {
		return;
	}

	att = att_get(conn);
	if (!att) {
		return;
	}

	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&att->chans, chan, tmp, node) {
		/* Check if request is outstanding */
		if (bt_att_chan_req_cancel(chan, req)) {
			return;
		}
	}

	/* Remove request from the list */
	sys_slist_find_and_remove(&att->reqs, &req->node);

	bt_att_req_free(req);
}

struct bt_att_req *bt_att_find_req_by_user_data(struct bt_conn *conn, const void *user_data)
{
	struct bt_att *att;
	struct bt_att_chan *chan;
	struct bt_att_req *req;

	if (user_data == NULL) {
		return NULL;
	}

	att = att_get(conn);
	if (!att) {
		return NULL;
	}

	SYS_SLIST_FOR_EACH_CONTAINER(&att->chans, chan, node) {
		if (chan->req != NULL && chan->req->user_data == user_data) {
			return chan->req;
		}
	}

	SYS_SLIST_FOR_EACH_CONTAINER(&att->reqs, req, node) {
		if (req->user_data == user_data) {
			return req;
		}
	}

	return NULL;
}

bool bt_att_fixed_chan_only(struct bt_conn *conn)
{
#if defined(CONFIG_BT_EATT)
	return bt_eatt_count(conn) == 0;
#else
	return true;
#endif /* CONFIG_BT_EATT */
}

void bt_att_clear_out_of_sync_sent(struct bt_conn *conn)
{
	struct bt_att *att = att_get(conn);
	struct bt_att_chan *chan;

	if (!att) {
		return;
	}

	SYS_SLIST_FOR_EACH_CONTAINER(&att->chans, chan, node) {
		atomic_clear_bit(chan->flags, ATT_OUT_OF_SYNC_SENT);
	}
}

bool bt_att_out_of_sync_sent_on_fixed(struct bt_conn *conn)
{
	struct bt_att_chan *att_chan;

	att_chan = att_get_uatt_chan(conn);
	if (att_chan == NULL) {
		return false;
	}

	return atomic_test_bit(att_chan->flags, ATT_OUT_OF_SYNC_SENT);
}

void bt_att_set_tx_meta_data(struct net_buf *buf, bt_gatt_complete_func_t func, void *user_data,
			     enum bt_att_chan_opt chan_opt)
{
	struct bt_att_tx_meta_data *data = att_get_tx_meta_data(buf);

	data->func = func;
	data->user_data = user_data;
	data->attr_count = 1;
	data->chan_opt = chan_opt;
}

void bt_att_increment_tx_meta_data_attr_count(struct net_buf *buf, uint16_t attr_count)
{
	struct bt_att_tx_meta_data *data = att_get_tx_meta_data(buf);

	data->attr_count += attr_count;
}

bool bt_att_tx_meta_data_match(const struct net_buf *buf, bt_gatt_complete_func_t func,
			       const void *user_data, enum bt_att_chan_opt chan_opt)
{
	const struct bt_att_tx_meta_data *meta = att_get_tx_meta_data(buf);

	return ((meta->func == func) &&
		(meta->user_data == user_data) &&
		(meta->chan_opt == chan_opt));
}

bool bt_att_chan_opt_valid(struct bt_conn *conn, enum bt_att_chan_opt chan_opt)
{
	if ((chan_opt & (BT_ATT_CHAN_OPT_ENHANCED_ONLY | BT_ATT_CHAN_OPT_UNENHANCED_ONLY)) ==
	    (BT_ATT_CHAN_OPT_ENHANCED_ONLY | BT_ATT_CHAN_OPT_UNENHANCED_ONLY)) {
		/* Enhanced and Unenhanced are mutually exclusive */
		return false;
	}

	/* Choosing EATT requires EATT channels connected and encryption enabled */
	if (chan_opt & BT_ATT_CHAN_OPT_ENHANCED_ONLY) {
		return (bt_conn_get_security(conn) > BT_SECURITY_L1) &&
		       !bt_att_fixed_chan_only(conn);
	}

	return true;
}
