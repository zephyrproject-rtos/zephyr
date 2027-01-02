/* conn.c - Bluetooth connection handling */

/*
 * Copyright (c) 2015-2016 Intel Corporation
 * Copyright (c) 2025 Nordic Semiconductor ASA
 * Copyright (c) 2025 Xiaomi Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/autoconf.h>
#include <zephyr/bluetooth/addr.h>
#include <zephyr/bluetooth/att.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/buf.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/direction.h>
#include <zephyr/bluetooth/gap.h>
#include <zephyr/bluetooth/hci.h>
#include <zephyr/bluetooth/hci_types.h>
#include <zephyr/bluetooth/hci_vs.h>
#include <zephyr/bluetooth/iso.h>
#include <zephyr/bluetooth/l2cap.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net_buf.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/iterable_sections.h>
#include <zephyr/sys/util.h>
#include <zephyr/sys/util_macro.h>
#include <zephyr/sys/slist.h>
#include <zephyr/debug/stack.h>
#include <zephyr/sys/__assert.h>
#include <zephyr/sys/clock.h>
#include <zephyr/toolchain.h>

#include "addr_internal.h"
#include "adv.h"
#include "att_internal.h"
#include "buf_view.h"
#include "classic/conn_br_internal.h"
#include "classic/ssp.h"
#include "common/assert.h"
#include "common/bt_str.h"
#include "conn_internal.h"
#include "classic/sco_internal.h"
#include "direction_internal.h"
#include "gatt_gap_svc_validate.h"
#include "hci_core.h"
#include "id.h"
#include "iso_internal.h"
#include "keys.h"
#include "l2cap_internal.h"
#include "scan.h"
#include "smp.h"

#define LOG_LEVEL CONFIG_BT_CONN_LOG_LEVEL
LOG_MODULE_REGISTER(bt_conn);

K_FIFO_DEFINE(free_tx);

#if defined(CONFIG_BT_CONN_TX_NOTIFY_WQ)
static struct k_work_q conn_tx_workq;
static K_KERNEL_STACK_DEFINE(conn_tx_workq_thread_stack, CONFIG_BT_CONN_TX_NOTIFY_WQ_STACK_SIZE);

/* See the same check for the RX workqueue in hci_core.c */
BUILD_ASSERT(CONFIG_BT_CONN_TX_NOTIFY_WQ_PRIO < CONFIG_NUM_COOP_PRIORITIES,
	     "The Bluetooth connection TX notify workqueue needs a cooperative priority");
#endif /* CONFIG_BT_CONN_TX_NOTIFY_WQ */

static void tx_free(struct bt_conn_tx *tx);

static void conn_tx_destroy(struct bt_conn *conn, struct bt_conn_tx *tx)
{
	__ASSERT_NO_MSG(tx);

	bt_conn_tx_cb_t cb = tx->cb;
	void *user_data = tx->user_data;

	LOG_DBG("conn %p tx %p cb %p ud %p", conn, tx, cb, user_data);

	/* Free up TX metadata before calling callback in case the callback
	 * tries to allocate metadata
	 */
	tx_free(tx);

	if (cb) {
		cb(conn, user_data, -ESHUTDOWN);
	}
}

#if defined(CONFIG_BT_CONN_TX)
static void tx_complete_work(struct k_work *work);
#endif /* CONFIG_BT_CONN_TX */

void bt_tx_irq_raise(void);

#if defined(CONFIG_BT_TAK)
/* Protects the key that bt_conn_le_tak_set() stored (bt_conn.le.tak, BT_CONN_LE_TAK_PRESENT) and
 * the state of an encryption with a TAK (BT_CONN_LE_TAK_ENC_CLAIMED, BT_CONN_LE_TAK_ENC_PENDING):
 * the application sets them, encrypt_change(), le_ltk_request() and the disconnection end
 * them.
 */
static struct k_spinlock tak_lock;

void bt_conn_le_tak_enc_done(struct bt_conn *conn)
{
	k_spinlock_key_t key = k_spin_lock(&tak_lock);

	atomic_clear_bit(conn->flags, BT_CONN_LE_TAK_ENC_CLAIMED);
	atomic_clear_bit(conn->flags, BT_CONN_LE_TAK_ENC_PENDING);

	k_spin_unlock(&tak_lock, key);
}
#endif /* CONFIG_BT_TAK */

#if defined(CONFIG_BT_TAK) && defined(CONFIG_BT_PERIPHERAL)
/* Forget a key that bt_conn_le_tak_set() stored for the Central to use. */
static void tak_discard(struct bt_conn *conn)
{
	k_spinlock_key_t key = k_spin_lock(&tak_lock);

	if (atomic_test_and_clear_bit(conn->flags, BT_CONN_LE_TAK_PRESENT)) {
		(void)memset(conn->le.tak, 0, sizeof(conn->le.tak));
	}

	k_spin_unlock(&tak_lock, key);
}
#else
static void tak_discard(struct bt_conn *conn)
{
	ARG_UNUSED(conn);
}
#endif /* CONFIG_BT_TAK && CONFIG_BT_PERIPHERAL */

/* Group Connected BT_CONN only in this */
#if defined(CONFIG_BT_CONN)
static void notify_recycled_conn_slot(void);
/* Peripheral timeout to initialize Connection Parameter Update procedure */
#define CONN_UPDATE_TIMEOUT  K_MSEC(CONFIG_BT_CONN_PARAM_UPDATE_TIMEOUT)

static void deferred_work(struct k_work *work);
static void notify_connected(struct bt_conn *conn);

static struct bt_conn acl_conns[CONFIG_BT_MAX_CONN];
NET_BUF_POOL_DEFINE(acl_tx_pool, CONFIG_BT_L2CAP_TX_BUF_COUNT,
		    BT_L2CAP_BUF_SIZE(CONFIG_BT_L2CAP_TX_MTU),
		    CONFIG_BT_CONN_TX_USER_DATA_SIZE, NULL);

#if defined(CONFIG_BT_SMP) || defined(CONFIG_BT_CLASSIC)
const struct bt_conn_auth_cb *bt_auth;
sys_slist_t bt_auth_info_cbs = SYS_SLIST_STATIC_INIT(&bt_auth_info_cbs);
#endif /* CONFIG_BT_SMP || CONFIG_BT_CLASSIC */

#if defined(CONFIG_BT_CONN_DYNAMIC_CALLBACKS)
static sys_slist_t conn_cbs = SYS_SLIST_STATIC_INIT(&conn_cbs);

#define BT_CONN_CB_DYNAMIC_FOREACH(_cn) \
	for (struct bt_conn_cb *_cn = SYS_SLIST_PEEK_HEAD_CONTAINER(&conn_cbs, _cn, _node); \
	     _cn != NULL; \
	     _cn = SYS_SLIST_PEEK_NEXT_CONTAINER(_cn, _node))
#else
#define BT_CONN_CB_DYNAMIC_FOREACH(_cn) \
	for (struct bt_conn_cb *_cn = NULL; false; )
#endif

static struct bt_conn_tx conn_tx[CONFIG_BT_BUF_ACL_TX_COUNT];

#if defined(CONFIG_BT_CLASSIC)
static struct bt_conn sco_conns[CONFIG_BT_MAX_SCO_CONN];
#endif /* CONFIG_BT_CLASSIC */

/* Helpers for the HCI command operation of a connection, conn->disconnect_op.
 *
 * A pending operation holds a reference to its connection. No pointer stores
 * that reference: the operation is a member of the connection, and the
 * completion function finds the connection with CONTAINER_OF(). Only these
 * three functions handle the reference: conn_hci_send() takes it,
 * conn_hci_cancel() releases it when the cancel succeeds, and conn_hci_take()
 * passes it to the completion function.
 */

/* Send a command through the operation of the connection. The caller keeps
 * its own reference. If 0 is returned, the operation holds a reference of its
 * own to the connection until it completes or is cancelled.
 */
static int conn_hci_send(struct bt_conn *conn, const struct bt_hci_cmd_desc *desc)
{
	/* Take a reference for the operation, which may complete before the
	 * call below returns. The caller has a reference, so bt_conn_ref()
	 * will never return NULL.
	 */
	struct bt_conn *ref = bt_conn_ref(conn);
	int err;

	__ASSERT_NO_MSG(ref != NULL);

	err = bt_hci_cmd_send_cb(&conn->disconnect_op, desc);
	if (err != 0) {
		/* This call queued nothing, so release the reference taken for it */
		bt_conn_unref(ref);
	}

	return err;
}

/* Try to cancel the command of the connection. If the cancel succeeds, the
 * completion function is not called and the operation's reference is released
 * here. It is not the last reference, as the caller holds its own. Otherwise
 * the command completes as usual: with -ECANCELED if its encoder was running,
 * or with the controller's response if it has been passed to the driver.
 */
static void conn_hci_cancel(struct bt_conn *conn)
{
	if (bt_hci_cmd_op_cancel(&conn->disconnect_op) == 0) {
		bt_conn_unref(conn);
	}
}

/* Get the connection of a completed operation, for the completion function.
 * As with bt_conn_take(), the operation's reference moves to the caller,
 * which releases it with bt_conn_unref(). The reference count does not change.
 */
static struct bt_conn *conn_hci_take(struct bt_hci_cmd_op *op)
{
	return CONTAINER_OF(op, struct bt_conn, disconnect_op);
}
#endif /* CONFIG_BT_CONN */

#if defined(CONFIG_BT_CONN_TX)
static void frag_destroy(struct net_buf *buf);

/* Storage for fragments (views) into the upper layers' PDUs. No user data:
 * the HCI driver may use a sent fragment's user data, so the view metadata
 * lives in frag_md_pool below instead.
 */
NET_BUF_POOL_FIXED_DEFINE(fragments, CONFIG_BT_CONN_FRAG_COUNT, 0, 0, frag_destroy);

struct frag_md {
	struct bt_buf_view_meta view_meta;
};
static struct frag_md frag_md_pool[CONFIG_BT_CONN_FRAG_COUNT];

static struct frag_md *get_frag_md(struct net_buf *fragment)
{
	return &frag_md_pool[net_buf_id(fragment)];
}

static void frag_destroy(struct net_buf *frag)
{
	/* allow next view to be allocated (and unlock the parent buf) */
	bt_buf_destroy_view(frag, &get_frag_md(frag)->view_meta);

	LOG_DBG("");

	/* Kick the TX processor to send the rest of the frags. */
	bt_tx_irq_raise();
}

static struct net_buf *get_data_frag(struct net_buf *outside, size_t winsize)
{
	struct net_buf *window;

	__ASSERT_NO_MSG(!bt_buf_has_view(outside));

	/* Keeping a ref is the caller's responsibility */
	window = net_buf_alloc_len(&fragments, 0, K_NO_WAIT);
	if (!window) {
		return window;
	}

	window = bt_buf_make_view(window, outside,
				  winsize, &get_frag_md(window)->view_meta);

	LOG_DBG("get-acl-frag: outside %p window %p size %zu", outside, window, winsize);

	return window;
}
#else /* !CONFIG_BT_CONN_TX */
static struct net_buf *get_data_frag(struct net_buf *outside, size_t winsize)
{
	ARG_UNUSED(outside);
	ARG_UNUSED(winsize);

	/* This will never get called. It's only to allow compilation to take
	 * place and the later linker stage to remove this implementation.
	 */

	return NULL;
}
#endif /* CONFIG_BT_CONN_TX */

#if defined(CONFIG_BT_ISO)
extern struct bt_conn iso_conns[CONFIG_BT_ISO_MAX_CHAN];

/* Callback TX buffers for ISO */
static struct bt_conn_tx iso_tx[CONFIG_BT_ISO_TX_BUF_COUNT];

int bt_conn_iso_init(void)
{
	for (size_t i = 0; i < ARRAY_SIZE(iso_tx); i++) {
		k_fifo_put(&free_tx, &iso_tx[i]);
	}

	return 0;
}
#endif /* CONFIG_BT_ISO */

struct k_sem *bt_conn_get_pkts(struct bt_conn *conn)
{
#if defined(CONFIG_BT_CLASSIC)
#if defined(CONFIG_BT_VOICE_OVER_HCI)
	if (bt_conn_is_sco(conn)) {
		if (bt_dev.br.sco_mtu != 0) {
			return &bt_dev.br.sco_pkts;
		}
		return NULL;
	}
#endif /* CONFIG_BT_VOICE_OVER_HCI */

	if (bt_conn_is_br(conn) || !bt_dev.le.acl_mtu) {
		return &bt_dev.br.pkts;
	}
#endif /* CONFIG_BT_CLASSIC */

#if defined(CONFIG_BT_ISO)
	/* Use ISO pkts semaphore if LE Read Buffer Size command returned
	 * dedicated ISO buffers.
	 */
	if (bt_conn_is_iso(conn)) {
		if (bt_dev.le.iso_mtu && bt_dev.le.iso_limit != 0) {
			return &bt_dev.le.iso_pkts;
		}

		return NULL;
	}
#endif /* CONFIG_BT_ISO */

#if defined(CONFIG_BT_CONN)
	if (bt_dev.le.acl_mtu) {
		return &bt_dev.le.acl_pkts;
	}
#endif /* CONFIG_BT_CONN */

	return NULL;
}

static inline const char *state2str(bt_conn_state_t state)
{
	switch (state) {
	case BT_CONN_DISCONNECTED:
		return "disconnected";
	case BT_CONN_DISCONNECT_COMPLETE:
		return "disconnect-complete";
	case BT_CONN_INITIATING:
		return "initiating";
	case BT_CONN_SCAN_BEFORE_INITIATING:
		return "scan-before-initiating";
	case BT_CONN_INITIATING_FILTER_LIST:
		return "initiating-filter-list";
	case BT_CONN_ADV_CONNECTABLE:
		return "adv-connectable";
	case BT_CONN_ADV_DIR_CONNECTABLE:
		return "adv-dir-connectable";
	case BT_CONN_CONNECTED:
		return "connected";
	case BT_CONN_DISCONNECTING:
		return "disconnecting";
	default:
		return "(unknown)";
	}
}

static void tx_free(struct bt_conn_tx *tx)
{
	LOG_DBG("%p", tx);
	tx->cb = NULL;
	tx->user_data = NULL;
	k_fifo_put(&free_tx, tx);
}

/* The caller holds conn->tx_lock to serialize with disconnect cleanup. */
static sys_snode_t *tx_pending_take(struct bt_conn *conn, struct bt_conn_tx *tx)
{
	sys_snode_t *node;

	if (tx == NULL) {
		node = sys_slist_get(&conn->tx_pending);
	} else {
		node = sys_slist_find_and_remove(&conn->tx_pending, &tx->node) ? &tx->node : NULL;
	}

	if (node != NULL) {
		__ASSERT_NO_MSG(atomic_get(&conn->in_ll));
		atomic_dec(&conn->in_ll);
	}

	return node;
}

#if defined(CONFIG_BT_CONN_TX)
static bool tx_complete_one(struct bt_conn *conn, struct bt_conn_tx *tx)
{
	k_spinlock_key_t key = k_spin_lock(&conn->tx_lock);
	sys_snode_t *node = tx_pending_take(conn, tx);

	if (node != NULL) {
		sys_slist_append(&conn->tx_complete, node);
	}
	k_spin_unlock(&conn->tx_lock, key);

	if (node == NULL) {
		return false;
	}

	k_sem_give(bt_conn_get_pkts(conn));
	bt_conn_tx_notify(conn, false);
	return true;
}

void bt_conn_tx_complete(struct bt_conn *conn, uint16_t count)
{
	while (count--) {
		if (!tx_complete_one(conn, NULL)) {
			LOG_ERR("packets count mismatch");
			__ASSERT_NO_MSG(0);
			break;
		}
	}
}

static struct k_work_q *tx_notify_workqueue_get(void)
{
#if defined(CONFIG_BT_CONN_TX_NOTIFY_WQ)
	return &conn_tx_workq;
#else
	return &k_sys_work_q;
#endif /* CONFIG_BT_CONN_TX_NOTIFY_WQ */
}

static void tx_notify_process(struct bt_conn *conn)
{
	/* TX notify processing is done only from a single thread. */
	__ASSERT_NO_MSG(k_current_get() == k_work_queue_thread_get(tx_notify_workqueue_get()));

	LOG_DBG("conn %p", (void *)conn);

	while (1) {
		struct bt_conn_tx *tx = NULL;
		k_spinlock_key_t key;
		bt_conn_tx_cb_t cb;
		void *user_data;

		key = k_spin_lock(&conn->tx_lock);
		if (!sys_slist_is_empty(&conn->tx_complete)) {
			const sys_snode_t *node = sys_slist_get_not_empty(&conn->tx_complete);

			tx = CONTAINER_OF(node, struct bt_conn_tx, node);
		}
		k_spin_unlock(&conn->tx_lock, key);

		if (!tx) {
			return;
		}

		LOG_DBG("tx %p cb %p user_data %p", tx, tx->cb, tx->user_data);

		/* Copy over the params */
		cb = tx->cb;
		user_data = tx->user_data;

		/* Free up TX notify since there may be user waiting */
		tx_free(tx);

		/* Run the callback, at this point it should be safe to
		 * allocate new buffers since the TX should have been
		 * unblocked by tx_free.
		 */
		if (cb) {
			cb(conn, user_data, 0);
		}

		LOG_DBG("raise TX IRQ");
		bt_tx_irq_raise();
	}
}
#endif /* CONFIG_BT_CONN_TX */

void bt_conn_tx_notify(struct bt_conn *conn, bool wait_for_completion)
{
#if defined(CONFIG_BT_CONN_TX)
	/* Ensure that function is called only from a single context. */
	if (k_current_get() == k_work_queue_thread_get(tx_notify_workqueue_get())) {
		/* What the queued work would do is done here, and a TX context
		 * completed later queues it again. Running work is this context
		 * itself, and cancelling it would refuse the next submission.
		 */
		if ((k_work_busy_get(&conn->tx_complete_work) & K_WORK_RUNNING) == 0) {
			(void)k_work_cancel(&conn->tx_complete_work);
		}

		tx_notify_process(conn);
	} else {
		struct k_work_sync sync;
		__maybe_unused int err;

		err = k_work_submit_to_queue(tx_notify_workqueue_get(), &conn->tx_complete_work);
		__ASSERT(err >= 0, "couldn't submit (err %d)", err);

		if (wait_for_completion) {
			(void)k_work_flush(&conn->tx_complete_work, &sync);
		}
	}
#else
	ARG_UNUSED(conn);
	ARG_UNUSED(wait_for_completion);
#endif /* CONFIG_BT_CONN_TX */
}

/* An ACL connection sends its HCI Disconnect as an operation, without
 * waiting. The other types still wait for the command. An ISO channel changes
 * its own state only after a successful call, so an asynchronous Disconnect of
 * an ISO channel would also have to restore that state when the controller
 * rejects the command, which this operation does not do.
 */
static bool conn_disconnects_async(const struct bt_conn *conn)
{
	return bt_conn_is_le(conn) || bt_conn_is_br(conn);
}

struct bt_conn *bt_conn_new(struct bt_conn *conns, size_t size)
{
	struct bt_conn *conn = NULL;
	int i;

	for (i = 0; i < size; i++) {
		if (atomic_cas(&conns[i].ref, 0, 1)) {
			conn = &conns[i];
			break;
		}
	}

	if (!conn) {
		return NULL;
	}

	(void)memset(conn, 0, offsetof(struct bt_conn, ref));

#if defined(CONFIG_BT_CONN)
	/* The deferred work must run on the Bluetooth workqueue: it performs
	 * channel and profile teardown, and the non-blocking work
	 * cancellations in those paths are only guaranteed to be effective
	 * against work items running on the same workqueue.
	 */
	k_work_init_delayable(&conn->deferred_work, deferred_work);
#endif /* CONFIG_BT_CONN */
#if defined(CONFIG_BT_CONN_TX)
	k_work_init(&conn->tx_complete_work, tx_complete_work);
#endif /* CONFIG_BT_CONN_TX */

	return conn;
}

void bt_conn_reset_rx_state(struct bt_conn *conn)
{
	if (!conn->rx) {
		return;
	}

	net_buf_drop(&conn->rx);
}

static void bt_acl_recv(struct bt_conn *conn, struct net_buf *buf,
			uint8_t flags)
{
	uint16_t acl_total_len;

	/* Check packet boundary flags */
	switch (flags) {
	case BT_ACL_START:
		if (conn->rx) {
			LOG_ERR("Unexpected first L2CAP frame");
			bt_conn_reset_rx_state(conn);
		}

		LOG_DBG("First, len %u final %u", buf->len,
			(buf->len < sizeof(uint16_t)) ? 0 : sys_get_le16(buf->data));

		conn->rx = buf;
		break;
	case BT_ACL_CONT:
		if (!conn->rx) {
			LOG_ERR("Unexpected L2CAP continuation");
			bt_conn_reset_rx_state(conn);
			net_buf_unref(buf);
			return;
		}

		if (!buf->len) {
			LOG_DBG("Empty ACL_CONT");
			net_buf_unref(buf);
			return;
		}

		if (buf->len > net_buf_tailroom(conn->rx)) {
			LOG_ERR("Not enough buffer space for L2CAP data");

			/* Frame is not complete but we still pass it to L2CAP
			 * so that it may handle error on protocol level
			 * eg disconnect channel.
			 */
			bt_l2cap_recv(conn, conn->rx, false);
			conn->rx = NULL;
			net_buf_unref(buf);
			return;
		}

		net_buf_add_mem(conn->rx, buf->data, buf->len);
		net_buf_unref(buf);
		break;
	default:
		/* BT_ACL_START_NO_FLUSH and BT_ACL_COMPLETE are not allowed on
		 * LE-U from Controller to Host.
		 * Only BT_ACL_POINT_TO_POINT is supported.
		 */
		LOG_ERR("Unexpected ACL flags (0x%02x)", flags);
		bt_conn_reset_rx_state(conn);
		net_buf_unref(buf);
		return;
	}

	if (conn->rx->len < sizeof(uint16_t)) {
		/* Still not enough data received to retrieve the L2CAP header
		 * length field.
		 */
		return;
	}

	acl_total_len = sys_get_le16(conn->rx->data) + sizeof(struct bt_l2cap_hdr);

	if (conn->rx->len < acl_total_len) {
		/* L2CAP frame not complete. */
		return;
	}

	if (!bt_conn_is_br(conn) && (conn->rx->len > acl_total_len)) {
		LOG_ERR("ACL len mismatch (%u > %u)", conn->rx->len, acl_total_len);
		bt_conn_reset_rx_state(conn);
		return;
	}

	/* L2CAP frame complete. */
	buf = net_buf_take(&conn->rx);

	LOG_DBG("Successfully parsed %u byte L2CAP packet", buf->len);
	if (bt_conn_is_br(conn)) {
		bt_br_acl_recv(conn, buf, true);
	} else {
		bt_l2cap_recv(conn, buf, true);
	}
}

void bt_conn_recv(struct bt_conn *conn, struct net_buf *buf, uint8_t flags)
{
	/* Make sure we notify any pending TX callbacks before processing
	 * new data for this connection.
	 *
	 * Always do so from the same context for sanity. In this case that will
	 * be either a dedicated Bluetooth connection TX workqueue or system workqueue.
	 */
	bt_conn_tx_notify(conn, true);

	LOG_DBG("handle %u len %u flags %02x", conn->handle, buf->len, flags);

	if (IS_ENABLED(CONFIG_BT_ISO_RX) && bt_conn_is_iso(conn)) {
		bt_iso_recv(conn, buf, flags);
		return;
	} else if (IS_ENABLED(CONFIG_BT_VOICE_OVER_HCI) && bt_conn_is_sco(conn)) {
		bt_sco_recv(conn, buf, flags);
		return;
	} else if (IS_ENABLED(CONFIG_BT_CONN)) {
		bt_acl_recv(conn, buf, flags);
	} else {
		__ASSERT(false, "Invalid connection type %u", conn->type);
	}
}

static bool dont_have_tx_context(struct bt_conn *conn)
{
	return k_fifo_is_empty(&free_tx);
}

static struct bt_conn_tx *conn_tx_alloc(void)
{
	struct bt_conn_tx *ret = k_fifo_get(&free_tx, K_NO_WAIT);

	LOG_DBG("%p", ret);

	return ret;
}

enum {
	FRAG_START,
	FRAG_CONT,
	FRAG_SINGLE,
	FRAG_END
};

static int send_acl(struct bt_conn *conn, struct net_buf *buf, uint8_t flags)
{
	struct bt_hci_acl_hdr *hdr;

	switch (flags) {
	case FRAG_START:
	case FRAG_SINGLE:
		flags = BT_ACL_START_NO_FLUSH;
#if defined(CONFIG_BT_CLASSIC)
		if (conn->type == BT_CONN_TYPE_BR && conn->br.tx_pdu_flushable) {
			flags = BT_ACL_START;
		}
#endif /* CONFIG_BT_CLASSIC */
		break;
	case FRAG_CONT:
	case FRAG_END:
		flags = BT_ACL_CONT;
		break;
	default:
		return -EINVAL;
	}

	hdr = net_buf_push(buf, sizeof(*hdr));
	hdr->handle = sys_cpu_to_le16(bt_acl_handle_pack(conn->handle, flags));
	hdr->len = sys_cpu_to_le16(buf->len - sizeof(*hdr));

	net_buf_push_u8(buf, BT_HCI_H4_ACL);

	return bt_send(buf);
}

static enum bt_iso_timestamp contains_iso_timestamp(struct net_buf *buf)
{
	enum bt_iso_timestamp ts;

	if (net_buf_headroom(buf) ==
	    (BT_BUF_ISO_SIZE(0) - sizeof(struct bt_hci_iso_sdu_ts_hdr))) {
		ts = BT_ISO_TS_PRESENT;
	} else {
		ts = BT_ISO_TS_ABSENT;
	}

	return ts;
}

static int send_iso(struct bt_conn *conn, struct net_buf *buf, uint8_t flags)
{
	struct bt_hci_iso_hdr *hdr;
	enum bt_iso_timestamp ts;

	switch (flags) {
	case FRAG_START:
		flags = BT_ISO_START;
		break;
	case FRAG_CONT:
		flags = BT_ISO_CONT;
		break;
	case FRAG_SINGLE:
		flags = BT_ISO_SINGLE;
		break;
	case FRAG_END:
		flags = BT_ISO_END;
		break;
	default:
		return -EINVAL;
	}

	/* The TS bit is set by `iso.c:conn_iso_send`. This special byte
	 * prepends the whole SDU, and won't be there for individual fragments.
	 *
	 * Conveniently, it is only legal to set the TS bit on the first HCI
	 * fragment, so we don't have to pass this extra metadata around for
	 * every fragment, only the first one.
	 */
	if (flags == BT_ISO_SINGLE || flags == BT_ISO_START) {
		ts = contains_iso_timestamp(buf);
	} else {
		ts = BT_ISO_TS_ABSENT;
	}

	hdr = net_buf_push(buf, sizeof(*hdr));
	hdr->handle = sys_cpu_to_le16(bt_iso_handle_pack(conn->handle, flags, ts));
	hdr->len = sys_cpu_to_le16(buf->len - sizeof(*hdr));

	net_buf_push_u8(buf, BT_HCI_H4_ISO);

	return bt_send(buf);
}

static int send_sco(struct bt_conn *conn, struct net_buf *buf, uint8_t flags)
{
#if defined(CONFIG_BT_VOICE_OVER_HCI)
	struct bt_hci_sco_hdr *hdr;

	switch (flags) {
	case FRAG_SINGLE:
		break;
	default:
		LOG_ERR("Partial packet is unsupported");
		return -EINVAL;
	}

	hdr = net_buf_push(buf, sizeof(*hdr));
	hdr->handle = sys_cpu_to_le16(bt_sco_handle_pack(conn->handle, 0));
	hdr->len = buf->len - sizeof(*hdr);

	net_buf_push_u8(buf, BT_HCI_H4_SCO);

	return bt_send(buf);
#else
	return -ENOTSUP;
#endif /* CONFIG_BT_VOICE_OVER_HCI */
}

static inline uint16_t conn_mtu(struct bt_conn *conn)
{
#if defined(CONFIG_BT_CLASSIC)
#if defined(CONFIG_BT_VOICE_OVER_HCI)
	if (bt_conn_is_sco(conn)) {
		return bt_dev.br.sco_mtu;
	}
#endif /* CONFIG_BT_VOICE_OVER_HCI */

	if (bt_conn_is_br(conn) || (!bt_conn_is_iso(conn) && !bt_dev.le.acl_mtu)) {
		return bt_dev.br.mtu;
	}
#endif /* CONFIG_BT_CLASSIC */
#if defined(CONFIG_BT_ISO)
	if (bt_conn_is_iso(conn)) {
		return bt_dev.le.iso_mtu;
	}
#endif /* CONFIG_BT_ISO */
#if defined(CONFIG_BT_CONN)
	return bt_dev.le.acl_mtu;
#else
	return 0;
#endif /* CONFIG_BT_CONN */
}

static bool is_iso_tx_conn(struct bt_conn *conn)
{
	return IS_ENABLED(CONFIG_BT_ISO_TX) && bt_conn_is_iso(conn);
}

static bool is_sco_conn(struct bt_conn *conn)
{
	return IS_ENABLED(CONFIG_BT_VOICE_OVER_HCI) && bt_conn_is_sco(conn);
}

static bool is_acl_conn(struct bt_conn *conn)
{
	return bt_conn_is_le(conn) || bt_conn_is_br(conn);
}

static bool is_bis_tx_conn(struct bt_conn *conn)
{
#if defined(CONFIG_BT_ISO_BROADCASTER)
	return bt_conn_is_iso(conn) && conn->iso.info.type == BT_ISO_CHAN_TYPE_BROADCASTER;
#else
	return false;
#endif /* CONFIG_BT_ISO_BROADCASTER */
}

static int send_buf(struct bt_conn *conn, struct net_buf *buf,
		    size_t len, bt_conn_tx_cb_t cb, void *ud)
{
	struct net_buf *frag = NULL;
	struct bt_conn_tx *tx = NULL;
	k_spinlock_key_t key;
	bool pending;
	uint8_t flags;
	int err;

	if (buf->len == 0) {
		__ASSERT_NO_MSG(0);

		err = -EMSGSIZE;
		goto error_return;
	}

	if (bt_buf_has_view(buf)) {
		__ASSERT_NO_MSG(0);

		err = -EIO;
		goto error_return;
	}

	LOG_DBG("conn %p buf %p len %zu buf->len %u cb %p ud %p",
		conn, buf, len, buf->len, cb, ud);

	/* Acquire the right to send 1 packet to the controller */
	if (k_sem_take(bt_conn_get_pkts(conn), K_NO_WAIT)) {
		/* This shouldn't happen now that we acquire the resources
		 * before calling `send_buf` (in `get_conn_ready`). All
		 * consumers of this semaphore run under the host lock
		 * (held across the whole TX processing pass), and givers
		 * only ever increase the count. So the sem value cannot
		 * have decreased since the get_conn_ready() check.
		 */
		__ASSERT(0, "No controller bufs");

		err = -ENOMEM;
		goto error_return;
	}

	/* Allocate and set the TX context */
	tx = conn_tx_alloc();

	/* See big comment above */
	if (!tx) {
		__ASSERT(0, "No TX context");
		k_sem_give(bt_conn_get_pkts(conn));
		err = -ENOMEM;
		goto error_return;
	}

	tx->cb = cb;
	tx->user_data = ud;

	uint16_t frag_len = MIN(conn_mtu(conn), len);

	/* Check that buf->ref is 1 or 2. It would be 1 if this
	 * was the only reference (e.g. buf was removed
	 * from the conn tx_queue). It would be 2 if the
	 * tx_data_pull kept it on the tx_queue for segmentation.
	 */
	__ASSERT_NO_MSG((buf->ref == 1) || (buf->ref == 2));

	/* The reference is always transferred to the frag, so when
	 * the frag is destroyed, the parent reference is decremented.
	 */
	frag = get_data_frag(buf, frag_len);

	/* Caller is supposed to check we have all resources to send */
	__ASSERT_NO_MSG(frag != NULL);

	/* If the current buffer doesn't fit a controller buffer */
	if (len > conn_mtu(conn)) {
		flags = conn->next_is_frag ? FRAG_CONT : FRAG_START;
		conn->next_is_frag = true;
	} else {
		flags = conn->next_is_frag ? FRAG_END : FRAG_SINGLE;
		conn->next_is_frag = false;
	}

	LOG_DBG("send frag: buf %p len %d", frag, frag_len);

	/* At this point, the buffer is either a fragment or a full HCI packet.
	 * The flags are also valid.
	 */
	LOG_DBG("conn %p buf %p len %u flags 0x%02x",
		conn, frag, frag->len, flags);

	/* Keep track of sent buffers. We have to append _before_
	 * sending, as we might get pre-empted if the HCI driver calls
	 * k_yield() before returning.
	 *
	 * In that case, the controller could also send a num-complete-packets
	 * event and our handler will be confused that there is no corresponding
	 * callback node in the `tx_pending` list.
	 */
	key = k_spin_lock(&conn->tx_lock);
	atomic_inc(&conn->in_ll);
	sys_slist_append(&conn->tx_pending, &tx->node);
	k_spin_unlock(&conn->tx_lock, key);

	if (is_iso_tx_conn(conn)) {
		err = send_iso(conn, frag, flags);
	} else if (is_acl_conn(conn)) {
		err = send_acl(conn, frag, flags);
	} else if (IS_ENABLED(CONFIG_BT_VOICE_OVER_HCI) && is_sco_conn(conn)) {
		err = send_sco(conn, frag, flags);
	} else {
		err = -EINVAL; /* asserts may be disabled */
		__ASSERT(false, "Invalid connection type %u", conn->type);
	}

	if (!err) {
#if defined(CONFIG_BT_VOICE_OVER_HCI)
		if (is_sco_conn(conn) && !bt_dev.br.sco_h2c_fc_enabled) {
			/* No NoCP event is expected. A priority disconnect may have
			 * already reclaimed this TX context while the driver was sending.
			 */
			(void)tx_complete_one(conn, tx);
		}
#endif /* CONFIG_BT_VOICE_OVER_HCI */
		return 0;
	}

	key = k_spin_lock(&conn->tx_lock);
	pending = tx_pending_take(conn, tx) != NULL;
	k_spin_unlock(&conn->tx_lock, key);

	LOG_ERR("Unable to send to driver (err %d)", err);

	/* If we get here, something has seriously gone wrong: the `parent` buf
	 * (of which the current fragment belongs) should also be destroyed.
	 */
	net_buf_unref(frag);

	/* `buf` might not get destroyed right away because it may
	 * still be on a conn tx_queue, and its `tx` pointer will still
	 * be reachable. Make sure that we don't try to use the
	 * destroyed context later.
	 */
	if (pending) {
		conn_tx_destroy(conn, tx);
		k_sem_give(bt_conn_get_pkts(conn));
	}

	/* Merge HCI driver errors */
	return -EIO;

error_return:
	/* Runtime handling of fatal errors when ASSERTS are disabled.
	 * Unref the buf and invoke callback with the error.
	 */
	net_buf_unref(buf);
	if (cb) {
		cb(conn, ud, err);
	}
	return err;
}

static void conn_destroy(struct bt_conn *conn, void *data)
{
	if (conn->state == BT_CONN_CONNECTED ||
	    conn->state == BT_CONN_DISCONNECTING) {
		bt_conn_set_state(conn, BT_CONN_DISCONNECT_COMPLETE);
	}

	if (conn->state != BT_CONN_DISCONNECTED) {
		bt_conn_set_state(conn, BT_CONN_DISCONNECTED);
	}
}

void bt_conn_cleanup_all(void)
{
	bt_conn_foreach(BT_CONN_TYPE_ALL, conn_destroy, NULL);
}

#if defined(CONFIG_BT_CONN)
/* Returns true if L2CAP has data to send on this conn */
static bool acl_has_data(struct bt_conn *conn)
{
	return sys_slist_peek_head(&conn->l2cap_data_ready) != NULL;
}
#endif	/* defined(CONFIG_BT_CONN) */

/* Whether c is an ACL connection that can send and holds as many packets in
 * the controller as conn or fewer, so that conn gives way to it
 */
static bool can_take_turn(struct bt_conn *conn, struct bt_conn *c)
{
	struct k_sem *pkts;

	if ((c == conn) || !is_acl_conn(c) || (c->state != BT_CONN_CONNECTED) ||
	    (c->has_data == NULL) || !c->has_data(c) ||
	    atomic_test_bit(c->flags, BT_CONN_TX_FAILED) ||
	    atomic_test_bit(c->flags, BT_CONN_TX_SKIPPED)) {
		return false;
	}

	pkts = bt_conn_get_pkts(c);

	return (pkts != NULL) && (k_sem_count_get(pkts) > 0U) &&
	       (atomic_get(&c->in_ll) <= atomic_get(&conn->in_ll));
}

/* Connection "Scheduler" of sorts:
 *
 * Will try to get the optimal number of queued buffers for the connection.
 *
 * Decides when to move on to the next connection. How the controller's
 * buffers are shared between connections is up to get_conn_ready().
 */
static bool should_stop_tx(struct bt_conn *conn)
{
	struct bt_conn *c;

	LOG_DBG("%p", conn);

	if (conn->state != BT_CONN_CONNECTED) {
		return true;
	}

	if (!conn->has_data(conn)) {
		LOG_DBG("No more data for %p", conn);
		return true;
	}

	/* Give way to another ACL connection that can send and holds as many
	 * packets in the controller or fewer. Otherwise a connection whose
	 * packets complete quickly keeps its place at the head of the list.
	 * ISO channels do not take part.
	 */
	SYS_SLIST_FOR_EACH_CONTAINER(&bt_dev.le.conn_ready, c, _conn_ready) {
		if (is_acl_conn(conn) && can_take_turn(conn, c)) {
			LOG_DBG("%p gives way to %p", conn, c);
			return true;
		}
	}

	/* Queue only 3 buffers per-conn for now */
	if (atomic_get(&conn->in_ll) < 3) {
		/* The goal of this heuristic is to allow the link-layer to
		 * extend an ACL connection event as long as the application
		 * layer can provide data.
		 *
		 * Here we chose three buffers, as some LLs need two enqueued
		 * packets to be able to set the more-data bit, and one more
		 * buffer to allow refilling by the app while one of them is
		 * being sent over-the-air.
		 */
		return false;
	}

	return true;
}

void bt_conn_data_ready(struct bt_conn *conn)
{
	bool added;

	LOG_DBG("DR");

	bt_conn_ref(conn);

	/* The conn_ready list is only ever modified under the host lock:
	 * here (append, any thread context) and in get_conn_ready() (remove,
	 * TX processor context, which holds the lock across the whole pass).
	 */
	bt_dev_lock();

	if (!sys_slist_find(&bt_dev.le.conn_ready, &conn->_conn_ready, NULL)) {
		sys_slist_append(&bt_dev.le.conn_ready, &conn->_conn_ready);

		added = true;
	} else {
		added = false;
	}

	bt_dev_unlock();

	if (!added) {
		bt_conn_unref(conn);
	}

	LOG_DBG("Connection %p %s conn_ready list", conn, added ? "added to" : "already in");

	/* Kick the TX processor */
	bt_tx_irq_raise();
}

static bool cannot_send_to_controller(struct bt_conn *conn)
{
	return k_sem_count_get(bt_conn_get_pkts(conn)) == 0;
}

static bool held_back_by_disable(struct bt_conn *conn)
{
	/* bt_disable() clears BT_DEV_READY and takes the connections down only
	 * once the controller has been reset. Until then what is queued for
	 * them stays where it is, to be dealt with by the teardown as for any
	 * connection that goes away with data queued.
	 */
	return conn->state == BT_CONN_CONNECTED && !atomic_test_bit(bt_dev.flags, BT_DEV_READY);
}

static bool held_back_by_tx_failure(struct bt_conn *conn)
{
	/* A connection that failed to send is being disconnected, see
	 * bt_conn_tx_processor().
	 */
	return conn->state == BT_CONN_CONNECTED && atomic_test_bit(conn->flags, BT_CONN_TX_FAILED);
}

static bool dont_have_viewbufs(void)
{
#if defined(CONFIG_BT_CONN_TX)
	/* The LIFO only tracks buffers that have been destroyed at least once,
	 * hence the uninit check beforehand.
	 */
	if (fragments.uninit_count > 0) {
		/* If there are uninitialized bufs, we are guaranteed allocation. */
		return false;
	}

	/* In practice k_fifo == k_lifo ABI. */
	return k_fifo_is_empty(&fragments.free);

#else  /* !CONFIG_BT_CONN_TX */
	return false;
#endif	/* CONFIG_BT_CONN_TX */
}

__maybe_unused static bool dont_have_methods(struct bt_conn *conn)
{
	return (conn->tx_data_pull == NULL) ||
		(conn->get_and_clear_cb == NULL) ||
		(conn->has_data == NULL);
}

/* The ACL buffer pools of the controller: one for LE, and one for BR/EDR if it
 * is enabled. Any further pool is counted without caching.
 */
#define ACL_TX_POOLS (1U + (IS_ENABLED(CONFIG_BT_CLASSIC) ? 1U : 0U))

/* The connections on a pool that have data queued or packets in flight,
 * counted once per pass of the TX processor
 */
struct tx_pool_users {
	struct k_sem *pkts;
	unsigned int n;
};

#if defined(CONFIG_BT_CONN)
static unsigned int tx_pool_users_count(struct k_sem *pkts)
{
	unsigned int n = 0U;

	ARRAY_FOR_EACH_PTR(acl_conns, c) {
		if (c->state != BT_CONN_CONNECTED || bt_conn_get_pkts(c) != pkts) {
			continue;
		}

		if (atomic_get(&c->in_ll) > 0 || (c->has_data != NULL && c->has_data(c))) {
			n++;
		}
	}

	return n;
}

static unsigned int tx_pool_users_get(struct tx_pool_users *users, size_t len,
				      struct k_sem *pkts)
{
	unsigned int n;
	size_t i;

	for (i = 0; i < len && users[i].pkts != NULL; i++) {
		if (users[i].pkts == pkts) {
			return users[i].n;
		}
	}

	n = tx_pool_users_count(pkts);

	/* Count without caching once every slot is taken */
	if (i < len) {
		users[i].pkts = pkts;
		users[i].n = n;
	}

	return n;
}
#endif /* CONFIG_BT_CONN */

/* Whether a connection holds fewer of its pool's buffers than its share. The
 * share is the pool's buffers, or the TX contexts if there are fewer, split
 * evenly between the connections on that pool that have data queued or
 * packets in flight, and is at least 1.
 */
static bool below_tx_share(struct bt_conn *conn, struct tx_pool_users *users, size_t len)
{
#if defined(CONFIG_BT_CONN)
	struct k_sem *pkts;
	unsigned int total;
	unsigned int n;

	/* ISO channels have buffers of their own, so the share does not
	 * hold them back
	 */
	if (!is_acl_conn(conn)) {
		return true;
	}

	pkts = bt_conn_get_pkts(conn);
	total = MIN(pkts->limit, ARRAY_SIZE(conn_tx));
	n = MAX(tx_pool_users_get(users, len, pkts), 1U);

	return atomic_get(&conn->in_ll) < MAX(total / n, 1U);
#else
	ARG_UNUSED(users);
	ARG_UNUSED(len);

	/* Only ISO channels, which are not shared */
	return true;
#endif /* CONFIG_BT_CONN */
}

/* Whether a connection on the same pool that was skipped in this pass is below its share. What is
 * free of the pool is left to it then, and does not go to a connection that has its share.
 */
static bool is_pool_reserved(struct bt_conn *conn, struct tx_pool_users *users, size_t len)
{
	struct bt_conn *c;

	SYS_SLIST_FOR_EACH_CONTAINER(&bt_dev.le.conn_ready, c, _conn_ready) {
		if (atomic_test_bit(c->flags, BT_CONN_TX_SKIPPED) && is_acl_conn(c) &&
		    bt_conn_get_pkts(c) == bt_conn_get_pkts(conn) &&
		    below_tx_share(c, users, len)) {
			return true;
		}
	}

	return false;
}

static struct bt_conn *get_conn_ready(void)
{
	struct bt_conn *conn, *tmp;
	struct bt_conn *first = NULL;
	sys_snode_t *prev = NULL;
	sys_snode_t *first_prev = NULL;
	struct tx_pool_users users[ACL_TX_POOLS] = {0};

	/* Called from the TX processor with the host lock held; the lock
	 * serializes conn_ready list access against bt_conn_data_ready().
	 */
	BT_DEV_LOCK_ASSERT();

	if (dont_have_viewbufs()) {
		/* We will get scheduled again when the (view) buffers are freed. If you
		 * hit this a lot, try increasing `CONFIG_BT_CONN_FRAG_COUNT`
		 */
		LOG_DBG("no view bufs");
		return NULL;
	}

	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&bt_dev.le.conn_ready, conn, tmp, _conn_ready) {
		__ASSERT_NO_MSG(tmp != conn);

		/* Iterate over the list of connections that have data to send
		 * and take the first one that can be sent and is below its share
		 * of the controller's buffers, else the first one that can be sent.
		 */

		if (held_back_by_disable(conn)) {
			LOG_DBG("not ready, holding back %p", conn);
			prev = &conn->_conn_ready;
			continue;
		}

		if (held_back_by_tx_failure(conn)) {
			LOG_DBG("sending failed, holding back %p", conn);
			prev = &conn->_conn_ready;
			continue;
		}

		if (atomic_test_bit(conn->flags, BT_CONN_TX_SKIPPED)) {
			LOG_DBG("nothing to send now on %p", conn);
			prev = &conn->_conn_ready;
			continue;
		}

		if (cannot_send_to_controller(conn)) {
			/* When buffers are full, try next connection. */
			LOG_DBG("no LL bufs for %p", conn);
			prev = &conn->_conn_ready;
			continue;
		}

		if (dont_have_tx_context(conn)) {
			/* When TX contexts are not available, try next connection. */
			LOG_DBG("no TX contexts for %p", conn);
			prev = &conn->_conn_ready;
			continue;
		}

		if (dont_have_methods(conn)) {
			/* When a connection is missing mandatory methods, try next connection. */
			LOG_DBG("conn %p (type %d) is missing mandatory methods", conn, conn->type);
			prev = &conn->_conn_ready;
			continue;
		}

		if (below_tx_share(conn, users, ARRAY_SIZE(users))) {
			break;
		}

		if (first == NULL && !is_pool_reserved(conn, users, ARRAY_SIZE(users))) {
			first = conn;
			first_prev = prev;
		}

		prev = &conn->_conn_ready;
	}

	if (conn == NULL) {
		conn = first;
		prev = first_prev;
	}

	if (conn != NULL) {
		if (should_stop_tx(conn)) {
			/* Move reference off the list */
			__ASSERT_NO_MSG(prev != &conn->_conn_ready);
			sys_slist_remove(&bt_dev.le.conn_ready, prev, &conn->_conn_ready);

			/* Append connection to list if it is connected and still has data. The
			 * TX processor is not raised for it here: it goes on with this
			 * connection, and raises itself at the end of the pass unless there is
			 * nothing to send.
			 */
			if (conn->has_data(conn) && (conn->state == BT_CONN_CONNECTED)) {
				LOG_DBG("appending %p to back of TX queue", conn);
				sys_slist_append(&bt_dev.le.conn_ready, &conn->_conn_ready);
				(void)bt_conn_ref(conn);
			}

			return conn;
		}

		return bt_conn_ref(conn);
	}

	/* No connection has data to send */
	return NULL;
}

/* Crazy that this file is compiled even if this is not true, but here we are. */
#if defined(CONFIG_BT_CONN)
static void acl_get_and_clear_cb(struct bt_conn *conn, struct net_buf *buf,
				 bt_conn_tx_cb_t *cb, void **ud)
{
	__ASSERT_NO_MSG(is_acl_conn(conn));

	*cb = closure_cb(buf->user_data);
	*ud = closure_data(buf->user_data);
	memset(buf->user_data, 0, buf->user_data_size);
}
#endif	/* defined(CONFIG_BT_CONN) */

static volatile bool _suspend_tx;

#if defined(CONFIG_BT_TESTING)
void bt_conn_suspend_tx(bool suspend)
{
	_suspend_tx = suspend;

	LOG_DBG("%sing all data TX", suspend ? "suspend" : "resum");

	bt_tx_irq_raise();
}
#endif	/* CONFIG_BT_TESTING */

static int disconnect_conn(struct bt_conn *conn)
{
#if defined(CONFIG_BT_ISO_UNICAST)
	if (bt_conn_is_iso(conn)) {
		/* Takes the state of the ISO channel along */
		return bt_iso_chan_disconnect(conn->iso.chan);
	}
#endif /* CONFIG_BT_ISO_UNICAST */

	return bt_conn_disconnect(conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
}

static void disconnect_after_tx_failure(struct bt_conn *conn, void *data)
{
	int err;

	ARG_UNUSED(data);

	if (!atomic_test_bit(conn->flags, BT_CONN_TX_FAILED)) {
		return;
	}

	if (conn->state != BT_CONN_CONNECTED) {
		atomic_clear_bit(conn->flags, BT_CONN_TX_FAILED);
		return;
	}

	/* The flag holds the connection back for as long as it is connected,
	 * so it stays set while the connection is being disconnected.
	 */
	err = disconnect_conn(conn);
	if (err == 0) {
		return;
	}

	/* Still connected, so let it go on sending */
	LOG_WRN("Unable to disconnect %p (err %d)", conn, err);
	atomic_clear_bit(conn->flags, BT_CONN_TX_FAILED);
	bt_tx_irq_raise();
}

static void tx_failure_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	bt_conn_foreach(BT_CONN_TYPE_ISO | BT_CONN_TYPE_SCO, disconnect_after_tx_failure, NULL);
}

/* Disconnecting a connection that is not an ACL connection waits for an HCI
 * command. The TX processor must not wait for one, because it holds the host
 * lock, see tx_processor(). In a build with only ACL connections, nothing
 * uses this work item.
 */
static K_WORK_DEFINE(tx_failure_work, tx_failure_handler);

/* Get the next connection to serve, and what it sends. buf is NULL if the connection is no longer
 * connected or has no data left, and the connection is NULL if there is none to serve.
 *
 * A connection can have data and nothing to send now: the driver may still have the previous
 * fragment of the same buffer, or there is no buffer for the next PDU. It stays in the list and is
 * skipped for the rest of this pass, so that the other connections are served. The TX processor is
 * not raised for it, which would run it again at once and find the same, for as long as that lasts.
 * When the buffer that it waits for is released, frag_destroy() raises the TX processor, or
 * br_tx_buf_destroy().
 */
static struct bt_conn *tx_data_get(struct net_buf **buf, size_t *buf_len)
{
	struct bt_conn *conn, *skipped;

	*buf = NULL;

	while (true) {
		conn = get_conn_ready();
		if (conn == NULL || conn->state != BT_CONN_CONNECTED) {
			break;
		}

		LOG_DBG("processing conn %p", conn);

		/* now that we are guaranteed resources, we can pull data from the upper
		 * layer (L2CAP or ISO).
		 */
		*buf = conn->tx_data_pull(conn, conn_mtu(conn), buf_len);
		if (*buf != NULL || !conn->has_data(conn)) {
			break;
		}

		LOG_DBG("no buf returned");

		/* conn_iso_send() queues data without the host lock (bt_dev_lock()), so
		 * get_conn_ready() may have taken the connection off the list before the data
		 * came. The flag is only cleared for connections in the list.
		 */
		if (sys_slist_find(&bt_dev.le.conn_ready, &conn->_conn_ready, NULL)) {
			atomic_set_bit(conn->flags, BT_CONN_TX_SKIPPED);
		}

		bt_conn_unref(conn);
	}

	SYS_SLIST_FOR_EACH_CONTAINER(&bt_dev.le.conn_ready, skipped, _conn_ready) {
		atomic_clear_bit(skipped->flags, BT_CONN_TX_SKIPPED);
	}

	return conn;
}

void bt_conn_tx_processor(void)
{
	LOG_DBG("start");
	struct bt_conn *conn;
	struct net_buf *buf;
	bt_conn_tx_cb_t cb = NULL;
	size_t buf_len;
	void *ud = NULL;

	if (!IS_ENABLED(CONFIG_BT_CONN_TX)) {
		/* Mom, can we have a real compiler? */
		return;
	}

	if (IS_ENABLED(CONFIG_BT_TESTING) && _suspend_tx) {
		return;
	}

	conn = tx_data_get(&buf, &buf_len);

	if (!conn) {
		LOG_DBG("no connection wants to do stuff");
		return;
	}

	if (!buf) {
		LOG_DBG("conn %p: nothing to send, state %d", conn, conn->state);

		/* A connection without data left leaves the list on the next pass:
		 * run that pass now while the list holds connections, so that those
		 * behind it are served without waiting for a completion or new data.
		 */
		if (!sys_slist_is_empty(&bt_dev.le.conn_ready)) {
			goto raise_and_exit;
		}

		goto exit;
	}

	bool last_buf = conn_mtu(conn) >= buf_len;

	if (last_buf) {
		/* Only pull the callback info from the last buffer.
		 * We still allocate one TX context per-fragment though.
		 */
		conn->get_and_clear_cb(conn, buf, &cb, &ud);
		LOG_DBG("pop: cb %p userdata %p", cb, ud);
	}

	LOG_DBG("TX process: conn %p buf %p (%s)",
		conn, buf, last_buf ? "last" : "frag");

	int err = send_buf(conn, buf, buf_len, cb, ud);

	if (err) {
		if (is_bis_tx_conn(conn)) {
			/* A BIS cannot be disconnected on its own, and
			 * terminating its BIG would take the other BISes down
			 * too: what failed is lost, and sending goes on.
			 */
			LOG_ERR("Failed to send on BIS %p (err %d)", conn, err);
			goto raise_and_exit;
		}

		LOG_ERR("Fatal error (%d). Disconnecting %p", err, conn);

		/* The flag stops sending on the connection for as long as
		 * it is connected. If the controller rejects the disconnect,
		 * the completion of the request clears the flag and sending
		 * resumes. For an ACL connection the request neither blocks
		 * nor allocates, which the TX processor must not do. Other
		 * connection types are disconnected from the Bluetooth
		 * workqueue.
		 */
		atomic_set_bit(conn->flags, BT_CONN_TX_FAILED);
		if (conn_disconnects_async(conn)) {
			err = bt_conn_disconnect(conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
		} else if (IS_ENABLED(CONFIG_BT_ISO) || IS_ENABLED(CONFIG_BT_CLASSIC)) {
			err = bt_work_submit(&tx_failure_work);
		} else {
			err = -ENOTSUP;
		}

		if (err < 0) {
			/* Nothing is going to disconnect the connection */
			LOG_ERR("Unable to disconnect %p (err %d)", conn, err);
			atomic_clear_bit(conn->flags, BT_CONN_TX_FAILED);
		}

		goto exit;
	}

raise_and_exit:
	/* Always kick the TX work. It will self-suspend if it doesn't get
	 * resources or there is nothing left to send.
	 */
	bt_tx_irq_raise();

exit:
	/* Give back the ref that `get_conn_ready()` gave us */
	bt_conn_unref(conn);
}

static void process_unack_tx(struct bt_conn *conn)
{
	LOG_DBG("%p", conn);

	/* What was sent in part is not continued on the object's next
	 * connection: a central CIS keeps its object, without it being zeroed.
	 */
	conn->next_is_frag = false;

	/* Return any unacknowledged packets */
	while (1) {
		struct bt_conn_tx *tx;
		sys_snode_t *node;
		k_spinlock_key_t key;

		key = k_spin_lock(&conn->tx_lock);
		node = tx_pending_take(conn, NULL);
		k_spin_unlock(&conn->tx_lock, key);

		if (!node) {
			bt_tx_irq_raise();
			return;
		}

		tx = CONTAINER_OF(node, struct bt_conn_tx, node);

		conn_tx_destroy(conn, tx);
		k_sem_give(bt_conn_get_pkts(conn));
	}
}

static struct bt_conn *conn_lookup_handle(struct bt_conn *conns, size_t size,
					  uint16_t handle)
{
	int i;

	for (i = 0; i < size; i++) {
		struct bt_conn *conn = bt_conn_ref(&conns[i]);

		if (!conn) {
			continue;
		}

		/* We only care about connections with a valid handle */
		if (!bt_conn_is_handle_valid(conn)) {
			bt_conn_unref(conn);
			continue;
		}

		if (conn->handle != handle) {
			bt_conn_unref(conn);
			continue;
		}

		return conn;
	}

	return NULL;
}

/* Held for every write of conn->state, and for the check before it */
static struct k_spinlock conn_state_lock;

/* Run the exit and entry actions of a transition from old_state to state,
 * after the new state has been stored
 */
static void conn_state_actions(struct bt_conn *conn, bt_conn_state_t old_state,
			       bt_conn_state_t state)
{
	/* Actions needed for exiting the old state */
	switch (old_state) {
	case BT_CONN_INITIATING:
		if (IS_ENABLED(CONFIG_BT_CENTRAL) && bt_conn_is_le(conn)) {
			k_work_cancel_delayable(&conn->deferred_work);
		}
		break;
	default:
		break;
	}

	/* Actions needed for entering the new state */
	switch (state) {
	case BT_CONN_CONNECTED:
		if (bt_conn_is_sco(conn)) {
			if (IS_ENABLED(CONFIG_BT_CLASSIC)) {
				bt_sco_connected(conn);
			}
			break;
		}

		if (bt_conn_is_iso(conn)) {
			bt_iso_connected(conn);
			break;
		}

#if defined(CONFIG_BT_CONN)
		sys_slist_init(&conn->channels);

		if (IS_ENABLED(CONFIG_BT_PERIPHERAL) &&
		    conn->role == BT_CONN_ROLE_PERIPHERAL) {

#if defined(CONFIG_BT_GAP_AUTO_UPDATE_CONN_PARAMS)
			if (bt_conn_is_le(conn)) {
				conn->le.conn_param_retry_countdown =
					CONFIG_BT_CONN_PARAM_RETRY_COUNT;
			}
#endif /* CONFIG_BT_GAP_AUTO_UPDATE_CONN_PARAMS */

			bt_work_schedule(&conn->deferred_work, CONN_UPDATE_TIMEOUT);
		}
#endif /* CONFIG_BT_CONN */

		break;
	case BT_CONN_DISCONNECTED:
		if (bt_conn_is_le(conn)) {
			tak_discard(conn);
			bt_conn_le_tak_enc_done(conn);
		}

		/* The flag is not to carry over to the next connection on this
		 * object, which is not always zeroed first: a central CIS keeps
		 * its object.
		 */
		atomic_clear_bit(conn->flags, BT_CONN_TX_FAILED);
#if defined(CONFIG_BT_CONN)
		/* Cancel a disconnect request that has not been sent yet, as
		 * it is no longer needed.
		 */
		conn_hci_cancel(conn);

		if (bt_conn_is_sco(conn)) {
			if (IS_ENABLED(CONFIG_BT_CLASSIC)) {
				bt_sco_disconnected(conn);
			}
			bt_conn_unref(conn);
			break;
		}

		/* Notify disconnection and queue a dummy buffer to wake
		 * up and stop the tx thread for states where it was
		 * running.
		 */
		switch (old_state) {
		case BT_CONN_DISCONNECT_COMPLETE:
			bt_conn_tx_notify(conn, true);

			bt_conn_reset_rx_state(conn);

			/* deferred_work() is not cancelled first: cancelling it while it
			 * runs, e.g. for a parameter update, makes the reschedule below
			 * fail and the cleanup is lost. BT_CONN_CLEANUP marks it as due.
			 */
			atomic_set_bit(conn->flags, BT_CONN_CLEANUP);

			LOG_DBG("trigger disconnect work");
			bt_work_reschedule(&conn->deferred_work, K_NO_WAIT);

			/* The last ref will be dropped during cleanup */
			break;
		case BT_CONN_INITIATING:
			/* LE Create Connection command failed. This might be
			 * directly from the API, don't notify application in
			 * this case.
			 */
			if (conn->err) {
				notify_connected(conn);
			}

			bt_conn_unref(conn);
			break;
		case BT_CONN_SCAN_BEFORE_INITIATING:
			/* This indicates that connection establishment
			 * has been stopped. This could either be triggered by
			 * the application through bt_conn_disconnect or by
			 * timeout set by bt_conn_le_create_param.timeout.
			 */
			if (IS_ENABLED(CONFIG_BT_CENTRAL)) {
				int err = bt_le_scan_user_remove(BT_LE_SCAN_USER_CONN);

				if (err) {
					LOG_WRN("Error while removing conn user from scanner (%d)",
						err);
				}

				if (conn->err) {
					notify_connected(conn);
				}
			}
			bt_conn_unref(conn);
			break;
		case BT_CONN_ADV_DIR_CONNECTABLE:
			/* this indicate Directed advertising stopped */
			if (conn->err) {
				notify_connected(conn);
			}

			bt_conn_unref(conn);
			break;
		case BT_CONN_INITIATING_FILTER_LIST:
			/* this indicates LE Create Connection with filter
			 * policy has been stopped. This can only be triggered
			 * by the application, so don't notify.
			 */
			bt_conn_unref(conn);
			break;
		case BT_CONN_ADV_CONNECTABLE:
			/* This can only happen when application stops the
			 * advertiser, conn->err is never set in this case.
			 */
			bt_conn_unref(conn);
			break;
		case BT_CONN_CONNECTED:
		case BT_CONN_DISCONNECTING:
		case BT_CONN_DISCONNECTED:
			/* Cannot happen. */
			LOG_WRN("Invalid (%u) old state", state);
			break;
		}
		break;
	case BT_CONN_INITIATING_FILTER_LIST:
		break;
	case BT_CONN_ADV_CONNECTABLE:
		break;
	case BT_CONN_SCAN_BEFORE_INITIATING:
		break;
	case BT_CONN_ADV_DIR_CONNECTABLE:
		break;
	case BT_CONN_INITIATING:
		/* The LE timeout is armed with the state. For other link types
		 * the controller handles the connection timeout.
		 */
		break;
	case BT_CONN_DISCONNECTING:
		break;
#endif /* CONFIG_BT_CONN */
	case BT_CONN_DISCONNECT_COMPLETE:
#if defined(CONFIG_BT_CONN)
		/* The Bluetooth workqueue may not set BT_CONN_DISCONNECTED
		 * for some time, for example when this runs on the priority
		 * receive path. Until then, an encoded request could still be
		 * sent when a command credit arrives, and by that time the
		 * controller may have assigned the handle to a new connection.
		 */
		conn_hci_cancel(conn);
#endif /* CONFIG_BT_CONN */

		if (conn->err == BT_HCI_ERR_CONN_FAIL_TO_ESTAB) {
			/* No ACK or data was ever received. The peripheral may be
			 * unaware of the connection attempt.
			 *
			 * Beware of confusing higher layer errors. Anything that looks
			 * like it's from the remote is synthetic.
			 */
			LOG_WRN("conn %p failed to establish. RF noise?", conn);
		}

		process_unack_tx(conn);
		break;
	default:
		LOG_WRN("no valid (%u) state was set", state);

		break;
	}
}

void bt_conn_set_state(struct bt_conn *conn, bt_conn_state_t state)
{
	bt_conn_state_t old_state;
	k_spinlock_key_t key;

	LOG_DBG("%s -> %s", state2str(conn->state), state2str(state));

	/* Called concurrently from application threads, bt_disable() and the
	 * Bluetooth workqueue, so the state is checked and changed under a
	 * lock: only one caller runs the actions of a transition.
	 */
	key = k_spin_lock(&conn_state_lock);
	old_state = conn->state;
	conn->state = state;

	if (old_state == state) {
		k_spin_unlock(&conn_state_lock, key);
		LOG_WRN("no transition %s", state2str(state));
		return;
	}

	/* For a connection other than ISO, take a reference for the
	 * transition out of DISCONNECTED and keep it until the connection is
	 * DISCONNECTED again. It is taken under the lock, before another
	 * caller can see the new state. The caller holds a reference, so the
	 * count is not zero, and bt_conn_ref() cannot be used here because
	 * its logging can block, which is not allowed under a spinlock.
	 */
	if (old_state == BT_CONN_DISCONNECTED && !bt_conn_is_iso(conn)) {
		__ASSERT(atomic_get(&conn->ref) != 0, "Invalid conn %p", conn);

		(void)atomic_inc(&conn->ref);
	}

#if defined(CONFIG_BT_CENTRAL)
	/* Another thread may leave INITIATING, and cancel the timeout in its
	 * exit actions, before this thread runs the entry actions, so arm
	 * the create timeout under the lock instead.
	 */
	if (state == BT_CONN_INITIATING && bt_conn_is_le(conn) &&
	    bt_dev.create_param.timeout != 0U) {
		(void)bt_work_schedule(&conn->deferred_work,
				       K_MSEC(10 * bt_dev.create_param.timeout));
	}
#endif /* CONFIG_BT_CENTRAL */
	k_spin_unlock(&conn_state_lock, key);

	conn_state_actions(conn, old_state, state);
}

struct bt_conn *bt_conn_lookup_handle(uint16_t handle, enum bt_conn_type type)
{
	struct bt_conn *conn;

#if defined(CONFIG_BT_CONN)
	conn = conn_lookup_handle(acl_conns, ARRAY_SIZE(acl_conns), handle);
	if (conn) {
		goto found;
	}
#endif /* CONFIG_BT_CONN */

#if defined(CONFIG_BT_ISO)
	conn = conn_lookup_handle(iso_conns, ARRAY_SIZE(iso_conns), handle);
	if (conn) {
		goto found;
	}
#endif

#if defined(CONFIG_BT_CLASSIC)
	conn = conn_lookup_handle(sco_conns, ARRAY_SIZE(sco_conns), handle);
	if (conn) {
		goto found;
	}
#endif

found:
	if (conn) {
		if (type & conn->type) {
			return conn;
		}
		LOG_WRN("incompatible handle %u", handle);
		bt_conn_unref(conn);
	}
	return NULL;
}

struct bt_conn *bt_hci_conn_lookup_handle(uint16_t handle)
{
	return bt_conn_lookup_handle(handle, BT_CONN_TYPE_ALL);
}

void bt_conn_foreach(enum bt_conn_type type,
		     void (*func)(struct bt_conn *conn, void *data),
		     void *data)
{
	int i;

#if defined(CONFIG_BT_CONN)
	for (i = 0; i < ARRAY_SIZE(acl_conns); i++) {
		struct bt_conn *conn = bt_conn_ref(&acl_conns[i]);

		if (!conn) {
			continue;
		}

		if (!(conn->type & type)) {
			bt_conn_unref(conn);
			continue;
		}

		func(conn, data);
		bt_conn_unref(conn);
	}
#if defined(CONFIG_BT_CLASSIC)
	if (type & BT_CONN_TYPE_SCO) {
		for (i = 0; i < ARRAY_SIZE(sco_conns); i++) {
			struct bt_conn *conn = bt_conn_ref(&sco_conns[i]);

			if (!conn) {
				continue;
			}

			func(conn, data);
			bt_conn_unref(conn);
		}
	}
#endif /* defined(CONFIG_BT_CLASSIC) */
#endif /* CONFIG_BT_CONN */

#if defined(CONFIG_BT_ISO)
	if (type & BT_CONN_TYPE_ISO) {
		for (i = 0; i < ARRAY_SIZE(iso_conns); i++) {
			struct bt_conn *conn = bt_conn_ref(&iso_conns[i]);

			if (!conn) {
				continue;
			}

			func(conn, data);
			bt_conn_unref(conn);
		}
	}
#endif /* defined(CONFIG_BT_ISO) */
}

struct bt_conn *bt_conn_ref(struct bt_conn *conn)
{
	atomic_val_t old;

	__ASSERT_NO_MSG(conn);

	/* Reference counter must be checked to avoid incrementing ref from
	 * zero, then we should return NULL instead.
	 * Loop on clear-and-set in case someone has modified the reference
	 * count since the read, and start over again when that happens.
	 */
	do {
		old = atomic_get(&conn->ref);

		if (!old) {
			return NULL;
		}
	} while (!atomic_cas(&conn->ref, old, old + 1));

	LOG_DBG("handle %u ref %ld -> %ld", conn->handle, old, old + 1);

	return conn;
}

#if defined(CONFIG_BT_CONN)
static K_SEM_DEFINE(pending_recycled_events, 0, K_SEM_MAX_LIMIT);

static void recycled_work_handler(struct k_work *work)
{
	if (k_sem_take(&pending_recycled_events, K_NO_WAIT) == 0) {
		notify_recycled_conn_slot();
		k_work_submit(work);
	}
}

static K_WORK_DEFINE(recycled_work, recycled_work_handler);
#endif /* CONFIG_BT_CONN */

void bt_conn_unref(struct bt_conn *conn)
{
	atomic_val_t old;
	bool deallocated;
	uint16_t conn_handle;
	/* Used only if CONFIG_ASSERT and CONFIG_BT_CONN_TX. */
	__maybe_unused bool conn_tx_is_pending;

	__ASSERT(conn, "Invalid connection reference");

	/* If we're removing the last reference, the connection object will be
	 * considered freed and possibly re-allocated by the Bluetooth Host stack
	 * as soon as we decrement the counter.
	 * To prevent inconsistencies when accessing the connection's state,
	 * we store its properties of interest before decrementing the ref-count,
	 * then unset the local pointer.
	 */
	conn_handle = conn->handle;
#if CONFIG_BT_CONN_TX && CONFIG_ASSERT
	conn_tx_is_pending = k_work_is_pending(&conn->tx_complete_work);
#endif
	old = atomic_dec(&conn->ref);

	LOG_DBG("handle %u ref %ld -> %ld", conn_handle, old, (old - 1));

	__ASSERT(old > 0, "Conn reference counter is 0");

	/* Whether we removed the last reference. */
	deallocated = (old == 1);
	if (!deallocated) {
		return;
	}

	IF_ENABLED(CONFIG_BT_CONN_TX,
		   (__ASSERT(!conn_tx_is_pending,
			     "tx_complete_work is pending when conn is deallocated");))

#if defined(CONFIG_BT_CONN)
	/* Notify listeners that a slot has been freed and can be taken.
	 * No guarantees are made on requests to claim connection object
	 * as only the first claim will be served.
	 */
	if (IS_ARRAY_ELEMENT(acl_conns, conn)) {
		k_sem_give(&pending_recycled_events);
		k_work_submit(&recycled_work);
	}
#endif /* CONFIG_BT_CONN */
}

void bt_conn_drop(struct bt_conn **orig)
{
	struct bt_conn *conn = bt_conn_take(orig);

	if (conn != NULL) {
		bt_conn_unref(conn);
	}
}

uint8_t bt_conn_index(const struct bt_conn *conn)
{
	ptrdiff_t index = 0;

	switch (conn->type) {
#if defined(CONFIG_BT_ISO)
	case BT_CONN_TYPE_ISO:
		__ASSERT(IS_ARRAY_ELEMENT(iso_conns, conn), "Invalid bt_conn pointer %p not in %p",
			 conn, iso_conns);
		index = ARRAY_INDEX(iso_conns, conn);
		break;
#endif
#if defined(CONFIG_BT_CLASSIC)
	case BT_CONN_TYPE_SCO:
		__ASSERT(IS_ARRAY_ELEMENT(sco_conns, conn), "Invalid bt_conn pointer %p not in %p",
			 conn, sco_conns);
		index = ARRAY_INDEX(sco_conns, conn);
		break;
#endif
	default:
#if defined(CONFIG_BT_CONN)
		__ASSERT(IS_ARRAY_ELEMENT(acl_conns, conn), "Invalid bt_conn pointer %p not in %p",
			 conn, acl_conns);
		index = ARRAY_INDEX(acl_conns, conn);
#else
		__ASSERT(false, "Invalid connection type %u", conn->type);
#endif /* CONFIG_BT_CONN */
		break;
	}

	return (uint8_t)index;
}


#if defined(CONFIG_NET_BUF_LOG)
struct net_buf *bt_conn_create_pdu_timeout_debug(struct net_buf_pool *pool,
						 size_t reserve,
						 k_timeout_t timeout,
						 const char *func, int line)
#else
struct net_buf *bt_conn_create_pdu_timeout(struct net_buf_pool *pool,
					   size_t reserve, k_timeout_t timeout)
#endif
{
	struct net_buf *buf;

	/*
	 * PDU must not be allocated from ISR as we block with 'K_FOREVER'
	 * during the allocation
	 */
	__ASSERT_NO_MSG(!k_is_in_isr());

	if (!K_TIMEOUT_EQ(timeout, K_NO_WAIT) &&
	    k_current_get() == k_work_queue_thread_get(&k_sys_work_q)) {
		LOG_WRN("Timeout discarded. No blocking in syswq.");
		timeout = K_NO_WAIT;
	}

	/*
	 * Only K_FOREVER is forced to K_NO_WAIT here: it is the only timeout
	 * that blocks bt_workq indefinitely, since bt_workq is also what
	 * releases the buffers. Bounded timeouts (e.g. BT_L2CAP_RTX_TIMEOUT)
	 * only stall RX processing briefly and are intentionally left
	 * untouched.
	 */
	if (K_TIMEOUT_EQ(timeout, K_FOREVER) && bt_is_work_thread()) {
		LOG_DBG("Timeout K_FOREVER discarded. No blocking in bt_workq.");
		timeout = K_NO_WAIT;
	}

	if (!pool) {
#if defined(CONFIG_BT_CONN)
		pool = &acl_tx_pool;
#else
		return NULL;
#endif /* CONFIG_BT_CONN */
	}

	if (IS_ENABLED(CONFIG_BT_CONN_LOG_LEVEL_DBG)) {
#if defined(CONFIG_NET_BUF_LOG)
		buf = net_buf_alloc_fixed_debug(pool, K_NO_WAIT, func, line);
#else
		buf = net_buf_alloc(pool, K_NO_WAIT);
#endif
		if (!buf) {
			LOG_WRN("Unable to allocate buffer with K_NO_WAIT");
#if defined(CONFIG_NET_BUF_LOG)
			buf = net_buf_alloc_fixed_debug(pool, timeout, func,
							line);
#else
			buf = net_buf_alloc(pool, timeout);
#endif
		}
	} else {
#if defined(CONFIG_NET_BUF_LOG)
		buf = net_buf_alloc_fixed_debug(pool, timeout, func,
							line);
#else
		buf = net_buf_alloc(pool, timeout);
#endif
	}

	if (!buf) {
		LOG_DBG("Unable to allocate buffer within timeout");
		return NULL;
	}

	reserve += sizeof(struct bt_hci_acl_hdr) + BT_BUF_RESERVE;
	net_buf_reserve(buf, reserve);

	return buf;
}

#if defined(CONFIG_BT_CONN_TX)
static void tx_complete_work(struct k_work *work)
{
	struct bt_conn *conn = CONTAINER_OF(work, struct bt_conn, tx_complete_work);

	tx_notify_process(conn);
}
#endif /* CONFIG_BT_CONN_TX */

#if defined(CONFIG_BT_CONN)
static void notify_recycled_conn_slot(void)
{
	BT_CONN_CB_DYNAMIC_FOREACH(callback) {
		if (callback->recycled) {
			callback->recycled();
		}
	}

	STRUCT_SECTION_FOREACH(bt_conn_cb, cb) {
		if (cb->recycled) {
			cb->recycled();
		}
	}
}
#endif

#if !defined(CONFIG_BT_CONN)
int bt_conn_disconnect(struct bt_conn *conn, uint8_t reason)
{
	ARG_UNUSED(conn);
	ARG_UNUSED(reason);

	/* Dummy implementation to satisfy the compiler */

	return 0;
}
#endif	/* !CONFIG_BT_CONN */

/* Group Connected BT_CONN only in this */
#if defined(CONFIG_BT_CONN)

#if defined(CONFIG_BT_AUTO_PHY_PERIPHERAL_1M)
#define AUTO_PHY_PERIPHERAL                  BT_HCI_LE_PHY_1M
#define AUTO_PHY_PERIPHERAL_PREF             BT_HCI_LE_PHY_PREFER_1M
#define AUTO_PHY_PERIPHERAL_SUPPORTED(_feat) (true)
#elif defined(CONFIG_BT_AUTO_PHY_PERIPHERAL_2M)
#define AUTO_PHY_PERIPHERAL                  BT_HCI_LE_PHY_2M
#define AUTO_PHY_PERIPHERAL_PREF             BT_HCI_LE_PHY_PREFER_2M
#define AUTO_PHY_PERIPHERAL_SUPPORTED(feat)  BT_FEAT_LE_PHY_2M(feat)
#elif defined(CONFIG_BT_AUTO_PHY_PERIPHERAL_CODED)
#define AUTO_PHY_PERIPHERAL                  BT_HCI_LE_PHY_CODED
#define AUTO_PHY_PERIPHERAL_PREF             BT_HCI_LE_PHY_PREFER_CODED
#define AUTO_PHY_PERIPHERAL_SUPPORTED(feat)  BT_FEAT_LE_PHY_CODED(feat)
#else
/* Dummy values when there's no preference */
#define AUTO_PHY_PERIPHERAL                  (0)
#define AUTO_PHY_PERIPHERAL_PREF             (0)
#define AUTO_PHY_PERIPHERAL_SUPPORTED(_feat) (false)
#endif

#if defined(CONFIG_BT_AUTO_PHY_CENTRAL_1M)
#define AUTO_PHY_CENTRAL                  BT_HCI_LE_PHY_1M
#define AUTO_PHY_CENTRAL_PREF             BT_HCI_LE_PHY_PREFER_1M
#define AUTO_PHY_CENTRAL_SUPPORTED(_feat) (true)
#elif defined(CONFIG_BT_AUTO_PHY_CENTRAL_2M)
#define AUTO_PHY_CENTRAL                  BT_HCI_LE_PHY_2M
#define AUTO_PHY_CENTRAL_PREF             BT_HCI_LE_PHY_PREFER_2M
#define AUTO_PHY_CENTRAL_SUPPORTED(feat)  BT_FEAT_LE_PHY_2M(feat)
#elif defined(CONFIG_BT_AUTO_PHY_CENTRAL_CODED)
#define AUTO_PHY_CENTRAL                  BT_HCI_LE_PHY_CODED
#define AUTO_PHY_CENTRAL_PREF             BT_HCI_LE_PHY_PREFER_CODED
#define AUTO_PHY_CENTRAL_SUPPORTED(feat)  BT_FEAT_LE_PHY_CODED(feat)
#else
/* Dummy values when there's no preference */
#define AUTO_PHY_CENTRAL                  (0)
#define AUTO_PHY_CENTRAL_PREF             (0)
#define AUTO_PHY_CENTRAL_SUPPORTED(_feat) (false)
#endif

static int do_phy_update(struct bt_conn *conn)
{
	uint8_t phy, pref;
	bool supported;

	switch (conn->role) {
#if !defined(CONFIG_BT_AUTO_PHY_CENTRAL_NONE)
	case BT_HCI_ROLE_CENTRAL:
		phy = AUTO_PHY_CENTRAL;
		pref = AUTO_PHY_CENTRAL_PREF;
		supported = AUTO_PHY_CENTRAL_SUPPORTED(bt_dev.le.features);
		break;
#endif
#if !defined(CONFIG_BT_AUTO_PHY_PERIPHERAL_NONE)
	case BT_HCI_ROLE_PERIPHERAL:
		phy = AUTO_PHY_PERIPHERAL;
		pref = AUTO_PHY_PERIPHERAL_PREF;
		supported = AUTO_PHY_PERIPHERAL_SUPPORTED(bt_dev.le.features);
		break;
#endif
	default:
		return 0;
	}

	if (!supported) {
		LOG_WRN("PHY 0x%02x not supported", phy);
		return 0;
	}

#if defined(CONFIG_BT_USER_PHY_UPDATE)
	if (IS_ENABLED(CONFIG_BT_EXT_ADV)) {
		/* If the current PHYs are already the preferred PHYs, no need to issue
		 * a PHY update procedure. The current PHYs are BT_GAP_LE_PHY_* values,
		 * so the preferred PHY is converted to the same before comparing.
		 */
		const uint8_t gap_phy = bt_get_phy(phy);

		if (conn->le.phy.tx_phy == gap_phy && conn->le.phy.rx_phy == gap_phy) {
			return 0;
		}
	}
#endif

	return bt_le_set_phy(conn, 0U, pref, pref, BT_HCI_LE_PHY_CODED_ANY);
}

/* Default T_IFS; any value up to it is acceptable. */
#define AUTO_FRAME_SPACE_MAX_US 150U

static int do_frame_space_update(struct bt_conn *conn)
{
	struct bt_conn_le_frame_space_update_param param = {
		.spacing_types = BT_CONN_LE_FRAME_SPACE_TYPES_MASK_ACL_IFS,
		.frame_space_min = 0U,
		.frame_space_max = AUTO_FRAME_SPACE_MAX_US,
	};
	/* Peer features may not be exchanged yet when the auto procedures run. */
	const bool peer_known = atomic_test_bit(conn->flags, BT_CONN_LE_FEATURES_EXCHANGED);

	if ((conn->role == BT_HCI_ROLE_CENTRAL &&
	     !IS_ENABLED(CONFIG_BT_AUTO_FRAME_SPACE_UPDATE_CENTRAL)) ||
	    (conn->role == BT_HCI_ROLE_PERIPHERAL &&
	     !IS_ENABLED(CONFIG_BT_AUTO_FRAME_SPACE_UPDATE_PERIPHERAL))) {
		return 0;
	}

	if (!IS_ENABLED(CONFIG_BT_FRAME_SPACE_UPDATE) ||
	    !BT_FEAT_LE_FRAME_SPACE_UPDATE_SET(bt_dev.le.features)) {
		LOG_WRN("Frame Space Update not supported");
		return 0;
	}

	if (IS_ENABLED(CONFIG_BT_AUTO_FRAME_SPACE_UPDATE_1M)) {
		param.phys |= BT_HCI_LE_FRAME_SPACE_UPDATE_PHY_1M_MASK;
	}

	if (IS_ENABLED(CONFIG_BT_AUTO_FRAME_SPACE_UPDATE_2M) &&
	    BT_FEAT_LE_PHY_2M(bt_dev.le.features) &&
	    (!peer_known || BT_FEAT_LE_PHY_2M(conn->le.features))) {
		param.phys |= BT_HCI_LE_FRAME_SPACE_UPDATE_PHY_2M_MASK;
	}

	if (IS_ENABLED(CONFIG_BT_AUTO_FRAME_SPACE_UPDATE_CODED) &&
	    BT_FEAT_LE_PHY_CODED(bt_dev.le.features) &&
	    (!peer_known || BT_FEAT_LE_PHY_CODED(conn->le.features))) {
		param.phys |= BT_HCI_LE_FRAME_SPACE_UPDATE_PHY_CODED_MASK;
	}

	if (param.phys == 0U) {
		return 0;
	}

	return bt_conn_le_frame_space_update(conn, &param);
}

static bool can_initiate_feature_exchange(struct bt_conn *conn)
{
	/* Spec says both central and peripheral can send the command. However,
	 * peripheral-initiated feature exchange is an optional feature.
	 *
	 * We provide an optimization if we are in the same image as the
	 * controller, as we know at compile time whether it supports or not
	 * peripheral feature exchange.
	 */

	if (IS_ENABLED(CONFIG_BT_CENTRAL) && (conn->role == BT_HCI_ROLE_CENTRAL)) {
		return true;
	}

	if (IS_ENABLED(CONFIG_HAS_BT_CTLR) && IS_ENABLED(CONFIG_BT_CTLR_PER_INIT_FEAT_XCHG)) {
		return true;
	}

	return BT_FEAT_LE_PER_INIT_FEAT_XCHG(bt_dev.le.features);
}

static void perform_auto_initiated_procedures(struct bt_conn *conn, void *unused)
{
	int err;

	ARG_UNUSED(unused);

	LOG_DBG("[%p] Running auto-initiated procedures", conn);

	if (conn->state != BT_CONN_CONNECTED) {
		/* It is possible that connection was disconnected directly from
		 * connected callback so we must check state before doing
		 * connection parameters update.
		 */
		return;
	}

	if (atomic_test_and_set_bit(conn->flags, BT_CONN_AUTO_INIT_PROCEDURES_DONE)) {
		/* We have already run the auto-initiated procedures */
		return;
	}

	if (!atomic_test_bit(conn->flags, BT_CONN_LE_FEATURES_EXCHANGED) &&
	    can_initiate_feature_exchange(conn)) {
		err = bt_hci_le_read_remote_features(conn);
		if (err) {
			LOG_ERR("Failed read remote features (%d)", err);
		}
		if (conn->state != BT_CONN_CONNECTED) {
			return;
		}
	}

	if (IS_ENABLED(CONFIG_BT_REMOTE_VERSION) &&
	    !atomic_test_bit(conn->flags, BT_CONN_AUTO_VERSION_INFO)) {
		err = bt_hci_read_remote_version(conn);
		if (err) {
			LOG_ERR("Failed read remote version (%d)", err);
		}
		if (conn->state != BT_CONN_CONNECTED) {
			return;
		}
	}

	if (IS_ENABLED(CONFIG_BT_PHY_UPDATE) &&
	    (!IS_ENABLED(CONFIG_BT_AUTO_PHY_CENTRAL_NONE) ||
	     !IS_ENABLED(CONFIG_BT_AUTO_PHY_PERIPHERAL_NONE))) {
		err = do_phy_update(conn);
		if (err) {
			LOG_ERR("Failed LE Set PHY (%d)", err);
		}

		if (conn->state != BT_CONN_CONNECTED) {
			return;
		}
	}

	if (IS_ENABLED(CONFIG_BT_AUTO_FRAME_SPACE_UPDATE)) {
		err = do_frame_space_update(conn);
		if (err != 0) {
			/* Expected if the peer does not support Frame Space Update. */
			LOG_WRN("Failed LE Frame Space Update (%d)", err);
		}

		if (conn->state != BT_CONN_CONNECTED) {
			return;
		}
	}

	/* Data length should be automatically updated to the maximum by the
	 * controller. Not updating it is a quirk and this is the workaround.
	 */
	if (IS_ENABLED(CONFIG_BT_AUTO_DATA_LEN_UPDATE) && BT_FEAT_LE_DLE(bt_dev.le.features) &&
	    bt_drv_quirk_no_auto_dle()) {
		uint16_t tx_octets, tx_time;

		err = bt_hci_le_read_max_data_len(&tx_octets, &tx_time);
		if (!err) {
			err = bt_le_set_data_len(conn, tx_octets, tx_time);
			if (err) {
				LOG_ERR("Failed to set data len (%d)", err);
			}
		}
	}

	LOG_DBG("[%p] Successfully ran auto-initiated procedures", conn);
}

/* Executes procedures after a connection is established:
 * - read remote features
 * - read remote version
 * - update PHY
 * - update frame space
 * - update data length
 */
static void auto_initiated_procedures(struct k_work *unused)
{
	ARG_UNUSED(unused);

	bt_conn_foreach(BT_CONN_TYPE_LE, perform_auto_initiated_procedures, NULL);
}

static K_WORK_DEFINE(procedures_on_connect, auto_initiated_procedures);

static void schedule_auto_initiated_procedures(struct bt_conn *conn)
{
	LOG_DBG("[%p] Scheduling auto-init procedures", conn);
	bt_work_submit(&procedures_on_connect);
}

void bt_conn_connected(struct bt_conn *conn)
{
	schedule_auto_initiated_procedures(conn);
	bt_l2cap_connected(conn);
	notify_connected(conn);
}

#if defined(CONFIG_BT_CLASSIC)
void bt_conn_br_refuse(struct bt_conn *conn, uint8_t reason)
{
	int err;

	/* Before the state that lets the priority handler find the handle and
	 * set the reason of the disconnection.
	 */
	conn->err = reason;

	/* Not the connected state, which would let the application use the
	 * connection while the controller handles the command.
	 */
	bt_conn_set_state(conn, BT_CONN_DISCONNECTING);

	err = bt_hci_disconnect(conn->handle, reason);
	if (err != 0) {
		LOG_WRN("Failed to disconnect (err %d)", err);

		/* Most likely the link went down during the check, before
		 * hci_disconn_complete_prio() could find the connection. Take it
		 * down here; deferred_work() notifies the disconnection after
		 * this returns.
		 */
		if (conn->state == BT_CONN_DISCONNECTING) {
			bt_conn_set_state(conn, BT_CONN_DISCONNECT_COMPLETE);
			bt_conn_set_state(conn, BT_CONN_DISCONNECTED);
		}
	}

	/* The peer can send until the link is down, so L2CAP is not started */
	notify_connected(conn);
}

void bt_conn_br_role_changed(struct bt_conn *conn, uint8_t status)
{
	BT_CONN_CB_DYNAMIC_FOREACH(callback) {
		if (callback->br.role_changed) {
			callback->br.role_changed(conn, status);
		}
	}

	STRUCT_SECTION_FOREACH(bt_conn_cb, cb) {
		if (cb->br.role_changed) {
			cb->br.role_changed(conn, status);
		}
	}
}

void bt_conn_br_packet_type_changed(struct bt_conn *conn, uint8_t status, uint16_t packet_type)
{
	BT_CONN_CB_DYNAMIC_FOREACH(callback) {
		if (callback->br.packet_type_changed != NULL) {
			callback->br.packet_type_changed(conn, status, packet_type);
		}
	}

	STRUCT_SECTION_FOREACH(bt_conn_cb, cb) {
		if (cb->br.packet_type_changed != NULL) {
			cb->br.packet_type_changed(conn, status, packet_type);
		}
	}
}
#endif

static bool disconnect_reason_valid(uint8_t reason)
{
	switch (reason) {
	case BT_HCI_ERR_AUTH_FAIL:
	case BT_HCI_ERR_REMOTE_USER_TERM_CONN:
	case BT_HCI_ERR_REMOTE_LOW_RESOURCES:
	case BT_HCI_ERR_REMOTE_POWER_OFF:
	case BT_HCI_ERR_UNSUPP_REMOTE_FEATURE:
	case BT_HCI_ERR_PAIRING_NOT_SUPPORTED:
	case BT_HCI_ERR_UNACCEPT_CONN_PARAM:
		return true;
	default:
		return false;
	}
}

/* Change the state from "from" to "to", but only if the state is still
 * "from". Disconnection Complete is handled in the priority receive path,
 * which can preempt this thread between a check and a write of the state,
 * and moves the connection to BT_CONN_DISCONNECT_COMPLETE.
 * bt_conn_set_state() holds the same lock when it writes the state.
 */
static bool conn_state_swap(struct bt_conn *conn, bt_conn_state_t from, bt_conn_state_t to)
{
	k_spinlock_key_t key;
	bool swapped;

	key = k_spin_lock(&conn_state_lock);

	swapped = (conn->state == from);
	if (swapped) {
		conn->state = to;
	}

	k_spin_unlock(&conn_state_lock, key);

	if (swapped) {
		LOG_DBG("%s -> %s", state2str(from), state2str(to));
	}

	return swapped;
}

static int disconnect_encode(struct net_buf *buf, struct bt_hci_cmd_op *op)
{
	/* The operation is pending, so its reference keeps the connection valid */
	const struct bt_conn *conn = CONTAINER_OF(op, struct bt_conn, disconnect_op);
	struct bt_hci_cp_disconnect *cp;

	/* The connection may have been disconnected, or returned to connected,
	 * since the request was queued.
	 */
	if (conn->state != BT_CONN_DISCONNECTING) {
		return -ENOTCONN;
	}

	cp = net_buf_add(buf, sizeof(*cp));
	cp->handle = sys_cpu_to_le16(conn->handle);
	cp->reason = conn->disconnect_reason;

	return 0;
}

/* Handle the result of the HCI Disconnect command. On success there is
 * nothing to do, as the Disconnection Complete event follows.
 */
static void disconnect_done(struct bt_hci_cmd_op *op, int result)
{
	/* Takes over the operation's reference, which is released below */
	struct bt_conn *conn = conn_hci_take(op);

	/* Apply the policy of a synchronous Disconnect to the negative
	 * results, such as a controller that has stopped responding. Keep
	 * -ECANCELED, from a request that was cancelled or no longer applied
	 * when it was encoded, and the HCI status values for the checks below.
	 */
	if (result < 0 && result != -ECANCELED) {
		result = bt_hci_cmd_op_result(op, result);
	}

	if (result == BT_HCI_ERR_UNKNOWN_CONN_ID) {
		/* The controller has lost the connection without reporting
		 * it, unless hci_disconn_complete_prio() has changed the state
		 * in the meantime. conn_state_swap() checks and changes the
		 * state atomically, so that the teardown does not run twice.
		 */
		if (conn_state_swap(conn, BT_CONN_DISCONNECTING, BT_CONN_DISCONNECT_COMPLETE)) {
			LOG_WRN("conn %p is unknown to the controller", conn);
			conn->err = BT_HCI_ERR_UNKNOWN_CONN_ID;
			conn_state_actions(conn, BT_CONN_DISCONNECTING,
					   BT_CONN_DISCONNECT_COMPLETE);
			bt_hci_conn_lost(conn);
		}
	} else if (result > 0 || result == -EIO || result == -ENOBUFS) {
		/* Rejected by the controller, or never sent to it: the link
		 * is still up, unless a disconnection has happened in the
		 * meantime. Only the state is restored, without the entry
		 * actions of BT_CONN_CONNECTED, which would set the
		 * connection up again. No callback is called, as nothing
		 * has changed for the application.
		 */
		if (conn_state_swap(conn, BT_CONN_DISCONNECTING, BT_CONN_CONNECTED)) {
			LOG_WRN("Unable to disconnect %p (%d)", conn, result);

			/* Let the connection resume sending, even if the
			 * disconnect was due to a failure to send. The TX
			 * processor removed it from its ready list while it was
			 * not connected, so add it back.
			 */
			atomic_clear_bit(conn->flags, BT_CONN_TX_FAILED);
			bt_conn_data_ready(conn);
		}
	} else {
		/* Accepted by the controller: the Disconnection Complete
		 * event finishes the disconnection. Otherwise the Host is
		 * shutting down or has given up on the controller, and
		 * bt_disable() cleans up the connection.
		 */
	}

	/* This may be the last reference */
	bt_conn_unref(conn);
}

static const struct bt_hci_cmd_desc disconnect_cmd = {
	.opcode = BT_HCI_OP_DISCONNECT,
	.encode = disconnect_encode,
	.done = disconnect_done,
};

static int conn_disconnect(struct bt_conn *conn, uint8_t reason)
{
	int err;

	if (!conn_disconnects_async(conn)) {
		err = bt_hci_disconnect(conn->handle, reason);
		if (err != 0) {
			return err;
		}

		if (conn->state == BT_CONN_CONNECTED) {
			bt_conn_set_state(conn, BT_CONN_DISCONNECTING);
		}

		return 0;
	}

	if (!disconnect_reason_valid(reason)) {
		return -EINVAL;
	}

	/* Set up the state and the reason, which the completion relies on,
	 * before the request is queued, as it may complete immediately. The
	 * state is only changed if the connection is still connected: it may
	 * have been disconnected after the caller found it connected.
	 */
	if (!conn_state_swap(conn, BT_CONN_CONNECTED, BT_CONN_DISCONNECTING)) {
		return -ENOTCONN;
	}

	conn->disconnect_reason = reason;

	err = conn_hci_send(conn, &disconnect_cmd);
	if (err == 0) {
		return 0;
	}

	if (err == -EBUSY) {
		/* A disconnect has already been requested */
		return 0;
	}

	/* Nothing was queued. If the state is no longer DISCONNECTING, the
	 * connection was disconnected in the meantime, and the caller is told
	 * so.
	 */
	if (!conn_state_swap(conn, BT_CONN_DISCONNECTING, BT_CONN_CONNECTED)) {
		err = -ENOTCONN;
	}

	return err;
}

int bt_conn_disconnect(struct bt_conn *conn, uint8_t reason)
{
	switch (conn->state) {
	case BT_CONN_SCAN_BEFORE_INITIATING:
		conn->err = reason;
		bt_conn_set_state(conn, BT_CONN_DISCONNECTED);
		return 0;
	case BT_CONN_INITIATING:
		if (bt_conn_is_le(conn)) {
			if (IS_ENABLED(CONFIG_BT_CENTRAL)) {
				k_work_cancel_delayable(&conn->deferred_work);
				return bt_le_create_conn_cancel();
			}
		}
#if defined(CONFIG_BT_ISO)
		else if (bt_conn_is_iso(conn)) {
			return conn_disconnect(conn, reason);
		}
#endif /* CONFIG_BT_ISO */
#if defined(CONFIG_BT_CLASSIC)
		else if (bt_conn_is_br(conn)) {
			return bt_hci_connect_br_cancel(conn);
		} else if (bt_conn_is_sco(conn)) {
			/* There is no HCI cmd to cancel SCO connecting from spec */
			return -EPROTONOSUPPORT;
		}
#endif /* CONFIG_BT_CLASSIC */
		else {
			__ASSERT(false, "Invalid conn type %u", conn->type);
		}

		return 0;
	case BT_CONN_CONNECTED:
		return conn_disconnect(conn, reason);
	case BT_CONN_DISCONNECTING:
		return 0;
	case BT_CONN_DISCONNECTED:
	default:
		return -ENOTCONN;
	}
}

static void notify_connected(struct bt_conn *conn)
{
	BT_CONN_CB_DYNAMIC_FOREACH(callback) {
		if (callback->connected) {
			callback->connected(conn, conn->err);
		}
	}

	STRUCT_SECTION_FOREACH(bt_conn_cb, cb) {
		if (cb->connected) {
			cb->connected(conn, conn->err);
		}
	}
}

static void notify_disconnected(struct bt_conn *conn)
{
	BT_CONN_CB_DYNAMIC_FOREACH(callback) {
		if (callback->disconnected) {
			callback->disconnected(conn, conn->err);
		}
	}

	STRUCT_SECTION_FOREACH(bt_conn_cb, cb) {
		if (cb->disconnected) {
			cb->disconnected(conn, conn->err);
		}
	}
}

#if defined(CONFIG_BT_REMOTE_INFO)
void bt_conn_notify_remote_info(struct bt_conn *conn)
{
	struct bt_conn_remote_info remote_info;
	int err;

	err = bt_conn_get_remote_info(conn, &remote_info);
	if (err) {
		LOG_DBG("Notify remote info failed %d", err);
		return;
	}

	BT_CONN_CB_DYNAMIC_FOREACH(callback) {
		if (callback->remote_info_available) {
			callback->remote_info_available(conn, &remote_info);
		}
	}

	STRUCT_SECTION_FOREACH(bt_conn_cb, cb) {
		if (cb->remote_info_available) {
			cb->remote_info_available(conn, &remote_info);
		}
	}
}
#endif /* defined(CONFIG_BT_REMOTE_INFO) */

#if defined(CONFIG_BT_USER_CONN_PARAM_REJECTED)
void bt_conn_notify_le_param_rejected(struct bt_conn *conn, uint8_t hci_err)
{
	if (IS_ENABLED(CONFIG_BT_CONN_DYNAMIC_CALLBACKS)) {
		BT_CONN_CB_DYNAMIC_FOREACH(callback) {
			if (callback->le_param_update_rejected != NULL) {
				callback->le_param_update_rejected(conn, hci_err);
			}
		}
	}

	STRUCT_SECTION_FOREACH(bt_conn_cb, cb) {
		if (cb->le_param_update_rejected != NULL) {
			cb->le_param_update_rejected(conn, hci_err);
		}
	}
}
#endif /* defined(CONFIG_BT_USER_CONN_PARAM_REJECTED) */

void bt_conn_notify_le_param_updated(struct bt_conn *conn)
{
	uint16_t interval_1250us = conn->le.interval_us / BT_HCI_LE_INTERVAL_UNIT_US;

	/* If new connection parameters meet requirement of pending
	 * parameters don't send peripheral conn param request anymore on timeout
	 */
	if (atomic_test_bit(conn->flags, BT_CONN_PERIPHERAL_PARAM_SET) &&
	    interval_1250us >= conn->le.interval_min &&
	    interval_1250us <= conn->le.interval_max &&
	    conn->le.latency == conn->le.pending_latency &&
	    conn->le.timeout == conn->le.pending_timeout) {
		atomic_clear_bit(conn->flags, BT_CONN_PERIPHERAL_PARAM_SET);
	}

	BT_CONN_CB_DYNAMIC_FOREACH(callback) {
		if (callback->le_param_updated) {
			callback->le_param_updated(conn, interval_1250us,
						   conn->le.latency, conn->le.timeout);
		}
	}

	STRUCT_SECTION_FOREACH(bt_conn_cb, cb) {
		if (cb->le_param_updated) {
			cb->le_param_updated(conn, interval_1250us,
					     conn->le.latency, conn->le.timeout);
		}
	}
}

#if defined(CONFIG_BT_USER_DATA_LEN_UPDATE)
void bt_conn_notify_le_data_len_updated(struct bt_conn *conn)
{
	BT_CONN_CB_DYNAMIC_FOREACH(callback) {
		if (callback->le_data_len_updated) {
			callback->le_data_len_updated(conn, &conn->le.data_len);
		}
	}

	STRUCT_SECTION_FOREACH(bt_conn_cb, cb) {
		if (cb->le_data_len_updated) {
			cb->le_data_len_updated(conn, &conn->le.data_len);
		}
	}
}
#endif

#if defined(CONFIG_BT_USER_PHY_UPDATE)
void bt_conn_notify_le_phy_updated(struct bt_conn *conn)
{
	BT_CONN_CB_DYNAMIC_FOREACH(callback) {
		if (callback->le_phy_updated) {
			callback->le_phy_updated(conn, &conn->le.phy);
		}
	}

	STRUCT_SECTION_FOREACH(bt_conn_cb, cb) {
		if (cb->le_phy_updated) {
			cb->le_phy_updated(conn, &conn->le.phy);
		}
	}
}
#endif

bool bt_conn_le_param_req(struct bt_conn *conn, struct bt_le_conn_param *param)
{
	if (!bt_le_conn_params_valid(param)) {
		return false;
	}

	BT_CONN_CB_DYNAMIC_FOREACH(callback) {
		if (!callback->le_param_req) {
			continue;
		}

		if (!callback->le_param_req(conn, param)) {
			return false;
		}

		/* The callback may modify the parameters so we need to
		 * double-check that it returned valid parameters.
		 */
		if (!bt_le_conn_params_valid(param)) {
			return false;
		}
	}

	STRUCT_SECTION_FOREACH(bt_conn_cb, cb) {
		if (!cb->le_param_req) {
			continue;
		}

		if (!cb->le_param_req(conn, param)) {
			return false;
		}

		/* The callback may modify the parameters so we need to
		 * double-check that it returned valid parameters.
		 */
		if (!bt_le_conn_params_valid(param)) {
			return false;
		}
	}

	/* Default to accepting if there's no app callback */
	return true;
}

static int send_conn_le_param_update(struct bt_conn *conn,
				const struct bt_le_conn_param *param)
{
	LOG_DBG("conn %p features 0x%02x params (%d-%d %d %d)", conn, conn->le.features[0],
		param->interval_min, param->interval_max, param->latency, param->timeout);

	/* Proceed only if connection parameters contains valid values*/
	if (!bt_le_conn_params_valid(param)) {
		return -EINVAL;
	}

	/* Use LE connection parameter request if both local and remote support
	 * it; or if local role is central then use LE connection update.
	 */
	if ((BT_FEAT_LE_CONN_PARAM_REQ_PROC(bt_dev.le.features) &&
	     BT_FEAT_LE_CONN_PARAM_REQ_PROC(conn->le.features) &&
	     !atomic_test_bit(conn->flags, BT_CONN_PERIPHERAL_PARAM_L2CAP)) ||
	     (conn->role == BT_HCI_ROLE_CENTRAL)) {
		int rc;

		rc = bt_conn_le_conn_update(conn, param);

		/* store those in case of fallback to L2CAP */
		if (rc == 0) {
			conn->le.interval_min = param->interval_min;
			conn->le.interval_max = param->interval_max;
			conn->le.pending_latency = param->latency;
			conn->le.pending_timeout = param->timeout;
		}

		return rc;
	}

	/* If remote central does not support LL Connection Parameters Request
	 * Procedure
	 */
	return bt_l2cap_update_conn_param(conn, param);
}

#if defined(CONFIG_BT_CLASSIC)
static struct bt_conn *conn_lookup_sco(struct bt_conn *conn)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(sco_conns); i++) {
		struct bt_conn *sco = bt_conn_ref(&sco_conns[i]);

		if (sco == NULL) {
			continue;
		}

		/* The type tells that the object has been set up that far */
		if (bt_conn_is_sco(sco) && sco->sco.acl == conn) {
			return sco;
		}

		bt_conn_unref(sco);
	}

	return NULL;
}
#endif /* CONFIG_BT_CLASSIC */

static void deferred_work(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct bt_conn *conn = CONTAINER_OF(dwork, struct bt_conn, deferred_work);
	const struct bt_le_conn_param *param;

	LOG_DBG("conn %p", conn);

	if (conn->state == BT_CONN_DISCONNECTED) {
		/* This work also runs when one of its timeouts (e.g. the parameter
		 * update after connecting) expires after the state became DISCONNECTED
		 * but before bt_conn_set_state() set BT_CONN_CLEANUP: no cleanup yet.
		 */
		if (!atomic_test_bit(conn->flags, BT_CONN_CLEANUP)) {
			return;
		}

		if (IS_ENABLED(CONFIG_BT_ISO) && bt_conn_is_iso(conn)) {
			/* bt_iso_disconnected is responsible for unref'ing the
			 * connection pointer, as it is conditional on whether
			 * the connection is a central or peripheral.
			 */
			atomic_clear_bit(conn->flags, BT_CONN_CLEANUP);
			bt_iso_disconnected(conn);
			return;
		}
#if defined(CONFIG_BT_ISO_UNICAST)
		bool acl_coupled_with_cis;

		/* Mark all CIS still associated with the ACL conn as disconnecting.
		 * If any CIS are associated with the ACL, we postpone the disconnect work until
		 * after the CIS has been disconnected from a HCI Disconnect event.
		 */
		acl_coupled_with_cis = false;
		ARRAY_FOR_EACH_PTR(iso_conns, iso_conn) {
			struct bt_conn *iso = bt_conn_ref(iso_conn);

			if (iso == NULL) {
				continue;
			}

			if (iso->iso.acl == conn) {
				struct bt_iso_chan *chan = iso->iso.chan;

				if (chan != NULL) {
					bt_iso_chan_set_state(chan, BT_ISO_STATE_DISCONNECTING);
				}

				acl_coupled_with_cis = true;
			}

			bt_conn_unref(iso);
		}

		if (acl_coupled_with_cis) {
			LOG_DBG("acl %p is pending on CIS disconnects, wait for CIS disconnects",
				conn);

			return;
		}
#endif
#if defined(CONFIG_BT_CLASSIC)
		struct bt_conn *sco;

		/* Mark all SCO channels associated
		 * with ACL conn as not connected, and
		 * remove ACL reference
		 */
		sco = conn_lookup_sco(conn);
		while (sco != NULL) {
			struct bt_sco_chan *chan = sco->sco.chan;

			if (chan != NULL) {
				bt_sco_chan_set_state(chan, BT_SCO_STATE_DISCONNECTING);
			}

			if (sco->state == BT_CONN_CONNECTED ||
			    sco->state == BT_CONN_DISCONNECTING ||
			    sco->state == BT_CONN_INITIATING) {
				/* Inherit the ACL disconnect reason if the SCO disconnect complete
				 * event is not notified.
				 */
				sco->err = conn->err;
			}

			if (sco->state == BT_CONN_CONNECTED ||
			    sco->state == BT_CONN_DISCONNECTING) {
				bt_conn_set_state(sco, BT_CONN_DISCONNECT_COMPLETE);
			}

			/* Finish SCO teardown when its ACL goes down. An SCO still being set up
			 * has no handle, so no Disconnection Complete event can tear it down.
			 */
			if (sco->state != BT_CONN_DISCONNECTED) {
				bt_conn_set_state(sco, BT_CONN_DISCONNECTED);
			} else {
				bt_sco_cleanup_acl(sco);
				if (chan != NULL) {
					bt_sco_chan_set_state(chan, BT_SCO_STATE_DISCONNECTED);
				}
			}

			bt_conn_unref(sco);
			sco = conn_lookup_sco(conn);
		}
#endif /* CONFIG_BT_CLASSIC */
		/* Cleared only here, so that the run that waits for a CIS above
		 * leaves it set for the run that completes the cleanup.
		 */
		atomic_clear_bit(conn->flags, BT_CONN_CLEANUP);
		bt_l2cap_disconnected(conn);
		notify_disconnected(conn);

		/* The application can keep this object, while the keys can be cleared and their
		 * slot reused for another peer.
		 */
		if (bt_conn_is_le(conn)) {
			conn->le.keys = NULL;
		}

		/* Release the reference we took for the very first
		 * state transition.
		 */
		bt_conn_unref(conn);
		return;
	}

	if (!bt_conn_is_le(conn)) {
		return;
	}

	if (IS_ENABLED(CONFIG_BT_CENTRAL) &&
	    conn->role == BT_CONN_ROLE_CENTRAL) {
		/* we don't call bt_conn_disconnect as it would also clear
		 * auto connect flag if it was set, instead just cancel
		 * connection directly
		 */
		if (bt_le_create_conn_cancel() == -ENOBUFS) {
			LOG_WRN("No buffers to cancel connection, retrying in 10 ms");
			bt_work_reschedule(dwork, K_MSEC(10));
		}
		return;
	}

	/* if application set own params use those, otherwise use defaults. */
	if (atomic_test_and_clear_bit(conn->flags,
				      BT_CONN_PERIPHERAL_PARAM_SET)) {
		int err;

		param = BT_LE_CONN_PARAM(conn->le.interval_min,
					 conn->le.interval_max,
					 conn->le.pending_latency,
					 conn->le.pending_timeout);

		err = send_conn_le_param_update(conn, param);
		if (!err) {
			atomic_clear_bit(conn->flags,
					 BT_CONN_PERIPHERAL_PARAM_AUTO_UPDATE);
		} else {
			LOG_WRN("Send LE param update failed (err %d)", err);
		}
	} else if (IS_ENABLED(CONFIG_BT_GAP_AUTO_UPDATE_CONN_PARAMS)) {
#if defined(CONFIG_BT_GAP_PERIPHERAL_PREF_PARAMS)
		int err;

		param = BT_LE_CONN_PARAM(
				CONFIG_BT_PERIPHERAL_PREF_MIN_INT,
				CONFIG_BT_PERIPHERAL_PREF_MAX_INT,
				CONFIG_BT_PERIPHERAL_PREF_LATENCY,
				CONFIG_BT_PERIPHERAL_PREF_TIMEOUT);

		err = send_conn_le_param_update(conn, param);
		if (!err) {
			atomic_set_bit(conn->flags,
				       BT_CONN_PERIPHERAL_PARAM_AUTO_UPDATE);
		} else {
			LOG_WRN("Send auto LE param update failed (err %d)",
				err);
		}
#endif
	} else {
		/* Neither the application nor the configuration
		 * set LE connection parameters.
		 */
	}

	atomic_set_bit(conn->flags, BT_CONN_PERIPHERAL_PARAM_UPDATE);
}

static struct bt_conn *acl_conn_new(void)
{
	return bt_conn_new(acl_conns, ARRAY_SIZE(acl_conns));
}

#if defined(CONFIG_BT_CLASSIC)
static struct bt_conn *sco_conn_new(void)
{
	return bt_conn_new(sco_conns, ARRAY_SIZE(sco_conns));
}

struct bt_conn *bt_conn_lookup_index_sco(uint8_t index)
{
	if (index >= ARRAY_SIZE(sco_conns)) {
		return NULL;
	}

	return bt_conn_ref(&sco_conns[index]);
}

struct bt_conn *bt_conn_lookup_addr_sco(const bt_addr_t *peer)
{
	struct bt_conn *acl = bt_conn_lookup_addr_br(peer);
	struct bt_conn *sco;

	if (acl == NULL) {
		return NULL;
	}

	/* An object that has lost its ACL connection, which the application
	 * can still hold a reference to, does not match.
	 */
	sco = conn_lookup_sco(acl);
	bt_conn_unref(acl);

	return sco;
}

struct bt_conn *bt_conn_lookup_addr_br(const bt_addr_t *peer)
{
	int i;

	if (peer == NULL) {
		LOG_DBG("Invalid peer address");
		return NULL;
	}

	for (i = 0; i < ARRAY_SIZE(acl_conns); i++) {
		struct bt_conn *conn = bt_conn_ref(&acl_conns[i]);

		if (!conn) {
			continue;
		}

		if (!bt_conn_is_br(conn)) {
			bt_conn_unref(conn);
			continue;
		}

		if (!bt_addr_eq(peer, &conn->br.dst)) {
			bt_conn_unref(conn);
			continue;
		}

		/* The application can hold a reference to the object of a
		 * connection that is gone while the peer connects again.
		 */
		if (conn->state == BT_CONN_DISCONNECTED) {
			bt_conn_unref(conn);
			continue;
		}

		return conn;
	}

	return NULL;
}

struct bt_conn *bt_conn_add_sco(const bt_addr_t *peer, int link_type)
{
	struct bt_conn *sco_conn = sco_conn_new();

	if (!sco_conn) {
		return NULL;
	}

	sco_conn->sco.acl = bt_conn_lookup_addr_br(peer);
	if (!sco_conn->sco.acl) {
		bt_conn_unref(sco_conn);
		return NULL;
	}

	bt_addr_copy(&sco_conn->sco.dst, peer);
	sco_conn->type = BT_CONN_TYPE_SCO;

#if defined(CONFIG_BT_VOICE_OVER_HCI)
	sco_conn->tx_data_pull = sco_data_pull;
	sco_conn->get_and_clear_cb = sco_get_and_clear_cb;
	sco_conn->has_data = sco_has_data;
	k_fifo_init(&sco_conn->sco.tx_queue);
#endif /* CONFIG_BT_VOICE_OVER_HCI */

	if (link_type == BT_HCI_SCO) {
		if (BT_FEAT_LMP_ESCO_CAPABLE(bt_dev.features)) {
			sco_conn->sco.pkt_type = (bt_dev.br.esco_pkt_type &
						  ESCO_PKT_MASK);
		} else {
			sco_conn->sco.pkt_type = (bt_dev.br.esco_pkt_type &
						  SCO_PKT_MASK);
		}
	} else if (link_type == BT_HCI_ESCO) {
		sco_conn->sco.pkt_type = (bt_dev.br.esco_pkt_type &
					  ~EDR_ESCO_PKT_MASK);
	} else {
		/* Ignoring unexpected link type BT_HCI_ACL. */
	}

	return sco_conn;
}

struct bt_conn *bt_conn_add_br(const bt_addr_t *peer)
{
	struct bt_conn *conn = acl_conn_new();

	if (!conn) {
		return NULL;
	}

	bt_addr_copy(&conn->br.dst, peer);
	conn->type = BT_CONN_TYPE_BR;
	conn->tx_data_pull = l2cap_br_data_pull;
	conn->get_and_clear_cb = acl_get_and_clear_cb;
	conn->has_data = acl_has_data;

#if defined(CONFIG_BT_POWER_MODE_CONTROL)
	conn->br.mode = BT_ACTIVE_MODE;
#endif /* CONFIG_BT_POWER_MODE_CONTROL */

	return conn;
}
#endif /* CONFIG_BT_CLASSIC */

#if defined(CONFIG_BT_SMP)
bool bt_conn_ltk_present(const struct bt_conn *conn)
{
	const struct bt_keys *keys = conn->le.keys;

	if (!keys) {
		keys = bt_keys_find_addr(conn->id, &conn->le.dst);
	}

	if (keys) {
		if (conn->role == BT_HCI_ROLE_CENTRAL) {
			return keys->keys & (BT_KEYS_LTK_P256 | BT_KEYS_PERIPH_LTK);
		} else {
			return keys->keys & (BT_KEYS_LTK_P256 | BT_KEYS_LTK);
		}
	}

	return false;
}

void bt_conn_identity_resolved(struct bt_conn *conn)
{
	const bt_addr_le_t *rpa;

	if (conn->role == BT_HCI_ROLE_CENTRAL) {
		rpa = &conn->le.resp_addr;
	} else {
		rpa = &conn->le.init_addr;
	}

	BT_CONN_CB_DYNAMIC_FOREACH(callback) {
		if (callback->identity_resolved) {
			callback->identity_resolved(conn, rpa, &conn->le.dst);
		}
	}

	STRUCT_SECTION_FOREACH(bt_conn_cb, cb) {
		if (cb->identity_resolved) {
			cb->identity_resolved(conn, rpa, &conn->le.dst);
		}
	}
}

#endif /* CONFIG_BT_SMP */

#if defined(CONFIG_BT_LE_ENCRYPTION)
BUILD_ASSERT(offsetof(struct bt_hci_cp_le_start_encryption_v2, hdt_mic_length) ==
	     sizeof(struct bt_hci_cp_le_start_encryption));

int bt_conn_le_start_encryption(struct bt_conn *conn, uint8_t rand[8],
				uint8_t ediv[2], const uint8_t *ltk, size_t len)
{
	/* The v2 command has the same parameters as v1, followed by the HDT MIC length and
	 * encryption type.
	 */
	struct bt_hci_cp_le_start_encryption_v2 *cp;
	const bool v2 = IS_ENABLED(CONFIG_BT_LE_ENCRYPTION_KEY_SCHEDULE) &&
			bt_dev_cmd_supported(BT_DEV_CMD_LE_START_ENCRYPTION_V2);
	struct net_buf *buf;

	if (len > sizeof(cp->ltk)) {
		return -EINVAL;
	}

	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (!buf) {
		return -ENOBUFS;
	}

	cp = net_buf_add(buf, v2 ? sizeof(*cp) : sizeof(struct bt_hci_cp_le_start_encryption));
	cp->handle = sys_cpu_to_le16(conn->handle);
	(void)memcpy(cp->rand_num, rand, sizeof(cp->rand_num));
	(void)memcpy(cp->ediv, ediv, sizeof(cp->ediv));

	memcpy(cp->ltk, ltk, len);
	if (len < sizeof(cp->ltk)) {
		(void)memset(cp->ltk + len, 0, sizeof(cp->ltk) - len);
	}

	if (v2) {
		/* The Host does not use the HDT PHY yet, so the MIC length only applies if the
		 * link moves to HDT later. Use 128-bit, which would be the default if a v1
		 * command was used with a Core v7 controller.
		 */
		cp->hdt_mic_length = BT_HCI_ENC_MIC_LENGTH_128BIT;
		cp->encryption_type = BT_HCI_LE_ENC_TYPE_LTK;

		return bt_hci_cmd_send_sync(BT_HCI_OP_LE_START_ENCRYPTION_V2,
					    net_buf_take_plain(&buf), NULL);
	}

	return bt_hci_cmd_send_sync(BT_HCI_OP_LE_START_ENCRYPTION, net_buf_take_plain(&buf), NULL);
}
#endif /* CONFIG_BT_LE_ENCRYPTION */

#if defined(CONFIG_BT_TAK)
int bt_conn_le_non_paired_set(struct bt_conn *conn)
{
	int err = 0;

	if (!bt_conn_is_le(conn)) {
		return -EINVAL;
	}

	/* A Pairing Request or a disconnection handled between the checks and the flag would
	 * leave SMP half way, or the flag on a connection that is gone.
	 */
	k_sched_lock();

	/* Core 7.0 Vol 3 Part C 10.6.2: not with a bonded peer, and SMP has to be out of use on the
	 * connection from here on.
	 */
	if (conn->state != BT_CONN_CONNECTED) {
		err = -ENOTCONN;
	} else if (bt_conn_le_non_paired(conn)) {
		/* Nothing to do */
	} else if (conn->encrypt != 0U || conn->le.keys != NULL ||
		   conn->required_sec_level > conn->sec_level ||
		   bt_le_bond_exists(conn->id, &conn->le.dst)) {
		err = -EPERM;
	} else {
		atomic_set_bit(conn->flags, BT_CONN_LE_NON_PAIRED);
	}

	k_sched_unlock();

	return err;
}

#if defined(CONFIG_BT_PERIPHERAL)
bool bt_conn_le_tak_take(struct bt_conn *conn, uint8_t ltk[BT_CONN_LE_TAK_SIZE])
{
	k_spinlock_key_t key = k_spin_lock(&tak_lock);
	bool is_present = atomic_test_and_clear_bit(conn->flags, BT_CONN_LE_TAK_PRESENT);

	if (is_present) {
		(void)memcpy(ltk, conn->le.tak, sizeof(conn->le.tak));
		(void)memset(conn->le.tak, 0, sizeof(conn->le.tak));

		/* No further key until the Encryption Change event (encrypt_change()), which
		 * a request that needs encryption may wait for, see bt_conn_set_security().
		 */
		atomic_set_bit(conn->flags, BT_CONN_LE_TAK_ENC_CLAIMED);
		atomic_set_bit(conn->flags, BT_CONN_LE_TAK_ENC_PENDING);
	}

	k_spin_unlock(&tak_lock, key);

	return is_present;
}

int bt_conn_le_tak_store(struct bt_conn *conn, const uint8_t tak[BT_CONN_LE_TAK_SIZE])
{
	k_spinlock_key_t key = k_spin_lock(&tak_lock);
	int err = 0;

	/* Checked under the lock: tak_discard() runs after the state has changed, and
	 * bt_conn_le_tak_take() sets the flag under it. encrypt_change() records the
	 * encryption before it clears the flag, hence the order of the last two.
	 */
	if (conn->state != BT_CONN_CONNECTED) {
		err = -ENOTCONN;
	} else if (atomic_test_bit(conn->flags, BT_CONN_LE_TAK_ENC_CLAIMED)) {
		err = -EBUSY;
	} else if (conn->encrypt != 0U) {
		err = -EALREADY;
	} else {
		(void)memcpy(conn->le.tak, tak, sizeof(conn->le.tak));
		atomic_set_bit(conn->flags, BT_CONN_LE_TAK_PRESENT);
	}

	k_spin_unlock(&tak_lock, key);

	return err;
}
#endif /* CONFIG_BT_PERIPHERAL */

static int tak_start_encryption(struct bt_conn *conn, const uint8_t tak[BT_CONN_LE_TAK_SIZE])
{
	uint8_t rand_value[8] = { 0 };
	uint8_t ediv[2] = { 0 };
	k_spinlock_key_t key;
	int err;

	if (atomic_test_and_set_bit(conn->flags, BT_CONN_LE_TAK_ENC_CLAIMED)) {
		return -EBUSY;
	}

	/* encrypt_change() records the encryption before it clears the flag, so a link that
	 * an earlier key encrypted in the meantime shows here.
	 */
	if (conn->encrypt != 0U) {
		err = -EALREADY;
	} else {
		err = bt_conn_le_start_encryption(conn, rand_value, ediv, tak, BT_CONN_LE_TAK_SIZE);
	}

	if (err != 0) {
		atomic_clear_bit(conn->flags, BT_CONN_LE_TAK_ENC_CLAIMED);

		return err;
	}

	/* From here on a request that needs encryption may wait for this one, see
	 * bt_conn_set_security(): the Controller has taken the command, so an Encryption Change
	 * event will end the wait. Unless encrypt_change() has seen it already.
	 */
	key = k_spin_lock(&tak_lock);

	if (atomic_test_bit(conn->flags, BT_CONN_LE_TAK_ENC_CLAIMED)) {
		atomic_set_bit(conn->flags, BT_CONN_LE_TAK_ENC_PENDING);
	}

	k_spin_unlock(&tak_lock, key);

	return 0;
}

int bt_conn_le_tak_set(struct bt_conn *conn, const uint8_t tak[BT_CONN_LE_TAK_SIZE])
{
	/* All zeros is a buffer that no key derivation wrote to, and the key of opportunistic
	 * encryption (Core 7.0 Vol 6 Part B 5.1.3.1.3).
	 */
	static const uint8_t zero_tak[BT_CONN_LE_TAK_SIZE];

	if (!bt_conn_is_le(conn) || util_memeq(tak, zero_tak, sizeof(zero_tak))) {
		return -EINVAL;
	}

	if (conn->state != BT_CONN_CONNECTED) {
		return -ENOTCONN;
	}

	if (!bt_conn_le_non_paired(conn)) {
		return -EPERM;
	}

	if (conn->encrypt != 0U) {
		return -EALREADY;
	}

	if (!BT_FEAT_LE_ENCR(bt_dev.le.features)) {
		return -ENOTSUP;
	}

	if (IS_ENABLED(CONFIG_BT_PERIPHERAL) && conn->role == BT_HCI_ROLE_PERIPHERAL) {
		return bt_conn_le_tak_store(conn, tak);
	}

	return tak_start_encryption(conn, tak);
}
#endif /* CONFIG_BT_TAK */

#if defined(CONFIG_BT_LE_ENCRYPTION) || defined(CONFIG_BT_CLASSIC)
uint8_t bt_conn_enc_key_size(const struct bt_conn *conn)
{
	if (!bt_conn_is_le(conn) && !bt_conn_is_br(conn)) {
		LOG_DBG("Invalid connection type: %u for %p", conn->type, conn);
		return 0;
	}

	if (!conn->encrypt) {
		return 0;
	}

#if defined(CONFIG_BT_CLASSIC)
	if (bt_conn_is_br(conn)) {
		const struct bt_keys_link_key *link_key = conn->br.link_key;

		return link_key != NULL ? link_key->enc_key_size : 0U;
	}
#endif /* CONFIG_BT_CLASSIC */

	if (bt_conn_le_tak_encrypted(conn)) {
		return BT_CONN_LE_TAK_SIZE;
	}

	if (IS_ENABLED(CONFIG_BT_SMP)) {
		const struct bt_keys *keys = conn->le.keys;

		return keys != NULL ? keys->enc_size : 0U;
	}

	return 0;
}

static void reset_pairing(struct bt_conn *conn)
{
#if defined(CONFIG_BT_CLASSIC)
	if (bt_conn_is_br(conn)) {
		atomic_clear_bit(conn->flags, BT_CONN_BR_PAIRING);
		atomic_clear_bit(conn->flags, BT_CONN_BR_PAIRED);
		atomic_clear_bit(conn->flags, BT_CONN_BR_PAIRING_INITIATOR);
		atomic_clear_bit(conn->flags, BT_CONN_BR_LEGACY_SECURE);
		atomic_clear_bit(conn->flags, BT_CONN_BR_GENERAL_BONDING);
	}
#endif /* CONFIG_BT_CLASSIC */

	/* Reset required security level to current operational */
	conn->required_sec_level = conn->sec_level;
}

void bt_conn_security_changed(struct bt_conn *conn, uint8_t hci_err,
			      enum bt_security_err err)
{
	reset_pairing(conn);
	bt_l2cap_security_changed(conn, hci_err);

	BT_CONN_CB_DYNAMIC_FOREACH(callback) {
		if (callback->security_changed) {
			callback->security_changed(conn, conn->sec_level, err);
		}
	}

	STRUCT_SECTION_FOREACH(bt_conn_cb, cb) {
		if (cb->security_changed) {
			cb->security_changed(conn, conn->sec_level, err);
		}
	}

#if defined(CONFIG_BT_KEYS_OVERWRITE_OLDEST)
	if (!err && conn->sec_level >= BT_SECURITY_L2) {
		if (bt_conn_is_le(conn)) {
			bt_keys_update_usage(conn->id, bt_conn_get_dst(conn));
		}

#if defined(CONFIG_BT_CLASSIC)
		if (bt_conn_is_br(conn)) {
			bt_keys_link_key_update_usage(&conn->br.dst);
		}
#endif /* CONFIG_BT_CLASSIC */

	}
#endif
}

static int start_security(struct bt_conn *conn)
{
	if (bt_conn_is_br(conn)) {
		return bt_ssp_start_security(conn);
	}

	if (IS_ENABLED(CONFIG_BT_SMP)) {
		return bt_smp_start_security(conn);
	}

	return -EINVAL;
}

int bt_conn_set_security(struct bt_conn *conn, bt_security_t sec)
{
	bt_security_t prev_sec_level;
	bool force_pair, prev_force_pair;
	int err;

	if (!bt_conn_is_le(conn) && !bt_conn_is_br(conn)) {
		LOG_DBG("Invalid connection type: %u for %p", conn->type, conn);
		return -EINVAL;
	}

	if (conn->state != BT_CONN_CONNECTED) {
		return -ENOTCONN;
	}

	force_pair = sec & BT_SECURITY_FORCE_PAIR;
	sec &= ~BT_SECURITY_FORCE_PAIR;

	/* Core 7.0 Vol 3 Part C 10.3.4: no pairing, and bt_conn_le_tak_set() puts a TAK to use as
	 * soon as it gets one, so there is nothing to start. A request for encryption waits
	 * for one that is in progress, as it does for a pairing.
	 */
	if (bt_conn_le_non_paired(conn)) {
		/* Read before the level: encrypt_change() raises the level first and ends
		 * the pending state second.
		 */
		bool is_pending = atomic_test_bit(conn->flags, BT_CONN_LE_TAK_ENC_PENDING);

		if (!force_pair &&
		    ((is_pending && sec <= BT_SECURITY_L2) || conn->sec_level >= sec)) {
			return 0;
		}

		return -EPERM;
	}

	if (IS_ENABLED(CONFIG_BT_SMP_SC_ONLY)) {
		sec = BT_SECURITY_L4;
	}

	if (IS_ENABLED(CONFIG_BT_SMP_OOB_LEGACY_PAIR_ONLY)) {
		sec = BT_SECURITY_L3;
	}

	/* nothing to do */
	if (!force_pair && (conn->sec_level >= sec || conn->required_sec_level >= sec)) {
		return 0;
	}

	prev_sec_level = conn->required_sec_level;
	prev_force_pair = atomic_test_bit(conn->flags, BT_CONN_FORCE_PAIR);

	atomic_set_bit_to(conn->flags, BT_CONN_FORCE_PAIR, force_pair);
	conn->required_sec_level = sec;

	err = start_security(conn);

	if (err == -EALREADY) {
		/* keep the settings of the request already in flight */
		conn->required_sec_level = prev_sec_level;
		atomic_set_bit_to(conn->flags, BT_CONN_FORCE_PAIR, prev_force_pair);
	} else if (err) {
		/* reset required security level in case of error */
		conn->required_sec_level = conn->sec_level;
	}

	return err;
}

bt_security_t bt_conn_get_security(const struct bt_conn *conn)
{
	if (!bt_conn_is_le(conn) && !bt_conn_is_br(conn)) {
		LOG_DBG("Invalid connection type: %u for %p", conn->type, conn);
		return BT_SECURITY_L0;
	}

	return conn->sec_level;
}
#else
bt_security_t bt_conn_get_security(const struct bt_conn *conn)
{
	return BT_SECURITY_L1;
}
#endif /* CONFIG_BT_LE_ENCRYPTION || CONFIG_BT_CLASSIC */

#if defined(CONFIG_BT_CONN_DYNAMIC_CALLBACKS)

int bt_conn_cb_register(struct bt_conn_cb *cb)
{
	if (sys_slist_find(&conn_cbs, &cb->_node, NULL)) {
		return -EEXIST;
	}

	sys_slist_append(&conn_cbs, &cb->_node);

	return 0;
}

int bt_conn_cb_unregister(struct bt_conn_cb *cb)
{
	if (cb == NULL) {
		return -EINVAL;
	}

	if (!sys_slist_find_and_remove(&conn_cbs, &cb->_node)) {
		return -ENOENT;
	}

	return 0;
}

#endif /* CONFIG_BT_CONN_DYNAMIC_CALLBACKS */

bool bt_conn_exists_le(uint8_t id, const bt_addr_le_t *peer)
{
	struct bt_conn *conn = bt_conn_lookup_addr_le(id, peer);
	bool exists;

	if (conn == NULL) {
		return false;
	}

	/* An object in the "disconnected" state only has references left, from the application
	 * or from the stack until after the disconnected callback. A new connection gets its own.
	 */
	exists = conn->state != BT_CONN_DISCONNECTED;
	if (exists) {
		LOG_WRN("Found valid connection (%p) with address %s in %s state ", conn,
			bt_addr_le_str(peer), state2str(conn->state));
	}

	bt_conn_unref(conn);

	return exists;
}

struct bt_conn *bt_conn_add_le(uint8_t id, const bt_addr_le_t *peer)
{
	struct bt_conn *conn = acl_conn_new();

	if (!conn) {
		return NULL;
	}

	conn->id = id;
	bt_addr_le_copy(&conn->le.dst, peer);
#if defined(CONFIG_BT_LE_ENCRYPTION)
	conn->sec_level = BT_SECURITY_L1;
	conn->required_sec_level = BT_SECURITY_L1;
#endif /* CONFIG_BT_LE_ENCRYPTION */
	conn->type = BT_CONN_TYPE_LE;
	conn->tx_data_pull = l2cap_data_pull;
	conn->get_and_clear_cb = acl_get_and_clear_cb;
	conn->has_data = acl_has_data;
	conn->le.interval_min = BT_GAP_INIT_CONN_INT_MIN;
	conn->le.interval_max = BT_GAP_INIT_CONN_INT_MAX;

	return conn;
}

bool bt_conn_is_peer_addr_le(const struct bt_conn *conn, uint8_t id,
			     const bt_addr_le_t *peer)
{
	if (id != conn->id) {
		return false;
	}

	/* Check against conn dst address as it may be the identity address */
	if (bt_addr_le_eq(peer, &conn->le.dst)) {
		return true;
	}

	/* Check against initial connection address */
	if (conn->role == BT_HCI_ROLE_CENTRAL) {
		return bt_addr_le_eq(peer, &conn->le.resp_addr);
	}

	return bt_addr_le_eq(peer, &conn->le.init_addr);
}

struct bt_conn *bt_conn_lookup_addr_le(uint8_t id, const bt_addr_le_t *peer)
{
	struct bt_conn *found = NULL;
	int i;

	for (i = 0; i < ARRAY_SIZE(acl_conns); i++) {
		struct bt_conn *conn = bt_conn_ref(&acl_conns[i]);

		if (!conn) {
			continue;
		}

		if (!bt_conn_is_le(conn)) {
			bt_conn_unref(conn);
			continue;
		}

		if (!bt_conn_is_peer_addr_le(conn, id, peer)) {
			bt_conn_unref(conn);
			continue;
		}

		if (conn->state == BT_CONN_CONNECTED) {
			bt_conn_drop(&found);
			return conn;
		}

		/* The application can keep the object of a connection that is gone, and the peer
		 * can connect during an outgoing attempt, so several objects can match.
		 */
		if (found == NULL ||
		    (found->state == BT_CONN_DISCONNECTED && conn->state != BT_CONN_DISCONNECTED)) {
			bt_conn_drop(&found);
			found = bt_conn_take(&conn);
		} else {
			bt_conn_unref(conn);
		}
	}

	return found;
}

struct bt_conn *bt_conn_lookup_state_le(uint8_t id, const bt_addr_le_t *peer,
					const bt_conn_state_t state)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(acl_conns); i++) {
		struct bt_conn *conn = bt_conn_ref(&acl_conns[i]);

		if (!conn) {
			continue;
		}

		if (!bt_conn_is_le(conn)) {
			bt_conn_unref(conn);
			continue;
		}

		if (peer && !bt_conn_is_peer_addr_le(conn, id, peer)) {
			bt_conn_unref(conn);
			continue;
		}

		if (!(conn->state == state && conn->id == id)) {
			bt_conn_unref(conn);
			continue;
		}

		return conn;
	}

	return NULL;
}

const bt_addr_le_t *bt_conn_get_dst(const struct bt_conn *conn)
{
	if (!bt_conn_is_le(conn)) {
		LOG_DBG("Invalid connection type: %u for %p", conn->type, conn);
		return NULL;
	}

	return &conn->le.dst;
}

struct bt_conn_tmp_str bt_conn_dst_tmp_str(const struct bt_conn *conn)
{
	struct bt_conn_tmp_str val;

	switch (conn->type) {
#if defined(CONFIG_BT_CLASSIC)
	case BT_CONN_TYPE_BR:
		(void)bt_addr_to_str(&conn->br.dst, val.str, sizeof(val.str));
		break;
	case BT_CONN_TYPE_SCO:
		(void)bt_addr_to_str(&conn->sco.dst, val.str, sizeof(val.str));
		break;
#endif /* CONFIG_BT_CLASSIC */
	case BT_CONN_TYPE_LE:
		(void)bt_addr_le_to_str(&conn->le.dst, val.str, sizeof(val.str));
		break;
#if defined(CONFIG_BT_ISO_UNICAST)
	case BT_CONN_TYPE_ISO:
		/* No peer: a BIS, or a CIS that has not been connected */
		if (bt_addr_le_eq(&conn->iso.dst, BT_ADDR_LE_ANY)) {
			val.str[0] = '\0';
		} else {
			(void)bt_addr_le_to_str(&conn->iso.dst, val.str, sizeof(val.str));
		}
		break;
#endif /* CONFIG_BT_ISO_UNICAST */
	default:
		val.str[0] = '\0';
		break;
	}

	return val;
}

static enum bt_conn_state conn_internal_to_public_state(bt_conn_state_t state)
{
	switch (state) {
	case BT_CONN_DISCONNECTED:
	case BT_CONN_DISCONNECT_COMPLETE:
		return BT_CONN_STATE_DISCONNECTED;
	case BT_CONN_SCAN_BEFORE_INITIATING:
	case BT_CONN_INITIATING_FILTER_LIST:
	case BT_CONN_ADV_CONNECTABLE:
	case BT_CONN_ADV_DIR_CONNECTABLE:
	case BT_CONN_INITIATING:
		return BT_CONN_STATE_CONNECTING;
	case BT_CONN_CONNECTED:
		return BT_CONN_STATE_CONNECTED;
	case BT_CONN_DISCONNECTING:
		return BT_CONN_STATE_DISCONNECTING;
	default:
		__ASSERT(false, "Invalid conn state %u", state);
		return 0;
	}
}

int bt_conn_get_info(const struct bt_conn *conn, struct bt_conn_info *info)
{
	info->type = conn->type;
	info->role = conn->role;
	info->id = conn->id;
	info->state = conn_internal_to_public_state(conn->state);
	info->security.flags = 0;
#if defined(CONFIG_BT_LE_ENCRYPTION_KEY_SCHEDULE)
	info->security.mic_length = BT_SECURITY_MIC_LENGTH_32BIT;
#endif
	info->security.level = bt_conn_get_security(conn);
#if defined(CONFIG_BT_LE_ENCRYPTION) || defined(CONFIG_BT_CLASSIC)
	info->security.enc_key_size = bt_conn_enc_key_size(conn);
#else
	info->security.enc_key_size = 0;
#endif /* CONFIG_BT_LE_ENCRYPTION || CONFIG_BT_CLASSIC */

	switch (conn->type) {
	case BT_CONN_TYPE_LE: {
		info->le.dst = &conn->le.dst;
		info->le.src = &bt_dev.id_addr[conn->id];
		if (conn->role == BT_HCI_ROLE_CENTRAL) {
			info->le.local = &conn->le.init_addr;
			info->le.remote = &conn->le.resp_addr;
		} else {
			info->le.local = &conn->le.resp_addr;
			info->le.remote = &conn->le.init_addr;
		}
		info->le.interval_us = conn->le.interval_us;
		info->le.latency = conn->le.latency;
		info->le.timeout = conn->le.timeout;
#if defined(CONFIG_BT_USER_PHY_UPDATE)
		info->le.phy = &conn->le.phy;
#endif
#if defined(CONFIG_BT_USER_DATA_LEN_UPDATE)
		info->le.data_len = &conn->le.data_len;
#endif
#if defined(CONFIG_BT_SUBRATING)
		info->le.subrate = &conn->le.subrate;
#endif
		const struct bt_keys *keys = conn->le.keys;

		if (keys != NULL) {
			if ((keys->flags & BT_KEYS_SC) != 0U) {
				info->security.flags |= BT_SECURITY_FLAG_SC;
			}
			if ((keys->flags & BT_KEYS_OOB) != 0U) {
				info->security.flags |= BT_SECURITY_FLAG_OOB;
			}
		}
		if (bt_conn_le_tak_encrypted(conn)) {
			info->security.flags |= BT_SECURITY_FLAG_TAK;
		}
#if defined(CONFIG_BT_LE_ENCRYPTION_KEY_SCHEDULE)
		if (conn->encrypt != 0U) {
			switch (conn->le.mic_length) {
			case BT_HCI_ENC_MIC_LENGTH_64BIT:
				info->security.mic_length = BT_SECURITY_MIC_LENGTH_64BIT;
				break;
			case BT_HCI_ENC_MIC_LENGTH_128BIT:
				info->security.mic_length = BT_SECURITY_MIC_LENGTH_128BIT;
				break;
			default:
				/* 32-bit. A link with a reserved MIC length is not encrypted
				 * for the Host, see update_sec_level().
				 */
				break;
			}
		}
#endif /* CONFIG_BT_LE_ENCRYPTION_KEY_SCHEDULE */
		return 0;
	}
#if defined(CONFIG_BT_CLASSIC)
	case BT_CONN_TYPE_BR:
		info->br.dst = &conn->br.dst;
		return 0;
	case BT_CONN_TYPE_SCO:
		info->sco.air_mode = conn->sco.air_mode;
		info->sco.link_type = conn->sco.link_type;
		info->sco.mtu = bt_dev.br.sco_mtu;
		info->sco.interval = conn->sco.interval;
		return 0;
#endif
#if defined(CONFIG_BT_ISO)
	case BT_CONN_TYPE_ISO:
#if defined(CONFIG_BT_ISO_UNICAST)
		if ((conn->iso.info.type == BT_ISO_CHAN_TYPE_CENTRAL ||
		     conn->iso.info.type == BT_ISO_CHAN_TYPE_PERIPHERAL) &&
		    !bt_addr_le_eq(&conn->iso.dst, BT_ADDR_LE_ANY)) {
			info->le.dst = &conn->iso.dst;
			info->le.src = &bt_dev.id_addr[conn->id];
		} else {
			info->le.src = BT_ADDR_LE_NONE;
			info->le.dst = BT_ADDR_LE_NONE;
		}
#else
		info->le.src = BT_ADDR_LE_NONE;
		info->le.dst = BT_ADDR_LE_NONE;
#endif /* CONFIG_BT_ISO_UNICAST */
		return 0;
#endif /* CONFIG_BT_ISO */
	default:
		break;
	}

	return -EINVAL;
}

bool bt_conn_is_type(const struct bt_conn *conn, enum bt_conn_type type)
{
	if (conn == NULL) {
		return false;
	}

	return (conn->type & type) != 0;
}

int bt_conn_get_remote_info(const struct bt_conn *conn, struct bt_conn_remote_info *remote_info)
{
	if (!bt_conn_is_le(conn) && !bt_conn_is_br(conn)) {
		LOG_DBG("Invalid connection type: %u for %p", conn->type, conn);
		return -EINVAL;
	}

	if (!atomic_test_bit(conn->flags, BT_CONN_LE_FEATURES_EXCHANGED) ||
	    (IS_ENABLED(CONFIG_BT_REMOTE_VERSION) &&
	     !atomic_test_bit(conn->flags, BT_CONN_AUTO_VERSION_INFO))) {
		return -EBUSY;
	}

	remote_info->type = conn->type;
#if defined(CONFIG_BT_REMOTE_VERSION)
	/* The conn->rv values will be just zeroes if the operation failed */
	remote_info->version = conn->rv.version;
	remote_info->manufacturer = conn->rv.manufacturer;
	remote_info->subversion = conn->rv.subversion;
#else
	remote_info->version = 0;
	remote_info->manufacturer = 0;
	remote_info->subversion = 0;
#endif

	switch (conn->type) {
	case BT_CONN_TYPE_LE:
		remote_info->le.features = conn->le.features;
		return 0;
#if defined(CONFIG_BT_CLASSIC)
	case BT_CONN_TYPE_BR:
		/* TODO: Make sure the HCI commands to read br features and
		*  extended features has finished. */
		return -ENOTSUP;
#endif
	default:
		return -EINVAL;
	}
}

/* Read Transmit Power Level HCI command */
static int bt_conn_get_tx_power_level(struct bt_conn *conn, uint8_t type,
				      int8_t *tx_power_level)
{
	int err;
	struct bt_hci_rp_read_tx_power_level *rp;
	struct net_buf *rsp;
	struct bt_hci_cp_read_tx_power_level *cp;
	struct net_buf *buf;

	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (!buf) {
		return -ENOBUFS;
	}

	cp = net_buf_add(buf, sizeof(*cp));
	cp->type = type;
	cp->handle = sys_cpu_to_le16(conn->handle);

	err = bt_hci_cmd_send_sync(BT_HCI_OP_READ_TX_POWER_LEVEL, net_buf_take_plain(&buf), &rsp);
	if (err) {
		return err;
	}

	rp = (void *) rsp->data;
	*tx_power_level = rp->tx_power_level;
	net_buf_unref(rsp);

	return 0;
}

#if defined(CONFIG_BT_TRANSMIT_POWER_CONTROL)
void bt_conn_notify_tx_power_report(struct bt_conn *conn, struct bt_conn_le_tx_power_report report)
{
	BT_CONN_CB_DYNAMIC_FOREACH(callback) {
		if (callback->tx_power_report) {
			callback->tx_power_report(conn, &report);
		}
	}

	STRUCT_SECTION_FOREACH(bt_conn_cb, cb)
	{
		if (cb->tx_power_report) {
			cb->tx_power_report(conn, &report);
		}
	}
}

int bt_conn_le_enhanced_get_tx_power_level(struct bt_conn *conn,
					   struct bt_conn_le_tx_power *tx_power)
{
	int err;
	struct bt_hci_rp_le_read_tx_power_level *rp;
	struct net_buf *rsp;
	struct bt_hci_cp_le_read_tx_power_level *cp;
	struct net_buf *buf;

	if (!bt_conn_is_le(conn)) {
		LOG_DBG("Invalid connection type: %u for %p", conn->type, conn);
		return -EINVAL;
	}

	if (!tx_power->phy) {
		return -EINVAL;
	}

	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (!buf) {
		return -ENOBUFS;
	}

	cp = net_buf_add(buf, sizeof(*cp));
	cp->handle = sys_cpu_to_le16(conn->handle);
	cp->phy = tx_power->phy;

	err = bt_hci_cmd_send_sync(BT_HCI_OP_LE_ENH_READ_TX_POWER_LEVEL, net_buf_take_plain(&buf),
				   &rsp);
	if (err) {
		return err;
	}

	rp = (void *) rsp->data;
	tx_power->phy = rp->phy;
	tx_power->current_level = rp->current_tx_power_level;
	tx_power->max_level = rp->max_tx_power_level;
	net_buf_unref(rsp);

	return 0;
}

int bt_conn_le_get_remote_tx_power_level(struct bt_conn *conn,
					 enum bt_conn_le_tx_power_phy phy)
{
	struct bt_hci_cp_le_read_tx_power_level *cp;
	struct net_buf *buf;

	if (!bt_conn_is_le(conn)) {
		LOG_DBG("Invalid connection type: %u for %p", conn->type, conn);
		return -EINVAL;
	}

	if (!phy) {
		return -EINVAL;
	}

	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (!buf) {
		return -ENOBUFS;
	}

	cp = net_buf_add(buf, sizeof(*cp));
	cp->handle = sys_cpu_to_le16(conn->handle);
	cp->phy = phy;

	return bt_hci_cmd_send_sync(BT_HCI_OP_LE_READ_REMOTE_TX_POWER_LEVEL,
				    net_buf_take_plain(&buf), NULL);
}

int bt_conn_le_set_tx_power_report_enable(struct bt_conn *conn,
					  bool local_enable,
					  bool remote_enable)
{
	struct bt_hci_cp_le_set_tx_power_report_enable *cp;
	struct net_buf *buf;

	if (!bt_conn_is_le(conn)) {
		LOG_DBG("Invalid connection type: %u for %p", conn->type, conn);
		return -EINVAL;
	}

	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (!buf) {
		return -ENOBUFS;
	}

	cp = net_buf_add(buf, sizeof(*cp));
	cp->handle = sys_cpu_to_le16(conn->handle);
	cp->local_enable = local_enable ? BT_HCI_LE_TX_POWER_REPORT_ENABLE :
		BT_HCI_LE_TX_POWER_REPORT_DISABLE;
	cp->remote_enable = remote_enable ? BT_HCI_LE_TX_POWER_REPORT_ENABLE :
		BT_HCI_LE_TX_POWER_REPORT_DISABLE;

	return bt_hci_cmd_send_sync(BT_HCI_OP_LE_SET_TX_POWER_REPORT_ENABLE,
				    net_buf_take_plain(&buf), NULL);
}
#endif /* CONFIG_BT_TRANSMIT_POWER_CONTROL */

int bt_conn_le_get_tx_power_level(struct bt_conn *conn,
				  struct bt_conn_le_tx_power *tx_power_level)
{
	int err;

	if (!bt_conn_is_le(conn)) {
		LOG_DBG("Invalid connection type: %u for %p", conn->type, conn);
		return -EINVAL;
	}

	if (tx_power_level->phy != 0) {
		if (IS_ENABLED(CONFIG_BT_TRANSMIT_POWER_CONTROL)) {
			return bt_conn_le_enhanced_get_tx_power_level(conn, tx_power_level);
		} else {
			return -ENOTSUP;
		}
	}

	err = bt_conn_get_tx_power_level(conn, BT_TX_POWER_LEVEL_CURRENT,
					 &tx_power_level->current_level);
	if (err) {
		return err;
	}

	err = bt_conn_get_tx_power_level(conn, BT_TX_POWER_LEVEL_MAX,
					 &tx_power_level->max_level);
	return err;
}

#if defined(CONFIG_BT_PATH_LOSS_MONITORING)
void bt_conn_notify_path_loss_threshold_report(struct bt_conn *conn,
					       struct bt_conn_le_path_loss_threshold_report report)
{
	BT_CONN_CB_DYNAMIC_FOREACH(callback) {
		if (callback->path_loss_threshold_report) {
			callback->path_loss_threshold_report(conn, &report);
		}
	}

	STRUCT_SECTION_FOREACH(bt_conn_cb, cb)
	{
		if (cb->path_loss_threshold_report) {
			cb->path_loss_threshold_report(conn, &report);
		}
	}
}

int bt_conn_le_set_path_loss_mon_param(struct bt_conn *conn,
				       const struct bt_conn_le_path_loss_reporting_param *params)
{
	struct bt_hci_cp_le_set_path_loss_reporting_parameters *cp;
	struct net_buf *buf;

	if (!bt_conn_is_le(conn)) {
		LOG_DBG("Invalid connection type: %u for %p", conn->type, conn);
		return -EINVAL;
	}

	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (!buf) {
		return -ENOBUFS;
	}

	cp = net_buf_add(buf, sizeof(*cp));
	cp->handle = sys_cpu_to_le16(conn->handle);
	cp->high_threshold = params->high_threshold;
	cp->high_hysteresis = params->high_hysteresis;
	cp->low_threshold = params->low_threshold;
	cp->low_hysteresis = params->low_hysteresis;
	cp->min_time_spent = sys_cpu_to_le16(params->min_time_spent);

	return bt_hci_cmd_send_sync(BT_HCI_OP_LE_SET_PATH_LOSS_REPORTING_PARAMETERS,
				    net_buf_take_plain(&buf), NULL);
}

int bt_conn_le_set_path_loss_mon_enable(struct bt_conn *conn, bool reporting_enable)
{
	struct bt_hci_cp_le_set_path_loss_reporting_enable *cp;
	struct net_buf *buf;

	if (!bt_conn_is_le(conn)) {
		LOG_DBG("Invalid connection type: %u for %p", conn->type, conn);
		return -EINVAL;
	}

	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (!buf) {
		return -ENOBUFS;
	}

	cp = net_buf_add(buf, sizeof(*cp));
	cp->handle = sys_cpu_to_le16(conn->handle);
	cp->enable = reporting_enable ? BT_HCI_LE_PATH_LOSS_REPORTING_ENABLE :
			BT_HCI_LE_PATH_LOSS_REPORTING_DISABLE;

	return bt_hci_cmd_send_sync(BT_HCI_OP_LE_SET_PATH_LOSS_REPORTING_ENABLE,
				    net_buf_take_plain(&buf), NULL);
}
#endif /* CONFIG_BT_PATH_LOSS_MONITORING */

#if defined(CONFIG_BT_SUBRATING)
void bt_conn_notify_subrate_change(struct bt_conn *conn,
				   const struct bt_conn_le_subrate_changed params)
{
	BT_CONN_CB_DYNAMIC_FOREACH(callback) {
		if (callback->subrate_changed) {
			callback->subrate_changed(conn, &params);
		}
	}

	STRUCT_SECTION_FOREACH(bt_conn_cb, cb)
	{
		if (cb->subrate_changed) {
			cb->subrate_changed(conn, &params);
		}
	}
}

#if defined(CONFIG_BT_SHORTER_CONNECTION_INTERVALS)
void bt_conn_notify_conn_rate_change(struct bt_conn *conn, uint8_t status,
				     const struct bt_conn_le_conn_rate_changed *params)
{
	BT_CONN_CB_DYNAMIC_FOREACH(callback) {
		if (callback->conn_rate_changed != NULL) {
			callback->conn_rate_changed(conn, status, params);
		}
	}

	STRUCT_SECTION_FOREACH(bt_conn_cb, cb) {
		if (cb->conn_rate_changed != NULL) {
			cb->conn_rate_changed(conn, status, params);
		}
	}
}
#endif /* CONFIG_BT_SHORTER_CONNECTION_INTERVALS */

static bool le_subrate_common_params_valid(const struct bt_conn_le_subrate_param *param)
{
	/* All limits according to BT Core spec 5.4 [Vol 4, Part E, 7.8.123] */

	if (param->subrate_min < 0x0001 || param->subrate_min > 0x01F4 ||
	    param->subrate_max < 0x0001 || param->subrate_max > 0x01F4 ||
	    param->subrate_min > param->subrate_max) {
		return false;
	}

	if (param->max_latency > 0x01F3 ||
	    param->subrate_max * (param->max_latency + 1) > 500) {
		return false;
	}

	if (param->continuation_number > 0x01F3 ||
	    param->continuation_number >= param->subrate_max) {
		return false;
	}

	if (param->supervision_timeout < 0x000A ||
	    param->supervision_timeout > 0xC80) {
		return false;
	}

	return true;
}

int bt_conn_le_subrate_set_defaults(const struct bt_conn_le_subrate_param *params)
{
	struct bt_hci_cp_le_set_default_subrate *cp;
	struct net_buf *buf;

	if (!IS_ENABLED(CONFIG_BT_CENTRAL)) {
		return -ENOTSUP;
	}

	if (!le_subrate_common_params_valid(params)) {
		return -EINVAL;
	}

	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (!buf) {
		return -ENOBUFS;
	}

	cp = net_buf_add(buf, sizeof(*cp));
	cp->subrate_min = sys_cpu_to_le16(params->subrate_min);
	cp->subrate_max = sys_cpu_to_le16(params->subrate_max);
	cp->max_latency = sys_cpu_to_le16(params->max_latency);
	cp->continuation_number = sys_cpu_to_le16(params->continuation_number);
	cp->supervision_timeout = sys_cpu_to_le16(params->supervision_timeout);

	return bt_hci_cmd_send_sync(BT_HCI_OP_LE_SET_DEFAULT_SUBRATE, net_buf_take_plain(&buf),
				    NULL);
}

int bt_conn_le_subrate_request(struct bt_conn *conn,
			       const struct bt_conn_le_subrate_param *params)
{
	struct bt_hci_cp_le_subrate_request *cp;
	struct net_buf *buf;

	if (!bt_conn_is_le(conn)) {
		LOG_DBG("Invalid connection type: %u for %p", conn->type, conn);
		return -EINVAL;
	}

	if (!le_subrate_common_params_valid(params)) {
		return -EINVAL;
	}

	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (!buf) {
		return -ENOBUFS;
	}

	cp = net_buf_add(buf, sizeof(*cp));
	cp->handle = sys_cpu_to_le16(conn->handle);
	cp->subrate_min = sys_cpu_to_le16(params->subrate_min);
	cp->subrate_max = sys_cpu_to_le16(params->subrate_max);
	cp->max_latency = sys_cpu_to_le16(params->max_latency);
	cp->continuation_number = sys_cpu_to_le16(params->continuation_number);
	cp->supervision_timeout = sys_cpu_to_le16(params->supervision_timeout);

	return bt_hci_cmd_send_sync(BT_HCI_OP_LE_SUBRATE_REQUEST, net_buf_take_plain(&buf), NULL);
}
#endif /* CONFIG_BT_SUBRATING */

#if defined(CONFIG_BT_SHORTER_CONNECTION_INTERVALS)
int bt_conn_le_read_min_conn_interval_groups(struct bt_conn_le_min_conn_interval_info *info)
{
	struct net_buf *rsp;
	struct bt_hci_op_le_read_min_supported_conn_interval *rp;
	int err;

	if (info == NULL) {
		return -EINVAL;
	}

	err = bt_hci_cmd_send_sync(BT_HCI_OP_LE_READ_MIN_SUPPORTED_CONN_INTERVAL, NULL,
				   &rsp);
	if (err != 0) {
		return err;
	}

	rp = (struct bt_hci_op_le_read_min_supported_conn_interval *)rsp->data;

	if (rp->num_groups > BT_CONN_LE_MAX_CONN_INTERVAL_GROUPS) {
		LOG_ERR("Too many groups: %d (max %d)",
			rp->num_groups, BT_CONN_LE_MAX_CONN_INTERVAL_GROUPS);
		net_buf_unref(rsp);
		return -ENOMEM;
	}

	info->min_supported_conn_interval_us =
		BT_CONN_SCI_INTERVAL_TO_US(rp->min_supported_conn_interval);
	info->num_groups = rp->num_groups;

	/* Copy groups up to the number allocated by the application */
	for (uint8_t i = 0; i < rp->num_groups; i++) {
		info->groups[i].min_125us = sys_le16_to_cpu(rp->groups[i].group_min);
		info->groups[i].max_125us = sys_le16_to_cpu(rp->groups[i].group_max);
		info->groups[i].stride_125us = sys_le16_to_cpu(rp->groups[i].group_stride);
	}

	net_buf_unref(rsp);
	return 0;
}

int bt_conn_le_read_min_conn_interval(uint16_t *min_interval_us)
{
	int err;
	struct net_buf *rsp;
	struct bt_hci_op_le_read_min_supported_conn_interval *rp;

	if (min_interval_us == NULL) {
		return -EINVAL;
	}

	err = bt_hci_cmd_send_sync(BT_HCI_OP_LE_READ_MIN_SUPPORTED_CONN_INTERVAL, NULL,
				   &rsp);
	if (err != 0) {
		return err;
	}

	rp = (struct bt_hci_op_le_read_min_supported_conn_interval *)rsp->data;
	*min_interval_us = BT_CONN_SCI_INTERVAL_TO_US(rp->min_supported_conn_interval);

	net_buf_unref(rsp);
	return 0;
}

static bool le_conn_rate_common_params_valid(const struct bt_conn_le_conn_rate_param *param)
{
	/* All limits according to BT Core spec 6.2 [Vol 4, Part E, 7.8.154] */

	if (!IN_RANGE(param->interval_min_125us, BT_HCI_LE_SCI_INTERVAL_MIN_125US,
		    BT_HCI_LE_SCI_INTERVAL_MAX_125US) ||
	    !IN_RANGE(param->interval_max_125us, BT_HCI_LE_SCI_INTERVAL_MIN_125US,
		    BT_HCI_LE_SCI_INTERVAL_MAX_125US) ||
	    param->interval_min_125us > param->interval_max_125us) {
		return false;
	}

	if (!IN_RANGE(param->subrate_min, BT_HCI_LE_SUBRATE_FACTOR_MIN,
		     BT_HCI_LE_SUBRATE_FACTOR_MAX) ||
	    !IN_RANGE(param->subrate_max, BT_HCI_LE_SUBRATE_FACTOR_MIN,
		     BT_HCI_LE_SUBRATE_FACTOR_MAX) ||
	    param->subrate_min > param->subrate_max) {
		return false;
	}

	if (!IN_RANGE(param->max_latency, 0, BT_HCI_LE_PERIPHERAL_LATENCY_MAX) ||
	    param->subrate_max * (param->max_latency + 1) > 500) {
		return false;
	}

	if (!IN_RANGE(param->continuation_number, 0, BT_HCI_LE_CONTINUATION_NUM_MAX) ||
	    param->continuation_number >= param->subrate_max) {
		return false;
	}

	if (!IN_RANGE(param->supervision_timeout_10ms, BT_HCI_LE_SUPERVISION_TIMEOUT_MIN,
		     BT_HCI_LE_SUPERVISION_TIMEOUT_MAX)) {
		return false;
	}

	if (!IN_RANGE(param->min_ce_len_125us, BT_HCI_LE_SCI_CE_LEN_MIN_125US,
		     BT_HCI_LE_SCI_CE_LEN_MAX_125US) ||
	    !IN_RANGE(param->max_ce_len_125us, BT_HCI_LE_SCI_CE_LEN_MIN_125US,
		     BT_HCI_LE_SCI_CE_LEN_MAX_125US) ||
	    param->max_ce_len_125us < param->min_ce_len_125us) {
		return false;
	}

	return true;
}

#if defined(CONFIG_BT_CENTRAL)
int bt_conn_le_conn_rate_set_defaults(const struct bt_conn_le_conn_rate_param *params)
{
	struct bt_hci_op_le_set_default_rate_parameters *cp;
	struct net_buf *buf;

	if (params == NULL || !le_conn_rate_common_params_valid(params)) {
		return -EINVAL;
	}

	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (buf == NULL) {
		return -ENOBUFS;
	}

	cp = net_buf_add(buf, sizeof(*cp));
	cp->conn_interval_min = sys_cpu_to_le16(params->interval_min_125us);
	cp->conn_interval_max = sys_cpu_to_le16(params->interval_max_125us);
	cp->subrate_min = sys_cpu_to_le16(params->subrate_min);
	cp->subrate_max = sys_cpu_to_le16(params->subrate_max);
	cp->max_latency = sys_cpu_to_le16(params->max_latency);
	cp->continuation_number = sys_cpu_to_le16(params->continuation_number);
	cp->supervision_timeout = sys_cpu_to_le16(params->supervision_timeout_10ms);
	cp->min_ce_len = sys_cpu_to_le16(params->min_ce_len_125us);
	cp->max_ce_len = sys_cpu_to_le16(params->max_ce_len_125us);

	return bt_hci_cmd_send_sync(BT_HCI_OP_LE_SET_DEFAULT_RATE_PARAMETERS,
				    net_buf_take_plain(&buf), NULL);
}
#endif /* CONFIG_BT_CENTRAL */

int bt_conn_le_conn_rate_request(struct bt_conn *conn,
				 const struct bt_conn_le_conn_rate_param *params)
{
	struct bt_hci_op_le_connection_rate_request *cp;
	struct net_buf *buf;

	if (!bt_conn_is_le(conn)) {
		LOG_DBG("Invalid connection type: %u for %p", conn->type, conn);
		return -EINVAL;
	}

	if (params == NULL || !le_conn_rate_common_params_valid(params)) {
		return -EINVAL;
	}

	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (buf == NULL) {
		return -ENOBUFS;
	}

	cp = net_buf_add(buf, sizeof(*cp));
	cp->handle = sys_cpu_to_le16(conn->handle);
	cp->conn_interval_min = sys_cpu_to_le16(params->interval_min_125us);
	cp->conn_interval_max = sys_cpu_to_le16(params->interval_max_125us);
	cp->subrate_min = sys_cpu_to_le16(params->subrate_min);
	cp->subrate_max = sys_cpu_to_le16(params->subrate_max);
	cp->max_latency = sys_cpu_to_le16(params->max_latency);
	cp->continuation_number = sys_cpu_to_le16(params->continuation_number);
	cp->supervision_timeout = sys_cpu_to_le16(params->supervision_timeout_10ms);
	cp->min_ce_len = sys_cpu_to_le16(params->min_ce_len_125us);
	cp->max_ce_len = sys_cpu_to_le16(params->max_ce_len_125us);

	return bt_hci_cmd_send_sync(BT_HCI_OP_LE_CONNECTION_RATE_REQUEST, net_buf_take_plain(&buf),
				    NULL);
}
#endif /* CONFIG_BT_SHORTER_CONNECTION_INTERVALS */

#if defined(CONFIG_BT_LE_EXTENDED_FEAT_SET)
void bt_conn_notify_read_all_remote_feat_complete(struct bt_conn *conn,
					struct bt_conn_le_read_all_remote_feat_complete *params)
{
	BT_CONN_CB_DYNAMIC_FOREACH(callback) {
		if (callback->read_all_remote_feat_complete != NULL) {
			callback->read_all_remote_feat_complete(conn, params);
		}
	}

	STRUCT_SECTION_FOREACH(bt_conn_cb, cb)
	{
		if (cb->read_all_remote_feat_complete != NULL) {
			cb->read_all_remote_feat_complete(conn, params);
		}
	}
}

int bt_conn_le_read_all_remote_features(struct bt_conn *conn, uint8_t pages_requested)
{
	struct bt_hci_cp_le_read_all_remote_features *cp;
	struct net_buf *buf;

	if (!bt_conn_is_le(conn)) {
		LOG_DBG("Invalid connection type: %u for %p", conn->type, conn);
		return -EINVAL;
	}

	if (pages_requested > BT_HCI_LE_FEATURE_PAGE_MAX) {
		return -EINVAL;
	}

	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (buf == NULL) {
		return -ENOBUFS;
	}

	cp = net_buf_add(buf, sizeof(*cp));
	cp->handle = sys_cpu_to_le16(conn->handle);
	cp->pages_requested = pages_requested;

	return bt_hci_cmd_send_sync(BT_HCI_OP_LE_READ_ALL_REMOTE_FEATURES, net_buf_take_plain(&buf),
				    NULL);
}
#endif /* CONFIG_BT_LE_EXTENDED_FEAT_SET */

#if defined(CONFIG_BT_FRAME_SPACE_UPDATE)
void bt_conn_notify_frame_space_update_complete(struct bt_conn *conn,
						struct bt_conn_le_frame_space_updated *params)
{
	if (IS_ENABLED(CONFIG_BT_CONN_DYNAMIC_CALLBACKS)) {
		struct bt_conn_cb *callback;

		SYS_SLIST_FOR_EACH_CONTAINER(&conn_cbs, callback, _node) {
			if (callback->frame_space_updated != NULL) {
				callback->frame_space_updated(conn, params);
			}
		}
	}

	STRUCT_SECTION_FOREACH(bt_conn_cb, cb)
	{
		if (cb->frame_space_updated != NULL) {
			cb->frame_space_updated(conn, params);
		}
	}
}

static bool frame_space_update_param_valid(const struct bt_conn_le_frame_space_update_param *param)
{
	if (param->frame_space_min > BT_CONN_LE_FRAME_SPACE_MAX ||
	    param->frame_space_max > BT_CONN_LE_FRAME_SPACE_MAX ||
	    param->frame_space_min > param->frame_space_max) {
		return false;
	}

	if (param->spacing_types == 0) {
		return false;
	}

	if (param->phys == 0) {
		return false;
	}

	return true;
}

int bt_conn_le_frame_space_update(struct bt_conn *conn,
				  const struct bt_conn_le_frame_space_update_param *param)
{
	struct bt_hci_cp_le_frame_space_update *cp;
	struct net_buf *buf;

	if (!bt_conn_is_le(conn)) {
		LOG_DBG("Invalid connection type: %u for %p", conn->type, conn);
		return -EINVAL;
	}

	if (!frame_space_update_param_valid(param)) {
		return -EINVAL;
	}

	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (buf == NULL) {
		return -ENOBUFS;
	}

	cp = net_buf_add(buf, sizeof(*cp));
	cp->handle = sys_cpu_to_le16(conn->handle);
	cp->frame_space_min = sys_cpu_to_le16(param->frame_space_min);
	cp->frame_space_max = sys_cpu_to_le16(param->frame_space_max);
	cp->spacing_types = sys_cpu_to_le16(param->spacing_types);
	cp->phys = param->phys;

	return bt_hci_cmd_send_sync(BT_HCI_OP_LE_FRAME_SPACE_UPDATE, net_buf_take_plain(&buf),
				    NULL);
}
#endif /* CONFIG_BT_FRAME_SPACE_UPDATE */

#if defined(CONFIG_BT_CHANNEL_SOUNDING)
void bt_conn_notify_remote_cs_capabilities(struct bt_conn *conn, uint8_t status,
					   struct bt_conn_le_cs_capabilities *params)
{
	BT_CONN_CB_DYNAMIC_FOREACH(callback) {
		if (callback->le_cs_read_remote_capabilities_complete) {
			callback->le_cs_read_remote_capabilities_complete(conn, status,
										params);
		}
	}

	STRUCT_SECTION_FOREACH(bt_conn_cb, cb) {
		if (cb->le_cs_read_remote_capabilities_complete) {
			cb->le_cs_read_remote_capabilities_complete(conn, status, params);
		}
	}
}

void bt_conn_notify_remote_cs_fae_table(struct bt_conn *conn, uint8_t status,
					struct bt_conn_le_cs_fae_table *params)
{
	BT_CONN_CB_DYNAMIC_FOREACH(callback) {
		if (callback->le_cs_read_remote_fae_table_complete) {
			callback->le_cs_read_remote_fae_table_complete(conn, status,
									params);
		}
	}

	STRUCT_SECTION_FOREACH(bt_conn_cb, cb) {
		if (cb->le_cs_read_remote_fae_table_complete) {
			cb->le_cs_read_remote_fae_table_complete(conn, status, params);
		}
	}
}

void bt_conn_notify_cs_config_created(struct bt_conn *conn, uint8_t status,
				      struct bt_conn_le_cs_config *params)
{
	BT_CONN_CB_DYNAMIC_FOREACH(callback) {
		if (callback->le_cs_config_complete) {
			callback->le_cs_config_complete(conn, status, params);
		}
	}

	STRUCT_SECTION_FOREACH(bt_conn_cb, cb) {
		if (cb->le_cs_config_complete) {
			cb->le_cs_config_complete(conn, status, params);
		}
	}
}

void bt_conn_notify_cs_config_removed(struct bt_conn *conn, uint8_t config_id)
{
	BT_CONN_CB_DYNAMIC_FOREACH(callback) {
		if (callback->le_cs_config_removed) {
			callback->le_cs_config_removed(conn, config_id);
		}
	}

	STRUCT_SECTION_FOREACH(bt_conn_cb, cb) {
		if (cb->le_cs_config_removed) {
			cb->le_cs_config_removed(conn, config_id);
		}
	}
}

void bt_conn_notify_cs_security_enable_available(struct bt_conn *conn, uint8_t status)
{
	BT_CONN_CB_DYNAMIC_FOREACH(callback) {
		if (callback->le_cs_security_enable_complete) {
			callback->le_cs_security_enable_complete(conn, status);
		}
	}

	STRUCT_SECTION_FOREACH(bt_conn_cb, cb) {
		if (cb->le_cs_security_enable_complete) {
			cb->le_cs_security_enable_complete(conn, status);
		}
	}
}

void bt_conn_notify_cs_procedure_enable_available(struct bt_conn *conn, uint8_t status,
					struct bt_conn_le_cs_procedure_enable_complete *params)
{
	BT_CONN_CB_DYNAMIC_FOREACH(callback) {
		if (callback->le_cs_procedure_enable_complete) {
			callback->le_cs_procedure_enable_complete(conn, status, params);
		}
	}

	STRUCT_SECTION_FOREACH(bt_conn_cb, cb) {
		if (cb->le_cs_procedure_enable_complete) {
			cb->le_cs_procedure_enable_complete(conn, status, params);
		}
	}
}

void bt_conn_notify_cs_subevent_result(struct bt_conn *conn,
				       struct bt_conn_le_cs_subevent_result *result)
{
	BT_CONN_CB_DYNAMIC_FOREACH(callback) {
		if (callback->le_cs_subevent_data_available) {
			callback->le_cs_subevent_data_available(conn, result);
		}
	}

	STRUCT_SECTION_FOREACH(bt_conn_cb, cb) {
		if (cb->le_cs_subevent_data_available) {
			cb->le_cs_subevent_data_available(conn, result);
		}
	}
}
#endif /* CONFIG_BT_CHANNEL_SOUNDING */

int bt_conn_le_param_update(struct bt_conn *conn,
			    const struct bt_le_conn_param *param)
{
	if (!bt_conn_is_le(conn)) {
		LOG_DBG("Invalid connection type: %u for %p", conn->type, conn);
		return -EINVAL;
	}

	LOG_DBG("conn %p features 0x%02x params (%d-%d %d %d)", conn, conn->le.features[0],
		param->interval_min, param->interval_max, param->latency, param->timeout);

	if (IS_ENABLED(CONFIG_BT_CENTRAL) &&
	    conn->role == BT_CONN_ROLE_CENTRAL) {
		return send_conn_le_param_update(conn, param);
	}

	if (IS_ENABLED(CONFIG_BT_PERIPHERAL)) {
		/* if peripheral conn param update timer expired just send request */
		if (atomic_test_bit(conn->flags, BT_CONN_PERIPHERAL_PARAM_UPDATE)) {
			return send_conn_le_param_update(conn, param);
		}

		/* store new conn params to be used by update timer */
		conn->le.interval_min = param->interval_min;
		conn->le.interval_max = param->interval_max;
		conn->le.pending_latency = param->latency;
		conn->le.pending_timeout = param->timeout;
		atomic_set_bit(conn->flags, BT_CONN_PERIPHERAL_PARAM_SET);
	}

	return 0;
}

#if defined(CONFIG_BT_USER_DATA_LEN_UPDATE)
int bt_conn_le_data_len_update(struct bt_conn *conn,
			       const struct bt_conn_le_data_len_param *param)
{
	if (!bt_conn_is_le(conn)) {
		LOG_DBG("Invalid connection type: %u for %p", conn->type, conn);
		return -EINVAL;
	}

	if (conn->le.data_len.tx_max_len == param->tx_max_len &&
	    conn->le.data_len.tx_max_time == param->tx_max_time) {
		return -EALREADY;
	}

	return bt_le_set_data_len(conn, param->tx_max_len, param->tx_max_time);
}
#endif /* CONFIG_BT_USER_DATA_LEN_UPDATE */

#if defined(CONFIG_BT_USER_PHY_UPDATE)
int bt_conn_le_phy_update(struct bt_conn *conn,
			  const struct bt_conn_le_phy_param *param)
{
	uint8_t phy_opts, all_phys;

	if (!bt_conn_is_le(conn)) {
		LOG_DBG("Invalid connection type: %u for %p", conn->type, conn);
		return -EINVAL;
	}

	/* The Host can only request the GFSK PHYs (LE 1M, LE 2M and LE Coded) for now. The LE
	 * Coded coding scheme is selected through param->options, so BT_GAP_LE_PHY_CODED_S2,
	 * BT_GAP_LE_PHY_CODED_S8 and BT_GAP_LE_PHY_HDT are rejected rather than sent on.
	 */
	if (((param->pref_tx_phy | param->pref_rx_phy) &
	     ~(BT_GAP_LE_PHY_1M | BT_GAP_LE_PHY_2M | BT_GAP_LE_PHY_CODED)) != 0U) {
		LOG_DBG("Unsupported PHY preference (TX 0x%02x, RX 0x%02x)", param->pref_tx_phy,
			param->pref_rx_phy);
		return -EINVAL;
	}

	if ((param->options & BT_CONN_LE_PHY_OPT_CODED_S2) &&
	    (param->options & BT_CONN_LE_PHY_OPT_CODED_S8)) {
		phy_opts = BT_HCI_LE_PHY_CODED_ANY;
	} else if (param->options & BT_CONN_LE_PHY_OPT_CODED_S2) {
		phy_opts = BT_HCI_LE_PHY_CODED_S2;
	} else if (param->options & BT_CONN_LE_PHY_OPT_CODED_S8) {
		phy_opts = BT_HCI_LE_PHY_CODED_S8;
	} else {
		phy_opts = BT_HCI_LE_PHY_CODED_ANY;
	}

	all_phys = 0U;
	if (param->pref_tx_phy == BT_GAP_LE_PHY_NONE) {
		all_phys |= BT_HCI_LE_PHY_TX_ANY;
	}

	if (param->pref_rx_phy == BT_GAP_LE_PHY_NONE) {
		all_phys |= BT_HCI_LE_PHY_RX_ANY;
	}

	return bt_le_set_phy(conn, all_phys, param->pref_tx_phy,
			     param->pref_rx_phy, phy_opts);
}

int bt_conn_le_set_default_phy(uint8_t pref_tx_phy, uint8_t pref_rx_phy)
{
	uint8_t all_phys = 0U;

	/* The Host can only request the GFSK PHYs (LE 1M, LE 2M and LE Coded) for now, so
	 * BT_GAP_LE_PHY_CODED_S2, BT_GAP_LE_PHY_CODED_S8 and BT_GAP_LE_PHY_HDT are rejected.
	 */
	if (((pref_tx_phy | pref_rx_phy) &
	     ~(BT_GAP_LE_PHY_1M | BT_GAP_LE_PHY_2M | BT_GAP_LE_PHY_CODED)) != 0U) {
		LOG_DBG("Unsupported PHY preference (TX 0x%02x, RX 0x%02x)", pref_tx_phy,
			pref_rx_phy);
		return -EINVAL;
	}

	if (pref_tx_phy == BT_GAP_LE_PHY_NONE) {
		all_phys |= BT_HCI_LE_PHY_TX_ANY;
	}

	if (pref_rx_phy == BT_GAP_LE_PHY_NONE) {
		all_phys |= BT_HCI_LE_PHY_RX_ANY;
	}

	return bt_le_set_default_phy(all_phys, pref_tx_phy, pref_rx_phy);
}
#endif

#if defined(CONFIG_BT_CENTRAL)
static void bt_conn_set_param_le(struct bt_conn *conn,
				 const struct bt_le_conn_param *param)
{
	conn->le.interval_min = param->interval_min;
	conn->le.interval_max = param->interval_max;
	conn->le.latency = param->latency;
	conn->le.timeout = param->timeout;
}

static void create_param_setup(const struct bt_conn_le_create_param *param)
{
	bt_dev.create_param = *param;

	bt_dev.create_param.timeout =
		(bt_dev.create_param.timeout != 0) ?
		bt_dev.create_param.timeout :
		(MSEC_PER_SEC / 10) * CONFIG_BT_CREATE_CONN_TIMEOUT;

	bt_dev.create_param.interval_coded =
		(bt_dev.create_param.interval_coded != 0) ?
		bt_dev.create_param.interval_coded :
		bt_dev.create_param.interval;

	bt_dev.create_param.window_coded =
		(bt_dev.create_param.window_coded != 0) ?
		bt_dev.create_param.window_coded :
		bt_dev.create_param.window;
}

#define CONN_LE_OPT_DECISION_ALL                                                                   \
	(BT_CONN_LE_OPT_DECISIONS | BT_CONN_LE_OPT_DECISIONS_ONLY |                                \
	 BT_CONN_LE_OPT_DECISIONS_LIST_ONLY)

#if defined(CONFIG_BT_FILTER_ACCEPT_LIST)
static int create_auto_decision_check(const struct bt_conn_le_create_param *create_param)
{
	const uint32_t decisions = create_param->options & CONN_LE_OPT_DECISION_ALL;

	if (decisions == 0) {
		return 0;
	}

	/* Each option selects a different initiator filter policy */
	if (!IS_ENABLED(CONFIG_BT_DECISION_BASED_ADV_FILTERING) || !IS_POWER_OF_TWO(decisions)) {
		return -EINVAL;
	}

	/* Only the extended create connection command has the decision filter policies */
	if (!BT_DEV_FEAT_LE_EXT_ADV(bt_dev.le.features) || !bt_le_decision_supported()) {
		return -ENOTSUP;
	}

	return 0;
}

int bt_conn_le_create_auto(const struct bt_conn_le_create_param *create_param,
			   const struct bt_le_conn_param *param)
{
	struct bt_conn *conn;
	int err;

	if (!atomic_test_bit(bt_dev.flags, BT_DEV_READY)) {
		return -EAGAIN;
	}

	if (!bt_dev_le_supported()) {
		return -ENOTSUP;
	}

	if (!bt_le_conn_params_valid(param)) {
		return -EINVAL;
	}

	err = create_auto_decision_check(create_param);
	if (err) {
		return err;
	}

	conn = bt_conn_lookup_state_le(BT_ID_DEFAULT, BT_ADDR_LE_NONE,
				       BT_CONN_INITIATING_FILTER_LIST);
	if (conn) {
		bt_conn_unref(conn);
		return -EALREADY;
	}

	/* Scanning either to connect or explicit scan, either case scanner was
	 * started by application and should not be stopped.
	 */
	if (!BT_LE_STATES_SCAN_INIT(bt_dev.le.states) &&
	    atomic_test_bit(bt_dev.flags, BT_DEV_SCANNING)) {
		return -EINVAL;
	}

	if (atomic_test_bit(bt_dev.flags, BT_DEV_INITIATING)) {
		return -EINVAL;
	}

	if (!bt_id_conn_random_addr_check()) {
		return -EINVAL;
	}

	conn = bt_conn_add_le(BT_ID_DEFAULT, BT_ADDR_LE_NONE);
	if (!conn) {
		return -ENOMEM;
	}

	bt_conn_set_param_le(conn, param);
	create_param_setup(create_param);

	if (IS_ENABLED(CONFIG_BT_SMP) && atomic_test_bit(bt_dev.flags, BT_DEV_ID_PENDING)) {
		bt_id_pending_keys_update();
	}

	atomic_set_bit(conn->flags, BT_CONN_AUTO_CONNECT);
	bt_conn_set_state(conn, BT_CONN_INITIATING_FILTER_LIST);

	err = bt_le_create_conn(conn);
	if (err) {
		LOG_ERR("Failed to start filtered scan");
		conn->err = 0;
		bt_conn_set_state(conn, BT_CONN_DISCONNECTED);
		bt_conn_unref(conn);
		return err;
	}

	/* Since we don't give the application a reference to manage in
	 * this case, we need to release this reference here.
	 */
	bt_conn_unref(conn);
	return 0;
}

int bt_conn_create_auto_stop(void)
{
	struct bt_conn *conn;
	int err;

	if (!atomic_test_bit(bt_dev.flags, BT_DEV_READY)) {
		return -EINVAL;
	}

	conn = bt_conn_lookup_state_le(BT_ID_DEFAULT, BT_ADDR_LE_NONE,
				       BT_CONN_INITIATING_FILTER_LIST);
	if (!conn) {
		return -EINVAL;
	}

	if (!atomic_test_bit(bt_dev.flags, BT_DEV_INITIATING)) {
		bt_conn_unref(conn);
		return -EINVAL;
	}

	bt_conn_set_state(conn, BT_CONN_DISCONNECTED);
	bt_conn_unref(conn);

	err = bt_le_create_conn_cancel();
	if (err) {
		LOG_ERR("Failed to stop initiator");
		return err;
	}

	return 0;
}
#endif /* defined(CONFIG_BT_FILTER_ACCEPT_LIST) */

static int conn_le_create_common_checks(const bt_addr_le_t *peer,
					const struct bt_le_conn_param *conn_param)
{

	if (!atomic_test_bit(bt_dev.flags, BT_DEV_READY)) {
		LOG_DBG("Conn check failed: BT dev not ready.");
		return -EAGAIN;
	}

	if (!bt_dev_le_supported()) {
		LOG_DBG("Conn check failed: Controller without LE.");
		return -ENOTSUP;
	}

	if (!bt_le_conn_params_valid(conn_param)) {
		LOG_DBG("Conn check failed: invalid parameters.");
		return -EINVAL;
	}

	if (!BT_LE_STATES_SCAN_INIT(bt_dev.le.states) && bt_le_explicit_scanner_running()) {
		LOG_DBG("Conn check failed: scanner was explicitly requested.");
		return -EAGAIN;
	}

	if (atomic_test_bit(bt_dev.flags, BT_DEV_INITIATING)) {
		LOG_DBG("Conn check failed: device is already initiating.");
		return -EALREADY;
	}

	if (!bt_id_conn_random_addr_check()) {
		LOG_DBG("Conn check failed: invalid random address.");
		return -EINVAL;
	}

	if (bt_conn_exists_le(BT_ID_DEFAULT, peer)) {
		LOG_DBG("Conn check failed: ACL connection already exists.");
		return -EINVAL;
	}

	return 0;
}

static struct bt_conn *conn_le_create_helper(const bt_addr_le_t *peer,
				     const struct bt_le_conn_param *conn_param)
{
	bt_addr_le_t dst;
	struct bt_conn *conn;

	if (bt_addr_le_is_resolved(peer)) {
		bt_addr_le_copy_resolved(&dst, peer);
	} else {
		bt_addr_le_copy(&dst, bt_lookup_id_addr(BT_ID_DEFAULT, peer));
	}

	/* Only default identity supported for now */
	conn = bt_conn_add_le(BT_ID_DEFAULT, &dst);
	if (!conn) {
		return NULL;
	}

	bt_conn_set_param_le(conn, conn_param);

	return conn;
}

int bt_conn_le_create(const bt_addr_le_t *peer, const struct bt_conn_le_create_param *create_param,
		      const struct bt_le_conn_param *conn_param, struct bt_conn **ret_conn)
{
	struct bt_conn *conn;
	int err;

	if (ret_conn == NULL) {
		return -EINVAL;
	}

	if (*ret_conn != NULL) {
		/* This rule helps application developers prevent leaks of connection references. If
		 * a bt_conn variable is not null, it presumably holds a reference and must not be
		 * overwritten. To avoid this warning, initialize the variables to null, and set
		 * them to null when moving the reference.
		 */
		LOG_WRN("*conn should be unreferenced and initialized to NULL");

		if (IS_ENABLED(CONFIG_BT_CONN_CHECK_NULL_BEFORE_CREATE)) {
			return -EINVAL;
		}
	}

	err = conn_le_create_common_checks(peer, conn_param);
	if (err) {
		return err;
	}

	/* bt_conn_le_create uses a filter policy that ignores decision PDUs.
	 * bt_conn_le_create_auto variant must be used.
	 */
	if ((create_param->options & CONN_LE_OPT_DECISION_ALL) != 0U) {
		return -EINVAL;
	}

	conn = conn_le_create_helper(peer, conn_param);
	if (!conn) {
		return -ENOMEM;
	}

	if (BT_LE_STATES_SCAN_INIT(bt_dev.le.states) &&
	    bt_le_explicit_scanner_running() &&
	    !bt_le_explicit_scanner_uses_same_params(create_param)) {
		LOG_WRN("Use same scan and connection create params to obtain best performance");
	}

	create_param_setup(create_param);

	if (IS_ENABLED(CONFIG_BT_SMP) && atomic_test_bit(bt_dev.flags, BT_DEV_ID_PENDING)) {
		bt_id_pending_keys_update();
	}

#if defined(CONFIG_BT_SMP)
	if (bt_dev.le.rl_entries > bt_dev.le.rl_size) {
		/* Use host-based identity resolving. */
		bt_conn_set_state(conn, BT_CONN_SCAN_BEFORE_INITIATING);

		err = bt_le_scan_user_add(BT_LE_SCAN_USER_CONN);
		if (err) {
			bt_le_scan_user_remove(BT_LE_SCAN_USER_CONN);
			bt_conn_set_state(conn, BT_CONN_DISCONNECTED);
			bt_conn_unref(conn);

			return err;
		}

		*ret_conn = conn;
		return 0;
	}
#endif

	bt_conn_set_state(conn, BT_CONN_INITIATING);

	err = bt_le_create_conn(conn);
	if (err) {
		conn->err = 0;
		bt_conn_set_state(conn, BT_CONN_DISCONNECTED);
		bt_conn_unref(conn);

		/* Best-effort attempt to inform the scanner that the initiator stopped. */
		int scan_check_err = bt_le_scan_user_add(BT_LE_SCAN_USER_NONE);

		if (scan_check_err) {
			LOG_WRN("Error while updating the scanner (%d)", scan_check_err);
		}
		return err;
	}

	*ret_conn = conn;
	return 0;
}

int bt_conn_le_create_synced(const struct bt_le_ext_adv *adv,
			     const struct bt_conn_le_create_synced_param *synced_param,
			     const struct bt_le_conn_param *conn_param, struct bt_conn **ret_conn)
{
	struct bt_conn *conn;
	int err;

	if (ret_conn == NULL) {
		return -EINVAL;
	}

	if (*ret_conn != NULL) {
		/* This rule helps application developers prevent leaks of connection references. If
		 * a bt_conn variable is not null, it presumably holds a reference and must not be
		 * overwritten. To avoid this warning, initialize the variables to null, and set
		 * them to null when moving the reference.
		 */
		LOG_WRN("*conn should be unreferenced and initialized to NULL");

		if (IS_ENABLED(CONFIG_BT_CONN_CHECK_NULL_BEFORE_CREATE)) {
			return -EINVAL;
		}
	}

	err = conn_le_create_common_checks(synced_param->peer, conn_param);
	if (err) {
		return err;
	}

	if (!atomic_test_bit(adv->flags, BT_PER_ADV_ENABLED)) {
		return -EINVAL;
	}

	if (!BT_FEAT_LE_PAWR_ADVERTISER(bt_dev.le.features)) {
		return -ENOTSUP;
	}

	if (synced_param->subevent >= BT_HCI_PAWR_SUBEVENT_MAX) {
		return -EINVAL;
	}

	conn = conn_le_create_helper(synced_param->peer, conn_param);
	if (!conn) {
		return -ENOMEM;
	}

	if (bt_addr_le_is_resolved(synced_param->peer)) {
		bt_addr_le_copy_resolved(&conn->le.resp_addr, synced_param->peer);
	} else {
		bt_addr_le_copy(&conn->le.resp_addr, synced_param->peer);
	}

	/* The connection creation timeout is not really useful for PAwR.
	 * The controller will give a result for the connection attempt
	 * within a periodic interval. We do not know the periodic interval
	 * used, so disable the timeout.
	 */
	bt_dev.create_param.timeout = 0;
	bt_conn_set_state(conn, BT_CONN_INITIATING);

	err = bt_le_create_conn_synced(conn, adv, synced_param->subevent);
	if (err) {
		conn->err = 0;
		bt_conn_set_state(conn, BT_CONN_DISCONNECTED);
		bt_conn_unref(conn);

		return err;
	}

	*ret_conn = conn;
	return 0;
}
#endif /* CONFIG_BT_CENTRAL */

int bt_conn_le_conn_update(struct bt_conn *conn,
			   const struct bt_le_conn_param *param)
{
	struct hci_cp_le_conn_update *conn_update;
	struct net_buf *buf;

	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (!buf) {
		return -ENOBUFS;
	}

	conn_update = net_buf_add(buf, sizeof(*conn_update));
	(void)memset(conn_update, 0, sizeof(*conn_update));
	conn_update->handle = sys_cpu_to_le16(conn->handle);
	conn_update->conn_interval_min = sys_cpu_to_le16(param->interval_min);
	conn_update->conn_interval_max = sys_cpu_to_le16(param->interval_max);
	conn_update->conn_latency = sys_cpu_to_le16(param->latency);
	conn_update->supervision_timeout = sys_cpu_to_le16(param->timeout);

	return bt_hci_cmd_send_sync(BT_HCI_OP_LE_CONN_UPDATE, net_buf_take_plain(&buf), NULL);
}

#if defined(CONFIG_BT_SMP) || defined(CONFIG_BT_CLASSIC)
int bt_conn_auth_cb_register(const struct bt_conn_auth_cb *cb)
{
	if (!cb) {
		bt_auth = NULL;
		return 0;
	}

	if (bt_auth == cb) {
		return -EEXIST;
	}

	if (bt_auth) {
		return -EALREADY;
	}

	/* The cancel callback must always be provided if the app provides
	 * interactive callbacks.
	 */
	if (!cb->cancel &&
	    (cb->passkey_display || cb->passkey_entry || cb->passkey_confirm ||
#if defined(CONFIG_BT_CLASSIC)
	     cb->pincode_entry ||
#endif
	     cb->pairing_confirm)) {
		return -EINVAL;
	}

	bt_auth = cb;
	return 0;
}

#if defined(CONFIG_BT_SMP)
int bt_conn_auth_cb_overlay(struct bt_conn *conn, const struct bt_conn_auth_cb *cb)
{
	if (!bt_conn_is_le(conn) && !bt_conn_is_br(conn)) {
		LOG_DBG("Invalid connection type: %u for %p", conn->type, conn);
		return -EINVAL;
	}

	/* The cancel callback must always be provided if the app provides
	 * interactive callbacks.
	 */
	if (cb && !cb->cancel &&
	    (cb->passkey_display || cb->passkey_entry || cb->passkey_confirm ||
	     cb->pairing_confirm)) {
		return -EINVAL;
	}

	if (bt_conn_is_le(conn)) {
		return bt_smp_auth_cb_overlay(conn, cb);
	}

	return -ENOTSUP;
}
#endif

int bt_conn_auth_info_cb_register(struct bt_conn_auth_info_cb *cb)
{
	if (cb == NULL) {
		return -EINVAL;
	}

	if (sys_slist_find(&bt_auth_info_cbs, &cb->node, NULL)) {
		return -EALREADY;
	}

	sys_slist_append(&bt_auth_info_cbs, &cb->node);

	return 0;
}

int bt_conn_auth_info_cb_unregister(struct bt_conn_auth_info_cb *cb)
{
	if (cb == NULL) {
		return -EINVAL;
	}

	if (!sys_slist_find_and_remove(&bt_auth_info_cbs, &cb->node)) {
		return -EALREADY;
	}

	return 0;
}

int bt_conn_auth_passkey_entry(struct bt_conn *conn, unsigned int passkey)
{
	if (!bt_conn_is_le(conn) && !bt_conn_is_br(conn)) {
		LOG_DBG("Invalid connection type: %u for %p", conn->type, conn);
		return -EINVAL;
	}

	if (IS_ENABLED(CONFIG_BT_SMP) && bt_conn_is_le(conn)) {
		return bt_smp_auth_passkey_entry(conn, passkey);
	}

	if (bt_conn_is_br(conn)) {
		if (!bt_auth) {
			return -EINVAL;
		}

		return bt_ssp_auth_passkey_entry(conn, passkey);
	}

	return -EINVAL;
}

#if defined(CONFIG_BT_PASSKEY_KEYPRESS)
int bt_conn_auth_keypress_notify(struct bt_conn *conn,
				 enum bt_conn_auth_keypress type)
{
	if (!bt_conn_is_le(conn)) {
		LOG_DBG("Invalid connection type: %u for %p", conn->type, conn);
		return -EINVAL;
	}

	if (IS_ENABLED(CONFIG_BT_SMP)) {
		return bt_smp_auth_keypress_notify(conn, type);
	}

	LOG_ERR("Not implemented for conn type %d", conn->type);
	return -EINVAL;
}
#endif

int bt_conn_auth_passkey_confirm(struct bt_conn *conn)
{
	if (!bt_conn_is_le(conn) && !bt_conn_is_br(conn)) {
		LOG_DBG("Invalid connection type: %u for %p", conn->type, conn);
		return -EINVAL;
	}

	if (IS_ENABLED(CONFIG_BT_SMP) && bt_conn_is_le(conn)) {
		return bt_smp_auth_passkey_confirm(conn);
	}

	if (bt_conn_is_br(conn)) {
		if (!bt_auth) {
			return -EINVAL;
		}

		return bt_ssp_auth_passkey_confirm(conn);
	}

	return -EINVAL;
}

int bt_conn_auth_cancel(struct bt_conn *conn)
{
	if (!bt_conn_is_le(conn) && !bt_conn_is_br(conn)) {
		LOG_DBG("Invalid connection type: %u for %p", conn->type, conn);
		return -EINVAL;
	}

	if (IS_ENABLED(CONFIG_BT_SMP) && bt_conn_is_le(conn)) {
		return bt_smp_auth_cancel(conn);
	}

	if (bt_conn_is_br(conn)) {
		if (!bt_auth) {
			return -EINVAL;
		}

		return bt_ssp_auth_cancel(conn);
	}

	return -EINVAL;
}

int bt_conn_auth_pairing_confirm(struct bt_conn *conn)
{
	if (!bt_conn_is_le(conn) && !bt_conn_is_br(conn)) {
		LOG_DBG("Invalid connection type: %u for %p", conn->type, conn);
		return -EINVAL;
	}

	if (IS_ENABLED(CONFIG_BT_SMP) && bt_conn_is_le(conn)) {
		return bt_smp_auth_pairing_confirm(conn);
	}

	if (bt_conn_is_br(conn)) {
		if (!bt_auth) {
			return -EINVAL;
		}

		return bt_ssp_auth_pairing_confirm(conn);
	}

	return -EINVAL;
}
#endif /* CONFIG_BT_SMP || CONFIG_BT_CLASSIC */

struct bt_conn *bt_conn_lookup_index(uint8_t index)
{
	if (index >= ARRAY_SIZE(acl_conns)) {
		return NULL;
	}

	return bt_conn_ref(&acl_conns[index]);
}

int bt_conn_init(void)
{
	int err, i;

	k_fifo_init(&free_tx);
	for (i = 0; i < ARRAY_SIZE(conn_tx); i++) {
		k_fifo_put(&free_tx, &conn_tx[i]);
	}

	bt_att_init();

	if (IS_ENABLED(CONFIG_BT_GATT_GAP_SVC_VALIDATE)) {
		err = gatt_gap_svc_validate();
		if (err != 0) {
			LOG_DBG("GATT GAP service validation failed (err %d)", err);
			return err;
		}
	}

	err = bt_smp_init();
	if (err) {
		return err;
	}

	bt_l2cap_init();

	/* Initialize background scan */
	if (IS_ENABLED(CONFIG_BT_CENTRAL)) {
		for (i = 0; i < ARRAY_SIZE(acl_conns); i++) {
			struct bt_conn *conn = bt_conn_ref(&acl_conns[i]);

			if (!conn) {
				continue;
			}

#if !defined(CONFIG_BT_FILTER_ACCEPT_LIST)
			if (atomic_test_bit(conn->flags,
					    BT_CONN_AUTO_CONNECT)) {
				/* Only the default identity is supported */
				conn->id = BT_ID_DEFAULT;
				bt_conn_set_state(conn,
						  BT_CONN_SCAN_BEFORE_INITIATING);
			}
#endif /* !defined(CONFIG_BT_FILTER_ACCEPT_LIST) */

			bt_conn_unref(conn);
		}
	}

	return 0;
}

#if defined(CONFIG_BT_DF_CONNECTION_CTE_RX)
void bt_hci_le_df_connection_iq_report_common(uint8_t event, struct net_buf *buf)
{
	struct bt_df_conn_iq_samples_report iq_report;
	struct bt_conn *conn;
	int err;

	if (event == BT_HCI_EVT_LE_CONNECTION_IQ_REPORT) {
		err = hci_df_prepare_connection_iq_report(buf, &iq_report, &conn);
		if (err) {
			LOG_ERR("Prepare CTE conn IQ report failed %d", err);
			return;
		}
	} else if (IS_ENABLED(CONFIG_BT_DF_VS_CONN_IQ_REPORT_16_BITS_IQ_SAMPLES) &&
		   event == BT_HCI_EVT_VS_LE_CONNECTION_IQ_REPORT) {
		err = hci_df_vs_prepare_connection_iq_report(buf, &iq_report, &conn);
		if (err) {
			LOG_ERR("Prepare CTE conn IQ report failed %d", err);
			return;
		}
	} else {
		LOG_ERR("Unhandled VS connection IQ report");
		return;
	}

	BT_CONN_CB_DYNAMIC_FOREACH(callback) {
		if (callback->cte_report_cb) {
			callback->cte_report_cb(conn, &iq_report);
		}
	}

	STRUCT_SECTION_FOREACH(bt_conn_cb, cb)
	{
		if (cb->cte_report_cb) {
			cb->cte_report_cb(conn, &iq_report);
		}
	}

	bt_conn_unref(conn);
}

void bt_hci_le_df_connection_iq_report(struct net_buf *buf)
{
	bt_hci_le_df_connection_iq_report_common(BT_HCI_EVT_LE_CONNECTION_IQ_REPORT, buf);
}

#if defined(CONFIG_BT_DF_VS_CONN_IQ_REPORT_16_BITS_IQ_SAMPLES)
void bt_hci_le_vs_df_connection_iq_report(struct net_buf *buf)
{
	bt_hci_le_df_connection_iq_report_common(BT_HCI_EVT_VS_LE_CONNECTION_IQ_REPORT, buf);
}
#endif /* CONFIG_BT_DF_VS_CONN_IQ_REPORT_16_BITS_IQ_SAMPLES */
#endif /* CONFIG_BT_DF_CONNECTION_CTE_RX */

#if defined(CONFIG_BT_DF_CONNECTION_CTE_REQ)
void bt_hci_le_df_cte_req_failed(struct net_buf *buf)
{
	struct bt_df_conn_iq_samples_report iq_report;
	struct bt_conn *conn;
	int err;

	err = hci_df_prepare_conn_cte_req_failed(buf, &iq_report, &conn);
	if (err) {
		LOG_ERR("Prepare CTE REQ failed IQ report failed %d", err);
		return;
	}

	BT_CONN_CB_DYNAMIC_FOREACH(callback) {
		if (callback->cte_report_cb) {
			callback->cte_report_cb(conn, &iq_report);
		}
	}

	STRUCT_SECTION_FOREACH(bt_conn_cb, cb)
	{
		if (cb->cte_report_cb) {
			cb->cte_report_cb(conn, &iq_report);
		}
	}

	bt_conn_unref(conn);
}
#endif /* CONFIG_BT_DF_CONNECTION_CTE_REQ */

#if defined(CONFIG_BT_POWER_MODE_CONTROL)
int bt_conn_br_enter_sniff_mode(struct bt_conn *conn, uint16_t min_interval, uint16_t max_interval,
			     uint16_t attempt, uint16_t timeout)
{
	struct bt_hci_cp_sniff_mode *cp;
	struct net_buf *buf;

	if (!bt_conn_is_type(conn, BT_CONN_TYPE_BR)) {
		return -EINVAL;
	}

	if (conn->state != BT_CONN_CONNECTED) {
		return -ENOTCONN;
	}

	if (conn->br.mode == BT_SNIFF_MODE) {
		return -EBUSY;
	}

	/* Check if the parameters are valid */
	if (min_interval < 0x0006 || min_interval > 0x0540 || max_interval < 0x0006 ||
	    max_interval > 0x0540 || min_interval > max_interval || attempt == 0 ||
	    attempt > 0x01F3 || timeout > 0x0028) {
		return -EINVAL;
	}

	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (!buf) {
		return -ENOBUFS;
	}

	cp = net_buf_add(buf, sizeof(*cp));
	cp->handle = sys_cpu_to_le16(conn->handle);
	cp->max_interval = sys_cpu_to_le16(max_interval);
	cp->min_interval = sys_cpu_to_le16(min_interval);
	cp->attempt = sys_cpu_to_le16(attempt);
	cp->timeout = sys_cpu_to_le16(timeout);

	return bt_hci_cmd_send_sync(BT_HCI_OP_SNIFF_MODE, net_buf_take_plain(&buf), NULL);
}

int bt_conn_br_exit_sniff_mode(struct bt_conn *conn)
{
	struct bt_hci_cp_exit_sniff_mode *cp;
	struct net_buf *buf;

	if (!bt_conn_is_type(conn, BT_CONN_TYPE_BR)) {
		return -EINVAL;
	}

	if (conn->state != BT_CONN_CONNECTED) {
		return -ENOTCONN;
	}

	if (conn->br.mode == BT_ACTIVE_MODE) {
		return -EBUSY;
	}

	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (!buf) {
		return -ENOBUFS;
	}

	cp = net_buf_add(buf, sizeof(*cp));
	cp->handle = sys_cpu_to_le16(conn->handle);

	return bt_hci_cmd_send_sync(BT_HCI_OP_EXIT_SNIFF_MODE, net_buf_take_plain(&buf), NULL);
}

int bt_conn_br_set_sniff_subrating(struct bt_conn *conn, uint16_t max_latency,
				   uint16_t min_remote_timeout,
				   uint16_t min_local_timeout)
{
	struct bt_hci_cp_sniff_subrating *cp;
	struct net_buf *buf;

	if (!bt_conn_is_type(conn, BT_CONN_TYPE_BR)) {
		return -EINVAL;
	}

	if (conn->state != BT_CONN_CONNECTED) {
		return -ENOTCONN;
	}

	/* Core Spec Vol 2, Part E, 7.2.14 */
	if (max_latency < 0x0002 || max_latency > 0xFFFE ||
	    min_remote_timeout > 0xFFFE || min_local_timeout > 0xFFFE) {
		return -EINVAL;
	}

	buf = bt_hci_cmd_alloc(K_FOREVER);
	if (!buf) {
		return -ENOBUFS;
	}

	cp = net_buf_add(buf, sizeof(*cp));
	cp->handle = sys_cpu_to_le16(conn->handle);
	cp->max_latency = sys_cpu_to_le16(max_latency);
	cp->min_remote_timeout = sys_cpu_to_le16(min_remote_timeout);
	cp->min_local_timeout = sys_cpu_to_le16(min_local_timeout);

	return bt_hci_cmd_send_sync(BT_HCI_OP_SNIFF_SUBRATING, net_buf_take_plain(&buf), NULL);
}

void bt_conn_notify_mode_changed(struct bt_conn *conn, uint8_t mode, uint16_t interval)
{
	BT_CONN_CB_DYNAMIC_FOREACH(callback) {
		if (callback->br.mode_changed) {
			callback->br.mode_changed(conn, mode, interval);
		}
	}

	STRUCT_SECTION_FOREACH(bt_conn_cb, cb) {
		if (cb->br.mode_changed) {
			cb->br.mode_changed(conn, mode, interval);
		}
	}
}

#endif /* CONFIG_BT_POWER_MODE_CONTROL */
#endif /* CONFIG_BT_CONN */

#if defined(CONFIG_BT_CONN_TX_NOTIFY_WQ)
static int bt_conn_tx_workq_init(void)
{
	const struct k_work_queue_config cfg = {
		.name = "BT CONN TX WQ",
		.no_yield = false,
		.essential = false,
	};

	k_work_queue_init(&conn_tx_workq);
	k_work_queue_start(&conn_tx_workq, conn_tx_workq_thread_stack,
			   K_THREAD_STACK_SIZEOF(conn_tx_workq_thread_stack),
			   K_PRIO_COOP(CONFIG_BT_CONN_TX_NOTIFY_WQ_PRIO), &cfg);

	return 0;
}

SYS_INIT(bt_conn_tx_workq_init, POST_KERNEL, CONFIG_BT_CONN_TX_NOTIFY_WQ_INIT_PRIORITY);
#endif /* CONFIG_BT_CONN_TX_NOTIFY_WQ */
