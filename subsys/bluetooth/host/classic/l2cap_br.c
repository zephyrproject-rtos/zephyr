/* l2cap_br.c - L2CAP BREDR oriented handling */

/*
 * Copyright (c) 2016 Intel Corporation
 * Copyright 2024-2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <string.h>
#include <errno.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/iterable_sections.h>
#include <zephyr/sys/util.h>
#include <zephyr/sys/crc.h>
#include <zephyr/random/random.h>

#include <zephyr/bluetooth/buf.h>
#include <zephyr/bluetooth/hci.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/classic/l2cap_br.h>

#include <common/hci_common_internal.h>
#include <host/buf_view.h>
#include <host/hci_core.h>
#include <host/conn_internal.h>
#include <host/keys.h>
#include <host/smp.h>
#include "l2cap_br_internal.h"
#include "conn_br_internal.h"
#include "avctp_internal.h"
#include "avrcp_internal.h"
#include "did_internal.h"
#include "rfcomm_internal.h"
#include "sdp_internal.h"

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(bt_l2cap_br, CONFIG_BT_L2CAP_LOG_LEVEL);

#define BR_CHAN_RTX(_w) CONTAINER_OF(k_work_delayable_from_work(_w), \
				     struct bt_l2cap_br_chan, rtx_work)

#define BR_CHAN_RET(_w) CONTAINER_OF(k_work_delayable_from_work(_w), \
				     struct bt_l2cap_br_chan, ret_work)

#define BR_CHAN_MONITOR(_w) CONTAINER_OF(k_work_delayable_from_work(_w), \
					 struct bt_l2cap_br_chan, monitor_work)

#define L2CAP_BR_ECHO_RTX(_w)                                                                      \
	CONTAINER_OF(k_work_delayable_from_work(_w), struct bt_l2cap_br, echo_rtx_work)

#define L2CAP_BR_PSM_START	0x0001
#define L2CAP_BR_PSM_END	0xffff
#define L2CAP_BR_PSM_DYN_START	0x1000
#define L2CAP_BR_PSM_DYN_END	L2CAP_BR_PSM_END

#define L2CAP_BR_CID_DYN_START	0x0040
#define L2CAP_BR_CID_DYN_END	0xffff
#define L2CAP_BR_CID_IS_DYN(_cid) \
	(_cid >= L2CAP_BR_CID_DYN_START && _cid <= L2CAP_BR_CID_DYN_END)

#define L2CAP_BR_MIN_MTU	48
#define L2CAP_BR_DEFAULT_MTU	672

#define L2CAP_BR_PSM_SDP	0x0001

#define L2CAP_BR_INFO_TIMEOUT K_SECONDS(4)
#define L2CAP_BR_CFG_TIMEOUT K_SECONDS(4)
#define L2CAP_BR_DISCONN_TIMEOUT K_SECONDS(1)
#define L2CAP_BR_DISCONN_INIT_TIMEOUT K_SECONDS(10)
#define L2CAP_BR_CONN_INIT_TIMEOUT K_SECONDS(10)
#define L2CAP_BR_CONN_TIMEOUT K_SECONDS(40)
#define L2CAP_BR_ECHO_TIMEOUT K_SECONDS(30)

/* Flush Timeout option value of a channel that is not flushed */
#define L2CAP_BR_FLUSH_TIMEOUT_INFINITE 0xffffU

/* Largest flush timeout in milliseconds that the Automatic Flush Timeout of the
 * link can hold, 0x07ff x 0.625 ms
 */
#define L2CAP_BR_FLUSH_TIMEOUT_MAX 1279U

/* Smallest Automatic Flush Timeout all Controllers support, 1.25 ms */
#define L2CAP_BR_AUTO_FLUSH_TIMEOUT_MIN 0x0002U

#define L2CAP_FEAT_FC_MASK           BIT(0)
#define L2CAP_FEAT_RET_MASK          BIT(1)
#define L2CAP_FEAT_QOS_MASK          BIT(2)
#define L2CAP_FEAT_ENH_RET_MASK      BIT(3)
#define L2CAP_FEAT_STREAM_MASK       BIT(4)
#define L2CAP_FEAT_FCS_MASK          BIT(5)
#define L2CAP_FEAT_EXT_FS_MASK       BIT(6)
#define L2CAP_FEAT_FIXED_CHAN_MASK   BIT(7)
#define L2CAP_FEAT_EXT_WIN_SIZE_MASK BIT(8)
#define L2CAP_FEAT_CONNLESS_MASK     BIT(9)
#define L2CAP_FEAT_ECBFC_MASK        BIT(10)

#if defined(CONFIG_BT_L2CAP_CONNLESS)
#define L2CAP_FEAT_CONNLESS_ENABLE_MASK L2CAP_FEAT_CONNLESS_MASK
#else
#define L2CAP_FEAT_CONNLESS_ENABLE_MASK 0
#endif /* CONFIG_BT_L2CAP_CONNLESS */

#if defined(CONFIG_BT_L2CAP_QOS)
#define L2CAP_FEAT_QOS_ENABLE_MASK L2CAP_FEAT_QOS_MASK
#else
#define L2CAP_FEAT_QOS_ENABLE_MASK 0
#endif /* CONFIG_BT_L2CAP_QOS */

#if defined(CONFIG_BT_L2CAP_RET)
#define L2CAP_FEAT_RET_ENABLE_MASK L2CAP_FEAT_RET_MASK
#else
#define L2CAP_FEAT_RET_ENABLE_MASK 0
#endif /* CONFIG_BT_L2CAP_RET */

#if defined(CONFIG_BT_L2CAP_FC)
#define L2CAP_FEAT_FC_ENABLE_MASK L2CAP_FEAT_FC_MASK
#else
#define L2CAP_FEAT_FC_ENABLE_MASK 0
#endif /* CONFIG_BT_L2CAP_FC */

#if defined(CONFIG_BT_L2CAP_ENH_RET)
#define L2CAP_FEAT_ENH_RET_ENABLE_MASK L2CAP_FEAT_ENH_RET_MASK
#else
#define L2CAP_FEAT_ENH_RET_ENABLE_MASK 0
#endif /* CONFIG_BT_L2CAP_ENH_RET */

#if defined(CONFIG_BT_L2CAP_STREAM)
#define L2CAP_FEAT_STREAM_ENABLE_MASK L2CAP_FEAT_STREAM_MASK
#else
#define L2CAP_FEAT_STREAM_ENABLE_MASK 0
#endif /* CONFIG_BT_L2CAP_STREAM */

#if defined(CONFIG_BT_L2CAP_FCS)
#define L2CAP_FEAT_FCS_ENABLE_MASK L2CAP_FEAT_FCS_MASK
#else
#define L2CAP_FEAT_FCS_ENABLE_MASK 0
#endif /* CONFIG_BT_L2CAP_FCS */

#if defined(CONFIG_BT_L2CAP_EXT_WIN_SIZE)
#define L2CAP_FEAT_EXT_WIN_SIZE_ENABLE_MASK L2CAP_FEAT_EXT_WIN_SIZE_MASK
#else
#define L2CAP_FEAT_EXT_WIN_SIZE_ENABLE_MASK 0
#endif /* CONFIG_BT_L2CAP_EXT_WIN_SIZE */

/*
 * L2CAP extended feature mask:
 * BR/EDR fixed channel support enabled
 */
#define L2CAP_EXTENDED_FEAT_MASK                                                               \
	(L2CAP_FEAT_FIXED_CHAN_MASK | L2CAP_FEAT_RET_ENABLE_MASK |                             \
	 L2CAP_FEAT_FC_ENABLE_MASK | L2CAP_FEAT_ENH_RET_ENABLE_MASK |                          \
	 L2CAP_FEAT_STREAM_ENABLE_MASK | L2CAP_FEAT_FCS_ENABLE_MASK |                          \
	 L2CAP_FEAT_EXT_WIN_SIZE_ENABLE_MASK | L2CAP_FEAT_CONNLESS_ENABLE_MASK |               \
	 L2CAP_FEAT_QOS_ENABLE_MASK)

enum {
	/* Connection oriented channels flags */
	L2CAP_FLAG_CONN_LCONF_DONE,       /* local config accepted by remote */
	L2CAP_FLAG_CONN_RCONF_DONE,       /* remote config accepted by local */
	L2CAP_FLAG_CONN_ACCEPTOR,         /* getting incoming connection req */
	L2CAP_FLAG_CONN_PENDING,          /* conn req waits for security or features */
	L2CAP_FLAG_CONN_WAIT_PAIRING,     /* connection setup deferred by an existing pairing */
	L2CAP_FLAG_CONN_CONF_RSP_SENDING, /* waiting for config response sent */
	L2CAP_FLAG_CONN_CONF_RSP_SENT,    /* config response sent, complete it */
	L2CAP_FLAG_CONN_CONF_RSP_FAILED,  /* config response failed, disconnect */
	L2CAP_FLAG_CONN_RSP_SEC_BLOCK,    /* retry conn rsp with sec block err */
	L2CAP_FLAG_CONN_RSP_SUCCESS,      /* retry conn rsp without err */
	L2CAP_FLAG_CONN_CONF_REQ,         /* retry config req */
	L2CAP_FLAG_CONN_CONF_REQ_RETRY,   /* retry config req retry */
	L2CAP_FLAG_CONN_REQ,              /* retry conn req */
	L2CAP_FLAG_DISCONN_REQ,           /* retry disconn req */

	/* Signaling channel flags */
	L2CAP_FLAG_SIG_INFO_FEAT_REQ, /* need to send l2cap info (feature) req */
	L2CAP_FLAG_SIG_INFO_PENDING,  /* retrieving remote l2cap info */
	L2CAP_FLAG_SIG_INFO_DONE,     /* remote l2cap info is done */

	/* fixed channels flags */
	L2CAP_FLAG_FIXED_CONNECTED, /* fixed connected */

	/* Retransmission and flow control flags*/
	L2CAP_FLAG_RET_TIMER,   /* Retransmission timer is working */
	L2CAP_FLAG_RET_LOST,    /* Channel lost to MaxTransmit */

	/* Receiving S-frame/I-frame flags */
	L2CAP_FLAG_RECV_FRAME_P,         /* Poll (P) flag of received frame */

	/* Sending S-frame/I-frame flags */
	L2CAP_FLAG_SEND_FRAME_REJ,         /* Report an REJ in received frame */
	L2CAP_FLAG_SEND_FRAME_REJ_CHANGED, /* Flag the REJ flag changed.
					    * After send received frame with REJ flag,
					    * clear the flag.
					    */
	L2CAP_FLAG_SEND_FRAME_P,           /* Poll (P) flag */
	L2CAP_FLAG_SEND_FRAME_P_CHANGED,   /* Poll (P) flag changed */
	L2CAP_FLAG_SEND_S_FRAME,           /* Need to send S-frame */

	/* Remote State */
	L2CAP_FLAG_REMOTE_BUSY, /* Remote Busy Flag */

	/* Local State */
	L2CAP_FLAG_LOCAL_BUSY,         /* Local Busy Flag */
	L2CAP_FLAG_LOCAL_BUSY_CHANGED, /* Local Busy Flag changed */
	L2CAP_FLAG_REJ_ACTIONED,       /* REJ Actioned */
	L2CAP_FLAG_SREJ_ACTIONED,      /* SREJ Actioned */
	L2CAP_FLAG_RET_I_FRAME,        /* Could Retransmit timeout I-frame */
	L2CAP_FLAG_NEW_I_FRAME,        /* Could Send Pending I-frames */
	L2CAP_FLAG_RET_REQ_I_FRAME,    /* Could Retransmit Requested I-frames */
	L2CAP_FLAG_RET_I_FRAMES,       /* Could Retransmit all unacked I-frames */

	/* Auth failed, disconnect ACL */
	L2CAP_FLAG_DISCONNECT_ACL,	/* Disconnect ACL */

	/* Total number of flags - must be at the end of the enum */
	L2CAP_NUM_FLAGS,
};

static sys_slist_t br_servers;

#if defined(CONFIG_BT_L2CAP_RET_FC)
static void br_tx_buf_destroy(struct net_buf *buf)
{
	net_buf_destroy(buf);

	LOG_DBG("");

	/* Kick the TX processor to send the rest of the frags. */
	bt_tx_irq_raise();
}

/* Pool for outgoing BR/EDR RET/FC transmit PDUs (I-frames/S-frames) */
NET_BUF_POOL_FIXED_DEFINE(br_tx_pool, CONFIG_BT_L2CAP_TX_BUF_COUNT,
			  BT_L2CAP_RT_FC_MAX_SDU_BUF_SIZE(CONFIG_BT_L2CAP_MPS),
			  CONFIG_BT_CONN_TX_USER_DATA_SIZE, br_tx_buf_destroy);
#endif /* CONFIG_BT_L2CAP_RET_FC */

struct bt_l2cap_br_recv_pending {
	void *node;
	/* Current received pending buffers */
	struct net_buf *buf;
	/* State of the received pending buffer */
	struct net_buf_simple_state state;
};

#if defined(CONFIG_BT_HCI_ACL_FLOW_CONTROL)
/*
 * `L2CAP_BR_RECV_PENDING_POOL_COUNT` should be aligned with the number of `acl_in_pool` net
 * buffers.
 */
#define L2CAP_BR_RECV_PENDING_POOL_COUNT (BT_BUF_ACL_RX_COUNT_EXTRA + BT_BUF_HCI_ACL_RX_COUNT)
#else
/*
 * To avoid consuming the event RX buffer, `BT_BUF_ACL_RX_COUNT` is used; however, due to
 * limitations on the number of TX buffers, this can lead to failures during bursts of L2CAP
 * signaling transmissions, for instance, L2CAP connection failures.
 * The TX buffers count can be increased by configuring `CONFIG_BT_L2CAP_SIG_TX_BUF_COUNT`.
 */
#define L2CAP_BR_RECV_PENDING_POOL_COUNT BT_BUF_ACL_RX_COUNT
#endif /* CONFIG_BT_HCI_ACL_FLOW_CONTROL */

K_MEM_SLAB_DEFINE_STATIC(br_recv_pending_pool, sizeof(struct bt_l2cap_br_recv_pending),
			 L2CAP_BR_RECV_PENDING_POOL_COUNT, sizeof(void *));

/* BR/EDR L2CAP signalling channel specific context */
struct bt_l2cap_br {
	/* The channel this context is associated with */
	struct bt_l2cap_br_chan	chan;
	/* Allocated net buffer for response/request */
	struct net_buf *allocated_buf;
	/* Received pending buffers */
	struct k_queue recv_pending_queue;
	/* Current received pending buffer */
	struct bt_l2cap_br_recv_pending recv_pending;
	/* Ident of the received pending buffer */
	uint8_t ident;
	/*
	 * 2.1 CHANNEL IDENTIFIERS in
	 * BLUETOOTH CORE SPECIFICATION Version 5.4 | Vol 3, Part A.
	 * The range of fixed L2CAP CID is 0x0001 ~ 0x0007 both for LE and BR.
	 * So use one octet buffer to keep the `Fixed channels supported`
	 * of peer device.
	 */
	uint8_t info_fixed_chan;
	uint32_t info_feat_mask;
	/* Identifier of the outstanding Echo Request, 0 if there is none. Kept
	 * apart from the signaling channel identifier, which tracks the
	 * Information Request, so that both can be outstanding at once.
	 */
	uint8_t echo_ident;
	struct k_work_delayable echo_rtx_work;

};

static struct bt_l2cap_br bt_l2cap_br_pool[CONFIG_BT_MAX_CONN];

BUILD_ASSERT(ATOMIC_BITMAP_SIZE(L2CAP_NUM_FLAGS) <= ARRAY_SIZE(bt_l2cap_br_pool[0].chan.flags),
	"L2CAP flags out of range");

static void br_sig_destroy(struct net_buf *buf)
{
	net_buf_destroy(buf);

	ARRAY_FOR_EACH(bt_l2cap_br_pool, i) {
		if (bt_l2cap_br_pool[i].chan.chan.conn != NULL) {
			bt_work_reschedule(&bt_l2cap_br_pool[i].chan.retry_work, K_NO_WAIT);
		}
	}
}

/* Pool for outgoing BR/EDR signaling packets, min MTU is 48 */
NET_BUF_POOL_FIXED_DEFINE(br_sig_pool, CONFIG_BT_L2CAP_SIG_TX_BUF_COUNT,
			  BT_L2CAP_BUF_SIZE(L2CAP_BR_MIN_MTU), CONFIG_BT_CONN_TX_USER_DATA_SIZE,
			  br_sig_destroy);

static sys_slist_t bt_l2cap_br_echo_cbs = SYS_SLIST_STATIC_INIT(&bt_l2cap_br_echo_cbs);

struct bt_l2cap_chan *bt_l2cap_br_lookup_rx_cid(struct bt_conn *conn,
						uint16_t cid)
{
	struct bt_l2cap_chan *chan;

	SYS_SLIST_FOR_EACH_CONTAINER(&conn->channels, chan, node) {
		if (BR_CHAN(chan)->rx.cid == cid) {
			return chan;
		}
	}

	return NULL;
}

struct bt_l2cap_chan *bt_l2cap_br_lookup_tx_cid(struct bt_conn *conn,
						uint16_t cid)
{
	struct bt_l2cap_chan *chan;

	SYS_SLIST_FOR_EACH_CONTAINER(&conn->channels, chan, node) {
		if (BR_CHAN(chan)->tx.cid == cid) {
			return chan;
		}
	}

	return NULL;
}

uint8_t bt_l2cap_br_get_remote_fixed_chan(struct bt_conn *conn)
{
	struct bt_l2cap_chan *chan_sig;
	struct bt_l2cap_br *br_chan_sig;

	chan_sig = bt_l2cap_br_lookup_rx_cid(conn, BT_L2CAP_CID_BR_SIG);
	if (!chan_sig) {
		return (uint8_t)0U;
	}

	br_chan_sig = CONTAINER_OF(chan_sig, struct bt_l2cap_br, chan.chan);

	return br_chan_sig->info_fixed_chan;
}

static uint16_t br_cid_next[CONFIG_BT_MAX_CONN];

static inline void bt_l2cap_br_cid_init(struct bt_conn *conn)
{
	size_t index;

	index = (size_t)bt_conn_index(conn);
	__ASSERT(index < ARRAY_SIZE(br_cid_next), "Index is out of bounds");

	br_cid_next[index] = L2CAP_BR_CID_DYN_START;
}

static inline uint16_t bt_l2cap_br_cid_increase(uint16_t cid)
{
	uint32_t next = cid;

	next = next + 1;

	if (next > L2CAP_BR_CID_DYN_END) {
		next = L2CAP_BR_CID_DYN_START;
	}
	return (uint16_t)next;
}

static struct bt_l2cap_br_chan *l2cap_br_chan_alloc_cid(struct bt_conn *conn,
							struct bt_l2cap_chan *chan)
{
	struct bt_l2cap_br_chan *br_chan = BR_CHAN(chan);
	uint16_t start;
	uint16_t sentinel;
	size_t index;

	/*
	 * No action needed if there's already a CID allocated, e.g. in
	 * the case of a fixed channel.
	 */
	if (br_chan->rx.cid > 0) {
		return br_chan;
	}

	index = (size_t)bt_conn_index(conn);
	__ASSERT(index < ARRAY_SIZE(br_cid_next), "Index is out of bounds");

	start = br_cid_next[index];
	sentinel = br_cid_next[index];

	/* L2CAP_BR_CID_DYN_END is 0xffff so we don't check against it since
	 * cid is uint16_t, just check against the start of the range.
	 */
	if (start < L2CAP_BR_CID_DYN_START) {
		start = L2CAP_BR_CID_DYN_START;
		sentinel = L2CAP_BR_CID_DYN_START;
	}

	do {
		if (bt_l2cap_br_lookup_rx_cid(conn, start) == NULL) {
			br_chan->rx.cid = start;
			br_cid_next[index] = bt_l2cap_br_cid_increase(start);
			return br_chan;
		}

		start = bt_l2cap_br_cid_increase(start);
	} while (start != sentinel);

	return NULL;
}

static void l2cap_br_chan_cleanup(struct bt_l2cap_chan *chan)
{
	bt_l2cap_chan_remove(chan->conn, chan);
	bt_l2cap_br_chan_del(chan);
}

static void l2cap_br_chan_cancel_work(struct bt_l2cap_br_chan *br_chan)
{
	struct k_work_sync sync = {0};

	/* Cancel ongoing work. Since the channel can be re-used after this
	 * we need to sync to make sure that the kernel does not have it
	 * in its queue anymore.
	 *
	 * On the work's own queue, non-synchronous cancellation suffices
	 * once deletion from a running channel work has been deferred.
	 */
	struct k_work_q *work_queue = br_chan->rtx_work.work.queue;

	if (work_queue == NULL || k_current_get() != work_queue->thread_id) {
		k_work_cancel_delayable_sync(&br_chan->rtx_work, &br_chan->rtx_sync);
	} else {
		k_work_cancel_delayable(&br_chan->rtx_work);
	}

	work_queue = br_chan->retry_work.work.queue;
	if (work_queue == NULL || k_current_get() != work_queue->thread_id) {
		k_work_cancel_delayable_sync(&br_chan->retry_work, &sync);
	} else {
		k_work_cancel_delayable(&br_chan->retry_work);
	}

#if defined(CONFIG_BT_L2CAP_RET_FC)
	work_queue = br_chan->ret_work.work.queue;
	if (work_queue == NULL || k_current_get() != work_queue->thread_id) {
		k_work_cancel_delayable_sync(&br_chan->ret_work, &sync);
	} else {
		k_work_cancel_delayable(&br_chan->ret_work);
	}

	work_queue = br_chan->monitor_work.work.queue;
	if (work_queue == NULL || k_current_get() != work_queue->thread_id) {
		k_work_cancel_delayable_sync(&br_chan->monitor_work, &sync);
	} else {
		k_work_cancel_delayable(&br_chan->monitor_work);
	}
#endif /* CONFIG_BT_L2CAP_RET_FC */
}

static void l2cap_br_chan_destroy(struct bt_l2cap_chan *chan)
{
	struct bt_l2cap_br_chan *br_chan = BR_CHAN(chan);

	LOG_DBG("chan %p cid 0x%04x", br_chan, br_chan->rx.cid);

	l2cap_br_chan_cancel_work(br_chan);
	ARRAY_FOR_EACH(BR_CHAN(chan)->flags, i) {
		atomic_clear(&BR_CHAN(chan)->flags[i]);
	}
}

#define L2CAP_BR_RETRY_INTERVAL_MAX 100
#define L2CAP_BR_RETRY_INTERVAL (K_MSEC(1 + (sys_rand32_get() % L2CAP_BR_RETRY_INTERVAL_MAX)))

static struct net_buf *l2cap_br_create_pdu(struct net_buf_pool *pool, k_timeout_t timeout)
{
	struct net_buf *buf;

	buf = bt_l2cap_create_pdu_timeout(pool, 0, timeout);
	if ((buf == NULL) && (pool != NULL)) {
		LOG_WRN("Fail to allocate buffer from pool %p", pool);

		/* If the pool is empty, try to allocate from the default pool without waiting. */
		buf = bt_l2cap_create_pdu_timeout(NULL, 0, K_NO_WAIT);
	}

	if (buf == NULL) {
		LOG_WRN("Fail to allocate buffer");
		return NULL;
	}

	LOG_DBG("allocated buffer %p", buf);
	return buf;
}

static struct net_buf *l2cap_br_get_allocated_buf(struct bt_l2cap_br *l2cap)
{
	return net_buf_take(&l2cap->allocated_buf);
}

static void l2cap_br_drop_allocated_buf(struct bt_l2cap_br *l2cap)
{
	net_buf_drop(&l2cap->allocated_buf);
}

static void l2cap_br_drop_recv_pending_bufs(struct bt_l2cap_br *l2cap)
{
	struct bt_l2cap_br_recv_pending *recv_pending;

	net_buf_drop(&l2cap->recv_pending.buf);

	recv_pending = k_queue_get(&l2cap->recv_pending_queue, K_NO_WAIT);
	while (recv_pending != NULL) {
		net_buf_drop(&recv_pending->buf);
		k_mem_slab_free(&br_recv_pending_pool, (void *)recv_pending);
		recv_pending = k_queue_get(&l2cap->recv_pending_queue, K_NO_WAIT);
	}
}

static void l2cap_br_recv_pending_done(struct bt_l2cap_br *l2cap)
{
	struct bt_l2cap_br_recv_pending *recv_pending;

	net_buf_drop(&l2cap->recv_pending.buf);

	recv_pending = k_queue_get(&l2cap->recv_pending_queue, K_NO_WAIT);
	if (recv_pending != NULL) {
		l2cap->recv_pending.buf = net_buf_take(&recv_pending->buf);
		l2cap->recv_pending.state = recv_pending->state;
		k_mem_slab_free(&br_recv_pending_pool, (void *)recv_pending);
		bt_work_reschedule(&l2cap->chan.retry_work, K_NO_WAIT);
	}
}

static bool l2cap_br_allocate_buf(struct bt_l2cap_br *l2cap)
{
	if (l2cap->allocated_buf != NULL) {
		return true;
	}

	l2cap->allocated_buf = l2cap_br_create_pdu(&br_sig_pool, K_NO_WAIT);
	if (l2cap->allocated_buf != NULL) {
		return true;
	}

	return false;
}

static struct bt_l2cap_br *l2cap_br_find_signal_channel(struct bt_conn *conn)
{
	struct bt_l2cap_chan *signaling_channel;

	if (conn == NULL) {
		return NULL;
	}

	signaling_channel = bt_l2cap_br_lookup_tx_cid(conn, BT_L2CAP_CID_BR_SIG);
	if (signaling_channel == NULL) {
		LOG_WRN("Invalid signaling channel");
		return NULL;
	}

	return CONTAINER_OF(signaling_channel, struct bt_l2cap_br, chan.chan);
}

static bool l2cap_br_pend_conn_req_reply_sec_block(struct bt_l2cap_br *l2cap,
						   struct bt_l2cap_chan *chan, bool retry);

static void l2cap_br_rtx_timeout(struct k_work *work)
{
	struct bt_l2cap_br_chan *chan = BR_CHAN_RTX(work);

	if (chan->chan.conn == NULL || chan->chan.conn->state != BT_CONN_CONNECTED) {
		/* The ACL connection is already gone; there is nothing left
		 * for the timeout to act on.
		 */
		return;
	}

	LOG_WRN("chan %p timeout", chan);

	if (chan->rx.cid == BT_L2CAP_CID_BR_SIG) {
		LOG_DBG("Skip BR/EDR signalling channel ");
		atomic_clear_bit(chan->flags, L2CAP_FLAG_SIG_INFO_PENDING);
		chan->ident = 0;
		return;
	}

	LOG_DBG("chan %p %s scid 0x%04x", chan, bt_l2cap_chan_state_str(chan->state), chan->rx.cid);

	switch (chan->state) {
	case BT_L2CAP_CONNECTED:
		if (!atomic_test_bit(chan->flags, L2CAP_FLAG_DISCONN_REQ)) {
			break;
		}
		__fallthrough;
	case BT_L2CAP_CONFIG:
		if (!atomic_test_bit(chan->flags, L2CAP_FLAG_DISCONN_REQ)) {
			(void)bt_l2cap_br_chan_disconnect(&chan->chan);
			break;
		}
		/* Due to the flags L2CAP_FLAG_DISCONN_REQ has been set, clear channel directly. */
		__fallthrough;
	case BT_L2CAP_DISCONNECTING:
		l2cap_br_chan_cleanup(&chan->chan);
		break;
	case BT_L2CAP_CONNECTING:
		if (atomic_test_and_clear_bit(chan->flags, L2CAP_FLAG_CONN_WAIT_PAIRING) &&
		    atomic_test_bit(chan->flags, L2CAP_FLAG_CONN_ACCEPTOR)) {
			struct bt_l2cap_br *l2cap = l2cap_br_find_signal_channel(chan->chan.conn);

			if (l2cap != NULL &&
			    l2cap_br_pend_conn_req_reply_sec_block(l2cap, &chan->chan, false)) {
				break;
			}
		}
		l2cap_br_chan_cleanup(&chan->chan);
		break;
	default:
		break;
	}
}

static void l2cap_br_echo_clear(struct bt_l2cap_br *l2cap)
{
	l2cap->echo_ident = 0U;
	(void)k_work_cancel_delayable(&l2cap->echo_rtx_work);
}

static void l2cap_br_echo_timeout(struct k_work *work)
{
	struct bt_l2cap_br *l2cap = L2CAP_BR_ECHO_RTX(work);

	LOG_WRN("ECHO RSP timeout, ident %u", l2cap->echo_ident);

	l2cap->echo_ident = 0U;
}

static uint8_t l2cap_br_get_ident(void)
{
	static uint8_t ident;

	ident++;
	/* handle integer overflow (0 is not valid) */
	if (!ident) {
		ident++;
	}

	return ident;
}

/* L2CAP channel wants to send a PDU */
static bool chan_has_data(struct bt_l2cap_br_chan *br_chan)
{
	return !sys_slist_is_empty(&br_chan->_pdu_tx_queue);
}

static void raise_data_ready(struct bt_l2cap_br_chan *br_chan)
{
	/* The l2cap_data_ready list is only ever modified under the host
	 * lock: here (append, any thread context), in cancel_data_ready()
	 * (remove, any thread context) and in lower_data_ready() (remove,
	 * TX processor context, which holds the lock across the whole pass).
	 */
	bt_dev_lock();

	if (!atomic_set(&br_chan->_pdu_ready_lock, 1)) {
		sys_slist_append(&br_chan->chan.conn->l2cap_data_ready,
				 &br_chan->_pdu_ready);
		LOG_DBG("data ready raised");
	} else {
		LOG_DBG("data ready already");
	}

	bt_dev_unlock();

	bt_conn_data_ready(br_chan->chan.conn);
}

static void lower_data_ready(struct bt_l2cap_br_chan *br_chan)
{
	struct bt_conn *conn = br_chan->chan.conn;
	__maybe_unused sys_snode_t *s;

	/* Only called from the TX processor, which holds the host lock
	 * across the whole processing pass.
	 */
	BT_DEV_LOCK_ASSERT();

	s = sys_slist_get(&conn->l2cap_data_ready);

	__ASSERT_NO_MSG(s == &br_chan->_pdu_ready);

	__maybe_unused atomic_t old = atomic_set(&br_chan->_pdu_ready_lock, 0);

	__ASSERT_NO_MSG(old);
}

static void cancel_data_ready(struct bt_l2cap_br_chan *br_chan)
{
	struct bt_conn *conn = br_chan->chan.conn;

	/* Take the host lock as this function can be called from any
	 * thread context and the data ready list must not be modified
	 * while we are removing the channel from it (see raise_data_ready()).
	 */
	bt_dev_lock();

	sys_slist_find_and_remove(&conn->l2cap_data_ready,
				  &br_chan->_pdu_ready);

	atomic_set(&br_chan->_pdu_ready_lock, 0);

	bt_dev_unlock();
}

#if defined(CONFIG_BT_L2CAP_RET_FC)
struct l2cap_br_closure {
	struct closure closure;
	uint16_t sdu_len;
	bool sent;
} __packed;

BUILD_ASSERT(sizeof(struct l2cap_br_closure) <= CONFIG_BT_CONN_TX_USER_DATA_SIZE);

static inline void l2cap_br_make_closure(void *storage, void *cb, void *data, uint16_t sdu_len)
{
	((struct l2cap_br_closure *)storage)->closure.cb = cb;
	((struct l2cap_br_closure *)storage)->closure.data = data;
	((struct l2cap_br_closure *)storage)->sdu_len = sdu_len;
	((struct l2cap_br_closure *)storage)->sent = false;
}

static inline void *l2cap_br_closure_cb(void *storage)
{
	return ((struct l2cap_br_closure *)storage)->closure.cb;
}

static inline void *l2cap_br_closure_data(void *storage)
{
	return ((struct l2cap_br_closure *)storage)->closure.data;
}

static inline uint16_t l2cap_br_closure_sdu_len(void *storage)
{
	return ((struct l2cap_br_closure *)storage)->sdu_len;
}

static inline bool l2cap_br_closure_sent(void *storage)
{
	return ((struct l2cap_br_closure *)storage)->sent;
}

static inline void l2cap_br_update_closure_sent(void *storage, bool sent)
{
	((struct l2cap_br_closure *)storage)->sent = sent;
}

static inline bool l2cap_br_sdu_is_pending(struct net_buf *sdu)
{
	return !l2cap_br_closure_sent(sdu->user_data);
}

static inline void l2cap_br_sdu_pull(struct net_buf *sdu, uint16_t len)
{
	net_buf_pull(sdu, len);
	if (sdu->len == 0) {
		l2cap_br_update_closure_sent(sdu->user_data, true);
	}
}

static inline void l2cap_br_sdu_restore(struct net_buf *sdu,
					struct net_buf_simple_state *state)
{
	net_buf_simple_restore(&sdu->b, state);
	l2cap_br_update_closure_sent(sdu->user_data, false);
}

enum l2cap_br_timer_type {
	BT_L2CAP_BR_TIMER_RET,
	BT_L2CAP_BR_TIMER_MONITOR,
};

static void l2cap_br_start_timer(struct bt_l2cap_br_chan *br_chan, enum l2cap_br_timer_type type,
				 bool restart)
{
	if (type == BT_L2CAP_BR_TIMER_RET) {
		if (!atomic_test_and_set_bit(br_chan->flags, L2CAP_FLAG_RET_TIMER)) {
			k_work_cancel_delayable(&br_chan->monitor_work);
			bt_work_schedule(&br_chan->ret_work, K_MSEC(br_chan->tx.ret_timeout));
			LOG_DBG("Start ret timer");
		} else {
			if (!restart) {
				return;
			}

			bt_work_reschedule(&br_chan->ret_work, K_MSEC(br_chan->tx.ret_timeout));
			LOG_DBG("Restart ret timer");
		}
	} else {
		if (atomic_test_and_clear_bit(br_chan->flags, L2CAP_FLAG_RET_TIMER)) {
			k_work_cancel_delayable(&br_chan->ret_work);
			bt_work_schedule(&br_chan->monitor_work,
					 K_MSEC(br_chan->tx.monitor_timeout));
			LOG_DBG("Start monitor timer");
		} else {
			if (!restart) {
				return;
			}

			bt_work_reschedule(&br_chan->monitor_work,
					   K_MSEC(br_chan->tx.monitor_timeout));
			LOG_DBG("Restart monitor timer");
		}
	}
}

static uint16_t bt_l2cap_br_get_outstanding_count(struct bt_l2cap_br_chan *br_chan)
{
	struct bt_l2cap_br_window *tx_win, *next;
	uint16_t count = 0;

	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&br_chan->_pdu_outstanding, tx_win, next, node) {
		count++;
	}

	return count;
}

static struct bt_l2cap_br_window *l2cap_br_find_window(struct bt_l2cap_br_chan *br_chan)
{
	struct bt_l2cap_br_window *win;
	uint16_t count;

	count = bt_l2cap_br_get_outstanding_count(br_chan);
	if (count >= br_chan->tx.max_window) {
		return NULL;
	}

	win = k_fifo_get(&br_chan->_free_tx_win, K_NO_WAIT);
	if (win) {
		memset(win, 0, sizeof(*win));
	}

	return win;
}

static void l2cap_br_free_window(struct bt_l2cap_br_chan *br_chan,
				 struct bt_l2cap_br_window *tx_win)
{
	if (tx_win) {
		memset(tx_win, 0, sizeof(*tx_win));
		k_fifo_put(&br_chan->_free_tx_win, tx_win);
	}
}

static uint16_t bt_l2cap_br_update_seq(struct bt_l2cap_br_chan *br_chan, uint16_t seq)
{
	if ((br_chan->tx.mode == BT_L2CAP_BR_LINK_MODE_ERET) ||
	    (br_chan->tx.mode == BT_L2CAP_BR_LINK_MODE_STREAM)) {
		if (br_chan->tx.extended_control) {
			seq = seq % BT_L2CAP_EXT_CONTROL_SEQ_MAX;
		} else {
			seq = seq % BT_L2CAP_CONTROL_SEQ_MAX;
		}
	} else if ((br_chan->tx.mode == BT_L2CAP_BR_LINK_MODE_RET) ||
		   (br_chan->tx.mode == BT_L2CAP_BR_LINK_MODE_FC)) {
		seq = seq % BT_L2CAP_CONTROL_SEQ_MAX;
	}

	return seq;
}

static struct bt_l2cap_br_window *l2cap_br_find_srej(struct bt_l2cap_br_chan *br_chan)
{
	struct bt_l2cap_br_window *tx_win, *next;

	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&br_chan->_pdu_outstanding, tx_win, next, node) {
		if (tx_win->srej) {
			return tx_win;
		}
	}

	return NULL;
}

static bool bt_l2cap_br_check_req_seq_valid(struct bt_l2cap_br_chan *br_chan, uint16_t req_seq)
{
	uint16_t outstanding_frames;
	uint16_t ack_frames;
	uint16_t outstanding_count;

	outstanding_frames = (uint16_t)(br_chan->next_tx_seq - br_chan->expected_ack_seq);
	ack_frames = (uint16_t)(req_seq - br_chan->expected_ack_seq);

	if ((br_chan->tx.mode == BT_L2CAP_BR_LINK_MODE_ERET) ||
	    (br_chan->tx.mode == BT_L2CAP_BR_LINK_MODE_STREAM)) {
		if (br_chan->tx.extended_control) {
			outstanding_frames = outstanding_frames % BT_L2CAP_EXT_CONTROL_SEQ_MAX;
			ack_frames = ack_frames % BT_L2CAP_EXT_CONTROL_SEQ_MAX;
		} else {
			outstanding_frames = outstanding_frames % BT_L2CAP_CONTROL_SEQ_MAX;
			ack_frames = ack_frames % BT_L2CAP_CONTROL_SEQ_MAX;
		}
	} else if ((br_chan->tx.mode == BT_L2CAP_BR_LINK_MODE_RET) ||
		   (br_chan->tx.mode == BT_L2CAP_BR_LINK_MODE_FC)) {
		outstanding_frames = outstanding_frames % BT_L2CAP_CONTROL_SEQ_MAX;
		ack_frames = ack_frames % BT_L2CAP_CONTROL_SEQ_MAX;
	}

	outstanding_count = bt_l2cap_br_get_outstanding_count(br_chan);
	__ASSERT(outstanding_count == outstanding_frames,
		 "Mismatch between window and seq %zu - %zu", outstanding_count,
		 outstanding_frames);

	if (ack_frames <= outstanding_frames) {
		return true;
	}

	return false;
}

static void l2cap_br_sdu_is_done(struct bt_l2cap_br_chan *br_chan, struct net_buf *sdu, int err)
{
	bt_conn_tx_cb_t cb;

	__ASSERT(sdu, "Invalid sdu buffer on chan %p", br_chan);

	/* The SDU is done */
	LOG_DBG("SDU is done, removing %p", sdu);

	if (!sys_slist_find_and_remove(&br_chan->_pdu_tx_queue, &sdu->node)) {
		LOG_WRN("SDU %p is not found", sdu);
	}

	cb = l2cap_br_closure_cb(sdu->user_data);
	if (cb) {
		cb(br_chan->chan.conn, l2cap_br_closure_data(sdu->user_data), err);
	}

	/* Remove the pdu */
	net_buf_unref(sdu);

	LOG_DBG("chan %p done", br_chan);

	/* Append channel to list if it still has data */
	if (chan_has_data(br_chan)) {
		LOG_DBG("chan %p ready", br_chan);
		raise_data_ready(br_chan);
	}
}

static int bt_l2cap_br_update_req_seq_direct(struct bt_l2cap_br_chan *br_chan, uint16_t req_seq,
					     bool rej)
{
	struct bt_l2cap_br_window *tx_win;
	struct net_buf *sdu;

	tx_win = (void *)sys_slist_peek_head(&br_chan->_pdu_outstanding);
	while (tx_win && (tx_win->tx_seq != req_seq)) {
		sdu = tx_win->sdu;
		if ((tx_win->sar == BT_L2CAP_CONTROL_SAR_UNSEG) ||
		    (tx_win->sar == BT_L2CAP_CONTROL_SAR_END)) {
			l2cap_br_sdu_is_done(br_chan, sdu, 0);
		}
		tx_win = (void *)sys_slist_get(&br_chan->_pdu_outstanding);
		l2cap_br_free_window(br_chan, tx_win);
		tx_win = (void *)sys_slist_peek_head(&br_chan->_pdu_outstanding);
	}
	br_chan->expected_ack_seq = req_seq;

	if (rej) {
		tx_win = (void *)sys_slist_peek_head(&br_chan->_pdu_outstanding);
		if (tx_win) {
			sdu = tx_win->sdu;
			__ASSERT(sdu, "Invalid sdu buffer on chan %p", br_chan);
			l2cap_br_sdu_restore(sdu, &tx_win->sdu_state);
			br_chan->next_tx_seq = tx_win->tx_seq;
		}

		while (tx_win) {
			tx_win = (void *)sys_slist_get(&br_chan->_pdu_outstanding);
			l2cap_br_free_window(br_chan, tx_win);
			tx_win = (void *)sys_slist_peek_head(&br_chan->_pdu_outstanding);
			if (tx_win) {
				sdu = tx_win->sdu;
				__ASSERT(sdu, "Invalid sdu buffer on chan %p", br_chan);
				if ((tx_win->sar == BT_L2CAP_CONTROL_SAR_UNSEG) ||
				    (tx_win->sar == BT_L2CAP_CONTROL_SAR_START)) {
					l2cap_br_sdu_restore(sdu, &tx_win->sdu_state);
				}
			}
		}
	}

	if (!atomic_test_bit(br_chan->flags, L2CAP_FLAG_REMOTE_BUSY)) {
		if (bt_l2cap_br_get_outstanding_count(br_chan)) {
			/*
			 * If unacknowledged I-frames have been sent but the retransmission
			 * timer has not elapsed, then the ongoing retransmission timer should
			 * not be restarted.
			 */
			l2cap_br_start_timer(br_chan, BT_L2CAP_BR_TIMER_RET, false);
		} else {
			l2cap_br_start_timer(br_chan, BT_L2CAP_BR_TIMER_MONITOR, false);
		}
	}

	if (chan_has_data(br_chan)) {
		LOG_DBG("chan %p ready", br_chan);
		raise_data_ready(br_chan);
	}

	return 0;
}

static int bt_l2cap_br_update_req_seq(struct bt_l2cap_br_chan *br_chan, uint16_t req_seq, bool rej)
{
	int err = 0;

	if (bt_l2cap_br_check_req_seq_valid(br_chan, req_seq)) {
		err = bt_l2cap_br_update_req_seq_direct(br_chan, req_seq, rej);
	} else {
		LOG_ERR("Invalid req seq %d received on %p", req_seq, br_chan);
		/* The L2CAP entity shall close the channel as a consequence
		 * of an ReqSeq Sequence error.
		 */
		bt_l2cap_br_chan_disconnect(&br_chan->chan);
		err = -ESHUTDOWN;
	}

	return err;
}

static void l2cap_br_send_s_frame(struct bt_l2cap_br_chan *br_chan)
{
	if (atomic_test_and_set_bit(br_chan->flags, L2CAP_FLAG_SEND_S_FRAME)) {
		LOG_DBG("S-frame is in pending on %p", br_chan);
	}
	LOG_DBG("chan %p ready", br_chan);
	raise_data_ready(br_chan);
}

static void l2cap_br_ret_timeout(struct k_work *work)
{
	struct bt_l2cap_br_chan *br_chan = BR_CHAN_RET(work);
	uint16_t expected_ack_seq;

	if (!br_chan->chan.conn || br_chan->chan.conn->state != BT_CONN_CONNECTED) {
		/* The ACL connection may have been disconnected while this
		 * work item was pending. Nothing to do in that case.
		 */
		return;
	}

	if (br_chan->state != BT_L2CAP_CONNECTED) {
		/* The channel is not connected */
		return;
	}

	/* Restart the timer */
	if (atomic_test_bit(br_chan->flags, L2CAP_FLAG_RET_TIMER)) {
		bt_work_schedule(&br_chan->ret_work, K_MSEC(br_chan->tx.ret_timeout));
	}

	LOG_DBG("chan %p retransmission timeout", br_chan);

	if (sys_slist_peek_head(&br_chan->_pdu_outstanding) == NULL) {
		return;
	}

	switch (br_chan->tx.mode) {
	case BT_L2CAP_BR_LINK_MODE_RET:
		LOG_WRN("Retrans on chan %p", br_chan);
		atomic_set_bit(br_chan->flags, L2CAP_FLAG_RET_I_FRAME);
		/* Append channel to list if it still has data */
		if (chan_has_data(br_chan)) {
			LOG_DBG("chan %p ready", br_chan);
			raise_data_ready(br_chan);
		}
		break;
	case BT_L2CAP_BR_LINK_MODE_FC:
		expected_ack_seq = bt_l2cap_br_update_seq(br_chan, br_chan->expected_ack_seq + 1);

		LOG_WRN("unacknowledged I-frame with sequence number %d",
			br_chan->expected_ack_seq);
		bt_l2cap_br_update_req_seq(br_chan, expected_ack_seq, false);
		break;
	case BT_L2CAP_BR_LINK_MODE_ERET:
		if (!atomic_test_and_set_bit(br_chan->flags, L2CAP_FLAG_SEND_FRAME_P)) {
			/* State: XMIT
			 * Retrans Timer expires Or Local Busy Clears
			 * Action: send RR(P=1) or RNR(P=1)
			 */
			br_chan->retry_count = 1;

			LOG_WRN("Send RR(P=1) on chan %p", br_chan);

			l2cap_br_start_timer(br_chan, BT_L2CAP_BR_TIMER_MONITOR, true);

			atomic_set_bit(br_chan->flags, L2CAP_FLAG_SEND_FRAME_P_CHANGED);
			l2cap_br_send_s_frame(br_chan);
		}
		break;
	default:
		/* Nothing to do */
		break;
	}
}

static void l2cap_br_monitor_timeout(struct k_work *work)
{
	struct bt_l2cap_br_chan *br_chan = BR_CHAN_MONITOR(work);

	if (!br_chan->chan.conn || br_chan->chan.conn->state != BT_CONN_CONNECTED) {
		/* The ACL connection may have been disconnected while this
		 * work item was pending. Nothing to do in that case.
		 */
		return;
	}

	if (br_chan->state != BT_L2CAP_CONNECTED) {
		/* The channel is not connected */
		return;
	}

	/* Restart the timer */
	if (!atomic_test_bit(br_chan->flags, L2CAP_FLAG_RET_TIMER)) {
		bt_work_schedule(&br_chan->monitor_work, K_MSEC(br_chan->tx.monitor_timeout));
	}

	LOG_DBG("chan %p monitor timeout", br_chan);

	if (br_chan->tx.mode == BT_L2CAP_BR_LINK_MODE_ERET) {
		if (!atomic_test_bit(br_chan->flags, L2CAP_FLAG_SEND_FRAME_P_CHANGED) &&
		    atomic_test_bit(br_chan->flags, L2CAP_FLAG_SEND_FRAME_P)) {
			/* State: WAIT_F
			 * Monitor Timer expires
			 * Action: send RR(P=1) or RNR(P=1)
			 */
			br_chan->retry_count++;
			if (br_chan->tx.max_transmit &&
			    (br_chan->retry_count > br_chan->tx.max_transmit)) {
				bt_l2cap_chan_disconnect(&br_chan->chan);
				return;
			}

			LOG_WRN("Resend RR(P=1) on chan %p", br_chan);

			atomic_set_bit(br_chan->flags, L2CAP_FLAG_SEND_FRAME_P_CHANGED);
			l2cap_br_start_timer(br_chan, BT_L2CAP_BR_TIMER_MONITOR, true);

			l2cap_br_send_s_frame(br_chan);
		}
	} else if ((br_chan->tx.mode == BT_L2CAP_BR_LINK_MODE_FC) ||
		   (br_chan->tx.mode == BT_L2CAP_BR_LINK_MODE_RET)) {
		/* Send S-Frame if there is not any pending I-frame */
		l2cap_br_send_s_frame(br_chan);
	}
}
#endif /* CONFIG_BT_L2CAP_RET_FC */

static void l2cap_br_retry_handler(struct k_work *work);

static bool l2cap_br_chan_add(struct bt_conn *conn, struct bt_l2cap_chan *chan,
			      bt_l2cap_chan_destroy_t destroy)
{
	struct bt_l2cap_br_chan *ch = BR_CHAN(chan);

	/* CID allocation failure still runs teardown without attaching conn. */
	ARRAY_FOR_EACH_PTR(ch->flags, flag) {
		atomic_clear(flag);
	}
	chan->conn = NULL;
	chan->destroy = destroy;
	sys_slist_init(&ch->_pdu_tx_queue);

	/* All dynamic channels have the destroy handler which makes sure that
	 * the RTX work structure is properly released with a cancel sync.
	 * The fixed signal channel is only removed when disconnected and the
	 * disconnected handler is always called from the Bluetooth workqueue,
	 * which the RTX work also runs on, so canceling from there should
	 * always succeed.
	 */
	k_work_init_delayable(&ch->rtx_work, l2cap_br_rtx_timeout);
	k_work_init_delayable(&ch->retry_work, l2cap_br_retry_handler);
#if defined(CONFIG_BT_L2CAP_RET_FC)
	k_work_init_delayable(&ch->ret_work, l2cap_br_ret_timeout);
	k_work_init_delayable(&ch->monitor_work, l2cap_br_monitor_timeout);
#endif /* CONFIG_BT_L2CAP_RET_FC */
	if (l2cap_br_chan_alloc_cid(conn, chan) == NULL) {
		LOG_WRN("Unable to allocate L2CAP CID");
		return false;
	}

	bt_l2cap_chan_add(conn, chan, destroy);

	return true;
}

static int bt_l2cap_br_basic_mode_send_buf_init(struct bt_l2cap_br_chan *chan, struct net_buf *buf,
						bt_conn_tx_cb_t cb, void *user_data)
{
	struct bt_l2cap_hdr *hdr;

	/* Checked before the header is added, since the caller keeps the buffer on error */
	if (buf->user_data_size < sizeof(struct closure)) {
		LOG_WRN("not enough room in user_data %d < %d pool %u",
			buf->user_data_size,
			CONFIG_BT_CONN_TX_USER_DATA_SIZE,
			buf->pool_id);
		return -EINVAL;
	}

	hdr = net_buf_push(buf, sizeof(*hdr));
	hdr->len = sys_cpu_to_le16(buf->len - sizeof(*hdr));
	hdr->cid = sys_cpu_to_le16(chan->tx.cid);

	LOG_DBG("push PDU: cb %p userdata %p", cb, user_data);

	make_closure(buf->user_data, cb, user_data);

	return 0;
}

#if defined(CONFIG_BT_L2CAP_RET_FC)
static int bt_l2cap_br_non_basic_mode_send_buf_init(struct net_buf *buf, bt_conn_tx_cb_t cb,
						    void *user_data)
{
	if (buf->user_data_size < sizeof(struct l2cap_br_closure)) {
		LOG_WRN("not enough room in user_data %d < %d pool %u",
			buf->user_data_size,
			CONFIG_BT_CONN_TX_USER_DATA_SIZE,
			buf->pool_id);
		return -EINVAL;
	}

	LOG_DBG("push PDU: cb %p userdata %p sdu_len %u", cb, user_data, buf->len);

	l2cap_br_make_closure(buf->user_data, cb, user_data, buf->len);
	return 0;
}
#endif /* CONFIG_BT_L2CAP_RET_FC */

static int bt_l2cap_br_send_buf_init(struct bt_l2cap_br_chan *chan, struct net_buf *buf,
				     bt_conn_tx_cb_t cb, void *user_data)
{
#if defined(CONFIG_BT_L2CAP_RET_FC)
	if (chan->tx.mode != BT_L2CAP_BR_LINK_MODE_BASIC) {
		return bt_l2cap_br_non_basic_mode_send_buf_init(buf, cb, user_data);
	}
#endif /* CONFIG_BT_L2CAP_RET_FC */
	return bt_l2cap_br_basic_mode_send_buf_init(chan, buf, cb, user_data);
}

int bt_l2cap_br_send_cb(struct bt_conn *conn, uint16_t cid, struct net_buf *buf,
			bt_conn_tx_cb_t cb, void *user_data)
{
	struct bt_l2cap_chan *ch = bt_l2cap_br_lookup_tx_cid(conn, cid);
	struct bt_l2cap_br_chan *br_chan;
	int err;

	if (ch == NULL) {
		LOG_WRN("CID %d is not found on conn %p", cid, conn);
		return -ESHUTDOWN;
	}

	if (ch->conn == NULL) {
		LOG_WRN("ACL conn of chan %p is invalid", ch);
		return -ENOTCONN;
	}

	br_chan = CONTAINER_OF(ch, struct bt_l2cap_br_chan, chan);

	LOG_DBG("chan %p buf %p len %u", br_chan, buf, buf->len);

	if (net_buf_headroom(buf) < BT_L2CAP_CHAN_SEND_RESERVE) {
		/* Call `net_buf_reserve(buf, BT_L2CAP_CHAN_SEND_RESERVE)`
		 * when allocating buffers intended for bt_l2cap_chan_send().
		 */
		LOG_ERR("Not enough headroom in buf %p", buf);
		return -EINVAL;
	}

	err = bt_l2cap_br_send_buf_init(br_chan, buf, cb, user_data);
	if (err != 0) {
		return err;
	}

	sys_slist_append(&br_chan->_pdu_tx_queue, &buf->node);
	raise_data_ready(br_chan);

	return 0;
}

/* Send the buffer and release it in case of failure.
 * Any other cleanup in failure to send should be handled by the disconnected
 * handler.
 */
static inline void l2cap_send(struct bt_conn *conn, uint16_t cid,
			      struct net_buf *buf)
{
	if (bt_l2cap_br_send_cb(conn, cid, buf, NULL, NULL)) {
		net_buf_unref(buf);
	}
}

static int l2cap_br_chan_send_req(struct bt_l2cap_br_chan *chan,
				  struct net_buf *buf, k_timeout_t timeout)
{
	int err;

	err = bt_l2cap_br_send_cb(chan->chan.conn, BT_L2CAP_CID_BR_SIG, buf, NULL, NULL);
	if (err != 0) {
		net_buf_unref(buf);
		return err;
	}

	/* BLUETOOTH SPECIFICATION Version 4.2 [Vol 3, Part A] page 126:
	 *
	 * The value of this timer is implementation-dependent but the minimum
	 * initial value is 1 second and the maximum initial value is 60
	 * seconds. One RTX timer shall exist for each outstanding signaling
	 * request, including each Echo Request. The timer disappears on the
	 * final expiration, when the response is received, or the physical
	 * link is lost.
	 */
	bt_work_reschedule(&chan->rtx_work, timeout);
	return 0;
}

#if defined(CONFIG_BT_L2CAP_RET_FC)
static uint16_t get_pdu_len(struct bt_l2cap_br_chan *br_chan, struct net_buf *buf)
{
	uint16_t pdu_len = buf->len;
	uint16_t actual_mps;

	if (br_chan->tx.mode == BT_L2CAP_BR_LINK_MODE_BASIC) {
		return pdu_len;
	}

	/* MPS is Max PDU Size. */
	actual_mps = br_chan->tx.mps;

	if (pdu_len <= actual_mps) {
		return pdu_len;
	}

	return actual_mps;
}

static int bt_l2cap_br_pack_s_frame_header(struct bt_l2cap_br_chan *br_chan, struct net_buf *buf,
					   uint8_t s)
{
	struct bt_l2cap_hdr *hdr;
	uint16_t std_control;
	uint16_t enh_control;
	uint32_t ext_control;
	uint8_t f_bit = 0;
	uint8_t r_bit = 0;
	uint8_t p_bit = 0;
	uint16_t pdu_len;

	pdu_len = BT_L2CAP_RT_FC_SDU_HDR_SIZE(br_chan) + BT_L2CAP_RT_FC_SDU_TAIL_SIZE(br_chan) -
		  BT_L2CAP_RT_FC_SDU_LEN_SIZE;

	hdr = net_buf_push(buf, sizeof(*hdr));

	hdr->len = sys_cpu_to_le16(pdu_len);
	hdr->cid = sys_cpu_to_le16(br_chan->tx.cid);

	if (s == BT_L2CAP_CONTROL_S_RR) {
		if (atomic_test_and_clear_bit(br_chan->flags, L2CAP_FLAG_SEND_FRAME_REJ_CHANGED) &&
		    atomic_test_bit(br_chan->flags, L2CAP_FLAG_SEND_FRAME_REJ)) {
			s = BT_L2CAP_CONTROL_S_REJ;
		}
	}

	if (s == BT_L2CAP_CONTROL_S_RR) {
		if (atomic_test_and_clear_bit(br_chan->flags, L2CAP_FLAG_RECV_FRAME_P)) {
			f_bit = 1;
		} else if (atomic_test_and_clear_bit(br_chan->flags,
						     L2CAP_FLAG_SEND_FRAME_P_CHANGED) &&
			   atomic_test_bit(br_chan->flags, L2CAP_FLAG_SEND_FRAME_P)) {
			p_bit = 1;
		} else if (atomic_test_and_clear_bit(br_chan->flags,
						     L2CAP_FLAG_LOCAL_BUSY_CHANGED) &&
			   atomic_test_bit(br_chan->flags, L2CAP_FLAG_LOCAL_BUSY)) {
			s = BT_L2CAP_CONTROL_S_RNR;
		}

		if (atomic_test_bit(br_chan->flags, L2CAP_FLAG_LOCAL_BUSY)) {
			s = BT_L2CAP_CONTROL_S_RNR;
		}
	}

	if (atomic_test_bit(br_chan->flags, L2CAP_FLAG_LOCAL_BUSY)) {
		if ((br_chan->tx.mode == BT_L2CAP_BR_LINK_MODE_ERET) &&
		    (s != BT_L2CAP_CONTROL_S_RNR)) {
			LOG_WRN("Local is busy and cannot send S-frame on %p", br_chan);
			return -EINVAL;
		}

		if (br_chan->tx.mode == BT_L2CAP_BR_LINK_MODE_RET) {
			r_bit = 1;
			s = BT_L2CAP_CONTROL_S_REJ;
		}
	}

	if (br_chan->tx.mode != BT_L2CAP_BR_LINK_MODE_STREAM) {
		br_chan->req_seq = br_chan->expected_tx_seq;
	} else {
		br_chan->req_seq = 0;
	}

	if ((br_chan->tx.mode == BT_L2CAP_BR_LINK_MODE_ERET) ||
	    (br_chan->tx.mode == BT_L2CAP_BR_LINK_MODE_STREAM)) {
		if (br_chan->tx.extended_control) {
			/* Space occupied for extended control field. */
			ext_control = sys_cpu_to_le32(BT_L2CAP_S_FRAME_EXT_CONTROL_SET(
				f_bit, br_chan->req_seq, s, p_bit));
			net_buf_add_le32(buf, ext_control);
		} else {
			/* Space occupied for enhanced control field. */
			enh_control = sys_cpu_to_le16(BT_L2CAP_S_FRAME_ENH_CONTROL_SET(
				s, p_bit, f_bit, br_chan->req_seq));
			net_buf_add_le16(buf, enh_control);
		}
	} else {
		/* Space occupied for standard control field. */
		std_control = sys_cpu_to_le16(
			BT_L2CAP_S_FRAME_STD_CONTROL_SET(s, r_bit, br_chan->req_seq));
		net_buf_add_le16(buf, std_control);
	}

	return 0;
}

static void bt_l2cap_br_pack_i_frame_header(struct bt_l2cap_br_chan *br_chan, struct net_buf *buf,
					    uint16_t pdu_len, uint8_t sar, uint8_t tx_seq)
{
	struct bt_l2cap_hdr *hdr;
	uint16_t std_control;
	uint16_t enh_control;
	uint32_t ext_control;
	uint8_t f_bit = 0;
	uint8_t r_bit = 0;

	/* HDR space has been reserved */
	hdr = net_buf_push(buf, sizeof(*hdr));

	hdr->len = sys_cpu_to_le16(pdu_len);
	hdr->cid = sys_cpu_to_le16(br_chan->tx.cid);

	if (atomic_test_and_clear_bit(br_chan->flags, L2CAP_FLAG_RECV_FRAME_P)) {
		f_bit = 1;
	}

	if (atomic_test_bit(br_chan->flags, L2CAP_FLAG_LOCAL_BUSY) &&
	    (br_chan->tx.mode == BT_L2CAP_BR_LINK_MODE_RET)) {
		r_bit = 1;
	}

	if (br_chan->tx.mode != BT_L2CAP_BR_LINK_MODE_STREAM) {
		br_chan->req_seq = br_chan->expected_tx_seq;
	} else {
		br_chan->req_seq = 0;
	}

	if ((br_chan->tx.mode == BT_L2CAP_BR_LINK_MODE_ERET) ||
	    (br_chan->tx.mode == BT_L2CAP_BR_LINK_MODE_STREAM)) {
		if (br_chan->tx.extended_control) {
			/* Space occupied for extended control field. */
			ext_control = BT_L2CAP_I_FRAME_EXT_CONTROL_SET(f_bit, tx_seq, sar,
								       br_chan->req_seq);
			net_buf_add_le32(buf, ext_control);
		} else {
			/* Space occupied for enhanced control field. */
			enh_control = BT_L2CAP_I_FRAME_ENH_CONTROL_SET(tx_seq, f_bit,
								       br_chan->req_seq, sar);
			net_buf_add_le16(buf, enh_control);
		}
	} else {
		/* Space occupied for standard control field. */
		std_control =
			BT_L2CAP_I_FRAME_STD_CONTROL_SET(tx_seq, r_bit, br_chan->req_seq, sar);
		net_buf_add_le16(buf, std_control);
	}
}

static struct net_buf *l2cap_br_get_next_sdu(struct bt_l2cap_br_chan *br_chan)
{
	struct net_buf *sdu, *next;

	if (br_chan->_pdu_buf) {
		return br_chan->_pdu_buf;
	}

	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&br_chan->_pdu_tx_queue, sdu, next, node) {
		if (l2cap_br_sdu_is_pending(sdu)) {
			return sdu;
		}
	}

	return NULL;
}

static bool l2cap_br_retransmit_is_required(struct bt_l2cap_br_chan *br_chan)
{
	struct bt_l2cap_br_window *tx_win, *next;

	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&br_chan->_pdu_outstanding, tx_win, next, node) {
		if (tx_win->retransmit) {
			return true;
		}
	}

	return false;
}

static bool l2cap_br_send_i_frame(struct bt_l2cap_br_chan *br_chan, struct net_buf *sdu)
{
	if (atomic_test_bit(br_chan->flags, L2CAP_FLAG_REMOTE_BUSY)) {
		return false;
	}

	if (atomic_test_bit(br_chan->flags, L2CAP_FLAG_RET_REQ_I_FRAME)) {
		if (l2cap_br_find_srej(br_chan)) {
			return true;
		}
	}

	if (atomic_test_bit(br_chan->flags, L2CAP_FLAG_RET_I_FRAME)) {
		if (sys_slist_peek_head(&br_chan->_pdu_outstanding) != NULL) {
			return true;
		}
	}

	if (atomic_test_bit(br_chan->flags, L2CAP_FLAG_RET_I_FRAMES)) {
		return l2cap_br_retransmit_is_required(br_chan);
	}

	if (atomic_test_bit(br_chan->flags, L2CAP_FLAG_SEND_FRAME_P)) {
		return false;
	}

	if (!atomic_test_bit(br_chan->flags, L2CAP_FLAG_NEW_I_FRAME)) {
		return false;
	}

	if (!sdu) {
		return false;
	}

	if (bt_l2cap_br_get_outstanding_count(br_chan) >= br_chan->tx.max_window) {
		return false;
	}

	if (k_fifo_peek_head(&br_chan->_free_tx_win)) {
		return true;
	}

	return false;
}

static struct bt_l2cap_br_window *l2cap_br_get_ret_win(struct bt_l2cap_br_chan *br_chan)
{
	struct bt_l2cap_br_window *tx_win, *next;

	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&br_chan->_pdu_outstanding, tx_win, next, node) {
		if (tx_win->retransmit) {
			return tx_win;
		}
	}

	atomic_clear_bit(br_chan->flags, L2CAP_FLAG_RET_I_FRAMES);
	return NULL;
}

static struct net_buf *l2cap_br_ret_fc_data_pull(struct bt_conn *conn, size_t amount,
						 size_t *length)
{
	const sys_snode_t *pdu_ready = sys_slist_peek_head(&conn->l2cap_data_ready);

	if (!pdu_ready) {
		LOG_DBG("nothing to send on this conn");
		return NULL;
	}

	struct bt_l2cap_br_chan *br_chan =
		CONTAINER_OF(pdu_ready, struct bt_l2cap_br_chan, _pdu_ready);

	/* A lost channel is closed: nothing more is sent on it */
	if (atomic_test_bit(br_chan->flags, L2CAP_FLAG_RET_LOST)) {
		lower_data_ready(br_chan);
		return NULL;
	}

	if (br_chan->_pdu_buf && bt_buf_has_view(br_chan->_pdu_buf)) {
		LOG_ERR("already have view on %p", br_chan->_pdu_buf);
		return NULL;
	}

	/* Leave the PDU buffer in the queue until we have sent all its
	 * fragments.
	 */
	struct net_buf *pdu = l2cap_br_get_next_sdu(br_chan);
	struct net_buf *send_buf = NULL;

	if (br_chan->_pdu_remaining == 0) {
		struct bt_l2cap_br_window *tx_win;
		bool first = true;
		uint8_t s_bit = BT_L2CAP_CONTROL_S_RR;
		bool alloc = false;

		if ((atomic_test_bit(br_chan->flags, L2CAP_FLAG_SEND_FRAME_REJ) &&
		     atomic_test_bit(br_chan->flags, L2CAP_FLAG_SEND_FRAME_REJ_CHANGED)) ||
		    (atomic_test_bit(br_chan->flags, L2CAP_FLAG_SEND_FRAME_P) &&
		     atomic_test_bit(br_chan->flags, L2CAP_FLAG_SEND_FRAME_P_CHANGED)) ||
		    (atomic_test_bit(br_chan->flags, L2CAP_FLAG_LOCAL_BUSY) &&
		     atomic_test_bit(br_chan->flags, L2CAP_FLAG_LOCAL_BUSY_CHANGED))) {
			alloc = true;
		}

		if (atomic_test_bit(br_chan->flags, L2CAP_FLAG_RECV_FRAME_P) &&
		    !l2cap_br_send_i_frame(br_chan, pdu)) {
			alloc = true;
		}

		/* Only send the S-frame if there is no any I-frames to be sent. */
		if (atomic_test_bit(br_chan->flags, L2CAP_FLAG_SEND_S_FRAME) &&
		    !l2cap_br_send_i_frame(br_chan, pdu)) {
			alloc = true;
		}

		if (alloc) {
			int err;

			/* Send S-Frame with R bit set. */
			send_buf = bt_l2cap_create_pdu_timeout(&br_tx_pool, 0, K_NO_WAIT);
			if (send_buf == NULL) {
				/* No buffer can be used for transmission.
				 * Waiting for buffer available.
				 */
				LOG_WRN("no buf for sending S-frame on %p", br_chan);
				return NULL;
			}

			err = bt_l2cap_br_pack_s_frame_header(br_chan, send_buf, s_bit);
			if (err < 0) {
				net_buf_unref(send_buf);
				LOG_WRN("Cannot sending S-frame on %p", br_chan);
				return NULL;
			}

			if (BT_L2CAP_RT_FC_SDU_TAIL_SIZE(br_chan)) {
				uint16_t fcs =
					crc16_reflect(0xa001, 0, send_buf->data, send_buf->len);

				net_buf_add_le16(send_buf, fcs);
			}
			br_chan->_pdu_remaining = send_buf->len;
			br_chan->_pdu_buf = send_buf;

			make_closure(send_buf->user_data, NULL, NULL);

			goto done;
		}

		if (atomic_test_bit(br_chan->flags, L2CAP_FLAG_REMOTE_BUSY)) {
			/* RemoteBusy = TRUE, Pending sending data
			 */
			LOG_DBG("Remote is busy, cannot send I-frame on %p", br_chan);
			lower_data_ready(br_chan);
			return NULL;
		}

		/* Found SREJ frame */
		if (atomic_test_bit(br_chan->flags, L2CAP_FLAG_RET_REQ_I_FRAME)) {
			tx_win = l2cap_br_find_srej(br_chan);
			if (tx_win) {
				first = false;
				goto send_i_frame;
			}
		}

		/* Retransmission i-Frame */
		if (atomic_test_and_clear_bit(br_chan->flags, L2CAP_FLAG_RET_I_FRAME)) {
			tx_win = (void *)sys_slist_peek_head(&br_chan->_pdu_outstanding);
			if (tx_win != NULL) {
				first = false;
				goto send_i_frame;
			}
		}

		if (atomic_test_bit(br_chan->flags, L2CAP_FLAG_RET_I_FRAMES)) {
			tx_win = l2cap_br_get_ret_win(br_chan);
			if (tx_win != NULL) {
				first = false;
				goto send_i_frame;
			}
		}

		if (atomic_test_bit(br_chan->flags, L2CAP_FLAG_SEND_FRAME_P)) {
			/* Cannot send any new I-frames if waiting for F bit.
			 * New I-frames cannot be sent while in the WAIT_F
			 * state to prevent the situation where retransmission of
			 * I-frames could result in the channel being disconnected.
			 */
			LOG_DBG("Waiting for F flag, cannot send I-frame on %p", br_chan);
			lower_data_ready(br_chan);
			return NULL;
		}

		/* Cannot send out new I-frame */
		if (!atomic_test_bit(br_chan->flags, L2CAP_FLAG_NEW_I_FRAME)) {
			/* Sending is blocked
			 */
			LOG_DBG("Sending is blocked, cannot send I-frame on %p", br_chan);
			lower_data_ready(br_chan);
			return NULL;
		}

		/* Check whether all PDUs have been sent. But not of all are confirmed. */
		if (!pdu) {
			/* No pending I-frame needs to be sent
			 */
			LOG_DBG("No pending I-frame needs to be sent on %p", br_chan);
			lower_data_ready(br_chan);
			return NULL;
		}

		tx_win = l2cap_br_find_window(br_chan);
		if (!tx_win) {
			/* No more window for sending I-frame PDU.
			 * Remove the channel from the ready-list, it will be added
			 * back later when the S-frame PDU has been received.
			 */
			LOG_DBG("no more window for sending I-frame on %p", br_chan);
			lower_data_ready(br_chan);
			return NULL;
		}

send_i_frame:
		send_buf = bt_l2cap_create_pdu_timeout(&br_tx_pool, 0, K_NO_WAIT);
		if (send_buf == NULL) {
			/* No buffer can be used for transmission.
			 * Waiting for buffer available.
			 */
			LOG_WRN("no buf for sending I-frame on %p", br_chan);
			/* Maybe we can disconnect channel here if retransmission I-frame. */

			/* Free allocated tx_win. */
			if (first) {
				l2cap_br_free_window(br_chan, tx_win);
			}
			return NULL;
		}

		make_closure(send_buf->user_data, NULL, NULL);

		uint16_t pdu_len;
		uint16_t actual_pdu_len;
		uint8_t sar;
		uint16_t fcs;

		if (first) {
			bool last_seg;
			bool start_seg;
			uint16_t sdu_len;

			sdu_len = l2cap_br_closure_sdu_len(pdu->user_data);
			start_seg = sdu_len > pdu->len ? false : true;
			__ASSERT(sdu_len >= pdu->len, "SDU length mismatch %u < %u", sdu_len,
				 pdu->len);

			net_buf_simple_save(&pdu->b, &tx_win->sdu_state);

			pdu_len = get_pdu_len(br_chan, pdu);

			actual_pdu_len = pdu_len + BT_L2CAP_RT_FC_SDU_HDR_SIZE(br_chan) +
					 BT_L2CAP_RT_FC_SDU_TAIL_SIZE(br_chan);

			last_seg = pdu_len == pdu->len;

			sar = start_seg ? (last_seg ? BT_L2CAP_CONTROL_SAR_UNSEG
						    : BT_L2CAP_CONTROL_SAR_START)
					: (last_seg ? BT_L2CAP_CONTROL_SAR_END
						    : BT_L2CAP_CONTROL_SAR_CONTI);
			if (sar == BT_L2CAP_CONTROL_SAR_START) {
				net_buf_push_le16(pdu, pdu->len);
				pdu_len += BT_L2CAP_RT_FC_SDU_LEN_SIZE;
			} else {
				/* Remove the SDU length from Header */
				actual_pdu_len -= BT_L2CAP_RT_FC_SDU_LEN_SIZE;
			}

			if (net_buf_tailroom(send_buf) < actual_pdu_len) {
				LOG_ERR("Tailroom of the buffer cannot be filled %zu / %zu",
					net_buf_tailroom(send_buf), actual_pdu_len);
				__ASSERT(false, "Tailroom of the buffer cannot be filled %zu / %zu",
					 net_buf_tailroom(send_buf), actual_pdu_len);
				net_buf_unref(send_buf);
				l2cap_br_free_window(br_chan, tx_win);
				return NULL;
			}

			if (br_chan->tx.mode != BT_L2CAP_BR_LINK_MODE_STREAM) {
				br_chan->req_seq = br_chan->expected_tx_seq;
			} else {
				br_chan->req_seq = 0;
			}

			br_chan->tx_seq = br_chan->next_tx_seq;
			tx_win->tx_seq = br_chan->tx_seq;
			tx_win->data = pdu->data;
			tx_win->len = pdu_len;
			tx_win->srej = false;
			tx_win->retransmit = false;
			tx_win->sar = sar;
			tx_win->transmit_counter = 1;
			tx_win->sdu = pdu;

			LOG_DBG("Sending I-frame %u: buf %p chan %p len %zu", tx_win->tx_seq, pdu,
				br_chan, pdu_len);
		} else {
			bool disconnect = false;

			pdu_len = tx_win->len;
			actual_pdu_len = pdu_len + BT_L2CAP_RT_FC_SDU_HDR_SIZE(br_chan) +
					 BT_L2CAP_RT_FC_SDU_TAIL_SIZE(br_chan);
			sar = tx_win->sar;
			/* Remove the SDU length from Header.
			 * Do not care SDU length, it has been handled in the first time.
			 */
			actual_pdu_len -= BT_L2CAP_RT_FC_SDU_LEN_SIZE;

			tx_win->srej = false;
			tx_win->retransmit = false;

			/* Compared before counting this transmission, which would wrap the counter
			 * for a MaxTransmit of 255
			 */
			if (br_chan->tx.mode == BT_L2CAP_BR_LINK_MODE_ERET) {
				if ((br_chan->tx.max_transmit != 0U) &&
				    (tx_win->transmit_counter >= br_chan->tx.max_transmit)) {
					disconnect = true;
				}
			} else {
				if (tx_win->transmit_counter >= br_chan->tx.max_transmit) {
					disconnect = true;
				}
			}

			if (disconnect) {
				/* If the TransmitCounter is equal to MaxTransmit this channel to
				 * the peer entity shall be assumed lost. The channel shall move
				 * to the CLOSED state and appropriate action shall be taken to
				 * report this to the upper layers.
				 */
				atomic_set_bit(br_chan->flags, L2CAP_FLAG_RET_LOST);
				bt_l2cap_br_chan_disconnect(&br_chan->chan);
				net_buf_unref(send_buf);
				return NULL;
			}

			tx_win->transmit_counter++;

			LOG_WRN("Retransmission I-frame %u: buf %p chan %p len %zu", tx_win->tx_seq,
				pdu, br_chan, pdu_len);
		}

		bt_l2cap_br_pack_i_frame_header(br_chan, send_buf, actual_pdu_len, sar,
						tx_win->tx_seq);

		net_buf_add_mem(send_buf, tx_win->data, pdu_len);

		if (BT_L2CAP_RT_FC_SDU_TAIL_SIZE(br_chan)) {
			fcs = crc16_reflect(0xa001, 0, send_buf->data, send_buf->len);
			net_buf_add_le16(send_buf, fcs);
		}

		br_chan->_pdu_remaining = send_buf->len;
		br_chan->_pdu_buf = send_buf;

		if (first) {
			br_chan->next_tx_seq =
				bt_l2cap_br_update_seq(br_chan, br_chan->next_tx_seq + 1);

			l2cap_br_sdu_pull(pdu, pdu_len);

			if (br_chan->rx.mode != BT_L2CAP_BR_LINK_MODE_STREAM) {
				sys_slist_append(&br_chan->_pdu_outstanding, &tx_win->node);
			} else {
				l2cap_br_free_window(br_chan, tx_win);

				if (pdu->len == 0) {
					l2cap_br_sdu_is_done(br_chan, pdu, 0);
				}
			}
		}
	}

	if (br_chan->_pdu_buf != NULL) {
		if (bt_l2cap_br_get_outstanding_count(br_chan) == 1) {
			/* It is the first one */
			l2cap_br_start_timer(br_chan, BT_L2CAP_BR_TIMER_RET, true);
		} else {
			l2cap_br_start_timer(br_chan, BT_L2CAP_BR_TIMER_RET, false);
		}
	}

done:
	/* Clear S frame flag if any frame sent */
	atomic_clear_bit(br_chan->flags, L2CAP_FLAG_SEND_S_FRAME);

	/* This is used by `conn.c` to figure out if the PDU is done sending. */
	*length = br_chan->_pdu_remaining;

	struct net_buf *buf;

	buf = net_buf_ref(br_chan->_pdu_buf);

	if (br_chan->_pdu_remaining > amount) {
		br_chan->_pdu_remaining -= amount;
	} else {
		net_buf_drop(&br_chan->_pdu_buf);
		br_chan->_pdu_remaining = 0;

		LOG_DBG("done sending PDU");

		/* Lowering the "request to send" and raising it again allows
		 * fair scheduling of channels on an ACL link: the channel is
		 * marked as "ready to send" by adding a reference to it on a
		 * FIFO on `conn`. Adding it again will send it to the back of
		 * the queue.
		 *
		 * TODO: add a user-controlled QoS function.
		 */
		LOG_DBG("chan %p done", br_chan);
		lower_data_ready(br_chan);

		/* Append channel to list if it still has data */
		if (chan_has_data(br_chan)) {
			LOG_DBG("chan %p ready", br_chan);
			raise_data_ready(br_chan);
		}
	}

	return buf;
}
#endif /* CONFIG_BT_L2CAP_RET_FC */

/* Whether the PDUs of a channel are sent automatically flushable */
static bool l2cap_br_chan_flushable(const struct bt_l2cap_br_chan *br_chan)
{
	return (br_chan->_flush_timeout != 0U) &&
	       (br_chan->_flush_timeout != L2CAP_BR_FLUSH_TIMEOUT_INFINITE);
}

struct net_buf *l2cap_br_data_pull(struct bt_conn *conn, size_t amount, size_t *length)
{
	const sys_snode_t *pdu_ready = sys_slist_peek_head(&conn->l2cap_data_ready);

	if (!pdu_ready) {
		LOG_DBG("nothing to send on this conn");
		return NULL;
	}

	__ASSERT_NO_MSG(conn->state == BT_CONN_CONNECTED);

	struct bt_l2cap_br_chan *br_chan;

	br_chan = CONTAINER_OF(pdu_ready, struct bt_l2cap_br_chan, _pdu_ready);

	/* Fragments of different PDUs are not interleaved, so this holds until
	 * the PDU returned here has been sent.
	 */
	conn->br.tx_pdu_flushable = l2cap_br_chan_flushable(br_chan);

#if defined(CONFIG_BT_L2CAP_RET_FC)
	if (br_chan->tx.mode != BT_L2CAP_BR_LINK_MODE_BASIC) {
		struct net_buf *buf;
		const sys_snode_t *next_pdu_ready;

		buf = l2cap_br_ret_fc_data_pull(conn, amount, length);

		/* When the returned buffer is a `NULL`, it means there is not any data needs to
		 * be sent. However maybe there is any frame pending on other L2CAP channel needs
		 * to be sent over the same ACL connection. Re-trigger the TX processor. It will
		 * call the function `l2cap_br_data_pull()` again and the pending buffer will be
		 * pulled from following L2CAP.
		 */
		next_pdu_ready = sys_slist_peek_head(&conn->l2cap_data_ready);
		if ((buf == NULL) && (next_pdu_ready != NULL) && (next_pdu_ready != pdu_ready)) {
			bt_tx_irq_raise();
		}

		return buf;
	}
#endif /* CONFIG_BT_L2CAP_RET_FC */

	/* Leave the PDU buffer in the queue until we have sent all its
	 * fragments.
	 */
	const sys_snode_t *tx_pdu = sys_slist_peek_head(&br_chan->_pdu_tx_queue);

	__ASSERT(tx_pdu, "signaled ready but no PDUs in the TX queue");

	struct net_buf *q_pdu = CONTAINER_OF(tx_pdu, struct net_buf, node);

	if (bt_buf_has_view(q_pdu)) {
		LOG_ERR("already have view on %p", q_pdu);
		return NULL;
	}

	struct net_buf *pdu = net_buf_ref(q_pdu);

	/* We can't interleave ACL fragments from different channels for the
	 * same ACL conn -> we have to wait until a full L2 PDU is transferred
	 * before switching channels.
	 */
	bool last_frag = amount >= pdu->len;

	if (last_frag) {
		LOG_DBG("last frag, removing %p", q_pdu);
		__maybe_unused bool found;

		found = sys_slist_find_and_remove(&br_chan->_pdu_tx_queue, &q_pdu->node);

		__ASSERT_NO_MSG(found);

		net_buf_unref(q_pdu);

		LOG_DBG("chan %p done", br_chan);
		lower_data_ready(br_chan);

		/* Append channel to list if it still has data */
		if (chan_has_data(br_chan)) {
			LOG_DBG("chan %p ready", br_chan);
			raise_data_ready(br_chan);
		}
	}

	*length = pdu->len;

	return pdu;
}

static void l2cap_br_get_info(struct bt_l2cap_br *l2cap, uint16_t info_type)
{
	struct bt_l2cap_info_req *info;
	struct net_buf *buf;
	struct bt_l2cap_sig_hdr *hdr;

	LOG_DBG("info type %u", info_type);

	if (atomic_test_bit(l2cap->chan.flags, L2CAP_FLAG_SIG_INFO_PENDING)) {
		return;
	}

	switch (info_type) {
	case BT_L2CAP_INFO_FEAT_MASK:
	case BT_L2CAP_INFO_FIXED_CHAN:
	case BT_L2CAP_INFO_CONNLESS_MTU:
		break;
	default:
		LOG_WRN("Unsupported info type %u", info_type);
		return;
	}

	buf = l2cap_br_get_allocated_buf(l2cap);
	__ASSERT(buf != NULL, "No buffers to send get info req");

	atomic_set_bit(l2cap->chan.flags, L2CAP_FLAG_SIG_INFO_PENDING);
	l2cap->chan.ident = l2cap_br_get_ident();

	hdr = net_buf_add(buf, sizeof(*hdr));
	hdr->code = BT_L2CAP_INFO_REQ;
	hdr->ident = l2cap->chan.ident;
	hdr->len = sys_cpu_to_le16(sizeof(*info));

	info = net_buf_add(buf, sizeof(*info));
	info->type = sys_cpu_to_le16(info_type);

	(void)l2cap_br_chan_send_req(&l2cap->chan, buf, L2CAP_BR_INFO_TIMEOUT);
}

#if defined(CONFIG_BT_L2CAP_LOG_LEVEL_DBG)
static void bt_l2cap_br_chan_set_state_debug(struct bt_l2cap_chan *chan,
					     bt_l2cap_chan_state_t state, const char *func,
					     int line)
{
	struct bt_l2cap_br_chan *br_chan;

	br_chan = BR_CHAN(chan);

	LOG_DBG("chan %p psm 0x%04x %s -> %s", chan, br_chan->psm,
		bt_l2cap_chan_state_str(br_chan->state), bt_l2cap_chan_state_str(state));

	/* check transitions validness */
	switch (state) {
	case BT_L2CAP_DISCONNECTED:
		/* regardless of old state always allows this state */
		break;
	case BT_L2CAP_CONNECTING:
		if (br_chan->state != BT_L2CAP_DISCONNECTED) {
			LOG_WRN("%s()%d: invalid transition", func, line);
		}
		break;
	case BT_L2CAP_CONFIG:
		if (br_chan->state != BT_L2CAP_CONNECTING) {
			LOG_WRN("%s()%d: invalid transition", func, line);
		}
		break;
	case BT_L2CAP_CONNECTED:
		if (br_chan->state != BT_L2CAP_CONFIG &&
		    br_chan->state != BT_L2CAP_CONNECTING) {
			LOG_WRN("%s()%d: invalid transition", func, line);
		}
		break;
	case BT_L2CAP_DISCONNECTING:
		if (br_chan->state != BT_L2CAP_CONFIG && br_chan->state != BT_L2CAP_CONNECTED) {
			LOG_WRN("%s()%d: invalid transition", func, line);
		}
		break;
	default:
		LOG_ERR("%s()%d: unknown (%u) state was set", func, line, state);
		return;
	}

	br_chan->state = state;
}

#define bt_l2cap_br_chan_set_state(_chan, _state) \
	bt_l2cap_br_chan_set_state_debug(_chan, _state, __func__, __LINE__)
#else
static void bt_l2cap_br_chan_set_state(struct bt_l2cap_chan *chan, bt_l2cap_chan_state_t state)
{
	BR_CHAN(chan)->state = state;
}
#endif /* CONFIG_BT_L2CAP_LOG_LEVEL_DBG */

static void connect_fixed_channel(struct bt_l2cap_br_chan *chan)
{
	if (atomic_test_and_set_bit(chan->flags, L2CAP_FLAG_FIXED_CONNECTED)) {
		return;
	}

	bt_l2cap_br_chan_set_state(&chan->chan, BT_L2CAP_CONNECTED);
	if (chan->chan.ops && chan->chan.ops->connected) {
		chan->chan.ops->connected(&chan->chan);
	}
}

static void connect_optional_fixed_channels(struct bt_l2cap_br *l2cap)
{
	/* can be change to loop if more BR/EDR fixed channels are added */
	if (l2cap->info_fixed_chan & BIT(BT_L2CAP_CID_BR_SMP)) {
		struct bt_l2cap_chan *chan;

		chan = bt_l2cap_br_lookup_rx_cid(l2cap->chan.chan.conn,
						 BT_L2CAP_CID_BR_SMP);
		if (chan) {
			connect_fixed_channel(BR_CHAN(chan));
		}
	}
}

static int l2cap_br_info_rsp(struct bt_l2cap_br *l2cap, uint8_t ident,
			     struct net_buf *buf)
{
	struct bt_l2cap_info_rsp *rsp;
	uint16_t type, result;
	int err = 0;

	if (atomic_test_bit(l2cap->chan.flags, L2CAP_FLAG_SIG_INFO_DONE)) {
		return 0;
	}

	if (atomic_test_and_clear_bit(l2cap->chan.flags,
				      L2CAP_FLAG_SIG_INFO_PENDING)) {
		/*
		 * Release RTX timer since got the response & there's pending
		 * command request.
		 */
		k_work_cancel_delayable(&l2cap->chan.rtx_work);
	}

	if (buf->len < sizeof(*rsp)) {
		LOG_ERR("Too small info rsp packet size");
		err = -EINVAL;
		goto done;
	}

	if (ident != l2cap->chan.ident) {
		LOG_WRN("Idents mismatch");
		err = -EINVAL;
		goto done;
	}

	rsp = net_buf_pull_mem(buf, sizeof(*rsp));
	result = sys_le16_to_cpu(rsp->result);
	if (result != BT_L2CAP_INFO_SUCCESS) {
		LOG_WRN("Result unsuccessful");
		err = -EINVAL;
		goto done;
	}

	type = sys_le16_to_cpu(rsp->type);

	switch (type) {
	case BT_L2CAP_INFO_FEAT_MASK:
		if (buf->len < sizeof(uint32_t)) {
			LOG_ERR("Invalid remote info feat mask");
			err = -EINVAL;
			break;
		}
		l2cap->info_feat_mask = net_buf_pull_le32(buf);
		LOG_DBG("remote info mask 0x%08x", l2cap->info_feat_mask);

		if (!(l2cap->info_feat_mask & L2CAP_FEAT_FIXED_CHAN_MASK)) {
			break;
		}

		l2cap_br_get_info(l2cap, BT_L2CAP_INFO_FIXED_CHAN);
		return 0;
	case BT_L2CAP_INFO_FIXED_CHAN:
		if (buf->len < sizeof(uint8_t)) {
			LOG_ERR("Invalid remote info fixed chan");
			err = -EINVAL;
			break;
		}
		/*
		 * 2.1 CHANNEL IDENTIFIERS in
		 * BLUETOOTH CORE SPECIFICATION Version 5.4 | Vol 3, Part A.
		 * The info length of `Fixed channels supported` is 8 octets.
		 * Then the range of fixed L2CAP CID is 0x0001 ~ 0x0007 both for LE and BR.
		 * So use one octet buffer to keep the `Fixed channels supported`
		 * of peer device.
		 */
		l2cap->info_fixed_chan = net_buf_pull_u8(buf);
		LOG_DBG("remote fixed channel mask 0x%02x", l2cap->info_fixed_chan);

		connect_optional_fixed_channels(l2cap);

#if defined(CONFIG_BT_L2CAP_CONNLESS)
		if (!(l2cap->info_feat_mask & L2CAP_FEAT_CONNLESS_MASK)) {
			break;
		}

		l2cap_br_get_info(l2cap, BT_L2CAP_INFO_CONNLESS_MTU);
		return 0;
	case BT_L2CAP_INFO_CONNLESS_MTU:
		{
			struct bt_l2cap_chan *connless_chan;

			if (buf->len < sizeof(uint16_t)) {
				LOG_ERR("Invalid remote info connectionless MTU");
				err = -EINVAL;
				break;
			}

			connless_chan = bt_l2cap_br_lookup_rx_cid(l2cap->chan.chan.conn,
								  BT_L2CAP_CID_CONNLESS);
			if (connless_chan != NULL) {
				BR_CHAN(connless_chan)->tx.mtu = net_buf_pull_le16(buf);
				break;
			}
		}
		__fallthrough;
#else
		break;
#endif /* CONFIG_BT_L2CAP_CONNLESS */
	default:
		LOG_WRN("type 0x%04x unsupported", type);
		err = -EINVAL;
		break;
	}
done:
	atomic_set_bit(l2cap->chan.flags, L2CAP_FLAG_SIG_INFO_DONE);
	l2cap->chan.ident = 0U;
	return err;
}

static uint8_t get_fixed_channels_mask(void)
{
	uint8_t mask = 0U;

	/* this needs to be enhanced if AMP Test Manager support is added */
	STRUCT_SECTION_FOREACH(bt_l2cap_br_fixed_chan, fchan) {
		if (fchan->cid == BT_L2CAP_CID_BR_SMP &&
		    (!IS_ENABLED(CONFIG_BT_SMP_DERIVE_LTK) || !bt_smp_br_supported())) {
			/* Nothing would be accepted on this channel, so do not
			 * invite the peer to start a derivation on it.
			 */
			continue;
		}

		mask |= BIT(fchan->cid);
	}

	return mask;
}

static int l2cap_br_info_req(struct bt_l2cap_br *l2cap, uint8_t ident,
			     struct net_buf *buf)
{
	struct bt_conn *conn = l2cap->chan.chan.conn;
	struct bt_l2cap_info_req *req = (void *)buf->data;
	struct bt_l2cap_info_rsp *rsp;
	struct net_buf *rsp_buf;
	struct bt_l2cap_sig_hdr *hdr_info;
	uint16_t type;

	if (buf->len < sizeof(*req)) {
		LOG_ERR("Too small info req packet size");
		return -EINVAL;
	}

	rsp_buf = l2cap_br_get_allocated_buf(l2cap);
	__ASSERT(rsp_buf != NULL, "No buffers to send get info rsp");

	type = sys_le16_to_cpu(req->type);
	LOG_DBG("type 0x%04x", type);

	hdr_info = net_buf_add(rsp_buf, sizeof(*hdr_info));
	hdr_info->code = BT_L2CAP_INFO_RSP;
	hdr_info->ident = ident;

	rsp = net_buf_add(rsp_buf, sizeof(*rsp));

	switch (type) {
	case BT_L2CAP_INFO_FEAT_MASK:
		rsp->type = sys_cpu_to_le16(BT_L2CAP_INFO_FEAT_MASK);
		rsp->result = sys_cpu_to_le16(BT_L2CAP_INFO_SUCCESS);
		net_buf_add_le32(rsp_buf, L2CAP_EXTENDED_FEAT_MASK);
		hdr_info->len = sys_cpu_to_le16(sizeof(*rsp) + sizeof(uint32_t));
		break;
	case BT_L2CAP_INFO_FIXED_CHAN:
		rsp->type = sys_cpu_to_le16(BT_L2CAP_INFO_FIXED_CHAN);
		rsp->result = sys_cpu_to_le16(BT_L2CAP_INFO_SUCCESS);
		/* fixed channel mask protocol data is 8 octets wide */
		(void)memset(net_buf_add(rsp_buf, 8), 0, 8);
		rsp->data[0] = get_fixed_channels_mask();

		hdr_info->len = sys_cpu_to_le16(sizeof(*rsp) + 8);
		break;
#if defined(CONFIG_BT_L2CAP_CONNLESS)
	case BT_L2CAP_INFO_CONNLESS_MTU:
		{
			struct bt_l2cap_chan *connless_chan;

			connless_chan = bt_l2cap_br_lookup_rx_cid(conn, BT_L2CAP_CID_CONNLESS);
			if (connless_chan != NULL) {
				rsp->type = sys_cpu_to_le16(BT_L2CAP_INFO_CONNLESS_MTU);
				rsp->result = sys_cpu_to_le16(BT_L2CAP_INFO_SUCCESS);
				net_buf_add_le16(rsp_buf, BR_CHAN(connless_chan)->rx.mtu);
				hdr_info->len = sys_cpu_to_le16(sizeof(*rsp) + sizeof(uint16_t));
				break;
			}
		}
		__fallthrough;
#endif /* CONFIG_BT_L2CAP_CONNLESS */
	default:
		rsp->type = req->type;
		rsp->result = sys_cpu_to_le16(BT_L2CAP_INFO_NOTSUPP);
		hdr_info->len = sys_cpu_to_le16(sizeof(*rsp));
		break;
	}

	l2cap_send(conn, BT_L2CAP_CID_BR_SIG, rsp_buf);

	return 0;
}

static void l2cap_br_get_info_req(struct bt_l2cap_br *l2cap)
{
	if (!l2cap_br_allocate_buf(l2cap)) {
		LOG_WRN("No buffers for l2cap info feature req");
		atomic_set_bit(l2cap->chan.flags, L2CAP_FLAG_SIG_INFO_FEAT_REQ);
		bt_work_schedule(&l2cap->chan.retry_work, L2CAP_BR_RETRY_INTERVAL);
		return;
	}

	l2cap_br_get_info(l2cap, BT_L2CAP_INFO_FEAT_MASK);
	l2cap_br_drop_allocated_buf(l2cap);
}

void bt_l2cap_br_connected(struct bt_conn *conn)
{
	struct bt_l2cap_chan *chan;

	bt_l2cap_br_cid_init(conn);

	STRUCT_SECTION_FOREACH(bt_l2cap_br_fixed_chan, fchan) {
		struct bt_l2cap_br_chan *br_chan;

		if (!fchan->accept) {
			continue;
		}

		if (fchan->accept(conn, &chan) < 0) {
			continue;
		}

		br_chan = BR_CHAN(chan);

		br_chan->rx.cid = fchan->cid;
		br_chan->tx.cid = fchan->cid;

		if (!l2cap_br_chan_add(conn, chan, NULL)) {
			return;
		}

		bt_l2cap_br_chan_set_state(chan, BT_L2CAP_CONNECTING);

		/*
		 * other fixed channels will be connected after Information
		 * Response is received
		 */
		if (fchan->cid == BT_L2CAP_CID_BR_SIG) {
			struct bt_l2cap_br *l2cap;

			connect_fixed_channel(br_chan);

			l2cap = CONTAINER_OF(br_chan, struct bt_l2cap_br, chan);
			l2cap_br_get_info_req(l2cap);
		}
	}
}

void bt_l2cap_br_disconnected(struct bt_conn *conn)
{
	struct bt_l2cap_chan *chan, *next;

	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&conn->channels, chan, next, node) {
		bt_l2cap_chan_remove(conn, chan);
		bt_l2cap_br_chan_del(chan);
	}
}

static struct bt_l2cap_server *l2cap_br_server_lookup_psm(uint16_t psm)
{
	struct bt_l2cap_server *server;

	SYS_SLIST_FOR_EACH_CONTAINER(&br_servers, server, node) {
		if (server->psm == psm) {
			return server;
		}
	}

	return NULL;
}

static void l2cap_br_conf_add_mtu(struct net_buf *buf, const uint16_t mtu)
{
	if (net_buf_tailroom(buf) < (sizeof(struct bt_l2cap_conf_opt) + sizeof(mtu))) {
		LOG_WRN("No tail room for opt mtu");
		return;
	}
	net_buf_add_u8(buf, BT_L2CAP_CONF_OPT_MTU);
	net_buf_add_u8(buf, sizeof(mtu));
	net_buf_add_le16(buf, mtu);
}

static void l2cap_br_conf_add_flush_timeout(struct net_buf *buf, const uint16_t timeout)
{
	if (net_buf_tailroom(buf) <
	    (sizeof(struct bt_l2cap_conf_opt) + sizeof(struct bt_l2cap_conf_opt_flush_timeout))) {
		LOG_WRN("No tail room for opt flush_timeout");
		return;
	}
	(void)net_buf_add_u8(buf, BT_L2CAP_CONF_OPT_FLUSH_TIMEOUT);
	(void)net_buf_add_u8(buf, sizeof(struct bt_l2cap_conf_opt_flush_timeout));
	net_buf_add_le16(buf, timeout);
}

#if defined(CONFIG_BT_L2CAP_RET_FC)
static void l2cap_br_conf_add_ret_fc(struct net_buf *buf,
				     const struct bt_l2cap_conf_opt_ret_fc *ret_fc)
{
	if (net_buf_tailroom(buf) < (sizeof(struct bt_l2cap_conf_opt) + sizeof(*ret_fc))) {
		LOG_WRN("No tail room for opt flash_timeout");
		return;
	}
	net_buf_add_u8(buf, BT_L2CAP_CONF_OPT_RET_FC);
	net_buf_add_u8(buf, sizeof(*ret_fc));
	net_buf_add_mem(buf, ret_fc, sizeof(*ret_fc));
}

static void l2cap_br_conf_add_fcs(struct net_buf *buf, const struct bt_l2cap_conf_opt_fcs *fcs)
{
	if (net_buf_tailroom(buf) < (sizeof(struct bt_l2cap_conf_opt) + sizeof(*fcs))) {
		LOG_WRN("No tail room for opt flash_timeout");
		return;
	}
	net_buf_add_u8(buf, BT_L2CAP_CONF_OPT_FCS);
	net_buf_add_u8(buf, sizeof(*fcs));
	net_buf_add_mem(buf, fcs, sizeof(*fcs));
}

static void
l2cap_br_conf_add_ext_win_size(struct net_buf *buf,
			       const struct bt_l2cap_conf_opt_ext_win_size *ext_win_size)
{
	if (net_buf_tailroom(buf) < (sizeof(struct bt_l2cap_conf_opt) + sizeof(*ext_win_size))) {
		LOG_WRN("No tail room for opt flash_timeout");
		return;
	}
	net_buf_add_u8(buf, BT_L2CAP_CONF_OPT_EXT_WIN_SIZE);
	net_buf_add_u8(buf, sizeof(*ext_win_size));
	net_buf_add_mem(buf, ext_win_size, sizeof(*ext_win_size));
}
#endif /* CONFIG_BT_L2CAP_RET_FC */

static void l2cap_br_conf_add_opt(struct net_buf *buf, const struct bt_l2cap_conf_opt *opt)
{
	if (net_buf_tailroom(buf) < (sizeof(*opt) + opt->len)) {
		LOG_WRN("No tail room for opt flash_timeout");
		return;
	}

	net_buf_add_u8(buf, opt->type & BT_L2CAP_CONF_MASK);
	net_buf_add_u8(buf, opt->len);
	net_buf_add_mem(buf, opt->data, opt->len);
}

#if defined(CONFIG_BT_L2CAP_RET_FC)
static uint16_t l2cap_br_get_rx_mtu(struct bt_l2cap_br_chan *br_chan)
{
	uint16_t rx_mtu;

	rx_mtu = BT_L2CAP_RX_MTU;

	if ((br_chan->rx.mode == BT_L2CAP_BR_LINK_MODE_BASIC) && !br_chan->rx.optional) {
		return rx_mtu;
	}

	/* Discount the overhead of the I-frame for non-basic modes. */
	if (IS_ENABLED(CONFIG_BT_L2CAP_ENH_RET) || IS_ENABLED(CONFIG_BT_L2CAP_STREAM)) {
		/* Due to the extended_control being used if any one side of the L2CAP entities
		 * supports Extended Window Size option, discount the maximum size of control
		 * field to avoid the issue that the MTU exceeding the maximum payload of the
		 * I-frame.
		 */
		rx_mtu -= BT_L2CAP_EXT_CONTROL_SIZE;
	} else {
		rx_mtu -= BT_L2CAP_STD_CONTROL_SIZE;
	}

	/* Due to the FCS field being used if any one side of the L2CAP entities does not
	 * support the FCS option, discount the FCS size to avoid the issue that the MTU
	 * exceeding the maximum payload of the I-frame.
	 */
	rx_mtu -= BT_L2CAP_FCS_SIZE;

	__ASSERT(rx_mtu >= L2CAP_BR_MIN_MTU,
		 "Invalid MTU (%u < %u). Please increase CONFIG_BT_BUF_ACL_RX_SIZE.", rx_mtu,
		 L2CAP_BR_MIN_MTU);

	return rx_mtu;
}

static int l2cap_br_check_chan_config(struct bt_conn *conn, struct bt_l2cap_br_chan *br_chan)
{
	struct bt_l2cap_chan *chan_sig;
	struct bt_l2cap_br *br_chan_sig;

	if (!conn) {
		return -ENOTCONN;
	}

	chan_sig = bt_l2cap_br_lookup_rx_cid(conn, BT_L2CAP_CID_BR_SIG);
	if (!chan_sig) {
		LOG_WRN("Ignoring data for unknown channel ID 0x%04x", BT_L2CAP_CID_BR_SIG);
		return -EINVAL;
	}

	br_chan_sig = CONTAINER_OF(chan_sig, struct bt_l2cap_br, chan.chan);

	br_chan->rx.mtu = MIN(br_chan->rx.mtu, l2cap_br_get_rx_mtu(br_chan));
	/* Disable segment/reassemble of l2cap rx pdu by default. */
	br_chan->rx.mps = br_chan->rx.mtu;

	br_chan->tx.mps = CONFIG_BT_L2CAP_MPS;
	br_chan->tx.mtu = L2CAP_BR_DEFAULT_MTU;
	/* Set FCS to default value */
	br_chan->tx.fcs = BT_L2CAP_BR_FCS_16BIT;

	/* Set default value */
	br_chan->rx.max_window = CONFIG_BT_L2CAP_MAX_WINDOW_SIZE;
	br_chan->rx.ret_timeout = CONFIG_BT_L2CAP_BR_RET_TIMEOUT;
	br_chan->rx.monitor_timeout = CONFIG_BT_L2CAP_BR_MONITOR_TIMEOUT;

	br_chan->tx.extended_control = false;
	br_chan->tx.optional = false;
	br_chan->tx.max_transmit = 1;
	br_chan->tx.max_window = CONFIG_BT_L2CAP_MAX_WINDOW_SIZE;
	br_chan->tx.ret_timeout = CONFIG_BT_L2CAP_BR_RET_TIMEOUT;
	br_chan->tx.monitor_timeout = CONFIG_BT_L2CAP_BR_MONITOR_TIMEOUT;

	/* Set all variables and sequence numbers to zero */
	br_chan->tx_seq = 0;
	br_chan->next_tx_seq = 0;
	br_chan->expected_ack_seq = 0;
	br_chan->req_seq = 0;
	br_chan->expected_tx_seq = 0;
	br_chan->buffer_seq = 0;

	memset(&br_chan->tx_win[0], 0, sizeof(br_chan->tx_win));

	sys_slist_init(&br_chan->_pdu_outstanding);
	k_fifo_init(&br_chan->_free_tx_win);

	for (int i = 0; i < ARRAY_SIZE(br_chan->tx_win); i++) {
		k_fifo_put(&br_chan->_free_tx_win, &br_chan->tx_win[i]);
	}

	switch (br_chan->rx.mode) {
	case BT_L2CAP_BR_LINK_MODE_BASIC:
		break;
	case BT_L2CAP_BR_LINK_MODE_RET:
		__fallthrough;
	case BT_L2CAP_BR_LINK_MODE_FC:
		if ((br_chan->rx.mode == BT_L2CAP_BR_LINK_MODE_FC) &&
		    (((br_chan_sig->info_feat_mask & L2CAP_FEAT_FC_MASK) == 0) ||
		     ((L2CAP_EXTENDED_FEAT_MASK & L2CAP_FEAT_FC_MASK) == 0))) {
			if (!br_chan->rx.optional) {
				LOG_ERR("Invalid mode %u", br_chan->rx.mode);
				return -ENOTSUP;
			}

			LOG_WRN("Unsupp mode %u, set basic mode", br_chan->rx.mode);
			br_chan->rx.mode = BT_L2CAP_BR_LINK_MODE_BASIC;
			break;
		}

		if ((br_chan->rx.mode == BT_L2CAP_BR_LINK_MODE_RET) &&
		    (((br_chan_sig->info_feat_mask & L2CAP_FEAT_RET_MASK) == 0) ||
		     ((L2CAP_EXTENDED_FEAT_MASK & L2CAP_FEAT_RET_MASK) == 0))) {
			if (!br_chan->rx.optional) {
				LOG_ERR("Invalid mode %u", br_chan->rx.mode);
				return -ENOTSUP;
			}

			LOG_WRN("Unsupp mode %u, set basic mode", br_chan->rx.mode);
			br_chan->rx.mode = BT_L2CAP_BR_LINK_MODE_BASIC;
			break;
		}

		if (((br_chan_sig->info_feat_mask & L2CAP_FEAT_ENH_RET_MASK) != 0) &&
		    ((L2CAP_EXTENDED_FEAT_MASK & L2CAP_FEAT_ENH_RET_MASK) != 0)) {
			/* If enhance transmission mode is supported by both side,
			 * the enhance transmission mode should be used instead of
			 * transmission or flow control mode.
			 */
			br_chan->rx.mode = BT_L2CAP_BR_LINK_MODE_ERET;
			br_chan->tx.mode = BT_L2CAP_BR_LINK_MODE_ERET;
		}
		break;
	case BT_L2CAP_BR_LINK_MODE_ERET:
		if (((br_chan_sig->info_feat_mask & L2CAP_FEAT_ENH_RET_MASK) == 0) ||
		    ((L2CAP_EXTENDED_FEAT_MASK & L2CAP_FEAT_ENH_RET_MASK) == 0)) {
			if (!br_chan->rx.optional) {
				LOG_ERR("Invalid mode %u", br_chan->rx.mode);
				return -ENOTSUP;
			}

			LOG_WRN("Unsupp mode %u, set basic mode", br_chan->rx.mode);
			br_chan->rx.mode = BT_L2CAP_BR_LINK_MODE_BASIC;
			break;
		}
		break;
	case BT_L2CAP_BR_LINK_MODE_STREAM:
		if (((br_chan_sig->info_feat_mask & L2CAP_FEAT_STREAM_MASK) == 0) ||
		    ((L2CAP_EXTENDED_FEAT_MASK & L2CAP_FEAT_STREAM_MASK) == 0)) {
			if (!br_chan->rx.optional) {
				LOG_ERR("Invalid mode %u", br_chan->rx.mode);
				return -ENOTSUP;
			}

			LOG_WRN("Unsupp mode %u, set basic mode", br_chan->rx.mode);
			br_chan->rx.mode = BT_L2CAP_BR_LINK_MODE_BASIC;
			break;
		}
		break;
	default:
		br_chan->rx.mode = BT_L2CAP_BR_LINK_MODE_BASIC;
		br_chan->tx.mode = BT_L2CAP_BR_LINK_MODE_BASIC;
		break;
	}

	/* Enhanced Retransmission and Streaming mode have their own rules for the
	 * flush timeout (Core Vol 3, Part A, 8.6.2.1 and 8.7), which are not
	 * handled, so only a channel in Basic mode is flushable
	 */
	if (br_chan->_flush_timeout != 0U && br_chan->rx.mode != BT_L2CAP_BR_LINK_MODE_BASIC) {
		LOG_WRN("Chan %p is not flushable, not in Basic mode", br_chan);
		br_chan->_flush_timeout = 0U;
	}

	atomic_set_bit(br_chan->flags, L2CAP_FLAG_NEW_I_FRAME);

	switch (br_chan->rx.mode) {
	case BT_L2CAP_BR_LINK_MODE_BASIC:
		br_chan->tx.fcs = 0;
		br_chan->rx.fcs = 0;
		break;
	case BT_L2CAP_BR_LINK_MODE_RET:
		__fallthrough;
	case BT_L2CAP_BR_LINK_MODE_FC:
		if (br_chan->rx.max_window < 1) {
			br_chan->rx.max_window = 1;
		} else if (br_chan->rx.max_window > 32) {
			br_chan->rx.max_window = 32;
		}

		if (br_chan->rx.max_transmit < 1) {
			br_chan->rx.max_transmit = 1;
		}

		br_chan->tx.fcs = BT_L2CAP_BR_FCS_16BIT;
		br_chan->rx.fcs = BT_L2CAP_BR_FCS_16BIT;
		break;
	case BT_L2CAP_BR_LINK_MODE_ERET:
		if (((br_chan_sig->info_feat_mask & L2CAP_FEAT_EXT_WIN_SIZE_MASK) == 0) ||
		    ((L2CAP_EXTENDED_FEAT_MASK & L2CAP_FEAT_EXT_WIN_SIZE_MASK) == 0)) {
			LOG_WRN("Unsupported extended window size");
			br_chan->rx.extended_control = false;
			br_chan->tx.extended_control = false;
		}

		if (br_chan->rx.max_window < 1) {
			br_chan->rx.max_window = 1;
		} else if (br_chan->rx.max_window > 63) {
			if (br_chan->rx.extended_control) {
				br_chan->rx.max_window = MIN(br_chan->rx.max_window, 0x3fff);
			} else {
				br_chan->rx.max_window = 63;
			}
		}

		if (br_chan->rx.max_transmit < 1) {
			br_chan->rx.max_transmit = 1;
		}

		if (((br_chan_sig->info_feat_mask & L2CAP_FEAT_FCS_MASK) == 0) ||
		    ((L2CAP_EXTENDED_FEAT_MASK & L2CAP_FEAT_FCS_MASK) == 0)) {
			LOG_WRN("Unsupported FCS option, force to enable FCS");
			br_chan->tx.fcs = BT_L2CAP_BR_FCS_16BIT;
			br_chan->rx.fcs = BT_L2CAP_BR_FCS_16BIT;
		}
		break;
	case BT_L2CAP_BR_LINK_MODE_STREAM:
		if (((br_chan_sig->info_feat_mask & L2CAP_FEAT_EXT_WIN_SIZE_MASK) == 0) ||
		    ((L2CAP_EXTENDED_FEAT_MASK & L2CAP_FEAT_EXT_WIN_SIZE_MASK) == 0)) {
			LOG_WRN("Unsupported extended window size");
			br_chan->rx.extended_control = false;
			br_chan->tx.extended_control = false;
		}

		br_chan->rx.max_transmit = 1;
		if (((br_chan_sig->info_feat_mask & L2CAP_FEAT_FCS_MASK) == 0) ||
		    ((L2CAP_EXTENDED_FEAT_MASK & L2CAP_FEAT_FCS_MASK) == 0)) {
			LOG_WRN("Unsupported FCS option, force to enable FCS");
			br_chan->tx.fcs = BT_L2CAP_BR_FCS_16BIT;
			br_chan->rx.fcs = BT_L2CAP_BR_FCS_16BIT;
		}
		break;
	default:
		/* Should not have gotten here */
		break;
	}

	return 0;
}
#endif /* CONFIG_BT_L2CAP_RET_FC */

static void l2cap_br_chan_disconn(struct bt_l2cap_chan *chan)
{
	int err = -EINVAL;

	/* Only send disconnect req when the L2CAP channel has been connected. */
	if ((BR_CHAN(chan)->state == BT_L2CAP_CONFIG) ||
	    (BR_CHAN(chan)->state == BT_L2CAP_CONNECTED)) {
		err = bt_l2cap_br_chan_disconnect(chan);
	}

	if (err != 0) {
		/* Fail to send disconnect request. Clean up the channel directly. */
		l2cap_br_chan_cleanup(chan);
	}
}

/* A flushable channel announces the flush timeout of the link in its first
 * configuration request, see Core Vol 3, Part A, 7.5, or
 * CONFIG_BT_L2CAP_TX_FLUSH_TO if the link has none yet
 */
static void l2cap_br_flush_timeout_init(struct bt_l2cap_br_chan *br_chan)
{
	uint16_t link_timeout = br_chan->chan.conn->br.auto_flush_to;

	br_chan->_flush_timeout = 0U;

	if (!br_chan->flushable || CONFIG_BT_L2CAP_TX_FLUSH_TO == 0) {
		return;
	}

	/* Without the Non-flushable Packet Boundary Flag the Controller cannot
	 * tell flushable PDUs from the others
	 */
	if (!BT_FEAT_NON_FLUSH_PB(bt_dev.features)) {
		LOG_WRN("Chan %p is not flushable, no Non-flushable PB flag", br_chan);
		return;
	}

	br_chan->_flush_timeout = (link_timeout != 0U) ? link_timeout : CONFIG_BT_L2CAP_TX_FLUSH_TO;
}

static void l2cap_br_conf(struct bt_l2cap_br *l2cap, struct bt_l2cap_chan *chan, bool init)
{
	struct bt_l2cap_sig_hdr *hdr;
	struct bt_l2cap_conf_req *conf;
	struct net_buf *buf;

	/* Before the mode is checked, which may drop the flush timeout. The
	 * next requests keep the value the peer agreed on.
	 */
	if (init) {
		l2cap_br_flush_timeout_init(BR_CHAN(chan));
	}

#if defined(CONFIG_BT_L2CAP_RET_FC)
	if (init) {
		int err;

		err = l2cap_br_check_chan_config(chan->conn, BR_CHAN(chan));
		if (err != 0) {
			/* Drop the allocated buffer. Then disconnect request can allocate it. */
			l2cap_br_drop_allocated_buf(l2cap);
			bt_l2cap_chan_disconnect(chan);
			return;
		}
	}
#endif /* CONFIG_BT_L2CAP_RET_FC */

	buf = l2cap_br_get_allocated_buf(l2cap);
	__ASSERT(buf != NULL, "No buffers to send config req");

	hdr = net_buf_add(buf, sizeof(*hdr));
	hdr->code = BT_L2CAP_CONF_REQ;
	hdr->ident = l2cap_br_get_ident();
	conf = net_buf_add(buf, sizeof(*conf));
	(void)memset(conf, 0, sizeof(*conf));

	conf->dcid = sys_cpu_to_le16(BR_CHAN(chan)->tx.cid);
	/* Set the ident for the signaling request */
	BR_CHAN(chan)->ident = hdr->ident;
	/*
	 * Add MTU option if app set non default BR/EDR L2CAP MTU,
	 * otherwise sent empty configuration data meaning default MTU
	 * to be used.
	 */
	if (BR_CHAN(chan)->rx.mtu != L2CAP_BR_DEFAULT_MTU) {
		l2cap_br_conf_add_mtu(buf, BR_CHAN(chan)->rx.mtu);
	}

	/* Core Vol 3, Part A, 5.2: a flush timeout other than the default
	 * 0xFFFF has to be specified
	 */
	if (BR_CHAN(chan)->_flush_timeout != 0U) {
		l2cap_br_conf_add_flush_timeout(buf, BR_CHAN(chan)->_flush_timeout);
	}

#if defined(CONFIG_BT_L2CAP_RET_FC)
	if (BR_CHAN(chan)->rx.mode != BT_L2CAP_BR_LINK_MODE_BASIC) {
		struct bt_l2cap_conf_opt_ret_fc ret_fc;
		struct bt_l2cap_conf_opt_fcs fcs;

		ret_fc.mode = BR_CHAN(chan)->rx.mode;
		ret_fc.tx_windows_size = BR_CHAN(chan)->rx.max_window;
		ret_fc.max_transmit = BR_CHAN(chan)->rx.max_transmit;
		ret_fc.retransmission_timeout = sys_cpu_to_le16(BR_CHAN(chan)->rx.ret_timeout);
		ret_fc.monitor_timeout = sys_cpu_to_le16(BR_CHAN(chan)->rx.monitor_timeout);
		ret_fc.mps = sys_cpu_to_le16(BR_CHAN(chan)->rx.mps);
		l2cap_br_conf_add_ret_fc(buf, &ret_fc);

		fcs.type = BR_CHAN(chan)->rx.fcs;
		if (fcs.type == BT_L2CAP_FCS_TYPE_NO) {
			l2cap_br_conf_add_fcs(buf, &fcs);
		}

		if (BR_CHAN(chan)->rx.extended_control &&
		    ((BR_CHAN(chan)->rx.mode == BT_L2CAP_BR_LINK_MODE_ERET) ||
		     (BR_CHAN(chan)->rx.mode == BT_L2CAP_BR_LINK_MODE_STREAM))) {
			struct bt_l2cap_conf_opt_ext_win_size ext_win_size;

			if (BR_CHAN(chan)->rx.mode == BT_L2CAP_BR_LINK_MODE_STREAM) {
				ext_win_size.max_windows_size = 0;
			} else {
				ext_win_size.max_windows_size =
					sys_cpu_to_le16(BR_CHAN(chan)->rx.max_window);
			}
			l2cap_br_conf_add_ext_win_size(buf, &ext_win_size);
		}
	}
#endif /* CONFIG_BT_L2CAP_RET_FC */

	hdr->len = sys_cpu_to_le16(buf->len - sizeof(*hdr));

	/*
	 * TODO:
	 * might be needed to start tracking number of configuration iterations
	 * on both directions
	 */
	(void)l2cap_br_chan_send_req(BR_CHAN(chan), buf, L2CAP_BR_CFG_TIMEOUT);
}

/* A channel at this level never waits for a security procedure: that would have raised it */
static bool l2cap_br_chan_waits_for_features(struct bt_l2cap_chan *chan)
{
	return (BR_CHAN(chan)->state == BT_L2CAP_CONNECTING) &&
	       (BR_CHAN(chan)->required_sec_level == BT_SECURITY_L1) &&
	       atomic_test_bit(BR_CHAN(chan)->flags, L2CAP_FLAG_CONN_PENDING);
}

enum l2cap_br_conn_security_result {
	L2CAP_CONN_SECURITY_PASSED,
	L2CAP_CONN_SECURITY_REJECT,
	L2CAP_CONN_SECURITY_PENDING
};

/*
 * Security helper against channel connection.
 * Returns L2CAP_CONN_SECURITY_PASSED if:
 * - existing security on link is applicable for requested PSM in connection,
 * - legacy (non SSP) devices connecting with low security requirements,
 * Returns L2CAP_CONN_SECURITY_PENDING if:
 * - authentication is already in progress or was started for the channel,
 * - a channel at low security level needs the remote's features, which are not known yet.
 * Returns L2CAP_CONN_SECURITY_REJECT if:
 * - bt_conn_set_security API returns an error other than -EBUSY,
 * - Or, the ACL connection has been encrypted, the security level of link key cannot be upgraded,
 *   and the security level is less than the required security level.
 */

static enum l2cap_br_conn_security_result
l2cap_br_conn_security(struct bt_conn *conn, struct bt_l2cap_chan *chan, const uint16_t psm)
{
	int check;
	struct bt_l2cap_br_chan *br_chan = BR_CHAN(chan);
	enum l2cap_br_conn_security_result result;
	bt_security_t required_sec_level;

	/* For SDP PSM there's no need to change existing security on link */
	if (br_chan->required_sec_level == BT_SECURITY_L0) {
		return L2CAP_CONN_SECURITY_PASSED;
	}

	/*
	 * Only the remote's features tell whether this level needs encryption. The lock keeps
	 * bt_l2cap_br_remote_features_done() from running between the test and the flag.
	 */
	if ((br_chan->required_sec_level == BT_SECURITY_L1) && (conn->encrypt == 0U)) {
		bool must_wait;

		k_sched_lock();

		must_wait = !atomic_test_bit(conn->flags, BT_CONN_BR_FEATURES_DONE);
		if (must_wait) {
			atomic_set_bit(br_chan->flags, L2CAP_FLAG_CONN_PENDING);
		}

		k_sched_unlock();

		if (must_wait) {
			return L2CAP_CONN_SECURITY_PENDING;
		}
	}

	/*
	 * No link key needed for legacy devices (pre 2.1) and when low security
	 * level is required.
	 */
	if (br_chan->required_sec_level == BT_SECURITY_L1 && !BT_FEAT_HOST_SSP(conn->br.features)) {
		return L2CAP_CONN_SECURITY_PASSED;
	}

	switch (br_chan->required_sec_level) {
	case BT_SECURITY_L4:
	case BT_SECURITY_L3:
	case BT_SECURITY_L2:
		break;
	default:
		/*
		 * For non SDP PSM connections GAP's Security Mode 4 requires at
		 * least unauthenticated link key and enabled encryption if
		 * remote supports SSP before any L2CAP CoC traffic. So preset
		 * local to MEDIUM security to trigger it if needed.
		 */
		if (BT_FEAT_HOST_SSP(conn->br.features)) {
			br_chan->required_sec_level = BT_SECURITY_L2;
		}
		break;
	}

	if (conn->sec_level < br_chan->required_sec_level && conn->encrypt && conn->br.link_key &&
	    (conn->br.link_key->flags & BT_LINK_KEY_AUTHENTICATED)) {
		/*
		 * If the ACL link has been encrypted and it has a authenticated link key, it means
		 * the pairing procedure has been done. And the security level of the link key can
		 * not be upgraded. In this case, if `conn->sec_level` is less than the required
		 * security level of the L2CAP channel, reject the L2CAP conn request.
		 */
		return L2CAP_CONN_SECURITY_REJECT;
	}

	required_sec_level = br_chan->required_sec_level;

	/*
	 * Publish the wait before bt_workq can handle a security result after -EBUSY.
	 * If a new HCI request blocks, recheck the link once it returns.
	 */
	k_sched_lock();
	check = bt_conn_set_security(conn, required_sec_level);
	if (conn->state != BT_CONN_CONNECTED || (check != 0 && check != -EBUSY)) {
		result = L2CAP_CONN_SECURITY_REJECT;
	} else if (conn->sec_level >= required_sec_level) {
		/*
		 * Check case when on existing connection security level already covers
		 * channel (service) security requirements against link security and
		 * bt_conn_set_security API returns 0 what implies also there was no
		 * need to trigger authentication.
		 */
		result = L2CAP_CONN_SECURITY_PASSED;
	} else if (check == -EBUSY || atomic_test_bit(conn->flags, BT_CONN_BR_PAIRING)) {
		atomic_set_bit(br_chan->flags, L2CAP_FLAG_CONN_PENDING);
		atomic_set_bit(br_chan->flags, L2CAP_FLAG_CONN_WAIT_PAIRING);
		/* Simple Pairing Complete need not be followed by Encryption Change. */
		bt_work_schedule(&br_chan->rtx_work, L2CAP_BR_CONN_TIMEOUT);
		result = L2CAP_CONN_SECURITY_PENDING;
	} else if (conn->required_sec_level >= required_sec_level) {
		/*
		 * It means local host just sent HCI authentication command to start
		 * procedure to increase link security since service/profile requires
		 * that.
		 *
		 * General Bonding refers to the process of performing bonding
		 * during connection setup or channel establishment procedures
		 * as a precursor to accessing a service.
		 * For current case, it is dedicated bonding.
		 */
		atomic_set_bit(conn->flags, BT_CONN_BR_GENERAL_BONDING);
		atomic_set_bit(br_chan->flags, L2CAP_FLAG_CONN_PENDING);
		result = L2CAP_CONN_SECURITY_PENDING;
	} else {
		/* The procedure ended without reaching the level */
		result = L2CAP_CONN_SECURITY_REJECT;
	}

	k_sched_unlock();

	return result;
}

static void l2cap_br_conn_rsp_sent_cb(struct bt_conn *conn, void *user_data, int err)
{
	uint16_t scid = POINTER_TO_UINT(user_data);
	struct bt_l2cap_chan *chan;

	chan = bt_l2cap_br_lookup_tx_cid(conn, scid);
	if (!chan) {
		return;
	}

	/* Check whether the ACL connection needs to be disconnected. */
	if (atomic_test_and_clear_bit(BR_CHAN(chan)->flags, L2CAP_FLAG_DISCONNECT_ACL)) {
		bt_conn_disconnect(conn, BT_HCI_ERR_AUTH_FAIL);
	}
}

static int l2cap_br_send_conn_rsp(struct bt_l2cap_br *l2cap, uint16_t scid, uint16_t dcid,
				  uint8_t ident, uint16_t result, uint16_t status)
{
	struct bt_conn *conn = l2cap->chan.chan.conn;
	struct net_buf *buf;
	struct bt_l2cap_conn_rsp *rsp;
	struct bt_l2cap_sig_hdr *hdr;
	int err;

	buf = l2cap_br_get_allocated_buf(l2cap);
	__ASSERT(buf != NULL, "No buffers to send conn rsp");

	hdr = net_buf_add(buf, sizeof(*hdr));
	hdr->code = BT_L2CAP_CONN_RSP;
	hdr->ident = ident;
	hdr->len = sys_cpu_to_le16(sizeof(*rsp));

	rsp = net_buf_add(buf, sizeof(*rsp));
	rsp->dcid = sys_cpu_to_le16(dcid);
	rsp->scid = sys_cpu_to_le16(scid);
	rsp->result = sys_cpu_to_le16(result);
	rsp->status = sys_cpu_to_le16(status);

	err = bt_l2cap_br_send_cb(conn, BT_L2CAP_CID_BR_SIG, buf, l2cap_br_conn_rsp_sent_cb,
				 UINT_TO_POINTER(scid));
	if (err != 0) {
		net_buf_unref(buf);
	}

	return err;
}

static int l2cap_br_conn_req_reply(struct bt_l2cap_br *l2cap, struct bt_l2cap_chan *chan,
				   uint16_t result)
{
	uint16_t status = BT_L2CAP_CS_NO_INFO;
	int err;

	if ((result == BT_L2CAP_BR_PENDING) && !l2cap_br_chan_waits_for_features(chan)) {
		status = BT_L2CAP_CS_AUTHEN_PEND;
	}

	err = l2cap_br_send_conn_rsp(l2cap, BR_CHAN(chan)->tx.cid, BR_CHAN(chan)->rx.cid,
				    BR_CHAN(chan)->ident, result, status);
	if (err == 0) {
		BR_CHAN(chan)->ident = 0U;
	}

	return err;
}

static void l2cap_br_chan_cleanup_tx(struct bt_l2cap_br_chan *br_chan)
{
	cancel_data_ready(br_chan);

	/* Remove buffers on the PDU TX queue. */
	while (chan_has_data(br_chan)) {
		const sys_snode_t *tx_buf = sys_slist_get(&br_chan->_pdu_tx_queue);

		struct net_buf *buf = CONTAINER_OF(tx_buf, struct net_buf, node);

		net_buf_unref(buf);
	}
}

static void l2cap_br_chan_del_now(struct bt_l2cap_chan *chan)
{
	const struct bt_l2cap_chan_ops *ops = chan->ops;
	struct bt_l2cap_br_chan *br_chan = CONTAINER_OF(chan, struct bt_l2cap_br_chan, chan);

	LOG_DBG("conn %p chan %p", chan->conn, chan);

	if (chan->conn == NULL) {
		goto destroy;
	}

	l2cap_br_chan_cleanup_tx(br_chan);

	if (ops->disconnected) {
		ops->disconnected(chan);
	}

	chan->conn = NULL;

destroy:
#if defined(CONFIG_BT_L2CAP_DYNAMIC_CHANNEL)
	/* Reset internal members of common channel */
	bt_l2cap_br_chan_set_state(chan, BT_L2CAP_DISCONNECTED);
	BR_CHAN(chan)->psm = 0U;
	if (L2CAP_BR_CID_IS_DYN(BR_CHAN(chan)->rx.cid)) {
		BR_CHAN(chan)->rx.cid = 0U;
	}
#endif
	if (chan->destroy) {
		chan->destroy(chan);
	}

	if (ops->released) {
		ops->released(chan);
	}
}

static sys_slist_t br_pending_delete = SYS_SLIST_STATIC_INIT(&br_pending_delete);
static struct k_spinlock br_pending_delete_lock;

static void l2cap_br_delete_work(struct k_work *work)
{
	ARG_UNUSED(work);

	while (true) {
		k_spinlock_key_t key = k_spin_lock(&br_pending_delete_lock);
		sys_snode_t *node = sys_slist_get(&br_pending_delete);
		struct bt_l2cap_chan *chan;
		struct bt_conn *conn;

		k_spin_unlock(&br_pending_delete_lock, key);
		if (node == NULL) {
			return;
		}

		chan = CONTAINER_OF(node, struct bt_l2cap_chan, node);
		conn = chan->conn;
		/* Wait through the kernel's handler epilogue before either callback. */
		l2cap_br_chan_cancel_work(BR_CHAN(chan));
		l2cap_br_chan_del_now(chan);
		if (conn != NULL) {
			bt_conn_unref(conn);
		}
	}
}

static K_WORK_DEFINE(br_delete_work, l2cap_br_delete_work);

static bool l2cap_br_work_is_current(struct k_work_delayable *work)
{
	return work->work.queue != NULL && work->work.queue->thread_id == k_current_get() &&
	       (k_work_busy_get(&work->work) & K_WORK_RUNNING) != 0;
}

void bt_l2cap_br_chan_del(struct bt_l2cap_chan *chan)
{
	struct bt_l2cap_br_chan *br_chan = BR_CHAN(chan);
	bool defer = l2cap_br_work_is_current(&br_chan->rtx_work) ||
		     l2cap_br_work_is_current(&br_chan->retry_work);

#if defined(CONFIG_BT_L2CAP_RET_FC)
	defer = defer || l2cap_br_work_is_current(&br_chan->ret_work) ||
		l2cap_br_work_is_current(&br_chan->monitor_work);
#endif

	if (defer) {
		k_spinlock_key_t key;
		int err;

		l2cap_br_chan_cancel_work(br_chan);
		if (chan->conn != NULL) {
			l2cap_br_chan_cleanup_tx(br_chan);
		}

		key = k_spin_lock(&br_pending_delete_lock);
		/* Keep the embedded work alive through the kernel's handler epilogue.
		 * The independent worker synchronizes cancellation before released().
		 * Channel deletion callers have already removed chan from the ACL list.
		 */
		if (!sys_slist_find(&br_pending_delete, &chan->node, NULL)) {
			if (chan->conn != NULL) {
				struct bt_conn *conn = bt_conn_ref(chan->conn);

				__ASSERT_NO_MSG(conn != NULL);
				ARG_UNUSED(conn);
			}
			sys_slist_append(&br_pending_delete, &chan->node);
		}
		k_spin_unlock(&br_pending_delete_lock, key);

		err = bt_work_submit(&br_delete_work);
		if (err < 0) {
			LOG_ERR("Failed to submit channel deletion (%d)", err);
		}
		return;
	}

	l2cap_br_chan_del_now(chan);
}

static void l2cap_br_config_req(struct bt_l2cap_br *l2cap, struct bt_l2cap_chan *chan)
{
	bool init;

	if (BR_CHAN(chan)->state != BT_L2CAP_CONFIG) {
		return;
	}

	if (!l2cap_br_allocate_buf(l2cap)) {
		LOG_WRN("No buffers for config req");
		atomic_set_bit(BR_CHAN(chan)->flags, L2CAP_FLAG_CONN_CONF_REQ);
		bt_work_schedule(&BR_CHAN(chan)->retry_work, L2CAP_BR_RETRY_INTERVAL);
		return;
	}

	/* `init` will be set to false if L2CAP_FLAG_CONN_CONF_REQ_RETRY has been set */
	init = !atomic_test_and_clear_bit(BR_CHAN(chan)->flags, L2CAP_FLAG_CONN_CONF_REQ_RETRY);

	l2cap_br_conf(l2cap, chan, init);
	l2cap_br_drop_allocated_buf(l2cap);
}

static void l2cap_br_conn_req(struct bt_l2cap_br *l2cap, uint8_t ident,
			      struct net_buf *buf)
{
	struct bt_conn *conn = l2cap->chan.chan.conn;
	struct bt_l2cap_chan *chan;
	struct bt_l2cap_server *server;
	struct bt_l2cap_conn_req *req = (void *)buf->data;
	uint16_t psm, scid, result;
	struct bt_l2cap_br_chan *br_chan;

	if (buf->len < sizeof(*req)) {
		LOG_ERR("Too small L2CAP conn req packet size");
		return;
	}

	psm = sys_le16_to_cpu(req->psm);
	scid = sys_le16_to_cpu(req->scid);

	LOG_DBG("psm 0x%02x scid 0x%04x", psm, scid);

	/* Check if there is a server registered */
	server = l2cap_br_server_lookup_psm(psm);
	if (!server) {
		result = BT_L2CAP_BR_ERR_PSM_NOT_SUPP;
		goto no_chan;
	}

	/*
	 * Report security violation for non SDP channel without encryption when
	 * remote supports SSP.
	 */
	if (server->sec_level != BT_SECURITY_L0 &&
	    BT_FEAT_HOST_SSP(conn->br.features) && !conn->encrypt) {
		result = BT_L2CAP_BR_ERR_SEC_BLOCK;
		goto no_chan;
	}

	if (!L2CAP_BR_CID_IS_DYN(scid)) {
		result = BT_L2CAP_BR_ERR_INVALID_SCID;
		goto no_chan;
	}

	chan = bt_l2cap_br_lookup_tx_cid(conn, scid);
	if (chan) {
		/*
		 * we have a chan here but this is due to SCID being already in
		 * use so it is not channel we are suppose to pass to
		 * l2cap_br_conn_req_reply as wrong DCID would be used
		 */
		result = BT_L2CAP_BR_ERR_SCID_IN_USE;
		goto no_chan;
	}

	/*
	 * Request server to accept the new connection and allocate the
	 * channel. If no free channels available for PSM server reply with
	 * proper result and quit since chan pointer is uninitialized then.
	 */
	if (server->accept(conn, server, &chan) < 0) {
		result = BT_L2CAP_BR_ERR_NO_RESOURCES;
		goto no_chan;
	}

	br_chan = BR_CHAN(chan);
	br_chan->required_sec_level = server->sec_level;
	br_chan->psm = psm;

	if (!l2cap_br_chan_add(conn, chan, l2cap_br_chan_destroy)) {
		/* Give the channel the server just accepted back to it,
		 * following the normal channel lifecycle so that the server
		 * knows the channel object is no longer in use.
		 */
		bt_l2cap_br_chan_del(chan);
		result = BT_L2CAP_BR_ERR_NO_RESOURCES;
		goto no_chan;
	}

	BR_CHAN(chan)->tx.cid = scid;
	br_chan->ident = ident;
	bt_l2cap_br_chan_set_state(chan, BT_L2CAP_CONNECTING);
	atomic_set_bit(BR_CHAN(chan)->flags, L2CAP_FLAG_CONN_ACCEPTOR);

#if !CONFIG_BT_L2CAP_RET_FC
	/* Disable fragmentation of l2cap rx pdu */
	BR_CHAN(chan)->rx.mtu = MIN(BR_CHAN(chan)->rx.mtu, BT_L2CAP_RX_MTU);
#endif /* CONFIG_BT_L2CAP_RET_FC */

	switch (l2cap_br_conn_security(conn, chan, psm)) {
	case L2CAP_CONN_SECURITY_PENDING:
		result = BT_L2CAP_BR_PENDING;
		break;
	case L2CAP_CONN_SECURITY_PASSED:
		result = BT_L2CAP_BR_SUCCESS;
		break;
	case L2CAP_CONN_SECURITY_REJECT:
	default:
		result = BT_L2CAP_BR_ERR_SEC_BLOCK;
		/* Set disconnect ACL flag. */
		atomic_set_bit(BR_CHAN(chan)->flags, L2CAP_FLAG_DISCONNECT_ACL);
		break;
	}
	/* Reply on connection request as acceptor */
	(void)l2cap_br_conn_req_reply(l2cap, chan, result);

	if (result != BT_L2CAP_BR_SUCCESS) {
		/* Disconnect link when security rules were violated */
		if (result == BT_L2CAP_BR_ERR_SEC_BLOCK) {
			/*
			 * Disconnect the ACL after the packet of response has been sent.
			 * The `L2CAP_FLAG_DISCONNECT_ACL` is used to flag whether ACL disconnect
			 * request needs to be sent when the L2CAP conn rsp sent out callback is
			 * triggered.
			 */
		} else if (result == BT_L2CAP_BR_PENDING) {
			/* Recover the ident when conn is pending */
			br_chan->ident = ident;
		}

		return;
	}

	bt_l2cap_br_chan_set_state(chan, BT_L2CAP_CONFIG);
	l2cap_br_config_req(l2cap, chan);
	return;

no_chan:
	(void)l2cap_br_send_conn_rsp(l2cap, scid, 0, ident, result, BT_L2CAP_CS_NO_INFO);
}

#define L2CAP_QOS_TOKEN_RATE_DEFAULT        0x00000000
#define L2CAP_QOS_TOKEN_BUCKET_SIZE_DEFAULT 0x00000000
#define L2CAP_QOS_PEAK_BANDWIDTH_DEFAULT    0x00000000
#define L2CAP_QOS_LATENCY_DEFAULT           0xffffffff
#define L2CAP_QOS_DELAY_DEFAULT             0xffffffff

static uint16_t l2cap_br_conf_rsp_opt_mtu(struct bt_l2cap_chan *chan, struct net_buf *buf,
					  size_t len)
{
	uint16_t mtu, result = BT_L2CAP_CONF_SUCCESS;
	struct bt_l2cap_conf_opt_mtu *opt_mtu;

	/* Core 4.2 [Vol 3, Part A, 5.1] MTU payload length */
	if (len != sizeof(*opt_mtu)) {
		LOG_ERR("Proposed MTU length %zu invalid", len);
		result = BT_L2CAP_CONF_REJECT;
		goto done;
	}

	opt_mtu = (struct bt_l2cap_conf_opt_mtu *)buf->data;

	mtu = sys_le16_to_cpu(opt_mtu->mtu);
	if (mtu < L2CAP_BR_MIN_MTU) {
		result = BT_L2CAP_CONF_REJECT;
		opt_mtu->mtu = sys_cpu_to_le16(BR_CHAN(chan)->rx.mtu);
		LOG_WRN("Proposed MTU %u invalid", mtu);
		goto done;
	}

	if (mtu < BR_CHAN(chan)->rx.mtu) {
		BR_CHAN(chan)->rx.mtu = mtu;
	} else if (mtu > BR_CHAN(chan)->rx.mtu) {
		LOG_WRN("Proposed MTU is more than given value (%u > %u)", mtu,
			BR_CHAN(chan)->rx.mtu);
		result = BT_L2CAP_CONF_REJECT;
		goto done;
	} else {
		LOG_WRN("Proposed MTU is the same as given value (%u == %u)", mtu,
			BR_CHAN(chan)->rx.mtu);
	}

	LOG_DBG("rx MTU %u", BR_CHAN(chan)->rx.mtu);
done:
	return result;
}

static uint16_t l2cap_br_conf_rsp_opt_flush_timeout(struct bt_l2cap_chan *chan, struct net_buf *buf,
						    size_t len)
{
	uint16_t result = BT_L2CAP_CONF_SUCCESS;
	struct bt_l2cap_conf_opt_flush_timeout *opt_to;

	if (len != sizeof(*opt_to)) {
		LOG_ERR("qos frame length %zu invalid", len);
		result = BT_L2CAP_CONF_REJECT;
		goto done;
	}

	opt_to = (struct bt_l2cap_conf_opt_flush_timeout *)buf->data;

	LOG_DBG("Flash timeout %u", opt_to->timeout);

	opt_to->timeout = sys_le16_to_cpu(opt_to->timeout);

	if (opt_to->timeout == 0) {
		/* 0 is illegal value */
		LOG_ERR("Flush timeout cannot be 0");
		result = BT_L2CAP_CONF_REJECT;
		goto done;
	}

	/* For tx, only the flush timeout of the request is supported, which
	 * is 0xFFFF (infinite amount of retransmissions) if it had none
	 */
	if (BR_CHAN(chan)->_flush_timeout != 0U) {
		if (opt_to->timeout != BR_CHAN(chan)->_flush_timeout) {
			result = BT_L2CAP_CONF_UNACCEPT;
		}
	} else if (opt_to->timeout != L2CAP_BR_FLUSH_TIMEOUT_INFINITE) {
		result = BT_L2CAP_CONF_UNACCEPT;
	}

done:
	return result;
}

static uint16_t l2cap_br_conf_rsp_opt_qos(struct bt_l2cap_chan *chan, struct net_buf *buf,
					  size_t len)
{
	uint16_t result = BT_L2CAP_CONF_SUCCESS;
	struct bt_l2cap_conf_opt_qos *opt_qos;
	struct bt_l2cap_chan *chan_sig;
	struct bt_l2cap_br *br_chan_sig;

	chan_sig = bt_l2cap_br_lookup_rx_cid(chan->conn, BT_L2CAP_CID_BR_SIG);
	if (!chan_sig) {
		LOG_WRN("Ignoring data for unknown channel ID 0x%04x", BT_L2CAP_CID_BR_SIG);
		result = BT_L2CAP_CONF_REJECT;
		goto done;
	}

	br_chan_sig = CONTAINER_OF(chan_sig, struct bt_l2cap_br, chan.chan);
	if (((br_chan_sig->info_feat_mask & L2CAP_FEAT_QOS_MASK) == 0) ||
	    ((L2CAP_EXTENDED_FEAT_MASK & L2CAP_FEAT_QOS_MASK) == 0)) {
		LOG_WRN("Unsupported extended flow spec");
		result = BT_L2CAP_CONF_REJECT;
		goto done;
	}

	if (len != sizeof(*opt_qos)) {
		LOG_ERR("qos frame length %zu invalid", len);
		result = BT_L2CAP_CONF_REJECT;
		goto done;
	}

	opt_qos = (struct bt_l2cap_conf_opt_qos *)buf->data;

	LOG_DBG("QOS Type %u", opt_qos->service_type);

	if (opt_qos->service_type == BT_L2CAP_QOS_TYPE_GUARANTEED) {
		result = BT_L2CAP_CONF_UNACCEPT;
		/* Set to default value */
		opt_qos->flags = 0x00;
		/* do not care */
		opt_qos->token_rate = sys_cpu_to_le32(L2CAP_QOS_TOKEN_RATE_DEFAULT);
		/* no token bucket is needed */
		opt_qos->token_bucket_size = sys_cpu_to_le32(L2CAP_QOS_TOKEN_BUCKET_SIZE_DEFAULT);
		/* do not care */
		opt_qos->peak_bandwidth = sys_cpu_to_le32(L2CAP_QOS_PEAK_BANDWIDTH_DEFAULT);
		/* do not care */
		opt_qos->latency = sys_cpu_to_le32(L2CAP_QOS_LATENCY_DEFAULT);
		/* do not care */
		opt_qos->delay_variation = sys_cpu_to_le32(L2CAP_QOS_DELAY_DEFAULT);
	}

done:
	return result;
}

#if defined(CONFIG_BT_L2CAP_RET_FC)
static uint16_t l2cap_br_conf_rsp_opt_ret_fc(struct bt_l2cap_chan *chan, struct net_buf *buf,
					     size_t len)
{
	uint16_t result = BT_L2CAP_CONF_UNACCEPT;
	struct bt_l2cap_conf_opt_ret_fc *opt_ret_fc;
	struct bt_l2cap_br_chan *br_chan;
	struct bt_l2cap_chan *chan_sig;
	struct bt_l2cap_br *br_chan_sig;
	bool accept = true;

	if (len != sizeof(*opt_ret_fc)) {
		LOG_ERR("ret_fc frame length %zu invalid", len);
		result = BT_L2CAP_CONF_REJECT;
		goto done;
	}

	chan_sig = bt_l2cap_br_lookup_rx_cid(chan->conn, BT_L2CAP_CID_BR_SIG);
	if (!chan_sig) {
		LOG_WRN("Ignoring data for unknown channel ID 0x%04x", BT_L2CAP_CID_BR_SIG);
		result = BT_L2CAP_CONF_REJECT;
		goto done;
	}

	br_chan_sig = CONTAINER_OF(chan_sig, struct bt_l2cap_br, chan.chan);

	opt_ret_fc = (struct bt_l2cap_conf_opt_ret_fc *)buf->data;

	LOG_DBG("ret_fc mode %u", opt_ret_fc->mode);

	br_chan = BR_CHAN(chan);

	if (opt_ret_fc->mode != br_chan->rx.mode) {
		if (br_chan->rx.optional) {
			br_chan->rx.mode = opt_ret_fc->mode;
		} else {
			opt_ret_fc->mode = br_chan->rx.mode;
			accept = false;
		}
	}

	if (opt_ret_fc->mode != BT_L2CAP_BR_LINK_MODE_BASIC) {
		if (sys_le16_to_cpu(opt_ret_fc->mps) < br_chan->rx.mps) {
			br_chan->rx.mps = sys_le16_to_cpu(opt_ret_fc->mps);
		} else {
			opt_ret_fc->mps = sys_cpu_to_le16(br_chan->rx.mps);
		}

		if ((opt_ret_fc->mode == BT_L2CAP_BR_LINK_MODE_RET) ||
		    (opt_ret_fc->mode == BT_L2CAP_BR_LINK_MODE_FC)) {
			if ((opt_ret_fc->tx_windows_size < 1) ||
			    (opt_ret_fc->tx_windows_size > 32)) {
				opt_ret_fc->tx_windows_size = CONFIG_BT_L2CAP_MAX_WINDOW_SIZE;
				accept = false;
			}

			if (opt_ret_fc->max_transmit < 1) {
				opt_ret_fc->max_transmit = 1;
				accept = false;
			}
		}

		if (opt_ret_fc->mode == BT_L2CAP_BR_LINK_MODE_ERET) {
			if ((opt_ret_fc->tx_windows_size < 1) ||
			    (opt_ret_fc->tx_windows_size > 63)) {
				opt_ret_fc->tx_windows_size = CONFIG_BT_L2CAP_MAX_WINDOW_SIZE;
				accept = false;
			}
		}

		opt_ret_fc->retransmission_timeout =
			sys_cpu_to_le16(CONFIG_BT_L2CAP_BR_RET_TIMEOUT);
		opt_ret_fc->monitor_timeout = sys_cpu_to_le16(CONFIG_BT_L2CAP_BR_MONITOR_TIMEOUT);

		if (opt_ret_fc->tx_windows_size > CONFIG_BT_L2CAP_MAX_WINDOW_SIZE) {
			opt_ret_fc->tx_windows_size =
				sys_cpu_to_le16(CONFIG_BT_L2CAP_MAX_WINDOW_SIZE);
		}

		if (!accept) {
			goto done;
		}

		br_chan->rx.ret_timeout = CONFIG_BT_L2CAP_BR_RET_TIMEOUT;
		br_chan->rx.monitor_timeout = CONFIG_BT_L2CAP_BR_MONITOR_TIMEOUT;
		br_chan->rx.max_transmit = opt_ret_fc->max_transmit;
		br_chan->rx.max_window = sys_le16_to_cpu(opt_ret_fc->tx_windows_size);
		br_chan->rx.mps = sys_le16_to_cpu(opt_ret_fc->mps);

		if ((opt_ret_fc->mode == BT_L2CAP_BR_LINK_MODE_RET) ||
		    (opt_ret_fc->mode == BT_L2CAP_BR_LINK_MODE_FC)) {
			/*
			 * Bluetooth Core specification Version 6.0 | Vol 3, Part A, section 5.4.
			 *
			 * In Retransmission mode and Flow Control mode this parameter should be
			 * negotiated to reflect the buffer sizes allocated for the connection on
			 * both sides.
			 */
			br_chan->tx.max_window = br_chan->rx.max_window;
		}
	}

	if (!accept) {
		goto done;
	}

	result = BT_L2CAP_CONF_SUCCESS;

done:
	return result;
}

static uint16_t l2cap_br_conf_rsp_opt_fcs(struct bt_l2cap_chan *chan, struct net_buf *buf,
					  size_t len)
{
	uint16_t result = BT_L2CAP_CONF_SUCCESS;
	struct bt_l2cap_conf_opt_fcs *opt_fcs;
	struct bt_l2cap_br_chan *br_chan;

	if (len != sizeof(*opt_fcs)) {
		LOG_ERR("fcs frame length %zu invalid", len);
		result = BT_L2CAP_CONF_REJECT;
		goto done;
	}

	opt_fcs = (struct bt_l2cap_conf_opt_fcs *)buf->data;

	LOG_DBG("FCS type %u", opt_fcs->type);

	if ((opt_fcs->type != BT_L2CAP_FCS_TYPE_NO) && (opt_fcs->type != BT_L2CAP_FCS_TYPE_16BIT)) {
		LOG_ERR("fcs type %u invalid", opt_fcs->type);
		result = BT_L2CAP_CONF_REJECT;
		goto done;
	}

	br_chan = BR_CHAN(chan);

	switch (br_chan->rx.mode) {
	case BT_L2CAP_BR_LINK_MODE_BASIC:
		result = BT_L2CAP_CONF_REJECT;
		goto done;
	case BT_L2CAP_BR_LINK_MODE_RET:
		__fallthrough;
	case BT_L2CAP_BR_LINK_MODE_FC:
		LOG_ERR("fcs opt is mandatory in mode %u", br_chan->rx.mode);
		if (opt_fcs->type != BT_L2CAP_BR_FCS_16BIT) {
			result = BT_L2CAP_CONF_UNACCEPT;
			opt_fcs->type = BT_L2CAP_BR_FCS_16BIT;
			br_chan->rx.fcs = opt_fcs->type;
			goto done;
		}
		break;
	case BT_L2CAP_BR_LINK_MODE_ERET:
		__fallthrough;
	case BT_L2CAP_BR_LINK_MODE_STREAM:
		br_chan->rx.fcs = opt_fcs->type;
		break;
	default:
		/* Should not have been here */
		LOG_ERR("Unknown mode %u", br_chan->rx.mode);
		break;
	}

done:
	return result;
}

#define L2CAP_EXT_FLOW_SPEC_SDU_DEFAULT 0xffff
#define L2CAP_EXT_FLOW_SPEC_DEFAULT     0xffffffff

static uint16_t l2cap_br_conf_rsp_opt_ext_flow_spec(struct bt_l2cap_chan *chan, struct net_buf *buf,
						    size_t len)
{
	uint16_t result = BT_L2CAP_CONF_SUCCESS;
	struct bt_l2cap_conf_opt_ext_flow_spec *ext_flow_spec;
	struct bt_l2cap_br_chan *br_chan;

	if (len != sizeof(*ext_flow_spec)) {
		LOG_ERR("fcs frame length %zu invalid", len);
		result = BT_L2CAP_CONF_REJECT;
		goto done;
	}

	ext_flow_spec = (struct bt_l2cap_conf_opt_ext_flow_spec *)buf->data;

	LOG_DBG("Ext Flow Spec %u %u %u %u %u %u", ext_flow_spec->identifier,
		ext_flow_spec->service_type, ext_flow_spec->sdu,
		ext_flow_spec->sdu_inter_arrival_time, ext_flow_spec->access_latency,
		ext_flow_spec->flush_timeout);

	br_chan = BR_CHAN(chan);

	/* Set to default value */
	result = BT_L2CAP_CONF_UNACCEPT;
	ext_flow_spec->identifier = 0x01;
	ext_flow_spec->service_type = 0x01;
	ext_flow_spec->sdu = sys_cpu_to_le16(L2CAP_EXT_FLOW_SPEC_SDU_DEFAULT);
	ext_flow_spec->sdu_inter_arrival_time = sys_cpu_to_le32(L2CAP_EXT_FLOW_SPEC_DEFAULT);
	ext_flow_spec->access_latency = sys_cpu_to_le32(L2CAP_EXT_FLOW_SPEC_DEFAULT);
	ext_flow_spec->flush_timeout = sys_cpu_to_le32(L2CAP_EXT_FLOW_SPEC_DEFAULT);

done:
	return result;
}

static uint16_t l2cap_br_conf_rsp_opt_ext_win_size(struct bt_l2cap_chan *chan, struct net_buf *buf,
						   size_t len)
{
	uint16_t result = BT_L2CAP_CONF_SUCCESS;
	struct bt_l2cap_conf_opt_ext_win_size *opt_ext_win_size;
	struct bt_l2cap_br_chan *br_chan;
	uint16_t win_size;

	if (len != sizeof(*opt_ext_win_size)) {
		LOG_ERR("fcs frame length %zu invalid", len);
		result = BT_L2CAP_CONF_REJECT;
		goto done;
	}

	opt_ext_win_size = (struct bt_l2cap_conf_opt_ext_win_size *)buf->data;
	win_size = sys_le16_to_cpu(opt_ext_win_size->max_windows_size);

	LOG_DBG("EXT Win Size value %u", win_size);

	br_chan = BR_CHAN(chan);

	switch (br_chan->rx.mode) {
	case BT_L2CAP_BR_LINK_MODE_BASIC:
		__fallthrough;
	case BT_L2CAP_BR_LINK_MODE_RET:
		__fallthrough;
	case BT_L2CAP_BR_LINK_MODE_FC:
		/* ignore */
		LOG_WRN("Ignored by mode %u", br_chan->rx.mode);
		break;
	case BT_L2CAP_BR_LINK_MODE_ERET:
		if ((win_size < 1) || (win_size > CONFIG_BT_L2CAP_MAX_WINDOW_SIZE)) {
			/* Set to default value */
			opt_ext_win_size->max_windows_size =
				sys_cpu_to_le16(CONFIG_BT_L2CAP_MAX_WINDOW_SIZE);
			result = BT_L2CAP_CONF_UNACCEPT;
			goto done;
		}

		br_chan->tx.extended_control = true;
		br_chan->tx.max_window = win_size;
		break;
	case BT_L2CAP_BR_LINK_MODE_STREAM:
		if (win_size) {
			result = BT_L2CAP_CONF_UNACCEPT;
			opt_ext_win_size->max_windows_size = 0;
			goto done;
		}
		br_chan->tx.extended_control = true;
		break;
	default:
		/* Should not have been here */
		LOG_ERR("Unknown mode %u", br_chan->rx.mode);
		break;
	}

done:
	return result;
}
#endif /* CONFIG_BT_L2CAP_RET_FC */

static int l2cap_br_conf_rsp_opt_check(struct bt_l2cap_chan *chan, uint16_t opt_len,
				       struct net_buf *buf)
{
	struct bt_l2cap_conf_opt *opt = NULL;
	uint16_t result = BT_L2CAP_CONF_SUCCESS;
	uint8_t hint;

	if (opt_len > buf->len) {
		return -EINVAL;
	}

	while (opt_len >= sizeof(*opt)) {
		opt = net_buf_pull_mem(buf, sizeof(*opt));

		opt_len -= sizeof(*opt);

		if (opt_len < opt->len) {
			LOG_ERR("Received too short option data");
			return -EINVAL;
		}

		opt_len -= opt->len;

		hint = opt->type & BT_L2CAP_CONF_HINT;
		if (hint) {
			return -EINVAL;
		}

		switch (opt->type & BT_L2CAP_CONF_MASK) {
		case BT_L2CAP_CONF_OPT_MTU:
			/* getting MTU modifies buf internals */
			result = l2cap_br_conf_rsp_opt_mtu(chan, buf, opt->len);
			if (result != BT_L2CAP_CONF_SUCCESS) {
				goto invalid_opt;
			}
			break;
		case BT_L2CAP_CONF_OPT_FLUSH_TIMEOUT:
			result = l2cap_br_conf_rsp_opt_flush_timeout(chan, buf, opt->len);
			if (result != BT_L2CAP_CONF_SUCCESS) {
				goto invalid_opt;
			}
			break;
		case BT_L2CAP_CONF_OPT_QOS:
			result = l2cap_br_conf_rsp_opt_qos(chan, buf, opt->len);
			if (result != BT_L2CAP_CONF_SUCCESS) {
				goto invalid_opt;
			}
			break;
#if defined(CONFIG_BT_L2CAP_RET_FC)
		case BT_L2CAP_CONF_OPT_RET_FC:
			result = l2cap_br_conf_rsp_opt_ret_fc(chan, buf, opt->len);
			if (result != BT_L2CAP_CONF_SUCCESS) {
				goto invalid_opt;
			}
			break;
		case BT_L2CAP_CONF_OPT_FCS:
			result = l2cap_br_conf_rsp_opt_fcs(chan, buf, opt->len);
			if (result != BT_L2CAP_CONF_SUCCESS) {
				goto invalid_opt;
			}
			break;
		case BT_L2CAP_CONF_OPT_EXT_FLOW_SPEC:
			result = l2cap_br_conf_rsp_opt_ext_flow_spec(chan, buf, opt->len);
			if (result != BT_L2CAP_CONF_SUCCESS) {
				goto invalid_opt;
			}
			break;
		case BT_L2CAP_CONF_OPT_EXT_WIN_SIZE:
			result = l2cap_br_conf_rsp_opt_ext_win_size(chan, buf, opt->len);
			if (result != BT_L2CAP_CONF_SUCCESS) {
				goto invalid_opt;
			}
			break;
#endif /* CONFIG_BT_L2CAP_RET_FC */
		default:
			result = BT_L2CAP_CONF_UNKNOWN_OPT;
			goto invalid_opt;
		}
		net_buf_pull(buf, opt->len);
	}

#if defined(CONFIG_BT_L2CAP_RET_FC)
	if (BR_CHAN(chan)->rx.fcs == BT_L2CAP_BR_FCS_16BIT) {
		/* If local enable FCS, peer also needs to enable it. */
		BR_CHAN(chan)->tx.fcs = BT_L2CAP_BR_FCS_16BIT;
	}

	if (BR_CHAN(chan)->rx.extended_control) {
		/* If peer enables extended control field,
		 * local also needs to enable it.
		 */
		BR_CHAN(chan)->tx.extended_control = true;
	}
#endif /* CONFIG_BT_L2CAP_RET_FC */

	return 0;

invalid_opt:
	return -EINVAL;
}

static uint16_t l2cap_br_conf_rsp_unaccept_opt_mtu(struct bt_l2cap_chan *chan, struct net_buf *buf,
						   size_t len)
{
	uint16_t mtu, result = BT_L2CAP_CONF_SUCCESS;
	struct bt_l2cap_conf_opt_mtu *opt_mtu;

	/* Core 4.2 [Vol 3, Part A, 5.1] MTU payload length */
	if (len != sizeof(*opt_mtu)) {
		LOG_ERR("Proposed MTU length %zu invalid", len);
		result = BT_L2CAP_CONF_REJECT;
		goto done;
	}

	opt_mtu = (struct bt_l2cap_conf_opt_mtu *)buf->data;

	mtu = sys_le16_to_cpu(opt_mtu->mtu);
	if (mtu < L2CAP_BR_MIN_MTU) {
		LOG_WRN("Proposed MTU %u invalid", mtu);
		result = BT_L2CAP_CONF_REJECT;
		goto done;
	}

	if (mtu < BR_CHAN(chan)->rx.mtu) {
		BR_CHAN(chan)->rx.mtu = mtu;
	} else if (mtu > BR_CHAN(chan)->rx.mtu) {
		LOG_WRN("Proposed MTU is more than given value (%u > %u)", mtu,
			BR_CHAN(chan)->rx.mtu);
		result = BT_L2CAP_CONF_REJECT;
		goto done;
	} else {
		LOG_WRN("Proposed MTU is the same as given value (%u == %u)", mtu,
			BR_CHAN(chan)->rx.mtu);
	}

done:
	LOG_DBG("rx MTU %u", BR_CHAN(chan)->rx.mtu);
	return result;
}

static uint16_t l2cap_br_conf_rsp_unaccept_opt_flush_timeout(struct bt_l2cap_chan *chan,
							     struct net_buf *buf, size_t len)
{
	uint16_t result = BT_L2CAP_CONF_SUCCESS;
	struct bt_l2cap_conf_opt_flush_timeout *opt_to;
	uint16_t timeout;

	if (len != sizeof(*opt_to)) {
		LOG_ERR("qos frame length %zu invalid", len);
		result = BT_L2CAP_CONF_REJECT;
		goto done;
	}

	opt_to = (struct bt_l2cap_conf_opt_flush_timeout *)buf->data;
	timeout = sys_le16_to_cpu(opt_to->timeout);

	LOG_DBG("Flush timeout %u", timeout);

	if (BR_CHAN(chan)->_flush_timeout == 0U) {
		/* The request had none, nor will the next one */
		goto done;
	}

	/* Take the value the peer can accept if the link can hold it, with
	 * 0xFFFF the channel is not flushed. Else the channel is disconnected,
	 * see Core Vol 3, Part A, 5.2. The next request carries the value, see
	 * 7.1.4.
	 */
	if (timeout == 0U ||
	    (timeout != L2CAP_BR_FLUSH_TIMEOUT_INFINITE && timeout > L2CAP_BR_FLUSH_TIMEOUT_MAX)) {
		LOG_WRN("Flush timeout %u cannot be used", timeout);
		result = BT_L2CAP_CONF_REJECT;
		goto done;
	}

	/* The flush timeout of a link that has one is not changed, since it
	 * applies to every flushable channel of the link (Core Vol 3, Part A,
	 * 7.5). The channel is then not flushed.
	 */
	if (timeout != L2CAP_BR_FLUSH_TIMEOUT_INFINITE && chan->conn->br.auto_flush_to != 0U &&
	    timeout != chan->conn->br.auto_flush_to) {
		LOG_WRN("Chan %p is not flushable, link flush timeout is %u", BR_CHAN(chan),
			chan->conn->br.auto_flush_to);
		timeout = L2CAP_BR_FLUSH_TIMEOUT_INFINITE;
	}

	BR_CHAN(chan)->_flush_timeout = timeout;

done:
	return result;
}

static uint16_t l2cap_br_conf_rsp_unaccept_opt_qos(struct bt_l2cap_chan *chan, struct net_buf *buf,
						   size_t len)
{
	uint16_t result = BT_L2CAP_CONF_SUCCESS;
	struct bt_l2cap_conf_opt_qos *opt_qos;
	struct bt_l2cap_chan *chan_sig;
	struct bt_l2cap_br *br_chan_sig;

	chan_sig = bt_l2cap_br_lookup_rx_cid(chan->conn, BT_L2CAP_CID_BR_SIG);
	if (!chan_sig) {
		LOG_WRN("Ignoring data for unknown channel ID 0x%04x", BT_L2CAP_CID_BR_SIG);
		result = BT_L2CAP_CONF_REJECT;
		goto done;
	}

	br_chan_sig = CONTAINER_OF(chan_sig, struct bt_l2cap_br, chan.chan);
	if (((br_chan_sig->info_feat_mask & L2CAP_FEAT_QOS_MASK) == 0) ||
	    ((L2CAP_EXTENDED_FEAT_MASK & L2CAP_FEAT_QOS_MASK) == 0)) {
		LOG_WRN("Unsupported extended flow spec");
		result = BT_L2CAP_CONF_REJECT;
		goto done;
	}

	if (len != sizeof(*opt_qos)) {
		LOG_ERR("qos frame length %zu invalid", len);
		result = BT_L2CAP_CONF_REJECT;
		goto done;
	}

	opt_qos = (struct bt_l2cap_conf_opt_qos *)buf->data;

	LOG_DBG("QOS Type %u", opt_qos->service_type);

done:
	return result;
}

#if defined(CONFIG_BT_L2CAP_RET_FC)
static uint16_t l2cap_br_conf_rsp_unaccept_opt_ret_fc(struct bt_l2cap_chan *chan,
						      struct net_buf *buf, size_t len)
{
	uint16_t result = BT_L2CAP_CONF_UNACCEPT;
	struct bt_l2cap_conf_opt_ret_fc *opt_ret_fc;
	struct bt_l2cap_br_chan *br_chan;

	if (len != sizeof(*opt_ret_fc)) {
		LOG_ERR("ret_fc frame length %zu invalid", len);
		result = BT_L2CAP_CONF_REJECT;
		goto done;
	}

	opt_ret_fc = (struct bt_l2cap_conf_opt_ret_fc *)buf->data;

	LOG_DBG("ret_fc mode %u", opt_ret_fc->mode);

	br_chan = BR_CHAN(chan);

	if (opt_ret_fc->mode != br_chan->rx.mode) {
		if (br_chan->rx.optional) {
			br_chan->rx.mode = opt_ret_fc->mode;
		} else {
			goto done;
		}
	}

	if (opt_ret_fc->mode != BT_L2CAP_BR_LINK_MODE_BASIC) {
		if (sys_le16_to_cpu(opt_ret_fc->mps) > br_chan->rx.mtu) {
			opt_ret_fc->mps = sys_cpu_to_le16(br_chan->rx.mtu);
		}

		if ((opt_ret_fc->mode == BT_L2CAP_BR_LINK_MODE_RET) ||
		    (opt_ret_fc->mode == BT_L2CAP_BR_LINK_MODE_FC)) {
			if ((opt_ret_fc->tx_windows_size < 1) ||
			    (opt_ret_fc->tx_windows_size > 32)) {
				opt_ret_fc->tx_windows_size = CONFIG_BT_L2CAP_MAX_WINDOW_SIZE;
			}

			if (opt_ret_fc->max_transmit < 1) {
				opt_ret_fc->max_transmit = 1;
			}
		}

		if (opt_ret_fc->mode == BT_L2CAP_BR_LINK_MODE_ERET) {
			if ((opt_ret_fc->tx_windows_size < 1) ||
			    (opt_ret_fc->tx_windows_size > 63)) {
				opt_ret_fc->tx_windows_size = CONFIG_BT_L2CAP_MAX_WINDOW_SIZE;
			}
		}

		opt_ret_fc->retransmission_timeout =
			sys_cpu_to_le16(CONFIG_BT_L2CAP_BR_RET_TIMEOUT);
		opt_ret_fc->monitor_timeout = sys_cpu_to_le16(CONFIG_BT_L2CAP_BR_MONITOR_TIMEOUT);

		if (opt_ret_fc->tx_windows_size > CONFIG_BT_L2CAP_MAX_WINDOW_SIZE) {
			opt_ret_fc->tx_windows_size = CONFIG_BT_L2CAP_MAX_WINDOW_SIZE;
		}

		br_chan->rx.ret_timeout = CONFIG_BT_L2CAP_BR_RET_TIMEOUT;
		br_chan->rx.monitor_timeout = CONFIG_BT_L2CAP_BR_MONITOR_TIMEOUT;
		br_chan->rx.max_transmit = opt_ret_fc->max_transmit;
		br_chan->rx.max_window = opt_ret_fc->tx_windows_size;
		br_chan->rx.mps = sys_le16_to_cpu(opt_ret_fc->mps);

		if ((opt_ret_fc->mode == BT_L2CAP_BR_LINK_MODE_RET) ||
		    (opt_ret_fc->mode == BT_L2CAP_BR_LINK_MODE_FC)) {
			/*
			 * Bluetooth Core specification Version 6.0 | Vol 3, Part A, section 5.4.
			 *
			 * In Retransmission mode and Flow Control mode this parameter should be
			 * negotiated to reflect the buffer sizes allocated for the connection on
			 * both sides.
			 */
			br_chan->tx.max_window = br_chan->rx.max_window;
		}
	}

	if (br_chan->rx.mode == BT_L2CAP_BR_LINK_MODE_BASIC) {
		br_chan->tx.mode = BT_L2CAP_BR_LINK_MODE_BASIC;
	}

	result = BT_L2CAP_CONF_SUCCESS;

done:
	return result;
}

static uint16_t l2cap_br_conf_rsp_unaccept_opt_fcs(struct bt_l2cap_chan *chan, struct net_buf *buf,
						   size_t len)
{
	uint16_t result = BT_L2CAP_CONF_SUCCESS;
	struct bt_l2cap_conf_opt_fcs *opt_fcs;
	struct bt_l2cap_br_chan *br_chan;

	if (len != sizeof(*opt_fcs)) {
		LOG_ERR("fcs frame length %zu invalid", len);
		result = BT_L2CAP_CONF_REJECT;
		goto done;
	}

	opt_fcs = (struct bt_l2cap_conf_opt_fcs *)buf->data;

	LOG_DBG("FCS type %u", opt_fcs->type);

	if ((opt_fcs->type != BT_L2CAP_FCS_TYPE_NO) && (opt_fcs->type != BT_L2CAP_FCS_TYPE_16BIT)) {
		LOG_ERR("fcs type %u invalid", opt_fcs->type);
		result = BT_L2CAP_CONF_REJECT;
		goto done;
	}

	br_chan = BR_CHAN(chan);

	switch (br_chan->rx.mode) {
	case BT_L2CAP_BR_LINK_MODE_BASIC:
		goto done;
	case BT_L2CAP_BR_LINK_MODE_RET:
		__fallthrough;
	case BT_L2CAP_BR_LINK_MODE_FC:
		LOG_ERR("fcs opt is mandatory in mode %u", br_chan->rx.mode);
		br_chan->rx.fcs = BT_L2CAP_BR_FCS_16BIT;
		break;
	case BT_L2CAP_BR_LINK_MODE_ERET:
		__fallthrough;
	case BT_L2CAP_BR_LINK_MODE_STREAM:
		br_chan->rx.fcs = opt_fcs->type;
		break;
	default:
		/* Should not have been here */
		LOG_ERR("Unknown mode %u", br_chan->rx.mode);
		break;
	}

done:
	return result;
}

static uint16_t l2cap_br_conf_rsp_unaccept_opt_ext_flow_spec(struct bt_l2cap_chan *chan,
							     struct net_buf *buf, size_t len)
{
	uint16_t result = BT_L2CAP_CONF_SUCCESS;
	struct bt_l2cap_conf_opt_ext_flow_spec *ext_flow_spec;

	if (len != sizeof(*ext_flow_spec)) {
		LOG_ERR("fcs frame length %zu invalid", len);
		result = BT_L2CAP_CONF_REJECT;
		goto done;
	}

	ext_flow_spec = (struct bt_l2cap_conf_opt_ext_flow_spec *)buf->data;

	LOG_DBG("Ext Flow Spec %u %u %u %u %u %u", ext_flow_spec->identifier,
		ext_flow_spec->service_type, ext_flow_spec->sdu,
		ext_flow_spec->sdu_inter_arrival_time, ext_flow_spec->access_latency,
		ext_flow_spec->flush_timeout);
done:
	return result;
}

static uint16_t l2cap_br_conf_rsp_unaccept_opt_ext_win_size(struct bt_l2cap_chan *chan,
							    struct net_buf *buf, size_t len)
{
	uint16_t result = BT_L2CAP_CONF_SUCCESS;
	struct bt_l2cap_conf_opt_ext_win_size *opt_ext_win_size;
	struct bt_l2cap_br_chan *br_chan;
	uint16_t win_size;

	if (len != sizeof(*opt_ext_win_size)) {
		LOG_ERR("fcs frame length %zu invalid", len);
		result = BT_L2CAP_CONF_REJECT;
		goto done;
	}

	opt_ext_win_size = (struct bt_l2cap_conf_opt_ext_win_size *)buf->data;
	win_size = sys_le16_to_cpu(opt_ext_win_size->max_windows_size);

	LOG_DBG("EXT Win Size value %u", win_size);

	br_chan = BR_CHAN(chan);

	switch (br_chan->rx.mode) {
	case BT_L2CAP_BR_LINK_MODE_BASIC:
		__fallthrough;
	case BT_L2CAP_BR_LINK_MODE_RET:
		__fallthrough;
	case BT_L2CAP_BR_LINK_MODE_FC:
		/* ignore */
		LOG_WRN("Ignored by mode %u", br_chan->rx.mode);
		break;
	case BT_L2CAP_BR_LINK_MODE_ERET:
		__fallthrough;
	case BT_L2CAP_BR_LINK_MODE_STREAM:
		if ((win_size < 1) || (win_size > CONFIG_BT_L2CAP_MAX_WINDOW_SIZE)) {
			/* Set to default value */
			br_chan->rx.max_window = CONFIG_BT_L2CAP_MAX_WINDOW_SIZE;
		} else {
			br_chan->rx.max_window = win_size;
		}
		break;
	default:
		/* Should not have been here */
		LOG_ERR("Unknown mode %u", br_chan->rx.mode);
		break;
	}

done:
	return result;
}
#endif /* CONFIG_BT_L2CAP_RET_FC */

static int l2cap_br_conf_rsp_unaccept_opt(struct bt_l2cap_chan *chan, uint16_t opt_len,
					  struct net_buf *buf)
{
	struct bt_l2cap_conf_opt *opt = NULL;
	uint16_t result = BT_L2CAP_CONF_SUCCESS;
	uint8_t hint;

	if (opt_len > buf->len) {
		return -EINVAL;
	}

	while (opt_len >= sizeof(*opt)) {
		opt = net_buf_pull_mem(buf, sizeof(*opt));

		opt_len -= sizeof(*opt);

		if (opt_len < opt->len) {
			LOG_ERR("Received too short option data");
			return -EINVAL;
		}

		opt_len -= opt->len;

		hint = opt->type & BT_L2CAP_CONF_HINT;
		if (hint) {
			return -EINVAL;
		}

		switch (opt->type & BT_L2CAP_CONF_MASK) {
		case BT_L2CAP_CONF_OPT_MTU:
			/* getting MTU modifies buf internals */
			result = l2cap_br_conf_rsp_unaccept_opt_mtu(chan, buf, opt->len);
			if (result != BT_L2CAP_CONF_SUCCESS) {
				goto invalid_opt;
			}
			break;
		case BT_L2CAP_CONF_OPT_FLUSH_TIMEOUT:
			result = l2cap_br_conf_rsp_unaccept_opt_flush_timeout(chan, buf, opt->len);
			if (result != BT_L2CAP_CONF_SUCCESS) {
				goto invalid_opt;
			}
			break;
		case BT_L2CAP_CONF_OPT_QOS:
			result = l2cap_br_conf_rsp_unaccept_opt_qos(chan, buf, opt->len);
			if (result != BT_L2CAP_CONF_SUCCESS) {
				goto invalid_opt;
			}
			break;
#if defined(CONFIG_BT_L2CAP_RET_FC)
		case BT_L2CAP_CONF_OPT_RET_FC:
			result = l2cap_br_conf_rsp_unaccept_opt_ret_fc(chan, buf, opt->len);
			if (result != BT_L2CAP_CONF_SUCCESS) {
				goto invalid_opt;
			}
			break;
		case BT_L2CAP_CONF_OPT_FCS:
			result = l2cap_br_conf_rsp_unaccept_opt_fcs(chan, buf, opt->len);
			if (result != BT_L2CAP_CONF_SUCCESS) {
				goto invalid_opt;
			}
			break;
		case BT_L2CAP_CONF_OPT_EXT_FLOW_SPEC:
			result = l2cap_br_conf_rsp_unaccept_opt_ext_flow_spec(chan, buf, opt->len);
			if (result != BT_L2CAP_CONF_SUCCESS) {
				goto invalid_opt;
			}
			break;
		case BT_L2CAP_CONF_OPT_EXT_WIN_SIZE:
			result = l2cap_br_conf_rsp_unaccept_opt_ext_win_size(chan, buf, opt->len);
			if (result != BT_L2CAP_CONF_SUCCESS) {
				goto invalid_opt;
			}
			break;
#endif /* CONFIG_BT_L2CAP_RET_FC */
		default:
			result = BT_L2CAP_CONF_UNKNOWN_OPT;
			goto invalid_opt;
		}
		net_buf_pull(buf, opt->len);
	}

#if defined(CONFIG_BT_L2CAP_RET_FC)
	if (BR_CHAN(chan)->rx.fcs == BT_L2CAP_BR_FCS_16BIT) {
		/* If local enable FCS, peer also needs to enable it. */
		BR_CHAN(chan)->tx.fcs = BT_L2CAP_BR_FCS_16BIT;
	}
#endif /* CONFIG_BT_L2CAP_RET_FC */
	return 0;

invalid_opt:
	return -EINVAL;
}

/* Flush timeout in milliseconds to Automatic Flush Timeout in 0.625 ms units.
 * 1 ms means no retransmissions, which the smallest supported value gives.
 */
static uint16_t l2cap_br_flush_timeout_to_hci(uint16_t timeout)
{
	uint16_t hci_timeout = (uint16_t)(((uint32_t)timeout * 8U) / 5U);

	return MAX(hci_timeout, L2CAP_BR_AUTO_FLUSH_TIMEOUT_MIN);
}

/* Set the Automatic Flush Timeout of the link once the peer accepted the flush
 * timeout, before the channel is connected. This waits for the Controller, so it
 * runs where the response of the peer is received and never from a TX callback,
 * which the host may run from the work queue that delivers the HCI events.
 *
 * The first flushable channel of a link sets it, and it is kept until the link
 * is disconnected. A later channel that agreed on another value, because its
 * configuration started before the link got one, is not flushed. The responses
 * are handled one at a time on the RX thread, so no lock is needed.
 */
static void l2cap_br_flush_timeout_apply(struct bt_l2cap_chan *chan)
{
	struct bt_l2cap_br_chan *br_chan = BR_CHAN(chan);
	struct bt_conn *conn = chan->conn;
	int err;

	if (!l2cap_br_chan_flushable(br_chan)) {
		return;
	}

	if (conn->br.auto_flush_to != 0U) {
		if (br_chan->_flush_timeout != conn->br.auto_flush_to) {
			LOG_WRN("Chan %p is not flushable, link flush timeout is %u", br_chan,
				conn->br.auto_flush_to);
			br_chan->_flush_timeout = L2CAP_BR_FLUSH_TIMEOUT_INFINITE;
		}
		return;
	}

	err = bt_conn_br_set_auto_flush_timeout(
		conn, l2cap_br_flush_timeout_to_hci(br_chan->_flush_timeout));
	if (err != 0) {
		LOG_WRN("Flush timeout of chan %p not set (err %d)", br_chan, err);
		br_chan->_flush_timeout = L2CAP_BR_FLUSH_TIMEOUT_INFINITE;
		return;
	}

	conn->br.auto_flush_to = br_chan->_flush_timeout;
}

static void l2cap_br_conf_rsp(struct bt_l2cap_br *l2cap, uint8_t ident, uint16_t len,
			      struct net_buf *buf)
{
	struct bt_conn *conn = l2cap->chan.chan.conn;
	struct bt_l2cap_chan *chan;
	struct bt_l2cap_conf_rsp *rsp = (void *)buf->data;
	uint16_t flags, scid, result, opt_len;
	struct bt_l2cap_br_chan *br_chan;
	int err;

	if (len < sizeof(*rsp)) {
		LOG_ERR("Too small L2CAP conf rsp packet size");
		return;
	}

	net_buf_pull(buf, sizeof(*rsp));

	flags = sys_le16_to_cpu(rsp->flags);
	scid = sys_le16_to_cpu(rsp->scid);
	result = sys_le16_to_cpu(rsp->result);
	opt_len = len - sizeof(*rsp);

	LOG_DBG("scid 0x%04x flags 0x%02x result 0x%02x len %u", scid, flags, result, opt_len);

	chan = bt_l2cap_br_lookup_rx_cid(conn, scid);
	if (!chan) {
		LOG_ERR("channel mismatch!");
		return;
	}

	br_chan = BR_CHAN(chan);
	if (br_chan->ident != ident) {
		LOG_WRN("ident mismatch (%u != %u)!", br_chan->ident, ident);
		return;
	}
	br_chan->ident = 0;

	/* Release RTX work since got the response */
	k_work_cancel_delayable(&br_chan->rtx_work);

	/*
	 * TODO: handle other results than success and parse response data if
	 * available
	 */
	switch (result) {
	case BT_L2CAP_CONF_SUCCESS:
		atomic_set_bit(br_chan->flags, L2CAP_FLAG_CONN_LCONF_DONE);
		err = l2cap_br_conf_rsp_opt_check(chan, opt_len, buf);
		if (err) {
			/* Drop the allocated buffer. Then disconnect request can allocate it. */
			l2cap_br_drop_allocated_buf(l2cap);
			/* currently disconnect channel if opt is invalid */
			bt_l2cap_chan_disconnect(chan);
			break;
		}
		if (br_chan->state == BT_L2CAP_CONFIG) {
			l2cap_br_flush_timeout_apply(chan);
		}
		if (br_chan->state == BT_L2CAP_CONFIG &&
		    atomic_test_bit(br_chan->flags, L2CAP_FLAG_CONN_RCONF_DONE)) {
			LOG_DBG("scid 0x%04x rx MTU %u dcid 0x%04x tx MTU %u", br_chan->rx.cid,
				br_chan->rx.mtu, br_chan->tx.cid, br_chan->tx.mtu);

			bt_l2cap_br_chan_set_state(chan, BT_L2CAP_CONNECTED);
			if (chan->ops && chan->ops->connected) {
				chan->ops->connected(chan);
			}
		}
		break;
	case BT_L2CAP_CONF_UNACCEPT:
		err = l2cap_br_conf_rsp_unaccept_opt(chan, opt_len, buf);
		if (!err) {
			atomic_set_bit(br_chan->flags, L2CAP_FLAG_CONN_CONF_REQ_RETRY);
			l2cap_br_config_req(l2cap, chan);
			break;
		}
		__fallthrough;
	default:
		/* Drop the allocated buffer. Then disconnect request can allocate it. */
		l2cap_br_drop_allocated_buf(l2cap);
		/* currently disconnect channel on non success result */
		bt_l2cap_chan_disconnect(chan);
		break;
	}
}

static int bt_l2cap_br_allocate_psm(uint16_t *psm)
{
	/* DYN_END is UINT16_MAX, so to be able to do a psm <= DYN_END comparison
	 * we need to use uint32_t as the type.
	 */
	static uint32_t allocated_psm = L2CAP_BR_PSM_DYN_START;

	if (allocated_psm < L2CAP_BR_PSM_DYN_END) {
		allocated_psm = allocated_psm + 1;
	} else {
		goto failed;
	}

	for (; allocated_psm <= L2CAP_BR_PSM_DYN_END; allocated_psm++) {
		/* Bluetooth Core Specification Version 6.0 | Vol 3, Part A, section 4.2
		 *
		 * The PSM field is at least two octets in length. All PSM values shall have
		 * the least significant bit of the most significant octet equal to 0 and the
		 * least significant bit of all other octets equal to 1.
		 */
		if ((allocated_psm & 0x0101) != 0x0001) {
			continue;
		}

		if (l2cap_br_server_lookup_psm((uint16_t)allocated_psm)) {
			LOG_DBG("PSM 0x%04x has been used", allocated_psm);
			continue;
		}

		LOG_DBG("Allocated PSM 0x%04x for new server", allocated_psm);
		*psm = (uint16_t)allocated_psm;
		return 0;
	}

failed:
	LOG_WRN("No free dynamic PSMs available");
	return -EADDRNOTAVAIL;
}

bt_security_t bt_l2cap_br_get_max_sec_level(void)
{
	struct bt_l2cap_server *server;
	bt_security_t sec_level = BT_SECURITY_L0;

	SYS_SLIST_FOR_EACH_CONTAINER(&br_servers, server, node) {
		if (sec_level < server->sec_level) {
			sec_level = server->sec_level;
		}
	}

	return sec_level;
}

int bt_l2cap_br_server_register(struct bt_l2cap_server *server)
{
	int err;

	if (server == NULL) {
		return -EINVAL;
	}

	if (sys_slist_find(&br_servers, &server->node, NULL)) {
		return -EEXIST;
	}

	if (!server->accept) {
		return -EINVAL;
	}

	if (server->sec_level > BT_SECURITY_L4) {
		return -EINVAL;
	} else if (server->sec_level == BT_SECURITY_L0 && server->psm != L2CAP_BR_PSM_SDP) {
		server->sec_level = BT_SECURITY_L1;
	}

	if (!server->psm) {
		err = bt_l2cap_br_allocate_psm(&server->psm);
		if (err) {
			return err;
		}
	} else {
		/* PSM must be odd and lsb of upper byte must be 0 */
		if ((server->psm & 0x0101) != 0x0001) {
			LOG_WRN("PSM must be odd and lsb of upper byte must be 0");
			return -EINVAL;
		}

		/* Check if given PSM is already in use */
		if (l2cap_br_server_lookup_psm(server->psm)) {
			LOG_WRN("PSM already registered");
			return -EADDRINUSE;
		}
	}

	LOG_DBG("PSM 0x%04x", server->psm);

	sys_slist_append(&br_servers, &server->node);

	return 0;
}

int bt_l2cap_br_server_unregister(struct bt_l2cap_server *server)
{
	if (server == NULL) {
		return -EINVAL;
	}

	if (!sys_slist_find_and_remove(&br_servers, &server->node)) {
		return -ENOENT;
	}

	LOG_DBG("PSM 0x%04x unregistered", server->psm);

	return 0;
}

static void l2cap_br_send_reject(struct bt_l2cap_br *l2cap, uint8_t ident, uint16_t reason,
				 void *data, uint8_t data_len)
{
	struct bt_conn *conn = l2cap->chan.chan.conn;
	struct bt_l2cap_cmd_reject *rej;
	struct bt_l2cap_sig_hdr *hdr;
	struct net_buf *buf;

	buf = l2cap_br_get_allocated_buf(l2cap);
	__ASSERT(buf != NULL, "No buffers to send reject packet");

	hdr = net_buf_add(buf, sizeof(*hdr));
	hdr->code = BT_L2CAP_CMD_REJECT;
	hdr->ident = ident;
	hdr->len = sys_cpu_to_le16(sizeof(*rej) + data_len);

	rej = net_buf_add(buf, sizeof(*rej));
	rej->reason = sys_cpu_to_le16(reason);

	/*
	 * optional data if available must be already in little-endian format
	 * made by caller.and be compliant with Core 4.2 [Vol 3, Part A, 4.1,
	 * table 4.4]
	 */
	if (data) {
		net_buf_add_mem(buf, data, data_len);
	}

	l2cap_send(conn, BT_L2CAP_CID_BR_SIG, buf);
}

static uint16_t l2cap_br_conf_opt_mtu(struct bt_l2cap_chan *chan, struct net_buf *buf, size_t len)
{
	uint16_t mtu, result = BT_L2CAP_CONF_SUCCESS;
	struct bt_l2cap_conf_opt_mtu *opt_mtu;

	/* Core 4.2 [Vol 3, Part A, 5.1] MTU payload length */
	if (len != sizeof(*opt_mtu)) {
		LOG_ERR("tx MTU length %zu invalid", len);
		result = BT_L2CAP_CONF_REJECT;
		goto done;
	}

	opt_mtu = (struct bt_l2cap_conf_opt_mtu *)buf->data;

	mtu = sys_le16_to_cpu(opt_mtu->mtu);
	if (mtu < L2CAP_BR_MIN_MTU) {
		result = BT_L2CAP_CONF_UNACCEPT;
		BR_CHAN(chan)->tx.mtu = L2CAP_BR_MIN_MTU;
		opt_mtu->mtu = sys_cpu_to_le16(L2CAP_BR_MIN_MTU);
		LOG_DBG("tx MTU %u invalid", mtu);
		goto done;
	}

	BR_CHAN(chan)->tx.mtu = mtu;
	LOG_DBG("tx MTU %u", mtu);
done:
	return result;
}

static uint16_t l2cap_br_conf_opt_flush_timeout(struct bt_l2cap_chan *chan, struct net_buf *buf,
						size_t len)
{
	uint16_t result = BT_L2CAP_CONF_SUCCESS;
	struct bt_l2cap_conf_opt_flush_timeout *opt_to;

	if (len != sizeof(*opt_to)) {
		LOG_ERR("qos frame length %zu invalid", len);
		result = BT_L2CAP_CONF_REJECT;
		goto done;
	}

	opt_to = (struct bt_l2cap_conf_opt_flush_timeout *)buf->data;

	LOG_DBG("Flush timeout %u", opt_to->timeout);

	opt_to->timeout = sys_le16_to_cpu(opt_to->timeout);

	if (opt_to->timeout == 0) {
		/* 0 is illegal value */
		LOG_ERR("Flush timeout cannot be 0");
		result = BT_L2CAP_CONF_REJECT;
		goto done;
	}

	if (opt_to->timeout < CONFIG_BT_L2CAP_RX_FLUSH_TO) {
		LOG_DBG("Flush timeout %u is too small", opt_to->timeout);
		opt_to->timeout = sys_cpu_to_le16(CONFIG_BT_L2CAP_RX_FLUSH_TO);
		result = BT_L2CAP_CONF_UNACCEPT;
	}

done:
	return result;
}

static uint16_t l2cap_br_conf_opt_qos(struct bt_l2cap_chan *chan, struct net_buf *buf, size_t len)
{
	uint16_t result = BT_L2CAP_CONF_SUCCESS;
	struct bt_l2cap_conf_opt_qos *opt_qos;
	struct bt_l2cap_chan *chan_sig;
	struct bt_l2cap_br *br_chan_sig;

	chan_sig = bt_l2cap_br_lookup_rx_cid(chan->conn, BT_L2CAP_CID_BR_SIG);
	if (!chan_sig) {
		LOG_WRN("Ignoring data for unknown channel ID 0x%04x", BT_L2CAP_CID_BR_SIG);
		result = BT_L2CAP_CONF_REJECT;
		goto done;
	}

	br_chan_sig = CONTAINER_OF(chan_sig, struct bt_l2cap_br, chan.chan);
	if (((br_chan_sig->info_feat_mask & L2CAP_FEAT_QOS_MASK) == 0) ||
	    ((L2CAP_EXTENDED_FEAT_MASK & L2CAP_FEAT_QOS_MASK) == 0)) {
		LOG_WRN("Unsupported extended flow spec");
		result = BT_L2CAP_CONF_REJECT;
		goto done;
	}

	if (len != sizeof(*opt_qos)) {
		LOG_ERR("qos frame length %zu invalid", len);
		result = BT_L2CAP_CONF_REJECT;
		goto done;
	}

	opt_qos = (struct bt_l2cap_conf_opt_qos *)buf->data;

	LOG_DBG("QOS Type %u", opt_qos->service_type);

	if (opt_qos->service_type == BT_L2CAP_QOS_TYPE_GUARANTEED) {
		result = BT_L2CAP_CONF_UNACCEPT;
		opt_qos->service_type = BT_L2CAP_QOS_TYPE_BEST_EFFORT;
		/* Set to default value */
		opt_qos->flags = 0x00;
		/* do not care */
		opt_qos->token_rate = sys_cpu_to_le32(L2CAP_QOS_TOKEN_RATE_DEFAULT);
		/* no token bucket is needed */
		opt_qos->token_bucket_size = sys_cpu_to_le32(L2CAP_QOS_TOKEN_BUCKET_SIZE_DEFAULT);
		/* do not care */
		opt_qos->peak_bandwidth = sys_cpu_to_le32(L2CAP_QOS_PEAK_BANDWIDTH_DEFAULT);
		/* do not care */
		opt_qos->latency = sys_cpu_to_le32(L2CAP_QOS_LATENCY_DEFAULT);
		/* do not care */
		opt_qos->delay_variation = sys_cpu_to_le32(L2CAP_QOS_DELAY_DEFAULT);
	}

done:
	return result;
}

#if defined(CONFIG_BT_L2CAP_RET_FC)
static uint16_t l2cap_br_conf_opt_ret_fc(struct bt_l2cap_chan *chan, struct net_buf *buf,
					 size_t len)
{
	uint16_t result = BT_L2CAP_CONF_UNACCEPT;
	struct bt_l2cap_conf_opt_ret_fc *opt_ret_fc;
	struct bt_l2cap_br_chan *br_chan;
	struct bt_l2cap_chan *chan_sig;
	struct bt_l2cap_br *br_chan_sig;
	uint16_t retransmission_timeout;
	uint16_t monitor_timeout;
	bool accept = true;
	uint8_t mode;

	if (len != sizeof(*opt_ret_fc)) {
		LOG_ERR("ret_fc frame length %zu invalid", len);
		result = BT_L2CAP_CONF_REJECT;
		goto done;
	}

	chan_sig = bt_l2cap_br_lookup_rx_cid(chan->conn, BT_L2CAP_CID_BR_SIG);
	if (!chan_sig) {
		LOG_WRN("Ignoring data for unknown channel ID 0x%04x", BT_L2CAP_CID_BR_SIG);
		result = BT_L2CAP_CONF_REJECT;
		goto done;
	}

	br_chan_sig = CONTAINER_OF(chan_sig, struct bt_l2cap_br, chan.chan);

	opt_ret_fc = (struct bt_l2cap_conf_opt_ret_fc *)buf->data;

	LOG_DBG("ret_fc mode %u", opt_ret_fc->mode);

	br_chan = BR_CHAN(chan);

	mode = opt_ret_fc->mode;

	switch (opt_ret_fc->mode) {
	case BT_L2CAP_BR_LINK_MODE_BASIC:
		break;
	case BT_L2CAP_BR_LINK_MODE_RET:
		__fallthrough;
	case BT_L2CAP_BR_LINK_MODE_FC:
		if (((br_chan_sig->info_feat_mask & L2CAP_FEAT_ENH_RET_MASK) != 0) &&
		    ((L2CAP_EXTENDED_FEAT_MASK & L2CAP_FEAT_ENH_RET_MASK) != 0)) {
			/* If enhance transmission mode is supported by both side,
			 * the enhance transmission mode should be used instead of
			 * transmission or flow control mode.
			 */
			mode = BT_L2CAP_BR_LINK_MODE_ERET;
		} else {
			if ((opt_ret_fc->mode == BT_L2CAP_BR_LINK_MODE_FC) &&
			    (((br_chan_sig->info_feat_mask & L2CAP_FEAT_FC_MASK) == 0) ||
			     ((L2CAP_EXTENDED_FEAT_MASK & L2CAP_FEAT_FC_MASK) == 0))) {
				mode = BT_L2CAP_BR_LINK_MODE_BASIC;
			}

			if ((opt_ret_fc->mode == BT_L2CAP_BR_LINK_MODE_RET) &&
			    (((br_chan_sig->info_feat_mask & L2CAP_FEAT_RET_MASK) == 0) ||
			     ((L2CAP_EXTENDED_FEAT_MASK & L2CAP_FEAT_RET_MASK) == 0))) {
				mode = BT_L2CAP_BR_LINK_MODE_BASIC;
			}
		}
		break;
	case BT_L2CAP_BR_LINK_MODE_ERET:
		if (((br_chan_sig->info_feat_mask & L2CAP_FEAT_ENH_RET_MASK) == 0) ||
		    ((L2CAP_EXTENDED_FEAT_MASK & L2CAP_FEAT_ENH_RET_MASK) == 0)) {
			/* If enhance transmission mode is unsupported by any side,
			 * the transmission mode should be used instead of
			 * enhance transmission mode.
			 */
			if (((br_chan_sig->info_feat_mask & L2CAP_FEAT_RET_MASK) != 0) &&
			    ((L2CAP_EXTENDED_FEAT_MASK & L2CAP_FEAT_RET_MASK) != 0)) {
				mode = BT_L2CAP_BR_LINK_MODE_RET;
			} else if (((br_chan_sig->info_feat_mask & L2CAP_FEAT_FC_MASK) != 0) &&
				   ((L2CAP_EXTENDED_FEAT_MASK & L2CAP_FEAT_FC_MASK) != 0)) {
				mode = BT_L2CAP_BR_LINK_MODE_FC;
			} else {
				mode = BT_L2CAP_BR_LINK_MODE_BASIC;
			}
		}
		break;
	case BT_L2CAP_BR_LINK_MODE_STREAM:
		if (((br_chan_sig->info_feat_mask & L2CAP_FEAT_STREAM_MASK) == 0) ||
		    ((L2CAP_EXTENDED_FEAT_MASK & L2CAP_FEAT_STREAM_MASK) == 0)) {
			/* Unsupported mode */
			mode = BT_L2CAP_BR_LINK_MODE_BASIC;
		}
		break;
	default:
		mode = BT_L2CAP_BR_LINK_MODE_BASIC;
		break;
	}

	if (!br_chan->rx.optional) {
		switch (mode) {
		case BT_L2CAP_BR_LINK_MODE_BASIC:
			__fallthrough;
		case BT_L2CAP_BR_LINK_MODE_ERET:
			__fallthrough;
		case BT_L2CAP_BR_LINK_MODE_STREAM:
			/* The tx mode should be same as rx mode */
			if (mode != br_chan->rx.mode) {
				mode = br_chan->rx.mode;
			}
			break;
		case BT_L2CAP_BR_LINK_MODE_RET:
			__fallthrough;
		case BT_L2CAP_BR_LINK_MODE_FC:
			/* The tx mode should be aligned with rx mode */
			if ((br_chan->rx.mode != BT_L2CAP_BR_LINK_MODE_RET) &&
			    (br_chan->rx.mode != BT_L2CAP_BR_LINK_MODE_FC)) {
				mode = br_chan->rx.mode;
			}
			break;
		default:
			break;
		}
	} else {
		if (br_chan->rx.mode == BT_L2CAP_BR_LINK_MODE_BASIC) {
			mode = br_chan->rx.mode;
		} else {
			br_chan->rx.mode = mode;
		}
	}

	if (opt_ret_fc->mode != mode) {
		accept = false;
		opt_ret_fc->mode = mode;
	}

	br_chan->tx.mode = mode;

	if (opt_ret_fc->mode != BT_L2CAP_BR_LINK_MODE_BASIC) {
		uint16_t mps = CONFIG_BT_L2CAP_MPS;

		if (sys_le16_to_cpu(opt_ret_fc->mps) > br_chan->tx.mtu) {
			/*
			 * There is an issue that the mps is bigger than tx mtu sent from the peer
			 * device. The L2CAP configuration request from the peer device contains
			 * a mps value that is bigger its tx mtu (sent in the same
			 * L2CAP_CONFIGURATION_REQ packet or omitted). The issue can occur when
			 * connecting to an iphone with the enhanced retransmission mode if the
			 * test profile is MAP or PBAP.
			 *
			 * Just adjust it to the tx mtu, and give the suggested value in the
			 * L2CAP_CONFIGURATION_RSP packet.
			 */
			opt_ret_fc->mps = sys_cpu_to_le16(br_chan->tx.mtu);
		}

		if (sys_le16_to_cpu(opt_ret_fc->mps) > mps) {
			opt_ret_fc->mps = sys_cpu_to_le16(mps);
		}

		if ((opt_ret_fc->mode == BT_L2CAP_BR_LINK_MODE_RET) ||
		    (opt_ret_fc->mode == BT_L2CAP_BR_LINK_MODE_FC)) {
			if ((opt_ret_fc->tx_windows_size < 1) ||
			    (opt_ret_fc->tx_windows_size > 32)) {
				opt_ret_fc->tx_windows_size = CONFIG_BT_L2CAP_MAX_WINDOW_SIZE;
				accept = false;
			}

			if (opt_ret_fc->max_transmit < 1) {
				opt_ret_fc->max_transmit = 1;
				accept = false;
			}
		}

		if (opt_ret_fc->mode == BT_L2CAP_BR_LINK_MODE_ERET) {
			if ((opt_ret_fc->tx_windows_size < 1) ||
			    (opt_ret_fc->tx_windows_size > 63)) {
				opt_ret_fc->tx_windows_size = CONFIG_BT_L2CAP_MAX_WINDOW_SIZE;
				accept = false;
			}
		}

		retransmission_timeout = sys_le16_to_cpu(opt_ret_fc->retransmission_timeout);

		monitor_timeout = sys_le16_to_cpu(opt_ret_fc->monitor_timeout);
		if (monitor_timeout < retransmission_timeout) {
			monitor_timeout = retransmission_timeout;
			accept = false;
		}

		if (opt_ret_fc->tx_windows_size > CONFIG_BT_L2CAP_MAX_WINDOW_SIZE) {
			opt_ret_fc->tx_windows_size = CONFIG_BT_L2CAP_MAX_WINDOW_SIZE;
		}

		if (monitor_timeout == 0) {
			monitor_timeout = CONFIG_BT_L2CAP_BR_MONITOR_TIMEOUT;
		}

		if (retransmission_timeout == 0) {
			retransmission_timeout = CONFIG_BT_L2CAP_BR_RET_TIMEOUT;
		}

		opt_ret_fc->retransmission_timeout = sys_cpu_to_le16(retransmission_timeout);
		opt_ret_fc->monitor_timeout = sys_cpu_to_le16(monitor_timeout);

		if (!accept) {
			goto done;
		}

		br_chan->tx.ret_timeout = retransmission_timeout;
		br_chan->tx.monitor_timeout = monitor_timeout;
		br_chan->tx.max_transmit = opt_ret_fc->max_transmit;
		br_chan->tx.max_window = opt_ret_fc->tx_windows_size;
		br_chan->tx.mps = sys_le16_to_cpu(opt_ret_fc->mps);

		if ((opt_ret_fc->mode == BT_L2CAP_BR_LINK_MODE_RET) ||
		    (opt_ret_fc->mode == BT_L2CAP_BR_LINK_MODE_FC)) {
			/*
			 * Bluetooth Core specification Version 6.0 | Vol 3, Part A, section 5.4.
			 *
			 * In Retransmission mode and Flow Control mode this parameter should be
			 * negotiated to reflect the buffer sizes allocated for the connection on
			 * both sides.
			 */
			br_chan->rx.max_window = br_chan->tx.max_window;
		}
	}

	if (!accept) {
		goto done;
	}

	result = BT_L2CAP_CONF_SUCCESS;

done:
	return result;
}

static uint16_t l2cap_br_conf_opt_fcs(struct bt_l2cap_chan *chan, struct net_buf *buf, size_t len)
{
	uint16_t result = BT_L2CAP_CONF_SUCCESS;
	struct bt_l2cap_conf_opt_fcs *opt_fcs;
	struct bt_l2cap_br_chan *br_chan;
	struct bt_l2cap_chan *chan_sig;
	struct bt_l2cap_br *br_chan_sig;

	chan_sig = bt_l2cap_br_lookup_rx_cid(chan->conn, BT_L2CAP_CID_BR_SIG);
	if (!chan_sig) {
		LOG_WRN("Ignoring data for unknown channel ID 0x%04x", BT_L2CAP_CID_BR_SIG);
		result = BT_L2CAP_CONF_REJECT;
		goto done;
	}

	br_chan_sig = CONTAINER_OF(chan_sig, struct bt_l2cap_br, chan.chan);
	if (((br_chan_sig->info_feat_mask & L2CAP_FEAT_FCS_MASK) == 0) ||
	    ((L2CAP_EXTENDED_FEAT_MASK & L2CAP_FEAT_FCS_MASK) == 0)) {
		LOG_WRN("Unsupported extended flow spec");
		result = BT_L2CAP_CONF_REJECT;
		goto done;
	}

	if (len != sizeof(*opt_fcs)) {
		LOG_ERR("fcs frame length %zu invalid", len);
		result = BT_L2CAP_CONF_REJECT;
		goto done;
	}

	opt_fcs = (struct bt_l2cap_conf_opt_fcs *)buf->data;

	LOG_DBG("FCS type %u", opt_fcs->type);

	if ((opt_fcs->type != BT_L2CAP_FCS_TYPE_NO) && (opt_fcs->type != BT_L2CAP_FCS_TYPE_16BIT)) {
		LOG_ERR("fcs type %u invalid", opt_fcs->type);
		result = BT_L2CAP_CONF_REJECT;
		goto done;
	}

	br_chan = BR_CHAN(chan);

	switch (br_chan->tx.mode) {
	case BT_L2CAP_BR_LINK_MODE_BASIC:
		result = BT_L2CAP_CONF_REJECT;
		goto done;
	case BT_L2CAP_BR_LINK_MODE_RET:
		__fallthrough;
	case BT_L2CAP_BR_LINK_MODE_FC:
		LOG_ERR("fcs opt is mandatory in mode %u", br_chan->tx.mode);
		if (opt_fcs->type != BT_L2CAP_BR_FCS_16BIT) {
			result = BT_L2CAP_CONF_UNACCEPT;
			opt_fcs->type = BT_L2CAP_BR_FCS_16BIT;
			br_chan->tx.fcs = opt_fcs->type;
			goto done;
		}
		br_chan->tx.fcs = BT_L2CAP_BR_FCS_16BIT;
		break;
	case BT_L2CAP_BR_LINK_MODE_ERET:
		__fallthrough;
	case BT_L2CAP_BR_LINK_MODE_STREAM:
		br_chan->tx.fcs = opt_fcs->type;
		break;
	default:
		/* Should not have been here */
		LOG_ERR("Unknown mode %u", br_chan->tx.mode);
		break;
	}

done:
	return result;
}

static uint16_t l2cap_br_conf_opt_ext_flow_spec(struct bt_l2cap_chan *chan, struct net_buf *buf,
						size_t len)
{
	uint16_t result = BT_L2CAP_CONF_SUCCESS;
	struct bt_l2cap_conf_opt_ext_flow_spec *ext_flow_spec;
	struct bt_l2cap_br_chan *br_chan;
	struct bt_l2cap_chan *chan_sig;
	struct bt_l2cap_br *br_chan_sig;

	chan_sig = bt_l2cap_br_lookup_rx_cid(chan->conn, BT_L2CAP_CID_BR_SIG);
	if (!chan_sig) {
		LOG_WRN("Ignoring data for unknown channel ID 0x%04x", BT_L2CAP_CID_BR_SIG);
		result = BT_L2CAP_CONF_REJECT;
		goto done;
	}

	br_chan_sig = CONTAINER_OF(chan_sig, struct bt_l2cap_br, chan.chan);
	if (((br_chan_sig->info_feat_mask & L2CAP_FEAT_EXT_FS_MASK) == 0) ||
	    ((L2CAP_EXTENDED_FEAT_MASK & L2CAP_FEAT_EXT_FS_MASK) == 0)) {
		LOG_WRN("Unsupported extended flow spec");
		result = BT_L2CAP_CONF_REJECT;
		goto done;
	}

	if (len != sizeof(*ext_flow_spec)) {
		LOG_ERR("fcs frame length %zu invalid", len);
		result = BT_L2CAP_CONF_REJECT;
		goto done;
	}

	ext_flow_spec = (struct bt_l2cap_conf_opt_ext_flow_spec *)buf->data;

	LOG_DBG("Ext Flow Spec %u %u %u %u %u %u", ext_flow_spec->identifier,
		ext_flow_spec->service_type, ext_flow_spec->sdu,
		ext_flow_spec->sdu_inter_arrival_time, ext_flow_spec->access_latency,
		ext_flow_spec->flush_timeout);

	br_chan = BR_CHAN(chan);

	/* Set to default value */
	result = BT_L2CAP_CONF_REJECT;
	ext_flow_spec->identifier = 0x01;
	ext_flow_spec->service_type = 0x01;
	ext_flow_spec->sdu = sys_cpu_to_le16(L2CAP_EXT_FLOW_SPEC_SDU_DEFAULT);
	ext_flow_spec->sdu_inter_arrival_time = sys_cpu_to_le32(L2CAP_EXT_FLOW_SPEC_DEFAULT);
	ext_flow_spec->access_latency = sys_cpu_to_le32(L2CAP_EXT_FLOW_SPEC_DEFAULT);
	ext_flow_spec->flush_timeout = sys_cpu_to_le32(L2CAP_EXT_FLOW_SPEC_DEFAULT);

done:
	return result;
}

static uint16_t l2cap_br_conf_opt_ext_win_size(struct bt_l2cap_chan *chan, struct net_buf *buf,
					       size_t len)
{
	uint16_t result = BT_L2CAP_CONF_SUCCESS;
	struct bt_l2cap_conf_opt_ext_win_size *opt_ext_win_size;
	struct bt_l2cap_br_chan *br_chan;
	uint16_t win_size;
	struct bt_l2cap_chan *chan_sig;
	struct bt_l2cap_br *br_chan_sig;

	chan_sig = bt_l2cap_br_lookup_rx_cid(chan->conn, BT_L2CAP_CID_BR_SIG);
	if (!chan_sig) {
		LOG_WRN("Ignoring data for unknown channel ID 0x%04x", BT_L2CAP_CID_BR_SIG);
		result = BT_L2CAP_CONF_REJECT;
		goto done;
	}

	br_chan_sig = CONTAINER_OF(chan_sig, struct bt_l2cap_br, chan.chan);
	if (((br_chan_sig->info_feat_mask & L2CAP_FEAT_EXT_WIN_SIZE_MASK) == 0) ||
	    ((L2CAP_EXTENDED_FEAT_MASK & L2CAP_FEAT_EXT_WIN_SIZE_MASK) == 0)) {
		LOG_WRN("Unsupported extended window size");
		result = BT_L2CAP_CONF_REJECT;
		goto done;
	}

	if (len != sizeof(*opt_ext_win_size)) {
		LOG_ERR("fcs frame length %zu invalid", len);
		result = BT_L2CAP_CONF_REJECT;
		goto done;
	}

	opt_ext_win_size = (struct bt_l2cap_conf_opt_ext_win_size *)buf->data;
	win_size = sys_le16_to_cpu(opt_ext_win_size->max_windows_size);

	LOG_DBG("EXT Win Size value %u", win_size);

	br_chan = BR_CHAN(chan);

	switch (br_chan->tx.mode) {
	case BT_L2CAP_BR_LINK_MODE_BASIC:
		__fallthrough;
	case BT_L2CAP_BR_LINK_MODE_RET:
		__fallthrough;
	case BT_L2CAP_BR_LINK_MODE_FC:
		/* ignore */
		LOG_WRN("Ignored by mode %u", br_chan->tx.mode);
		break;
	case BT_L2CAP_BR_LINK_MODE_ERET:
		if ((win_size < 1) || (win_size > 0x3fff)) {
			/* Set to default value */
			opt_ext_win_size->max_windows_size =
				sys_cpu_to_le16(CONFIG_BT_L2CAP_MAX_WINDOW_SIZE);
			result = BT_L2CAP_CONF_UNACCEPT;
			goto done;
		}
		if (win_size > CONFIG_BT_L2CAP_MAX_WINDOW_SIZE) {
			opt_ext_win_size->max_windows_size =
				sys_cpu_to_le16(CONFIG_BT_L2CAP_MAX_WINDOW_SIZE);
		}
		br_chan->tx.extended_control = true;
		br_chan->tx.max_window = win_size;
		break;
	case BT_L2CAP_BR_LINK_MODE_STREAM:
		if (win_size) {
			result = BT_L2CAP_CONF_UNACCEPT;
			opt_ext_win_size->max_windows_size = 0;
			goto done;
		}
		br_chan->tx.extended_control = true;
		break;
	default:
		/* Should not have been here */
		LOG_ERR("Unknown mode %u", br_chan->tx.mode);
		break;
	}

done:
	return result;
}
#endif /* CONFIG_BT_L2CAP_RET_FC */

static void l2cap_br_config_rsp_complete(struct bt_l2cap_chan *chan)
{
	if (!atomic_test_and_clear_bit(BR_CHAN(chan)->flags, L2CAP_FLAG_CONN_CONF_RSP_SENDING)) {
		LOG_DBG("No config response pending for chan %p", BR_CHAN(chan));
		return;
	}

	atomic_set_bit(BR_CHAN(chan)->flags, L2CAP_FLAG_CONN_RCONF_DONE);

	if (!atomic_test_bit(BR_CHAN(chan)->flags, L2CAP_FLAG_CONN_LCONF_DONE)) {
		LOG_DBG("Local config req is not done");
		return;
	}

	if (BR_CHAN(chan)->state == BT_L2CAP_CONFIG) {
		LOG_DBG("scid 0x%04x rx MTU %u dcid 0x%04x tx MTU %u", BR_CHAN(chan)->rx.cid,
			BR_CHAN(chan)->rx.mtu, BR_CHAN(chan)->tx.cid, BR_CHAN(chan)->tx.mtu);

		bt_l2cap_br_chan_set_state(chan, BT_L2CAP_CONNECTED);
		if (chan->ops != NULL && chan->ops->connected != NULL) {
			chan->ops->connected(chan);
		}
	}
}

static void l2cap_br_config_rsp_sent_cb(struct bt_conn *conn, void *user_data, int err)
{
	uint16_t scid = POINTER_TO_UINT(user_data);
	struct bt_l2cap_chan *chan;

	/* This runs on the TX notification context, while the channel is
	 * handled and closed on the Bluetooth workqueue. Use the channel under
	 * the host lock, which removals hold, and complete the configuration
	 * on the Bluetooth workqueue, as when data from the peer completes it,
	 * so that connected() is called there.
	 */
	bt_dev_lock();

	chan = bt_l2cap_br_lookup_tx_cid(conn, scid);
	if (chan == NULL) {
		bt_dev_unlock();
		return;
	}

	if (err != 0) {
		/* If data from the peer has completed the configuration, the
		 * peer has the response. Otherwise, clear the flag so that data
		 * from the peer cannot complete it meanwhile.
		 */
		if (!atomic_test_and_clear_bit(BR_CHAN(chan)->flags,
					       L2CAP_FLAG_CONN_CONF_RSP_SENDING)) {
			bt_dev_unlock();
			return;
		}

		LOG_ERR("Config response of chan %p failed to send (%d)", BR_CHAN(chan), err);
		atomic_set_bit(BR_CHAN(chan)->flags, L2CAP_FLAG_CONN_CONF_RSP_FAILED);
	} else {
		atomic_set_bit(BR_CHAN(chan)->flags, L2CAP_FLAG_CONN_CONF_RSP_SENT);
	}

	(void)bt_work_reschedule(&BR_CHAN(chan)->retry_work, K_NO_WAIT);

	bt_dev_unlock();
}

static void l2cap_br_conf_req(struct bt_l2cap_br *l2cap, uint8_t ident, uint16_t len,
			      struct net_buf *buf)
{
	struct bt_conn *conn = l2cap->chan.chan.conn;
	struct bt_l2cap_chan *chan;
	struct bt_l2cap_conf_req *req;
	struct bt_l2cap_sig_hdr *hdr;
	struct bt_l2cap_conf_rsp *rsp;
	struct bt_l2cap_conf_opt *opt = NULL;
	uint16_t flags, dcid, opt_len, hint, result = BT_L2CAP_CONF_SUCCESS;
	struct net_buf *rsp_buf;
	int err;

	if (len < sizeof(*req)) {
		LOG_ERR("Too small L2CAP conf req packet size");
		return;
	}

	req = net_buf_pull_mem(buf, sizeof(*req));
	flags = sys_le16_to_cpu(req->flags);
	dcid = sys_le16_to_cpu(req->dcid);
	opt_len = len - sizeof(*req);

	LOG_DBG("dcid 0x%04x flags 0x%02x len %u", dcid, flags, opt_len);

	chan = bt_l2cap_br_lookup_rx_cid(conn, dcid);
	if (!chan) {
		LOG_ERR("rx channel mismatch!");
		struct bt_l2cap_cmd_reject_cid_data data = {
			.scid = req->dcid,
			.dcid = 0,
		};

		l2cap_br_send_reject(l2cap, ident, BT_L2CAP_REJ_INVALID_CID, &data, sizeof(data));
		return;
	}

	rsp_buf = l2cap_br_get_allocated_buf(l2cap);
	__ASSERT(rsp_buf != NULL, "No buffers to send config rsp");

	hdr = net_buf_add(rsp_buf, sizeof(*hdr));
	hdr->code = BT_L2CAP_CONF_RSP;
	hdr->ident = ident;
	rsp = net_buf_add(rsp_buf, sizeof(*rsp));
	(void)memset(rsp, 0, sizeof(*rsp));

	rsp->scid = sys_cpu_to_le16(BR_CHAN(chan)->tx.cid);

	/*
	 * Core 5.4, Vol 3, Part A, section 4.5.
	 * When used in the L2CAP_CONFIGURATION_RSP packet,
	 * the continuation flag shall be set to one if the
	 * flag is set to one in the Request, except for
	 * those error conditions more appropriate for an
	 * L2CAP_COMMAND_REJECT_RSP packet.
	 */
	rsp->flags = sys_cpu_to_le16(flags & BT_L2CAP_CONF_FLAGS_MASK);

	if (!opt_len) {
		LOG_DBG("tx default MTU %u", L2CAP_BR_DEFAULT_MTU);
		BR_CHAN(chan)->tx.mtu = L2CAP_BR_DEFAULT_MTU;
		goto send_rsp;
	}

	while (opt_len >= sizeof(*opt)) {
		opt = net_buf_pull_mem(buf, sizeof(*opt));

		opt_len -= sizeof(*opt);

		/* make sure opt object can get safe dereference in iteration */
		if (opt_len < opt->len) {
			LOG_ERR("Received too short option data");
			result = BT_L2CAP_CONF_REJECT;
			break;
		}

		opt_len -= opt->len;

		hint = opt->type & BT_L2CAP_CONF_HINT;

		switch (opt->type & BT_L2CAP_CONF_MASK) {
		case BT_L2CAP_CONF_OPT_MTU:
			/* getting MTU modifies buf internals */
			result = l2cap_br_conf_opt_mtu(chan, buf, opt->len);
			if (result != BT_L2CAP_CONF_SUCCESS) {
				goto send_rsp;
			}
			break;
		case BT_L2CAP_CONF_OPT_FLUSH_TIMEOUT:
			result = l2cap_br_conf_opt_flush_timeout(chan, buf, opt->len);
			if (result != BT_L2CAP_CONF_SUCCESS) {
				goto send_rsp;
			}
			break;
		case BT_L2CAP_CONF_OPT_QOS:
			result = l2cap_br_conf_opt_qos(chan, buf, opt->len);
			if (result != BT_L2CAP_CONF_SUCCESS) {
				goto send_rsp;
			}
			l2cap_br_conf_add_opt(rsp_buf, opt);
			break;
#if defined(CONFIG_BT_L2CAP_RET_FC)
		case BT_L2CAP_CONF_OPT_RET_FC:
			result = l2cap_br_conf_opt_ret_fc(chan, buf, opt->len);
			if (result != BT_L2CAP_CONF_SUCCESS) {
				goto send_rsp;
			} else {
				l2cap_br_conf_add_opt(rsp_buf, opt);
			}
			break;
		case BT_L2CAP_CONF_OPT_FCS:
			result = l2cap_br_conf_opt_fcs(chan, buf, opt->len);
			if (result != BT_L2CAP_CONF_SUCCESS) {
				goto send_rsp;
			}
			break;
		case BT_L2CAP_CONF_OPT_EXT_FLOW_SPEC:
			result = l2cap_br_conf_opt_ext_flow_spec(chan, buf, opt->len);
			if (result != BT_L2CAP_CONF_SUCCESS) {
				goto send_rsp;
			}
			break;
		case BT_L2CAP_CONF_OPT_EXT_WIN_SIZE:
			result = l2cap_br_conf_opt_ext_win_size(chan, buf, opt->len);
			if (result != BT_L2CAP_CONF_SUCCESS) {
				goto send_rsp;
			} else {
				l2cap_br_conf_add_opt(rsp_buf, opt);
			}
			break;
#endif /* CONFIG_BT_L2CAP_RET_FC */
		default:
			if (!hint) {
				LOG_DBG("option %u not handled", opt->type);
				result = BT_L2CAP_CONF_UNKNOWN_OPT;
				goto send_rsp;
			}
			break;
		}

		/* Update buffer to point at next option */
		net_buf_pull(buf, opt->len);
	}

send_rsp:
	rsp->result = sys_cpu_to_le16(result);

	/*
	 * TODO: If options other than MTU became meaningful then processing
	 * the options chain need to be modified and taken into account when
	 * sending back to peer.
	 */
	if ((result == BT_L2CAP_CONF_UNKNOWN_OPT) || (result == BT_L2CAP_CONF_UNACCEPT)) {
		if (opt) {
			l2cap_br_conf_add_opt(rsp_buf, opt);
		}
	}

	hdr->len = sys_cpu_to_le16(rsp_buf->len - sizeof(*hdr));

	if (result != BT_L2CAP_CONF_SUCCESS) {
		l2cap_send(conn, BT_L2CAP_CID_BR_SIG, rsp_buf);
		return;
	}

#if defined(CONFIG_BT_L2CAP_RET_FC)
	if (BR_CHAN(chan)->tx.fcs != BR_CHAN(chan)->rx.fcs) {
		/* If FCS flag is not consistent of both sides, FCS should be used as default. */
		BR_CHAN(chan)->rx.fcs = BT_L2CAP_BR_FCS_16BIT;
		BR_CHAN(chan)->tx.fcs = BT_L2CAP_BR_FCS_16BIT;
	}

	if (BR_CHAN(chan)->tx.extended_control) {
		/* If peer enables extended control field,
		 * local also needs to enable it.
		 */
		BR_CHAN(chan)->rx.extended_control = true;
	}
#endif /* CONFIG_BT_L2CAP_RET_FC */

	atomic_set_bit(BR_CHAN(chan)->flags, L2CAP_FLAG_CONN_CONF_RSP_SENDING);
	err = bt_l2cap_br_send_cb(conn, BT_L2CAP_CID_BR_SIG, rsp_buf, l2cap_br_config_rsp_sent_cb,
				  UINT_TO_POINTER(BR_CHAN(chan)->tx.cid));
	if (err != 0) {
		atomic_clear_bit(BR_CHAN(chan)->flags, L2CAP_FLAG_CONN_CONF_RSP_SENDING);
		LOG_ERR("Failed to send config response of chan %p (%d)", BR_CHAN(chan), err);
		net_buf_unref(rsp_buf);
		l2cap_br_chan_disconn(chan);
	}
}

static void l2cap_br_disconn_req(struct bt_l2cap_br *l2cap, uint8_t ident, struct net_buf *buf)
{
	struct bt_conn *conn = l2cap->chan.chan.conn;
	struct bt_l2cap_br_chan *chan = NULL;
	struct bt_l2cap_disconn_req *req = (void *)buf->data;
	struct bt_l2cap_disconn_rsp *rsp;
	struct bt_l2cap_sig_hdr *hdr;
	struct bt_l2cap_chan *ch = NULL;
	uint16_t scid, dcid;

	if (buf->len < sizeof(*req)) {
		LOG_ERR("Too small disconn req packet size");
		return;
	}

	dcid = sys_le16_to_cpu(req->dcid);
	scid = sys_le16_to_cpu(req->scid);

	LOG_DBG("dcid 0x%04x scid 0x%04x", dcid, scid);

	/* Lookup, CID checks and removal see one state of the channel list,
	 * whatever thread adds or removes channels meanwhile
	 */
	bt_dev_lock();

	/* Fixed channels are never disconnected */
	if (L2CAP_BR_CID_IS_DYN(dcid)) {
		ch = bt_l2cap_br_lookup_rx_cid(conn, dcid);
	}

	/* The source CID must be the peer's endpoint of the channel, which a
	 * fixed CID never is
	 */
	if ((ch != NULL) && L2CAP_BR_CID_IS_DYN(scid) && (BR_CHAN(ch)->tx.cid == scid)) {
		chan = BR_CHAN(ch);
		bt_l2cap_chan_remove(conn, ch);
	}

	bt_dev_unlock();

	if (ch == NULL) {
		struct bt_l2cap_cmd_reject_cid_data data;

		/* Local endpoint first, which is the destination of the request */
		data.scid = req->dcid;
		data.dcid = req->scid;
		l2cap_br_send_reject(l2cap, ident, BT_L2CAP_REJ_INVALID_CID, &data, sizeof(data));
		return;
	}

	if (chan == NULL) {
		/* The destination CID names a channel and the source CID does
		 * not: the request is silently discarded
		 */
		LOG_WRN("scid 0x%04x is not the remote endpoint of dcid 0x%04x", scid, dcid);
		return;
	}

	buf = l2cap_br_get_allocated_buf(l2cap);
	__ASSERT(buf != NULL, "No buffers to send disconn rsp");

	hdr = net_buf_add(buf, sizeof(*hdr));
	hdr->code = BT_L2CAP_DISCONN_RSP;
	hdr->ident = ident;
	hdr->len = sys_cpu_to_le16(sizeof(*rsp));

	rsp = net_buf_add(buf, sizeof(*rsp));
	rsp->dcid = sys_cpu_to_le16(chan->rx.cid);
	rsp->scid = sys_cpu_to_le16(chan->tx.cid);

	bt_l2cap_br_chan_del(&chan->chan);

	l2cap_send(conn, BT_L2CAP_CID_BR_SIG, buf);
}

static void l2cap_br_connected(struct bt_l2cap_chan *chan)
{
	LOG_DBG("ch %p cid 0x%04x", BR_CHAN(chan), BR_CHAN(chan)->rx.cid);
}

static void l2cap_br_disconnected(struct bt_l2cap_chan *chan)
{
	struct bt_l2cap_br_chan *br_chan = BR_CHAN(chan);
	struct bt_l2cap_br *l2cap = CONTAINER_OF(chan, struct bt_l2cap_br, chan.chan);

	LOG_DBG("ch %p cid 0x%04x", br_chan, br_chan->rx.cid);

	k_work_cancel_delayable(&br_chan->retry_work);
	l2cap->ident = 0;
	l2cap_br_drop_allocated_buf(l2cap);
	l2cap_br_drop_recv_pending_bufs(l2cap);

	if (atomic_test_and_clear_bit(br_chan->flags, L2CAP_FLAG_SIG_INFO_PENDING)) {
		/* Cancel RTX work on signal channel.
		 * Disconnected callback is always called from the Bluetooth
		 * workqueue, which the RTX work also runs on, so this should
		 * always succeed.
		 */
		(void)k_work_cancel_delayable(&br_chan->rtx_work);
		br_chan->ident = 0;
	}

	l2cap_br_echo_clear(l2cap);
}

int bt_l2cap_br_chan_disconnect(struct bt_l2cap_chan *chan)
{
	struct bt_conn *conn = chan->conn;
	struct bt_l2cap_disconn_req *req;
	struct bt_l2cap_sig_hdr *hdr;
	struct bt_l2cap_br_chan *br_chan;
	struct net_buf *buf;

	if (conn == NULL) {
		return -ENOTCONN;
	}

	br_chan = BR_CHAN(chan);

	if (br_chan->state == BT_L2CAP_DISCONNECTING) {
		return -EALREADY;
	}

	if (atomic_test_and_clear_bit(BR_CHAN(chan)->flags, L2CAP_FLAG_CONN_REQ)) {
		LOG_WRN("Connect req is pending on chan %p", chan);
		bt_work_reschedule(&BR_CHAN(chan)->rtx_work, K_NO_WAIT);
		return 0;
	}

	LOG_DBG("chan %p scid 0x%04x dcid 0x%04x", chan, br_chan->rx.cid, br_chan->tx.cid);

	bt_work_schedule(&BR_CHAN(chan)->rtx_work, L2CAP_BR_DISCONN_INIT_TIMEOUT);

	buf = l2cap_br_create_pdu(&br_sig_pool, K_NO_WAIT);
	if (buf == NULL) {
		LOG_WRN("No buffers for disconnect req");
		atomic_set_bit(BR_CHAN(chan)->flags, L2CAP_FLAG_DISCONN_REQ);
		bt_work_schedule(&BR_CHAN(chan)->retry_work, L2CAP_BR_RETRY_INTERVAL);
		return 0;
	}

	atomic_clear_bit(BR_CHAN(chan)->flags, L2CAP_FLAG_DISCONN_REQ);
	hdr = net_buf_add(buf, sizeof(*hdr));
	hdr->code = BT_L2CAP_DISCONN_REQ;
	hdr->ident = l2cap_br_get_ident();
	hdr->len = sys_cpu_to_le16(sizeof(*req));

	req = net_buf_add(buf, sizeof(*req));
	req->dcid = sys_cpu_to_le16(br_chan->tx.cid);
	req->scid = sys_cpu_to_le16(br_chan->rx.cid);

	/* Set the ident for the signaling request */
	br_chan->ident = hdr->ident;

	(void)l2cap_br_chan_send_req(br_chan, buf, L2CAP_BR_DISCONN_TIMEOUT);
	bt_l2cap_br_chan_set_state(chan, BT_L2CAP_DISCONNECTING);

	return 0;
}

static void l2cap_br_disconn_rsp(struct bt_l2cap_br *l2cap, uint8_t ident, struct net_buf *buf)
{
	struct bt_conn *conn = l2cap->chan.chan.conn;
	struct bt_l2cap_br_chan *chan = NULL;
	struct bt_l2cap_disconn_rsp *rsp = (void *)buf->data;
	struct bt_l2cap_chan *ch = NULL;
	uint16_t dcid, scid;

	if (buf->len < sizeof(*rsp)) {
		LOG_ERR("Too small disconn rsp packet size");
		return;
	}

	dcid = sys_le16_to_cpu(rsp->dcid);
	scid = sys_le16_to_cpu(rsp->scid);

	LOG_DBG("dcid 0x%04x scid 0x%04x", dcid, scid);

	/* Lookup, identifier check and removal see one state of the channel
	 * list, whatever thread adds or removes channels meanwhile
	 */
	bt_dev_lock();

	/* Fixed channels are never disconnected */
	if (L2CAP_BR_CID_IS_DYN(dcid)) {
		ch = bt_l2cap_br_lookup_tx_cid(conn, dcid);
	}

	if ((ch != NULL) && (BR_CHAN(ch)->ident == ident)) {
		chan = BR_CHAN(ch);
		bt_l2cap_chan_remove(conn, ch);
	}

	bt_dev_unlock();

	if (ch == NULL) {
		LOG_WRN("No dcid 0x%04x channel found", dcid);
		return;
	}

	if (chan == NULL) {
		LOG_WRN("ident %u is not the pending request's on dcid 0x%04x", ident, dcid);
		return;
	}
	chan->ident = 0U;

	bt_l2cap_br_chan_del(&chan->chan);
}

static void l2cap_br_connect_req(struct bt_l2cap_br *l2cap, struct bt_l2cap_chan *chan)
{
	struct net_buf *buf;
	struct bt_l2cap_sig_hdr *hdr;
	struct bt_l2cap_conn_req *req;

	if (BR_CHAN(chan)->state != BT_L2CAP_CONNECTING) {
		return;
	}

	buf = l2cap_br_create_pdu(&br_sig_pool, K_NO_WAIT);
	if (buf == NULL) {
		LOG_WRN("No buffers for connect req");
		atomic_set_bit(BR_CHAN(chan)->flags, L2CAP_FLAG_CONN_REQ);
		bt_work_schedule(&BR_CHAN(chan)->retry_work, L2CAP_BR_RETRY_INTERVAL);
		return;
	}

	hdr = net_buf_add(buf, sizeof(*hdr));
	hdr->code = BT_L2CAP_CONN_REQ;
	hdr->ident = l2cap_br_get_ident();
	hdr->len = sys_cpu_to_le16(sizeof(*req));

	req = net_buf_add(buf, sizeof(*req));
	req->psm = sys_cpu_to_le16(BR_CHAN(chan)->psm);
	req->scid = sys_cpu_to_le16(BR_CHAN(chan)->rx.cid);

	/* Set the ident for the signaling request */
	BR_CHAN(chan)->ident = hdr->ident;

	if (l2cap_br_chan_send_req(BR_CHAN(chan), buf, L2CAP_BR_CONN_TIMEOUT) == 0) {
		atomic_clear_bit(BR_CHAN(chan)->flags, L2CAP_FLAG_CONN_WAIT_PAIRING);
	}
}

/* The disconnection can have taken the channel while the connect call was waiting */
static void l2cap_br_chan_connect_abort(struct bt_conn *conn, struct bt_l2cap_chan *chan)
{
	sys_snode_t *prev;
	bool is_listed;

	/* Whoever takes the channel off the list releases it */
	bt_dev_lock();
	is_listed = sys_slist_find(&conn->channels, &chan->node, &prev);
	if (is_listed) {
		sys_slist_remove(&conn->channels, prev, &chan->node);
	}
	bt_dev_unlock();

	if (is_listed) {
		bt_l2cap_br_chan_del(chan);
	}
}

static int l2cap_br_chan_connect_start(struct bt_conn *conn, struct bt_l2cap_chan *chan)
{
	struct bt_l2cap_br *l2cap;

	switch (l2cap_br_conn_security(conn, chan, BR_CHAN(chan)->psm)) {
	case L2CAP_CONN_SECURITY_PENDING:
		/*
		 * Authentication was triggered or the remote's features are awaited, wait with
		 * sending request on the context of either.
		 */
		return 0;
	case L2CAP_CONN_SECURITY_PASSED:
		break;
	case L2CAP_CONN_SECURITY_REJECT:
	default:
		l2cap_br_chan_connect_abort(conn, chan);
		return -EIO;
	}

	l2cap = l2cap_br_find_signal_channel(conn);
	if (l2cap == NULL) {
		LOG_ERR("Signaling channel not found");
		l2cap_br_chan_connect_abort(conn, chan);
		return -ENOTCONN;
	}

	bt_work_schedule(&BR_CHAN(chan)->rtx_work, L2CAP_BR_CONN_INIT_TIMEOUT);
	l2cap_br_connect_req(l2cap, chan);
	return 0;
}

int bt_l2cap_br_chan_connect(struct bt_conn *conn, struct bt_l2cap_chan *chan, uint16_t psm)
{
	struct bt_l2cap_br_chan *br_chan = BR_CHAN(chan);
#if defined(CONFIG_BT_L2CAP_RET_FC)
	int err;
#endif /* CONFIG_BT_L2CAP_RET_FC */

	if (!psm) {
		return -EINVAL;
	}

	if (br_chan->psm) {
		return -EEXIST;
	}

	/* PSM must be odd and lsb of upper byte must be 0 */
	if ((psm & 0x0101) != 0x0001) {
		return -EINVAL;
	}

	if (br_chan->required_sec_level > BT_SECURITY_L4) {
		return -EINVAL;
	} else if (br_chan->required_sec_level == BT_SECURITY_L0 && psm != L2CAP_BR_PSM_SDP) {
		br_chan->required_sec_level = BT_SECURITY_L1;
	}

	switch (br_chan->state) {
	case BT_L2CAP_CONNECTED:
		/* Already connected */
		return -EISCONN;
	case BT_L2CAP_DISCONNECTED:
		/* Can connect */
		break;
	case BT_L2CAP_CONFIG:
	case BT_L2CAP_DISCONNECTING:
	default:
		/* Bad context */
		return -EBUSY;
	}

	if (!br_chan->rx.mtu) {
		br_chan->rx.mtu = BT_L2CAP_RX_MTU;
	}
#if defined(CONFIG_BT_L2CAP_RET_FC)
	err = l2cap_br_check_chan_config(conn, br_chan);
	if (err) {
		return err;
	}
#else
	br_chan->rx.mtu = MIN(br_chan->rx.mtu, BT_L2CAP_RX_MTU);
#endif /* CONFIG_BT_L2CAP_RET_FC */

	if (!l2cap_br_chan_add(conn, chan, l2cap_br_chan_destroy)) {
		return -ENOMEM;
	}

	br_chan->psm = psm;
	bt_l2cap_br_chan_set_state(chan, BT_L2CAP_CONNECTING);

	return l2cap_br_chan_connect_start(conn, chan);
}

static void l2cap_br_conn_rsp(struct bt_l2cap_br *l2cap, uint8_t ident, struct net_buf *buf)
{
	struct bt_conn *conn = l2cap->chan.chan.conn;
	struct bt_l2cap_chan *chan;
	struct bt_l2cap_conn_rsp *rsp = (void *)buf->data;
	uint16_t dcid, scid, result, status;
	struct bt_l2cap_br_chan *br_chan;

	if (buf->len < sizeof(*rsp)) {
		LOG_ERR("Too small L2CAP conn rsp packet size");
		return;
	}

	dcid = sys_le16_to_cpu(rsp->dcid);
	scid = sys_le16_to_cpu(rsp->scid);
	result = sys_le16_to_cpu(rsp->result);
	status = sys_le16_to_cpu(rsp->status);

	LOG_DBG("dcid 0x%04x scid 0x%04x result %u status %u", dcid, scid, result, status);

	chan = bt_l2cap_br_lookup_rx_cid(conn, scid);
	if (!chan) {
		LOG_ERR("No scid 0x%04x channel found", scid);
		return;
	}

	br_chan = BR_CHAN(chan);
	if (br_chan->ident != ident) {
		LOG_WRN("ident mismatch (%u != %u)!", br_chan->ident, ident);
		return;
	}
	br_chan->ident = 0;

	/* Release RTX work since got the response */
	k_work_cancel_delayable(&br_chan->rtx_work);

	if (br_chan->state != BT_L2CAP_CONNECTING) {
		LOG_DBG("Invalid channel %p state %s", chan,
			bt_l2cap_chan_state_str(br_chan->state));
		return;
	}

	switch (result) {
	case BT_L2CAP_BR_SUCCESS:
		br_chan->ident = 0U;
		BR_CHAN(chan)->tx.cid = dcid;
		bt_l2cap_br_chan_set_state(chan, BT_L2CAP_CONFIG);
		l2cap_br_config_req(l2cap, chan);
		atomic_clear_bit(BR_CHAN(chan)->flags, L2CAP_FLAG_CONN_PENDING);
		break;
	case BT_L2CAP_BR_PENDING:
		br_chan->ident = ident;
		bt_work_reschedule(&br_chan->rtx_work, L2CAP_BR_CONN_TIMEOUT);
		break;
	default:
		l2cap_br_chan_cleanup(chan);
		break;
	}
}

int bt_l2cap_br_chan_send_cb(struct bt_l2cap_chan *chan, struct net_buf *buf, bt_conn_tx_cb_t cb,
			     void *user_data)
{
	struct bt_l2cap_br_chan *br_chan;

	if (!buf || !chan) {
		return -EINVAL;
	}

	br_chan = BR_CHAN(chan);

	LOG_DBG("chan %p buf %p len %zu", chan, buf, net_buf_frags_len(buf));

	if (!chan->conn || chan->conn->state != BT_CONN_CONNECTED) {
		return -ENOTCONN;
	}

	if (atomic_test_bit(chan->status, BT_L2CAP_STATUS_SHUTDOWN)) {
		return -ESHUTDOWN;
	}

	if (buf->len > br_chan->tx.mtu) {
		LOG_ERR("attempt to send %u bytes on %u MTU chan", buf->len, br_chan->tx.mtu);
		return -EMSGSIZE;
	}

	return bt_l2cap_br_send_cb(br_chan->chan.conn, br_chan->tx.cid, buf, cb, user_data);
}

int bt_l2cap_br_chan_send(struct bt_l2cap_chan *chan, struct net_buf *buf)
{
	return bt_l2cap_br_chan_send_cb(chan, buf, NULL, NULL);
}

static struct bt_l2cap_br_chan *bt_l2cap_br_lookup_ident(struct bt_conn *conn, uint8_t ident)
{
	struct bt_l2cap_chan *chan;

	SYS_SLIST_FOR_EACH_CONTAINER(&conn->channels, chan, node) {
		if (BR_CHAN(chan)->ident == ident) {
			return BR_CHAN(chan);
		}
	}

	return NULL;
}

static void l2cap_br_reject_rsp(struct bt_l2cap_br *l2cap, uint8_t ident, struct net_buf *buf)
{
	struct bt_conn *conn = l2cap->chan.chan.conn;
	struct bt_l2cap_br_chan *chan;

	if ((l2cap->echo_ident != 0U) && (ident == l2cap->echo_ident)) {
		LOG_WRN("ECHO REQ rejected");
		l2cap_br_echo_clear(l2cap);
		return;
	}

	do {
		chan = bt_l2cap_br_lookup_ident(conn, ident);
		if (chan != NULL) {
			/* Clear the ident to avoid the endless loop */
			chan->ident = 0;
			l2cap_br_chan_disconn(&chan->chan);
		}
	} while (chan != NULL);
}

static bool l2cap_br_echo_req_cb_registered(void)
{
	struct bt_l2cap_br_echo_cb *callback;

	SYS_SLIST_FOR_EACH_CONTAINER(&bt_l2cap_br_echo_cbs, callback, _node) {
		if (callback->req != NULL) {
			return true;
		}
	}

	return false;
}

/* Answer an Echo Request with an Echo Response without data */
static void l2cap_br_send_echo_rsp(struct bt_l2cap_br *l2cap, uint8_t ident)
{
	struct bt_l2cap_sig_hdr *hdr;
	struct net_buf *buf;

	buf = l2cap_br_get_allocated_buf(l2cap);
	__ASSERT(buf != NULL, "No buffers to send echo rsp");

	hdr = net_buf_add(buf, sizeof(*hdr));
	hdr->code = BT_L2CAP_ECHO_RSP;
	hdr->ident = ident;
	hdr->len = 0U;

	l2cap_send(l2cap->chan.chan.conn, BT_L2CAP_CID_BR_SIG, buf);
}

static void l2cap_br_echo_req(struct bt_l2cap_br *l2cap, uint8_t ident, struct net_buf *buf)
{
	struct bt_conn *conn = l2cap->chan.chan.conn;
	struct bt_l2cap_br_echo_cb *callback;
	struct net_buf_simple_state state;

	if (!l2cap_br_echo_req_cb_registered()) {
		/* An Echo Request is always to be answered */
		l2cap_br_send_echo_rsp(l2cap, ident);
		return;
	}

	net_buf_simple_save(&buf->b, &state);

	SYS_SLIST_FOR_EACH_CONTAINER(&bt_l2cap_br_echo_cbs, callback, _node) {
		if (callback->req) {
			/* The callback is to answer with bt_l2cap_br_echo_rsp() */
			callback->req(conn, ident, buf);
			/* The next callback gets the data whatever this one pulled */
			net_buf_simple_restore(&buf->b, &state);
		}
	}
}

static void l2cap_br_echo_rsp(struct bt_l2cap_br *l2cap, uint8_t ident, struct net_buf *buf)
{
	struct bt_conn *conn = l2cap->chan.chan.conn;
	struct bt_l2cap_br_echo_cb *callback;
	struct net_buf_simple_state state;

	if ((l2cap->echo_ident == 0U) || (ident != l2cap->echo_ident)) {
		/* Not a response to the outstanding request, if any */
		LOG_WRN("ident mismatch (%u != %u)!", l2cap->echo_ident, ident);
		return;
	}

	/* Cleared first so that the callbacks can send the next request */
	l2cap_br_echo_clear(l2cap);

	net_buf_simple_save(&buf->b, &state);

	SYS_SLIST_FOR_EACH_CONTAINER(&bt_l2cap_br_echo_cbs, callback, _node) {
		if (callback->rsp) {
			callback->rsp(conn, buf);
			/* The next callback gets the data whatever this one pulled */
			net_buf_simple_restore(&buf->b, &state);
		}
	}
}

static void l2cap_br_sig_handle(struct bt_l2cap_br *l2cap, struct bt_l2cap_sig_hdr *hdr,
				struct net_buf *buf)
{
	uint16_t len;
	struct net_buf_simple_state state;

	len = sys_le16_to_cpu(hdr->len);

	net_buf_simple_save(&buf->b, &state);

	/* Leave out any commands that follow in the same signaling packet */
	buf->len = len;

	switch (hdr->code) {
	case BT_L2CAP_INFO_RSP:
		l2cap_br_info_rsp(l2cap, hdr->ident, buf);
		break;
	case BT_L2CAP_INFO_REQ:
		l2cap_br_info_req(l2cap, hdr->ident, buf);
		break;
	case BT_L2CAP_DISCONN_REQ:
		l2cap_br_disconn_req(l2cap, hdr->ident, buf);
		break;
	case BT_L2CAP_CONN_REQ:
		l2cap_br_conn_req(l2cap, hdr->ident, buf);
		break;
	case BT_L2CAP_CONF_RSP:
		l2cap_br_conf_rsp(l2cap, hdr->ident, len, buf);
		break;
	case BT_L2CAP_CONF_REQ:
		l2cap_br_conf_req(l2cap, hdr->ident, len, buf);
		break;
	case BT_L2CAP_DISCONN_RSP:
		l2cap_br_disconn_rsp(l2cap, hdr->ident, buf);
		break;
	case BT_L2CAP_CONN_RSP:
		l2cap_br_conn_rsp(l2cap, hdr->ident, buf);
		break;
	case BT_L2CAP_CMD_REJECT:
		l2cap_br_reject_rsp(l2cap, hdr->ident, buf);
		break;
	case BT_L2CAP_ECHO_REQ:
		l2cap_br_echo_req(l2cap, hdr->ident, buf);
		break;
	case BT_L2CAP_ECHO_RSP:
		l2cap_br_echo_rsp(l2cap, hdr->ident, buf);
		break;
	default:
		LOG_WRN("Unknown/Unsupported L2CAP PDU code 0x%02x", hdr->code);
		l2cap_br_send_reject(l2cap, hdr->ident, BT_L2CAP_REJ_NOT_UNDERSTOOD, NULL, 0);
		break;
	}

	net_buf_simple_restore(&buf->b, &state);
	(void)net_buf_pull_mem(buf, len);
}

static bool l2cap_br_is_tx_buf_required(const struct bt_l2cap_sig_hdr *hdr)
{
	if (hdr == NULL) {
		return true;
	}

	switch (hdr->code) {
	case BT_L2CAP_INFO_RSP:
	case BT_L2CAP_INFO_REQ:
	case BT_L2CAP_DISCONN_REQ:
	case BT_L2CAP_CONN_REQ:
	case BT_L2CAP_CONF_REQ:
	default:
		return true;
	case BT_L2CAP_ECHO_REQ:
		/* The stack answers it unless a req callback is to */
		return !l2cap_br_echo_req_cb_registered();
	case BT_L2CAP_CONF_RSP:
	case BT_L2CAP_DISCONN_RSP:
	case BT_L2CAP_CONN_RSP:
	case BT_L2CAP_CMD_REJECT:
	case BT_L2CAP_ECHO_RSP:
		return false;
	}

	__ASSERT_NO_MSG(false);
	CODE_UNREACHABLE;
}

static struct bt_l2cap_sig_hdr *l2cap_br_parse_hdr(struct net_buf *buf)
{
	struct bt_l2cap_sig_hdr *hdr;
	uint16_t len;

	if (buf->len < sizeof(*hdr)) {
		LOG_ERR("Too small L2CAP signaling PDU");
		return NULL;
	}

	hdr = net_buf_pull_mem(buf, sizeof(*hdr));
	len = sys_le16_to_cpu(hdr->len);

	LOG_DBG("Signaling code 0x%02x ident %u len %u", hdr->code, hdr->ident, len);

	if (buf->len < len) {
		LOG_ERR("L2CAP length is short (%u < %u)", buf->len, len);
		return NULL;
	}

	return hdr;
}

static int l2cap_br_recv(struct bt_l2cap_chan *chan, struct net_buf *buf)
{
	struct bt_l2cap_br *l2cap = CONTAINER_OF(chan, struct bt_l2cap_br, chan.chan);
	struct bt_l2cap_sig_hdr *hdr;
	struct bt_l2cap_br_recv_pending *recv_pending;
	struct bt_conn *conn = chan->conn;
	uint16_t len;

	if (conn == NULL) {
		return 0;
	}

	if (l2cap->recv_pending.buf != NULL && l2cap->recv_pending.buf != buf) {
		int err;

		err = k_mem_slab_alloc(&br_recv_pending_pool, (void **)&recv_pending, K_NO_WAIT);
		if (err != 0) {
			/* There are two possible causes for this issue:
			 * 1. When `CONFIG_BT_HCI_ACL_FLOW_CONTROL` is enabled,
			 *    `L2CAP_BR_RECV_PENDING_POOL_COUNT` is less than the number of
			 *    `acl_in_pool` net buffers. The solution is to align these values.
			 *    Increasing `CONFIG_BT_L2CAP_SIG_TX_BUF_COUNT` can also alleviate it.
			 * 2. `CONFIG_BT_HCI_ACL_FLOW_CONTROL` is disabled. Since a unified HCI RX
			 *    pool is used, the number of net buffers in the data reception pool
			 *    exceeds the count of `br_recv_pending_pool`. An optimization is to
			 *    increase `CONFIG_BT_L2CAP_SIG_TX_BUF_COUNT` so that it is at least
			 *    `ACL_CONN * 1 + L2CAP_CHANNEL * 2`. Here, `ACL_CONN` represents the
			 *    maximum number of simultaneous ACL connections, and `L2CAP_CHANNEL`
			 *    represents the maximum number of L2CAP channels being created or
			 *    accepted simultaneously.
			 *
			 * In short, the number of L2CAP channel connections being simultaneously
			 * created and accepted should be minimized to alleviate or even avoid
			 * this issue.
			 */
			LOG_WRN("No available recv_pending buffers, drop signaling received buf");
			return 0;
		}
		recv_pending->buf = net_buf_ref(buf);
		net_buf_simple_save(&buf->b, &recv_pending->state);
		k_queue_append(&l2cap->recv_pending_queue, recv_pending);
		bt_work_schedule(&BR_CHAN(chan)->retry_work, L2CAP_BR_RETRY_INTERVAL);
		return 0;
	}

	if (l2cap->recv_pending.buf == NULL) {
		l2cap->recv_pending.buf = net_buf_ref(buf);
	}

	while (buf->len > 0) {
		net_buf_simple_save(&buf->b, &l2cap->recv_pending.state);

		hdr = l2cap_br_parse_hdr(buf);
		if (l2cap_br_is_tx_buf_required(hdr) && !l2cap_br_allocate_buf(l2cap)) {
			bt_work_schedule(&BR_CHAN(chan)->retry_work, L2CAP_BR_RETRY_INTERVAL);
			LOG_DBG("No net buffers available");
			return 0;
		}

		if (hdr == NULL) {
			goto reject;
		}

		len = sys_le16_to_cpu(hdr->len);

		if (!hdr->ident) {
			LOG_ERR("Invalid ident value in L2CAP PDU");
			(void)net_buf_pull_mem(buf, len);
			continue;
		}

		if (l2cap->ident == 0) {
			LOG_DBG("Save identifier of the first request in the L2CAP packet.");
			l2cap->ident = hdr->ident;
		}

		l2cap_br_sig_handle(l2cap, hdr, buf);
		l2cap_br_drop_allocated_buf(l2cap);
	}

	goto done;

reject:
	if (l2cap->ident != 0) {
		l2cap_br_send_reject(l2cap, l2cap->ident, BT_L2CAP_REJ_NOT_UNDERSTOOD, NULL, 0);
	}

done:
	l2cap->ident = 0;
	l2cap_br_drop_allocated_buf(l2cap);
	l2cap_br_recv_pending_done(l2cap);
	return 0;
}

/* Returns true when the channel was released and must not be touched any more */
static bool l2cap_br_pend_conn_req_reply_sec_block(struct bt_l2cap_br *l2cap,
						   struct bt_l2cap_chan *chan, bool retry)
{
	/* Send response to connection request only when in acceptor role */
	if (!atomic_test_bit(BR_CHAN(chan)->flags, L2CAP_FLAG_CONN_ACCEPTOR)) {
		return false;
	}

	if (BR_CHAN(chan)->state != BT_L2CAP_CONNECTING) {
		return false;
	}

	if (!l2cap_br_allocate_buf(l2cap)) {
		LOG_WRN("No buffers for conn rsp (sec block)");
		if (!retry) {
			return false;
		}

		/* The refusal replaces a success still waiting for a buffer */
		atomic_clear_bit(BR_CHAN(chan)->flags, L2CAP_FLAG_CONN_RSP_SUCCESS);
		atomic_set_bit(BR_CHAN(chan)->flags, L2CAP_FLAG_CONN_RSP_SEC_BLOCK);
		bt_work_schedule(&l2cap->chan.retry_work, L2CAP_BR_RETRY_INTERVAL);
		return false;
	}

	(void)l2cap_br_conn_req_reply(l2cap, chan, BT_L2CAP_BR_ERR_SEC_BLOCK);

	/* The refusal closes the channel, so the peer can retry with the same SCID */
	l2cap_br_chan_cleanup(chan);

	return true;
}

static void l2cap_br_pend_conn_req_reply_success(struct bt_l2cap_br *l2cap,
						 struct bt_l2cap_chan *chan)
{
	/* Send response to connection request only when in acceptor role */
	if (!atomic_test_bit(BR_CHAN(chan)->flags, L2CAP_FLAG_CONN_ACCEPTOR)) {
		return;
	}

	if (BR_CHAN(chan)->state != BT_L2CAP_CONNECTING) {
		return;
	}

	if (!l2cap_br_allocate_buf(l2cap)) {
		LOG_WRN("No buffers for conn rsp (success)");
		atomic_set_bit(BR_CHAN(chan)->flags, L2CAP_FLAG_CONN_RSP_SUCCESS);
		bt_work_schedule(&BR_CHAN(chan)->retry_work, L2CAP_BR_RETRY_INTERVAL);
		return;
	}

	if (l2cap_br_conn_req_reply(l2cap, chan, BT_L2CAP_BR_SUCCESS) != 0) {
		bt_work_schedule(&BR_CHAN(chan)->rtx_work, L2CAP_BR_CONN_TIMEOUT);
		return;
	}

	atomic_clear_bit(BR_CHAN(chan)->flags, L2CAP_FLAG_CONN_WAIT_PAIRING);
	bt_l2cap_br_chan_set_state(chan, BT_L2CAP_CONFIG);
	/*
	 * Initialize config request since remote needs to know
	 * local MTU segmentation.
	 */
	l2cap_br_config_req(l2cap, chan);
}

#define _L2CAP_BR_RETRY(_w) k_work_delayable_from_work(_w)
#define L2CAP_BR_RETRY(_w) CONTAINER_OF(_L2CAP_BR_RETRY(_w), struct bt_l2cap_br_chan, retry_work)

static void l2cap_br_retry_signaling_handler(struct bt_l2cap_br *l2cap)
{
	if (l2cap->recv_pending.buf == NULL) {
		l2cap_br_recv_pending_done(l2cap);
	}

	if (l2cap->recv_pending.buf == NULL) {
		return;
	}

	net_buf_simple_restore(&l2cap->recv_pending.buf->b, &l2cap->recv_pending.state);
	if (l2cap->chan.chan.conn != NULL) {
		(void)l2cap_br_recv(&l2cap->chan.chan, l2cap->recv_pending.buf);
	}
}

/* Returns true when the channel was released and must not be touched any more */
static bool l2cap_br_conn_sec_failed(struct bt_l2cap_br *l2cap, struct bt_l2cap_chan *chan)
{
	/*
	 * Security procedure status is non-zero so respond with
	 * security violation only as channel acceptor.
	 */
	if (atomic_test_bit(BR_CHAN(chan)->flags, L2CAP_FLAG_CONN_ACCEPTOR)) {
		return l2cap_br_pend_conn_req_reply_sec_block(l2cap, chan, true);
	}

	/* Release channel allocated to outgoing connection request */
	if (atomic_test_bit(BR_CHAN(chan)->flags, L2CAP_FLAG_CONN_PENDING)) {
		l2cap_br_chan_cleanup(chan);
		return true;
	}

	return false;
}

/* Runs from the work of the signaling channel, as releasing a channel from its own work would have
 * the kernel use the work item after the application got the channel back.
 *
 * Returns true when a channel was released. Its callbacks can block, and any other channel can be
 * gone by then, so the caller starts over.
 */
static bool l2cap_br_retry_sec_block(struct bt_l2cap_br *l2cap)
{
	struct bt_conn *conn = l2cap->chan.chan.conn;
	struct bt_l2cap_chan *chan;

	if (conn == NULL) {
		return false;
	}

	/*
	 * An existing pairing need not raise required_sec_level, and its security result
	 * can arrive after Simple Pairing Complete clears BT_CONN_BR_PAIRING.
	 */
	SYS_SLIST_FOR_EACH_CONTAINER(&conn->channels, chan, node) {
		const bt_security_t required_sec_level = BR_CHAN(chan)->required_sec_level;
		bool is_released = false;

		if (atomic_test_and_clear_bit(BR_CHAN(chan)->flags,
					      L2CAP_FLAG_CONN_RSP_SEC_BLOCK)) {
			is_released = l2cap_br_pend_conn_req_reply_sec_block(l2cap, chan, true);
		} else if ((BR_CHAN(chan)->state == BT_L2CAP_CONNECTING) &&
			   atomic_test_bit(BR_CHAN(chan)->flags, L2CAP_FLAG_CONN_PENDING) &&
			   (conn->sec_level < required_sec_level) &&
			   (conn->required_sec_level < required_sec_level) &&
			   !atomic_test_bit(BR_CHAN(chan)->flags, L2CAP_FLAG_CONN_WAIT_PAIRING)) {
			/* What this channel waited for did not start: no result will come */
			is_released = l2cap_br_conn_sec_failed(l2cap, chan);
		}

		if (is_released) {
			return true;
		}
	}

	return false;
}

void bt_l2cap_br_security_not_started(struct bt_conn *conn)
{
	struct bt_l2cap_br *l2cap = l2cap_br_find_signal_channel(conn);

	if (l2cap != NULL) {
		bt_work_reschedule(&l2cap->chan.retry_work, K_NO_WAIT);
	}
}

static void l2cap_br_retry_handler(struct k_work *work)
{
	struct bt_l2cap_br *l2cap = NULL;
	struct bt_l2cap_br_chan *chan = L2CAP_BR_RETRY(work);

	if (chan->rx.cid == BT_L2CAP_CID_BR_SIG) {
		l2cap = CONTAINER_OF(chan, struct bt_l2cap_br, chan);
		LOG_DBG("Retry BR/EDR signalling channel handler");
		while (l2cap_br_retry_sec_block(l2cap)) {
			/* A channel was released, look for the next one */
		}

		l2cap_br_retry_signaling_handler(l2cap);
	}

	if (chan->chan.conn == NULL) {
		/* The underlying connection is already gone; there is nothing
		 * left for the timeout to act on.
		 */
		return;
	}

	/* Sending the configuration response completed, see
	 * l2cap_br_config_rsp_sent_cb()
	 */
	if (atomic_test_and_clear_bit(chan->flags, L2CAP_FLAG_CONN_CONF_RSP_FAILED)) {
		/* A channel that is already disconnecting is cleaned up by its
		 * rtx_work or with the ACL. Cleaning it up here would cancel
		 * this work item from its own handler.
		 */
		if (chan->state == BT_L2CAP_CONFIG) {
			(void)bt_l2cap_br_chan_disconnect(&chan->chan);
		}

		return;
	}

	if (atomic_test_and_clear_bit(chan->flags, L2CAP_FLAG_CONN_CONF_RSP_SENT)) {
		l2cap_br_config_rsp_complete(&chan->chan);
	}

	if (l2cap == NULL) {
		l2cap = l2cap_br_find_signal_channel(chan->chan.conn);
	}

	if (l2cap == NULL) {
		LOG_WRN("Invalid signaling channel");
		return;
	}

	if (atomic_test_and_clear_bit(chan->flags, L2CAP_FLAG_SIG_INFO_FEAT_REQ)) {
		l2cap_br_get_info_req(l2cap);
	}

	if (atomic_test_and_clear_bit(chan->flags, L2CAP_FLAG_CONN_RSP_SUCCESS)) {
		l2cap_br_pend_conn_req_reply_success(l2cap, &chan->chan);
	}

	if (atomic_test_and_clear_bit(chan->flags, L2CAP_FLAG_CONN_CONF_REQ)) {
		l2cap_br_config_req(l2cap, &chan->chan);
	}

	if (atomic_test_and_clear_bit(chan->flags, L2CAP_FLAG_CONN_REQ)) {
		l2cap_br_connect_req(l2cap, &chan->chan);
	}

	if (atomic_test_and_clear_bit(chan->flags, L2CAP_FLAG_DISCONN_REQ)) {
		(void)bt_l2cap_br_chan_disconnect(&chan->chan);
	}
}

/* Returns true when the channel was released and must not be touched any more */
static bool l2cap_br_conn_pend(struct bt_l2cap_br *l2cap, struct bt_l2cap_chan *chan,
			       uint8_t status)
{
	if (BR_CHAN(chan)->state != BT_L2CAP_CONNECTING) {
		return false;
	}

	/* A refusal waiting for a buffer stands, whatever the link gets to in the meantime */
	if (atomic_test_bit(BR_CHAN(chan)->flags, L2CAP_FLAG_CONN_RSP_SEC_BLOCK)) {
		return false;
	}

	LOG_DBG("chan %p status 0x%02x encr 0x%02x", chan, status, chan->conn->encrypt);

	/*
	 * A channel waiting for the features is not waiting for a procedure that failed. A
	 * procedure that succeeded below the level of a channel does not help it.
	 */
	if (!l2cap_br_chan_waits_for_features(chan) &&
	    ((status != 0) || ((chan->conn->encrypt != 0U) &&
			       (chan->conn->sec_level < BR_CHAN(chan)->required_sec_level)))) {
		return l2cap_br_conn_sec_failed(l2cap, chan);
	}

	if (chan->conn->encrypt == 0) {
		return false;
	}

	/*
	 * Keep the existing deadline while a connection request or response waits for a buffer.
	 * For incoming connection state send confirming outstanding
	 * response and initiate configuration request.
	 */
	if (atomic_test_bit(BR_CHAN(chan)->flags, L2CAP_FLAG_CONN_ACCEPTOR)) {
		atomic_clear_bit(BR_CHAN(chan)->flags, L2CAP_FLAG_CONN_PENDING);
		l2cap_br_pend_conn_req_reply_success(l2cap, chan);
		return false;
	}

	if (atomic_test_and_clear_bit(BR_CHAN(chan)->flags, L2CAP_FLAG_CONN_PENDING)) {
		l2cap_br_connect_req(l2cap, chan);
	}

	return false;
}

void l2cap_br_encrypt_change(struct bt_conn *conn, uint8_t hci_status)
{
	struct bt_l2cap_chan *chan, *next;
	struct bt_l2cap_br *l2cap;
	struct bt_l2cap_chan *sig_ch = bt_l2cap_br_lookup_tx_cid(conn, BT_L2CAP_CID_BR_SIG);
	const sys_snode_t *last;

	if (sig_ch == NULL) {
		LOG_ERR("Invalid BR SIG channel");
		return;
	}

	l2cap = CONTAINER_OF(sig_ch, struct bt_l2cap_br, chan.chan);

	/* A callback can start a channel, which then waits for a procedure of its own */
	last = sys_slist_peek_tail(&conn->channels);

	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&conn->channels, chan, next, node) {
		const bool is_last = (&chan->node == last);

		if (!l2cap_br_conn_pend(l2cap, chan, hci_status) && chan->ops &&
		    chan->ops->encrypt_change) {
			chan->ops->encrypt_change(chan, hci_status);
		}

		if (is_last) {
			break;
		}
	}
}

static struct bt_l2cap_chan *l2cap_br_chan_waiting_for_features(struct bt_conn *conn)
{
	struct bt_l2cap_chan *chan;

	SYS_SLIST_FOR_EACH_CONTAINER(&conn->channels, chan, node) {
		if (l2cap_br_chan_waits_for_features(chan)) {
			return chan;
		}
	}

	return NULL;
}

void bt_l2cap_br_remote_features_done(struct bt_conn *conn)
{
	struct bt_l2cap_br *l2cap = l2cap_br_find_signal_channel(conn);
	struct bt_l2cap_chan *chan;

	if (l2cap == NULL) {
		return;
	}

	/* From the start of the list every time: starting a channel can block, and any other
	 * channel can be gone by then. One that was handled does not wait any more.
	 */
	chan = l2cap_br_chan_waiting_for_features(conn);
	while (chan != NULL) {
		atomic_clear_bit(BR_CHAN(chan)->flags, L2CAP_FLAG_CONN_PENDING);

		if (!atomic_test_bit(BR_CHAN(chan)->flags, L2CAP_FLAG_CONN_ACCEPTOR)) {
			(void)l2cap_br_chan_connect_start(conn, chan);
		} else if (BT_FEAT_HOST_SSP(conn->br.features) && (conn->encrypt == 0U)) {
			/* The answer l2cap_br_conn_req() gives when it knows the features: the
			 * channel is refused and the link stays.
			 */
			(void)l2cap_br_pend_conn_req_reply_sec_block(l2cap, chan, true);
		} else {
			l2cap_br_pend_conn_req_reply_success(l2cap, chan);
		}

		chan = l2cap_br_chan_waiting_for_features(conn);
	}
}

static void check_fixed_channel(struct bt_l2cap_chan *chan)
{
	struct bt_l2cap_br_chan *br_chan = BR_CHAN(chan);

	if (br_chan->rx.cid < L2CAP_BR_CID_DYN_START) {
		connect_fixed_channel(br_chan);
	}
}

/* A receiver returning -EINPROGRESS owns the reference it was given until it
 * calls bt_l2cap_chan_recv_complete(), while the caller still releases its own.
 */
static int l2cap_br_chan_recv(struct bt_l2cap_chan *chan, struct net_buf *buf)
{
	int err;

	err = chan->ops->recv(chan, net_buf_ref(buf));
	if (err != -EINPROGRESS) {
		net_buf_unref(buf);
	}

	return err;
}

#if defined(CONFIG_BT_L2CAP_RET_FC)
static bool bt_l2cap_br_check_tx_seq_out_of_sequence(struct bt_l2cap_br_chan *br_chan,
						     uint16_t tx_seq)
{
	uint16_t outstanding_frames;
	uint16_t tx_frames;

	outstanding_frames =
		(br_chan->buffer_seq + br_chan->rx.max_window) - br_chan->expected_tx_seq;
	tx_frames = (uint16_t)(tx_seq - br_chan->expected_tx_seq);

	if ((br_chan->tx.mode == BT_L2CAP_BR_LINK_MODE_ERET) ||
	    (br_chan->tx.mode == BT_L2CAP_BR_LINK_MODE_STREAM)) {
		if (br_chan->tx.extended_control) {
			outstanding_frames = outstanding_frames % BT_L2CAP_EXT_CONTROL_SEQ_MAX;
			tx_frames = tx_frames % BT_L2CAP_EXT_CONTROL_SEQ_MAX;
		} else {
			outstanding_frames = outstanding_frames % BT_L2CAP_CONTROL_SEQ_MAX;
			tx_frames = tx_frames % BT_L2CAP_CONTROL_SEQ_MAX;
		}
	} else if ((br_chan->tx.mode == BT_L2CAP_BR_LINK_MODE_RET) ||
		   (br_chan->tx.mode == BT_L2CAP_BR_LINK_MODE_FC)) {
		outstanding_frames = outstanding_frames % BT_L2CAP_CONTROL_SEQ_MAX;
		tx_frames = tx_frames % BT_L2CAP_CONTROL_SEQ_MAX;
	}

	if (tx_frames && (tx_frames < outstanding_frames)) {
		return true;
	}

	return false;
}

static bool bt_l2cap_br_check_tx_seq_duplicated(struct bt_l2cap_br_chan *br_chan, uint16_t tx_seq)
{
	uint16_t outstanding_frames;
	uint16_t tx_frames;

	outstanding_frames = (uint16_t)(br_chan->expected_tx_seq - br_chan->buffer_seq - 1);
	tx_frames = (uint16_t)(tx_seq - br_chan->buffer_seq);

	if ((br_chan->tx.mode == BT_L2CAP_BR_LINK_MODE_ERET) ||
	    (br_chan->tx.mode == BT_L2CAP_BR_LINK_MODE_STREAM)) {
		if (br_chan->tx.extended_control) {
			outstanding_frames = outstanding_frames % BT_L2CAP_EXT_CONTROL_SEQ_MAX;
			tx_frames = tx_frames % BT_L2CAP_EXT_CONTROL_SEQ_MAX;
		} else {
			outstanding_frames = outstanding_frames % BT_L2CAP_CONTROL_SEQ_MAX;
			tx_frames = tx_frames % BT_L2CAP_CONTROL_SEQ_MAX;
		}
	} else if ((br_chan->tx.mode == BT_L2CAP_BR_LINK_MODE_RET) ||
		   (br_chan->tx.mode == BT_L2CAP_BR_LINK_MODE_FC)) {
		outstanding_frames = outstanding_frames % BT_L2CAP_CONTROL_SEQ_MAX;
		tx_frames = tx_frames % BT_L2CAP_CONTROL_SEQ_MAX;
	}

	if (tx_frames <= outstanding_frames) {
		return true;
	}

	return false;
}

static void bt_l2cap_br_update_srej(struct bt_l2cap_br_chan *br_chan, uint16_t req_seq)
{
	if (bt_l2cap_br_check_req_seq_valid(br_chan, req_seq)) {
		struct bt_l2cap_br_window *tx_win, *next;

		SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&br_chan->_pdu_outstanding, tx_win, next, node) {
			if (tx_win->tx_seq == req_seq) {
				tx_win->srej = true;
				break;
			}
		}
	} else {
		LOG_WRN("Invalid req seq %d received on %p", req_seq, br_chan);
		/* The L2CAP entity shall close the channel as a consequence
		 * of an ReqSeq Sequence error.
		 */
		bt_l2cap_br_chan_disconnect(&br_chan->chan);
	}
	/* Append channel to list if it still has data */
	if (chan_has_data(br_chan)) {
		LOG_DBG("chan %p ready", br_chan);
		raise_data_ready(br_chan);
	}
}

static void l2cap_br_retransmit_i_frames(struct bt_l2cap_br_chan *br_chan)
{
	struct bt_l2cap_br_window *tx_win, *next;

	if (atomic_test_bit(br_chan->flags, L2CAP_FLAG_RET_I_FRAMES)) {
		LOG_WRN("Retransmit-I-frames is ongoing");
		return;
	}

	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&br_chan->_pdu_outstanding, tx_win, next, node) {
		tx_win->retransmit = true;
	}

	if (sys_slist_peek_head(&br_chan->_pdu_outstanding) != NULL) {
		atomic_set_bit(br_chan->flags, L2CAP_FLAG_RET_I_FRAMES);
	}
}

static void bt_l2cap_br_update_r(struct bt_l2cap_br_chan *br_chan, uint8_t r)
{
	if (br_chan->rx.mode != BT_L2CAP_BR_LINK_MODE_RET) {
		LOG_DBG("Only Support retransmission mode");
		return;
	}

	if (!r) {
		if (!atomic_test_and_clear_bit(br_chan->flags, L2CAP_FLAG_REMOTE_BUSY)) {
			/* R bit without any change */
			return;
		}

		/* R bit is changed from 1 -> 0 */
		if (bt_l2cap_br_get_outstanding_count(br_chan)) {
			/* If any unacknowledged I-frames have been sent then RetransmissionTimer
			 * shall be restarted.
			 */
			l2cap_br_start_timer(br_chan, BT_L2CAP_BR_TIMER_RET, true);
		} else {
			/* If the RetransmissionTimer is not running and the MonitorTimer is
			 * not running, then start the MonitorTimer.
			 */
			l2cap_br_start_timer(br_chan, BT_L2CAP_BR_TIMER_MONITOR, false);
		}

		/* Retransmit I-frames */
		l2cap_br_retransmit_i_frames(br_chan);
	} else {
		if (atomic_test_and_set_bit(br_chan->flags, L2CAP_FLAG_REMOTE_BUSY)) {
			/* R bit without any change */
			return;
		}

		/* R bit is changed from 0 -> 1 */
		l2cap_br_start_timer(br_chan, BT_L2CAP_BR_TIMER_MONITOR, false);
	}

	l2cap_br_send_s_frame(br_chan);
}

static int bt_l2cap_br_update_f(struct bt_l2cap_br_chan *br_chan, uint8_t f)
{
	if (br_chan->rx.mode == BT_L2CAP_BR_LINK_MODE_STREAM) {
		/* Ignore f bit if the mode is streaming. */
		return 0;
	}

	if (f) {
		if (!atomic_test_bit(br_chan->flags, L2CAP_FLAG_SEND_FRAME_P_CHANGED)) {
			if (!atomic_test_and_clear_bit(br_chan->flags, L2CAP_FLAG_SEND_FRAME_P)) {
				LOG_WRN("Unexpected F flag set on %p", br_chan);
				return -EINVAL;
			}

			if (bt_l2cap_br_get_outstanding_count(br_chan)) {
				/* If any unacknowledged I-frames have been sent then
				 * RetransmissionTimer shall be restarted.
				 */
				l2cap_br_start_timer(br_chan, BT_L2CAP_BR_TIMER_RET, true);
			} else {
				/* If the RetransmissionTimer is not running and the MonitorTimer
				 * is not running, then start the MonitorTimer.
				 */
				l2cap_br_start_timer(br_chan, BT_L2CAP_BR_TIMER_MONITOR, false);
			}
		}
		/* Append channel to list if it still has data */
		if (chan_has_data(br_chan)) {
			LOG_DBG("chan %p ready", br_chan);
			raise_data_ready(br_chan);
		}
	}

	return 0;
}

static void l2cap_br_stop_retransmit_i_frames(struct bt_l2cap_br_chan *br_chan)
{
	struct bt_l2cap_br_window *tx_win, *next;

	if (!atomic_test_and_clear_bit(br_chan->flags, L2CAP_FLAG_RET_I_FRAMES)) {
		LOG_WRN("Retransmit-I-frames was not started");
	}

	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&br_chan->_pdu_outstanding, tx_win, next, node) {
		tx_win->retransmit = false;
	}
}

static void bt_l2cap_br_ret_fc_s_recv(struct bt_l2cap_br_chan *br_chan, struct net_buf *buf)
{
	uint16_t control;
	uint32_t ext_control;
	uint16_t req_seq;
	uint8_t r = 0;
	uint8_t s;
	uint8_t f = 0;
	uint8_t p = 0;
	bool remote_busy = false;
	int err;

	if (br_chan->rx.mode == BT_L2CAP_BR_LINK_MODE_STREAM) {
		/* Ignore S-frame if the mode is streaming. */
		return;
	}

	if ((br_chan->rx.mode == BT_L2CAP_BR_LINK_MODE_ERET) ||
	    (br_chan->rx.mode == BT_L2CAP_BR_LINK_MODE_STREAM)) {
		if (br_chan->rx.extended_control) {
			ext_control = net_buf_pull_le32(buf);
			req_seq = BT_L2CAP_S_FRAME_EXT_CONTROL_GET_REQ_SEQ(ext_control);
			f = BT_L2CAP_S_FRAME_EXT_CONTROL_GET_F(ext_control);
			s = BT_L2CAP_S_FRAME_EXT_CONTROL_GET_S(ext_control);
			p = BT_L2CAP_S_FRAME_EXT_CONTROL_GET_P(ext_control);
		} else {
			control = net_buf_pull_le16(buf);
			req_seq = BT_L2CAP_S_FRAME_ENH_CONTROL_GET_REQ_SEQ(control);
			f = BT_L2CAP_S_FRAME_ENH_CONTROL_GET_F(control);
			s = BT_L2CAP_S_FRAME_ENH_CONTROL_GET_S(control);
			p = BT_L2CAP_S_FRAME_ENH_CONTROL_GET_P(control);
		}

		err = bt_l2cap_br_update_f(br_chan, f);
		if (err) {
			/* Discard the S-frame with invalid f bit */
			return;
		}
	} else {
		control = net_buf_pull_le16(buf);
		req_seq = BT_L2CAP_S_FRAME_STD_CONTROL_GET_REQ_SEQ(control);
		s = BT_L2CAP_S_FRAME_STD_CONTROL_GET_S(control);
		r = BT_L2CAP_S_FRAME_STD_CONTROL_GET_R(control);

		bt_l2cap_br_update_r(br_chan, r);
	}

	switch (s) {
	case BT_L2CAP_CONTROL_S_RR:
		if (p) {
			atomic_set_bit(br_chan->flags, L2CAP_FLAG_RECV_FRAME_P);
		} else {
			if (!atomic_test_bit(br_chan->flags, L2CAP_FLAG_SEND_FRAME_REJ)) {
				atomic_set_bit(br_chan->flags, L2CAP_FLAG_NEW_I_FRAME);
			} else if (f) {
				atomic_set_bit(br_chan->flags, L2CAP_FLAG_NEW_I_FRAME);
			}
		}

		bt_l2cap_br_update_req_seq(br_chan, req_seq, false);

		if (br_chan->rx.mode == BT_L2CAP_BR_LINK_MODE_RET) {
			break;
		}

		remote_busy = atomic_test_and_clear_bit(br_chan->flags, L2CAP_FLAG_REMOTE_BUSY);

		if (f && !atomic_test_and_clear_bit(br_chan->flags, L2CAP_FLAG_REJ_ACTIONED)) {
			/* Retransmit I-frames */
			l2cap_br_retransmit_i_frames(br_chan);
		}

		if (p) {
			/* Send IorRRorRNR(F=1) */
			atomic_set_bit(br_chan->flags, L2CAP_FLAG_NEW_I_FRAME);
			l2cap_br_send_s_frame(br_chan);

			if (remote_busy && bt_l2cap_br_get_outstanding_count(br_chan)) {
				/* Start-RetransTimer */
				l2cap_br_start_timer(br_chan, BT_L2CAP_BR_TIMER_RET, true);
			}
		}
		break;
	case BT_L2CAP_CONTROL_S_REJ:
		if (br_chan->rx.mode == BT_L2CAP_BR_LINK_MODE_FC) {
			/* Unsupported */
			LOG_DBG("Ignore REJ frame");
			break;
		}

		if (br_chan->rx.mode == BT_L2CAP_BR_LINK_MODE_RET) {
			bt_l2cap_br_update_req_seq(br_chan, req_seq, true);
			break;
		}

		atomic_clear_bit(br_chan->flags, L2CAP_FLAG_REMOTE_BUSY);
		atomic_set_bit(br_chan->flags, L2CAP_FLAG_NEW_I_FRAME);

		if (f == 0) {
			/* Retransmit I-frames */
			l2cap_br_retransmit_i_frames(br_chan);
			if (atomic_test_bit(br_chan->flags, L2CAP_FLAG_SEND_FRAME_P)) {
				atomic_set_bit(br_chan->flags, L2CAP_FLAG_REJ_ACTIONED);
			}
		}

		if (f && !atomic_test_and_clear_bit(br_chan->flags, L2CAP_FLAG_REJ_ACTIONED)) {
			/* Retransmit I-frames */
			l2cap_br_retransmit_i_frames(br_chan);
		}

		bt_l2cap_br_update_req_seq(br_chan, req_seq, true);
		/* Do not change br_chan->next_tx_seq to req_seq. Because the
		 * TxSeq are saved in tx_win.
		 */
		break;
	case BT_L2CAP_CONTROL_S_RNR:
		if (br_chan->rx.mode != BT_L2CAP_BR_LINK_MODE_ERET) {
			break;
		}

		LOG_WRN("RNR p=%d f=%d on chan %p", p, f, br_chan);
		if (p) {
			atomic_set_bit(br_chan->flags, L2CAP_FLAG_RECV_FRAME_P);
		}

		atomic_set_bit(br_chan->flags, L2CAP_FLAG_REMOTE_BUSY);
		bt_l2cap_br_update_req_seq(br_chan, req_seq, false);

		if (!p) {
			l2cap_br_start_timer(br_chan, BT_L2CAP_BR_TIMER_MONITOR, true);
		}

		if (!atomic_test_bit(br_chan->flags, L2CAP_FLAG_SEND_FRAME_REJ)) {
			l2cap_br_start_timer(br_chan, BT_L2CAP_BR_TIMER_MONITOR, true);
			atomic_clear_bit(br_chan->flags, L2CAP_FLAG_RET_I_FRAME);
			l2cap_br_stop_retransmit_i_frames(br_chan);
		}

		if ((atomic_test_bit(br_chan->flags, L2CAP_FLAG_SEND_FRAME_REJ) &&
		     !atomic_test_bit(br_chan->flags, L2CAP_FLAG_LOCAL_BUSY)) || (p != 0)) {
			/* Send RRorRNR (F=1) or Send RR (F=0) */
			l2cap_br_send_s_frame(br_chan);
		}
		break;
	case BT_L2CAP_CONTROL_S_SREJ:
		if (br_chan->rx.mode != BT_L2CAP_BR_LINK_MODE_ERET) {
			break;
		}

		bt_l2cap_br_update_srej(br_chan, req_seq);

		if (p) {
			atomic_set_bit(br_chan->flags, L2CAP_FLAG_RECV_FRAME_P);
			atomic_set_bit(br_chan->flags, L2CAP_FLAG_NEW_I_FRAME);
		}

		atomic_clear_bit(br_chan->flags, L2CAP_FLAG_REMOTE_BUSY);

		if (f) {
			if (atomic_test_and_clear_bit(br_chan->flags, L2CAP_FLAG_SREJ_ACTIONED) &&
			    (br_chan->srej_save_req_seq == req_seq)) {
				/* Clear flag L2CAP_FLAG_SREJ_ACTIONED */
			} else {
				/* Retransmit-Requested-I-frame */
				atomic_set_bit(br_chan->flags, L2CAP_FLAG_RET_REQ_I_FRAME);
			}
		} else {
			atomic_set_bit(br_chan->flags, L2CAP_FLAG_RET_REQ_I_FRAME);
			if (atomic_test_bit(br_chan->flags, L2CAP_FLAG_SEND_FRAME_P)) {
				atomic_set_bit(br_chan->flags, L2CAP_FLAG_SREJ_ACTIONED);
				br_chan->srej_save_req_seq = req_seq;
			}
		}

		if (p) {
			bt_l2cap_br_update_req_seq(br_chan, req_seq, false);
		}
		break;
	}
}

#if defined(CONFIG_BT_L2CAP_SEG_RECV)
static void bt_l2cap_br_recv_seg_direct(struct bt_l2cap_br_chan *br_chan, struct net_buf *seg,
					uint8_t sar)
{
	uint16_t seg_offset = 0;
	uint16_t sdu_remaining = 0;

	switch (sar) {
	case BT_L2CAP_CONTROL_SAR_UNSEG:
	case BT_L2CAP_CONTROL_SAR_START:
		if (sar == BT_L2CAP_CONTROL_SAR_START) {
			br_chan->_sdu_len = net_buf_pull_le16(seg);
		} else {
			br_chan->_sdu_len = seg->len;
		}

		if (br_chan->_sdu_len > br_chan->rx.mtu) {
			LOG_WRN("SDU exceeds MTU");
			goto failed;
		}

		if (br_chan->_sdu_len < seg->len) {
			LOG_WRN("Short data packet %u < %u", br_chan->_sdu_len, seg->len);
			goto failed;
		}

		br_chan->_sdu_len_done = seg->len;
		break;
	case BT_L2CAP_CONTROL_SAR_END:
	case BT_L2CAP_CONTROL_SAR_CONTI:
		seg_offset = br_chan->_sdu_len_done;
		sdu_remaining = br_chan->_sdu_len - br_chan->_sdu_len_done;

		br_chan->_sdu_len_done += seg->len;

		if (sdu_remaining < seg->len) {
			LOG_WRN("L2CAP RX PDU total exceeds SDU");
			goto failed;
		}

		if ((sar == BT_L2CAP_CONTROL_SAR_END) &&
		    (br_chan->_sdu_len_done < br_chan->_sdu_len)) {
			LOG_WRN("Short data packet %u < %u", br_chan->_sdu_len_done,
				br_chan->_sdu_len);
			goto failed;
		}
		break;
	}

	/* Tail call. */
	br_chan->chan.ops->seg_recv(&br_chan->chan, br_chan->_sdu_len, seg_offset, &seg->b);

	return;

failed:
	br_chan->_sdu_len = 0;
	br_chan->_sdu_len_done = 0;
	bt_l2cap_chan_disconnect(&br_chan->chan);
}
#endif /* CONFIG_BT_L2CAP_SEG_RECV */

static struct net_buf *l2cap_br_alloc_frag(k_timeout_t timeout, void *user_data)
{
	struct bt_l2cap_br_chan *chan = user_data;
	struct net_buf *frag = NULL;

	frag = chan->chan.ops->alloc_buf(&chan->chan);
	if (!frag) {
		return NULL;
	}

	LOG_DBG("frag %p tailroom %zu", frag, net_buf_tailroom(frag));

	return frag;
}

static int bt_l2cap_br_recv_seg(struct bt_l2cap_br_chan *br_chan, struct net_buf *seg, uint8_t sar)
{
	uint16_t len;
	struct net_buf *buf;

	LOG_DBG("seg on chan %p with len %zu", br_chan, seg->len);

	if ((sar == BT_L2CAP_CONTROL_SAR_UNSEG) || (sar == BT_L2CAP_CONTROL_SAR_START)) {
		if (br_chan->_sdu) {
			LOG_ERR("Last SDU is not done");
			net_buf_drop(&br_chan->_sdu);
			bt_l2cap_chan_disconnect(&br_chan->chan);
			return -ESHUTDOWN;
		}

		br_chan->_sdu = br_chan->chan.ops->alloc_buf(&br_chan->chan);
		if (!br_chan->_sdu) {
			LOG_WRN("Unable to allocate buffer for SDU");
			return -ENOBUFS;
		}

		if (sar == BT_L2CAP_CONTROL_SAR_UNSEG) {
			br_chan->_sdu_len = seg->len;
		} else {
			br_chan->_sdu_len = net_buf_pull_le16(seg);
		}

		if (br_chan->_sdu_len > br_chan->rx.mtu) {
			LOG_WRN("SDU exceeds MTU");
			net_buf_drop(&br_chan->_sdu);
			bt_l2cap_chan_disconnect(&br_chan->chan);
			return -ESHUTDOWN;
		}
	}

	if (!br_chan->_sdu) {
		LOG_ERR("Insufficient memory for SDU");
		if ((br_chan->rx.mode == BT_L2CAP_BR_LINK_MODE_FC) ||
		    (br_chan->rx.mode == BT_L2CAP_BR_LINK_MODE_STREAM)) {
			return -ENOBUFS;
		}
		bt_l2cap_chan_disconnect(&br_chan->chan);
		return -ESHUTDOWN;
	}

	if ((net_buf_frags_len(br_chan->_sdu) + seg->len) > br_chan->_sdu_len) {
		LOG_ERR("SDU length mismatch");
		net_buf_drop(&br_chan->_sdu);
		bt_l2cap_chan_disconnect(&br_chan->chan);
		return -ESHUTDOWN;
	}

	/* Append received segment to SDU */
	len = net_buf_append_bytes(br_chan->_sdu, seg->len, seg->data, K_NO_WAIT,
				   l2cap_br_alloc_frag, br_chan);
	if (len != seg->len) {
		LOG_ERR("Unable to store SDU");
		net_buf_drop(&br_chan->_sdu);
		bt_l2cap_chan_disconnect(&br_chan->chan);
		return -ESHUTDOWN;
	}

	LOG_DBG("chan %p len %zu / %zu", br_chan, net_buf_frags_len(br_chan->_sdu),
		br_chan->_sdu_len);

	if ((sar == BT_L2CAP_CONTROL_SAR_UNSEG) || (sar == BT_L2CAP_CONTROL_SAR_END)) {
		if (net_buf_frags_len(br_chan->_sdu) < br_chan->_sdu_len) {
			LOG_ERR("SDU length mismatch");
			net_buf_drop(&br_chan->_sdu);
			bt_l2cap_chan_disconnect(&br_chan->chan);
			return -ESHUTDOWN;
		}

		buf = net_buf_take(&br_chan->_sdu);
		br_chan->_sdu_len = 0;

		/* Receiving complete SDU, notify channel and reset SDU buf */
		int err;

		err = br_chan->chan.ops->recv(&br_chan->chan, buf);
		if (err < 0) {
			if (err != -EINPROGRESS) {
				LOG_ERR("err %d", err);
				bt_l2cap_chan_disconnect(&br_chan->chan);
				net_buf_unref(buf);
				return -ESHUTDOWN;
			}
			/* If the buf in progress, it will be freed by upper layer. */
			return err;
		}

		net_buf_unref(buf);
	}

	return 0;
}

static void bt_l2cap_br_update_expected_tx_seq(struct bt_l2cap_br_chan *br_chan, uint16_t seq)
{
	enum l2cap_br_timer_type type;

	if (br_chan->rx.mode == BT_L2CAP_BR_LINK_MODE_STREAM) {
		/* Ignore expected_tx_seq if the mode is streaming. */
		return;
	}

	if ((br_chan->rx.mode == BT_L2CAP_BR_LINK_MODE_ERET) ||
	    (br_chan->rx.mode == BT_L2CAP_BR_LINK_MODE_STREAM)) {
		if (br_chan->rx.extended_control) {
			seq = seq % BT_L2CAP_EXT_CONTROL_SEQ_MAX;
		} else {
			seq = seq % BT_L2CAP_CONTROL_SEQ_MAX;
		}
	} else if ((br_chan->rx.mode == BT_L2CAP_BR_LINK_MODE_RET) ||
		   (br_chan->rx.mode == BT_L2CAP_BR_LINK_MODE_FC)) {
		seq = seq % BT_L2CAP_CONTROL_SEQ_MAX;
	}

	/* Restart monitor timer if it is active */
	if (atomic_test_bit(br_chan->flags, L2CAP_FLAG_RET_TIMER)) {
		type = BT_L2CAP_BR_TIMER_RET;
	} else {
		type = BT_L2CAP_BR_TIMER_MONITOR;
	}
	l2cap_br_start_timer(br_chan, type, true);

	/* Currently, buffer seq is unsupported. */
	br_chan->buffer_seq = br_chan->expected_tx_seq;

	br_chan->expected_tx_seq = seq;

	/* Send S-Frame */
	l2cap_br_send_s_frame(br_chan);
}

static void bt_l2cap_br_rej_exception(struct bt_l2cap_br_chan *br_chan)
{
	if (atomic_test_and_set_bit(br_chan->flags, L2CAP_FLAG_SEND_FRAME_REJ)) {
		return;
	}

	LOG_DBG("Set REJ Exception received flag");
	atomic_set_bit(br_chan->flags, L2CAP_FLAG_SEND_FRAME_REJ_CHANGED);
	l2cap_br_send_s_frame(br_chan);
}

static void bt_l2cap_br_ret_fc_i_recv(struct bt_l2cap_br_chan *br_chan, struct net_buf *buf)
{
	uint16_t control;
	uint32_t ext_control;
	uint16_t req_seq;
	uint16_t tx_seq;
	uint8_t r = 0;
	uint8_t sar = 0;
	uint8_t f = 0;
	bool discard = false;
	bool expected_tx_seq = false;
	int err;

	if ((br_chan->rx.mode == BT_L2CAP_BR_LINK_MODE_ERET) ||
	    (br_chan->rx.mode == BT_L2CAP_BR_LINK_MODE_STREAM)) {
		if (br_chan->rx.extended_control) {
			ext_control = net_buf_pull_le32(buf);
			req_seq = BT_L2CAP_I_FRAME_EXT_CONTROL_GET_REQ_SEQ(ext_control);
			f = BT_L2CAP_I_FRAME_EXT_CONTROL_GET_F(ext_control);
			sar = BT_L2CAP_I_FRAME_EXT_CONTROL_GET_SAR(ext_control);
			tx_seq = BT_L2CAP_I_FRAME_EXT_CONTROL_GET_TX_SEQ(ext_control);
		} else {
			control = net_buf_pull_le16(buf);
			req_seq = BT_L2CAP_I_FRAME_ENH_CONTROL_GET_REQ_SEQ(control);
			f = BT_L2CAP_I_FRAME_ENH_CONTROL_GET_F(control);
			sar = BT_L2CAP_I_FRAME_ENH_CONTROL_GET_SAR(control);
			tx_seq = BT_L2CAP_I_FRAME_ENH_CONTROL_GET_TX_SEQ(control);
		}

		err = bt_l2cap_br_update_f(br_chan, f);
		if (err) {
			/* Invalid F bit. Ignore the I-frame. */
			return;
		}
	} else {
		control = net_buf_pull_le16(buf);
		req_seq = BT_L2CAP_I_FRAME_STD_CONTROL_GET_REQ_SEQ(control);
		sar = BT_L2CAP_I_FRAME_STD_CONTROL_GET_SAR(control);
		r = BT_L2CAP_I_FRAME_STD_CONTROL_GET_R(control);
		tx_seq = BT_L2CAP_I_FRAME_STD_CONTROL_GET_TX_SEQ(control);
		bt_l2cap_br_update_r(br_chan, r);
	}

	if (br_chan->rx.mode == BT_L2CAP_BR_LINK_MODE_STREAM) {
		bt_l2cap_br_update_expected_tx_seq(br_chan, tx_seq + 1);
		/* Missing report */
		goto valid_frame;
	}

	/* The first valid I-frame received after an REJ was sent, with a TxSeq of the
	 * received I-frame equal to ReqSeq of the REJ, shall clear the REJ Exception
	 * condition.
	 */
	if (br_chan->req_seq == tx_seq) {
		LOG_DBG("Seq %zu equals to req_seq, clears the REJ exception", tx_seq);
		atomic_clear_bit(br_chan->flags, L2CAP_FLAG_SEND_FRAME_REJ);
	}

	if (br_chan->expected_tx_seq == tx_seq) {
		/* Valid TX seq received */
		LOG_DBG("Valid information received seq %zu", tx_seq);
		expected_tx_seq = true;
	} else {
		if (bt_l2cap_br_check_tx_seq_duplicated(br_chan, tx_seq)) {
			/*
			 * The Information field shall be discarded since it has already been
			 * received.
			 */
			discard = true;
			LOG_DBG("Duplicated Information received %zu", tx_seq);
		} else if (bt_l2cap_br_check_tx_seq_out_of_sequence(br_chan, tx_seq)) {
			/* The missing I-frame(s) are considered lost and ExpectedTXSeq is
			 * set equal to TxSeq+1.
			 */
			LOG_DBG("Missing I-frame detected %zu", tx_seq);
			if (br_chan->rx.mode == BT_L2CAP_BR_LINK_MODE_FC) {
				expected_tx_seq = true;
				/* TODO: Missing report */
			} else {
				/* A REJ exception is triggered, and an REJ frame with
				 * ReqSeq equal to ExpectedTxSeq shall be sent to initiate
				 * recovery. The received I-frame shall be discarded.
				 */
				discard = true;
				LOG_DBG("Set REJ Exception");
				bt_l2cap_br_rej_exception(br_chan);
			}
		} else {
			/* An invalid TxSeq value is a value that does not meet either of
			 * the above conditions and TxSeq is not equal to ExpectedTxSeq.
			 * An I-frame with an invalid TxSeq is likely to have errors in
			 * the control field and shall be silently discarded.
			 */
			return;
		}
	}

	err = bt_l2cap_br_update_req_seq(br_chan, req_seq, false);
	if (err) {
		return;
	}

	if (discard) {
		return;
	}

	if (br_chan->rx.mode == BT_L2CAP_BR_LINK_MODE_ERET) {
		if (f && !atomic_test_and_clear_bit(br_chan->flags, L2CAP_FLAG_REJ_ACTIONED)) {
			/* Retransmit I-frames */
			l2cap_br_retransmit_i_frames(br_chan);
			/* Send-Pending-I-frames */
			atomic_set_bit(br_chan->flags, L2CAP_FLAG_NEW_I_FRAME);
		}
	}

valid_frame:
	/* Redirect to experimental API. */
	IF_ENABLED(CONFIG_BT_L2CAP_SEG_RECV, ({
		if (br_chan->chan.ops->seg_recv) {
			bt_l2cap_br_recv_seg_direct(br_chan, buf, sar);
			goto done;
		}
	}))

	if (br_chan->chan.ops->alloc_buf) {
		err = bt_l2cap_br_recv_seg(br_chan, buf, sar);
		if (err != -ENOBUFS) {
			goto done;
		}

		if ((br_chan->rx.mode != BT_L2CAP_BR_LINK_MODE_RET) &&
		    (br_chan->rx.mode != BT_L2CAP_BR_LINK_MODE_ERET)) {
			goto done;
		}

		expected_tx_seq = false;

		if (!atomic_test_and_set_bit(br_chan->flags, L2CAP_FLAG_LOCAL_BUSY)) {
			atomic_set_bit(br_chan->flags, L2CAP_FLAG_LOCAL_BUSY_CHANGED);
			l2cap_br_send_s_frame(br_chan);
		}
		goto done;
	}

	err = l2cap_br_chan_recv(&br_chan->chan, buf);
	if (err < 0) {
		if (err != -EINPROGRESS) {
			LOG_ERR("err %d", err);
			bt_l2cap_chan_disconnect(&br_chan->chan);
		}
		goto done;
	}

done:
	if (expected_tx_seq) {
		bt_l2cap_br_update_expected_tx_seq(br_chan, tx_seq + 1);
	}
}

static bool bt_l2cap_br_check_valid_fcs(struct bt_l2cap_br_chan *br_chan, struct net_buf *buf)
{
	if (br_chan->rx.mode != BT_L2CAP_BR_LINK_MODE_BASIC) {
		if (br_chan->rx.fcs == BT_L2CAP_BR_FCS_16BIT) {
			uint16_t lfcs;
			uint16_t cfcs;

			lfcs = net_buf_remove_le16(buf);
			cfcs = crc16_reflect(0xa001, 0, &buf->data[0], buf->len);

			if (lfcs != cfcs) {
				return false;
			}
		}
	}
	return true;
}

static uint16_t bt_l2cap_br_get_required_len(struct bt_l2cap_br_chan *br_chan)
{
	uint16_t len = 0;

	if (br_chan->rx.mode != BT_L2CAP_BR_LINK_MODE_BASIC) {
		if (br_chan->rx.fcs == BT_L2CAP_BR_FCS_16BIT) {
			len += BT_L2CAP_FCS_SIZE;
		}
	}

	if (br_chan->rx.mode != BT_L2CAP_BR_LINK_MODE_BASIC) {
		if (br_chan->rx.extended_control) {
			len += BT_L2CAP_EXT_CONTROL_SIZE;
		} else {
			len += BT_L2CAP_STD_CONTROL_SIZE;
		}
	}

	return len;
}

static void bt_l2cap_br_ret_fc_recv(struct bt_l2cap_br_chan *br_chan, struct net_buf *buf)
{
	struct bt_l2cap_hdr *hdr;
	uint16_t control;
	uint32_t ext_control;
	uint8_t type;
	uint8_t sar = BT_L2CAP_CONTROL_SAR_UNSEG;
	struct net_buf_simple_state state;

	hdr = (struct bt_l2cap_hdr *)buf->data;

	if (bt_l2cap_br_get_required_len(br_chan) > hdr->len) {
		LOG_WRN("Invalid Pdu len %u > %u", bt_l2cap_br_get_required_len(br_chan), hdr->len);
		bt_l2cap_chan_disconnect(&br_chan->chan);
		return;
	}

	if (buf->len != (hdr->len + sizeof(*hdr))) {
		LOG_WRN("Invalid frame %zd != %zd with short packet on%p", buf->len,
			(hdr->len + sizeof(*hdr)), br_chan);
		/* Discard the frame */
		return;
	}

	if (!bt_l2cap_br_check_valid_fcs(br_chan, buf)) {
		LOG_WRN("Invalid frame with incorrect FCS on %p", br_chan);
		/* Discard the frame */
		return;
	}

	/* Pull L2CAP Header from received frame */
	net_buf_pull_mem(buf, sizeof(*hdr));

	net_buf_simple_save(&buf->b, &state);
	if ((br_chan->rx.mode == BT_L2CAP_BR_LINK_MODE_ERET) ||
	    (br_chan->rx.mode == BT_L2CAP_BR_LINK_MODE_STREAM)) {
		if (br_chan->rx.extended_control) {
			ext_control = net_buf_pull_le32(buf);
			type = (uint8_t)BT_L2CAP_S_FRAME_EXT_CONTROL_GET_TYPE(ext_control);
			if (type == BT_L2CAP_CONTROL_TYPE_I) {
				sar = (uint8_t)BT_L2CAP_I_FRAME_EXT_CONTROL_GET_SAR(ext_control);
			}
		} else {
			control = net_buf_pull_le16(buf);
			type = (uint8_t)BT_L2CAP_S_FRAME_ENH_CONTROL_GET_TYPE(control);
			if (type == BT_L2CAP_CONTROL_TYPE_I) {
				sar = (uint8_t)BT_L2CAP_I_FRAME_ENH_CONTROL_GET_SAR(control);
			}
		}
	} else {
		control = net_buf_pull_le16(buf);
		type = (uint8_t)BT_L2CAP_S_FRAME_STD_CONTROL_GET_TYPE(control);
		if (type == BT_L2CAP_CONTROL_TYPE_I) {
			sar = (uint8_t)BT_L2CAP_I_FRAME_STD_CONTROL_GET_SAR(control);
		}
	}

	if (sar == BT_L2CAP_CONTROL_SAR_START) {
		__maybe_unused uint16_t sdu_length;

		if (buf->len < sizeof(sdu_length)) {
			LOG_WRN("Too short data packet");
			bt_l2cap_chan_disconnect(&br_chan->chan);
			return;
		}

		sdu_length = net_buf_pull_le16(buf);

		LOG_DBG("New segment i-frame arrived (SDU Len %u)", sdu_length);
	}

	if (buf->len > br_chan->rx.mps) {
		LOG_WRN("PDU size > MPS (%u > %u)", buf->len, br_chan->rx.mps);
		bt_l2cap_chan_disconnect(&br_chan->chan);
		return;
	}

	net_buf_simple_restore(&buf->b, &state);

	if (type == BT_L2CAP_CONTROL_TYPE_S) {
		bt_l2cap_br_ret_fc_s_recv(br_chan, buf);
	} else {
		bt_l2cap_br_ret_fc_i_recv(br_chan, buf);
	}
}
#endif /* CONFIG_BT_L2CAP_RET_FC */

void bt_l2cap_br_recv(struct bt_conn *conn, struct net_buf *buf)
{
	struct bt_l2cap_hdr *hdr;
	struct bt_l2cap_chan *chan;
	uint16_t cid;

	if (buf->len < sizeof(*hdr)) {
		LOG_ERR("Too small L2CAP PDU received");
		goto done;
	}

	hdr = net_buf_pull_mem(buf, sizeof(*hdr));
	cid = sys_le16_to_cpu(hdr->cid);

	chan = bt_l2cap_br_lookup_rx_cid(conn, cid);
	if (!chan) {
		LOG_WRN("Ignoring data for unknown channel ID 0x%04x", cid);
		goto done;
	}

	/*
	 * if data was received for fixed channel before Information
	 * Response we connect channel here.
	 */
	check_fixed_channel(chan);

	/* If data arrives while still in the config state, the peer must have already received the
	 * config response and moved to the connected state, so there's no need to wait for config
	 * response tx callback. Complete the pending config response now, otherwise this packet
	 * would be dropped since the channel isn't marked connected yet.
	 */
	if (BR_CHAN(chan)->state == BT_L2CAP_CONFIG) {
		l2cap_br_config_rsp_complete(chan);
	}

	if (BR_CHAN(chan)->state < BT_L2CAP_CONNECTED) {
		LOG_ERR("Chan %p in invalid state %u, ignoring data", chan, BR_CHAN(chan)->state);
		goto done;
	}

#if defined(CONFIG_BT_L2CAP_RET_FC)
	if (BR_CHAN(chan)->rx.mode != BT_L2CAP_BR_LINK_MODE_BASIC) {
		/* Add back HDR for FCS check */
		net_buf_push(buf, sizeof(*hdr));
		bt_l2cap_br_ret_fc_recv(BR_CHAN(chan), buf);
	} else {
#endif /* CONFIG_BT_L2CAP_RET_FC */
		(void)l2cap_br_chan_recv(chan, buf);
#if defined(CONFIG_BT_L2CAP_RET_FC)
	}
#endif /* CONFIG_BT_L2CAP_RET_FC */

done:
	net_buf_unref(buf);
}

int bt_l2cap_br_chan_recv_complete(struct bt_l2cap_chan *chan)
{
#if defined(CONFIG_BT_L2CAP_RET_FC)
	struct bt_l2cap_br_chan *br_chan;

	br_chan = BR_CHAN(chan);

	LOG_DBG("Receiving completed on %p", br_chan);

	if ((br_chan->rx.mode != BT_L2CAP_BR_LINK_MODE_ERET) &&
	    (br_chan->rx.mode != BT_L2CAP_BR_LINK_MODE_RET)) {
		LOG_DBG("Unsupported mode (%u)", br_chan->rx.mode);
		return 0;
	}

	if (!atomic_test_and_clear_bit(br_chan->flags, L2CAP_FLAG_LOCAL_BUSY)) {
		LOG_DBG("Local is not busy");
		return 0;
	}

	if (br_chan->rx.mode == BT_L2CAP_BR_LINK_MODE_RET) {
		/* Ignore local busy changed flag */
		atomic_clear_bit(br_chan->flags, L2CAP_FLAG_LOCAL_BUSY_CHANGED);
		l2cap_br_send_s_frame(br_chan);
		return 0;
	}

	/* ERET Mode */
	if (atomic_test_and_clear_bit(br_chan->flags, L2CAP_FLAG_LOCAL_BUSY_CHANGED)) {
		return 0;
	}

	if (!atomic_test_and_set_bit(br_chan->flags, L2CAP_FLAG_SEND_FRAME_P)) {
		/* State: XMIT
		 * Local Busy Clears
		 * Action: send RR(P=1)
		 */
		br_chan->retry_count = 1;
		l2cap_br_start_timer(br_chan, BT_L2CAP_BR_TIMER_MONITOR, true);
		atomic_set_bit(br_chan->flags, L2CAP_FLAG_SEND_FRAME_P_CHANGED);
		l2cap_br_send_s_frame(br_chan);
	}

	return 0;
#else
	return -ENOTSUP;
#endif /* CONFIG_BT_L2CAP_RET_FC */
}

static int l2cap_br_accept(struct bt_conn *conn, struct bt_l2cap_chan **chan)
{
	struct bt_l2cap_br *l2cap;
	uint8_t index;
	static const struct bt_l2cap_chan_ops ops = {
		.connected = l2cap_br_connected,
		.disconnected = l2cap_br_disconnected,
		.recv = l2cap_br_recv,
	};

	LOG_DBG("conn %p handle %u", conn, conn->handle);

	index = bt_conn_index(conn);
	__ASSERT(index < ARRAY_SIZE(bt_l2cap_br_pool), "Invalid ACL conn index");

	l2cap = &bt_l2cap_br_pool[index];

	if (l2cap->chan.state != BT_L2CAP_DISCONNECTED) {
		LOG_ERR("Signal chan %p is not idle (state %u)", &l2cap->chan, l2cap->chan.state);
		return -EBUSY;
	}

	l2cap->chan.chan.ops = &ops;
	*chan = &l2cap->chan.chan;
	k_queue_init(&l2cap->recv_pending_queue);
	ARRAY_FOR_EACH(l2cap->chan.flags, i) {
		atomic_clear(&l2cap->chan.flags[i]);
	}
	l2cap->echo_ident = 0U;
	k_work_init_delayable(&l2cap->echo_rtx_work, l2cap_br_echo_timeout);
	return 0;
}

BT_L2CAP_BR_CHANNEL_DEFINE(br_fixed_chan, BT_L2CAP_CID_BR_SIG, l2cap_br_accept);

void bt_l2cap_br_init(void)
{
	if (IS_ENABLED(CONFIG_BT_RFCOMM)) {
		bt_rfcomm_init();
	}

	if (IS_ENABLED(CONFIG_BT_AVCTP)) {
		bt_avctp_init();
	}

	bt_sdp_init();

	if (IS_ENABLED(CONFIG_BT_AVRCP)) {
		bt_avrcp_init();
	}

	if (IS_ENABLED(CONFIG_BT_DID)) {
		bt_did_init();
	}
}

#if defined(CONFIG_BT_TESTING)
int bt_l2cap_br_echo_cb_register(struct bt_l2cap_br_echo_cb *cb)
{
	if (cb == NULL) {
		return -EINVAL;
	}

	if (sys_slist_find(&bt_l2cap_br_echo_cbs, &cb->_node, NULL)) {
		return -EEXIST;
	}

	sys_slist_append(&bt_l2cap_br_echo_cbs, &cb->_node);

	return 0;
}

int bt_l2cap_br_echo_cb_unregister(struct bt_l2cap_br_echo_cb *cb)
{
	if (cb == NULL) {
		return -EINVAL;
	}

	if (!sys_slist_find_and_remove(&bt_l2cap_br_echo_cbs, &cb->_node)) {
		return -ENOENT;
	}

	return 0;
}

int bt_l2cap_br_echo_req(struct bt_conn *conn, struct net_buf *buf)
{
	struct bt_l2cap_chan *chan;
	struct bt_l2cap_br *l2cap;
	struct bt_l2cap_sig_hdr *hdr;
	struct net_buf_simple_state state;
	int err;

	if ((conn == NULL) || (buf == NULL)) {
		return -EINVAL;
	}

	LOG_DBG("ACL conn %p buf %p len %u", conn, buf, buf->len);

	if (buf->ref != 1) {
		LOG_WRN("Expecting 1 ref, got %d", buf->ref);
		return -EINVAL;
	}

	if (buf->len >= (L2CAP_BR_MIN_MTU - sizeof(*hdr))) {
		LOG_ERR("attempt to send %u bytes on %u MTU chan", buf->len, L2CAP_BR_MIN_MTU);
		return -EMSGSIZE;
	}

	if (net_buf_headroom(buf) < BT_L2CAP_BR_ECHO_REQ_RESERVE) {
		/* Call `net_buf_reserve(buf, BT_L2CAP_BR_ECHO_REQ_RESERVE)`
		 * when allocating buffers intended for bt_l2cap_br_echo_req().
		 */
		LOG_ERR("Not enough headroom in buf %p", buf);
		return -EINVAL;
	}

	chan = bt_l2cap_br_lookup_rx_cid(conn, BT_L2CAP_CID_BR_SIG);
	if (chan == NULL) {
		LOG_ERR("Signaling Channel %u not found", BT_L2CAP_CID_BR_SIG);
		return -ENOTCONN;
	}

	l2cap = CONTAINER_OF(BR_CHAN(chan), struct bt_l2cap_br, chan);

	if (l2cap->echo_ident != 0U) {
		LOG_ERR("Waiting for ECHO RSP");
		return -EBUSY;
	}

	net_buf_simple_save(&buf->b, &state);

	hdr = net_buf_push(buf, sizeof(*hdr));

	hdr->code = BT_L2CAP_ECHO_REQ;
	hdr->ident = l2cap_br_get_ident();
	hdr->len = sys_cpu_to_le16(buf->len - sizeof(*hdr));

	/* Set before sending, since the response can come before the send returns */
	l2cap->echo_ident = hdr->ident;
	bt_work_reschedule(&l2cap->echo_rtx_work, L2CAP_BR_ECHO_TIMEOUT);

	err = bt_l2cap_br_send_cb(conn, BT_L2CAP_CID_BR_SIG, buf, NULL, NULL);
	if (err != 0) {
		/* No response can come to a request that was not sent, and the
		 * caller still owns the buffer.
		 */
		l2cap_br_echo_clear(l2cap);
		net_buf_simple_restore(&buf->b, &state);
		return err;
	}

	return 0;
}

int bt_l2cap_br_echo_rsp(struct bt_conn *conn, uint8_t identifier, struct net_buf *buf)
{
	struct bt_l2cap_chan *chan;
	struct bt_l2cap_sig_hdr *hdr;
	struct net_buf_simple_state state;
	int err;

	if ((conn == NULL) || (buf == NULL) || (identifier == 0)) {
		return -EINVAL;
	}

	LOG_DBG("ACL conn %p buf %p len %u", conn, buf, buf->len);

	if (buf->ref != 1) {
		LOG_WRN("Expecting 1 ref, got %d", buf->ref);
		return -EINVAL;
	}

	if (buf->len >= (L2CAP_BR_MIN_MTU - sizeof(*hdr))) {
		LOG_ERR("attempt to send %u bytes on %u MTU chan", buf->len, L2CAP_BR_MIN_MTU);
		return -EMSGSIZE;
	}

	if (net_buf_headroom(buf) < BT_L2CAP_BR_ECHO_RSP_RESERVE) {
		/* Call `net_buf_reserve(buf, BT_L2CAP_BR_ECHO_RSP_RESERVE)`
		 * when allocating buffers intended for bt_l2cap_br_echo_rsp().
		 */
		LOG_ERR("Not enough headroom in buf %p", buf);
		return -EINVAL;
	}

	chan = bt_l2cap_br_lookup_rx_cid(conn, BT_L2CAP_CID_BR_SIG);
	if (chan == NULL) {
		LOG_ERR("Signaling Channel %u not found", BT_L2CAP_CID_BR_SIG);
		return -ENOTCONN;
	}

	net_buf_simple_save(&buf->b, &state);

	hdr = net_buf_push(buf, sizeof(*hdr));

	hdr->code = BT_L2CAP_ECHO_RSP;
	hdr->ident = identifier;
	hdr->len = sys_cpu_to_le16(buf->len - sizeof(*hdr));

	err = bt_l2cap_br_send_cb(conn, BT_L2CAP_CID_BR_SIG, buf, NULL, NULL);
	if (err != 0) {
		/* The caller still owns the buffer */
		net_buf_simple_restore(&buf->b, &state);
	}

	return err;
}
#endif /* CONFIG_BT_TESTING */

#if defined(CONFIG_BT_L2CAP_CONNLESS)

static sys_slist_t br_connless_cbs = SYS_SLIST_STATIC_INIT(br_connless_cbs);

int bt_l2cap_br_connless_register(struct bt_l2cap_br_connless_cb *cb)
{
	if (cb == NULL) {
		return -EINVAL;
	}

	if (cb->recv == NULL) {
		LOG_ERR("Recv callback should not be NULL");
		return -EINVAL;
	}

	/* PSM must be odd and lsb of upper byte must be 0 */
	if ((cb->psm != 0) && (cb->psm & 0x0101) != 0x0001) {
		LOG_ERR("PSM must be odd and lsb of upper byte must be 0");
		return -EINVAL;
	}

	if (cb->sec_level > BT_SECURITY_L4) {
		LOG_ERR("Invalid security level %u", cb->sec_level);
		return -EINVAL;
	}

	if (sys_slist_find(&br_connless_cbs, &cb->_node, NULL)) {
		return -EEXIST;
	}

	sys_slist_append(&br_connless_cbs, &cb->_node);
	return 0;
}

int bt_l2cap_br_connless_unregister(struct bt_l2cap_br_connless_cb *cb)
{
	if (cb == NULL) {
		return -EINVAL;
	}

	if (!sys_slist_find_and_remove(&br_connless_cbs, &cb->_node)) {
		return -ENOENT;
	}

	return 0;
}

static uint32_t bt_l2cap_br_get_remote_features(struct bt_conn *conn)
{
	struct bt_l2cap_chan *chan_sig;
	struct bt_l2cap_br *br_chan_sig;

	chan_sig = bt_l2cap_br_lookup_rx_cid(conn, BT_L2CAP_CID_BR_SIG);
	if (chan_sig == NULL) {
		return (uint32_t)0U;
	}

	br_chan_sig = CONTAINER_OF(chan_sig, struct bt_l2cap_br, chan.chan);

	return br_chan_sig->info_feat_mask;
}

int bt_l2cap_br_connless_send(struct bt_conn *conn, uint16_t psm, struct net_buf *buf)
{
	struct bt_l2cap_chan *chan;
	uint32_t remote_features;
	uint16_t mtu;
	int err;

	if ((conn == NULL) || (buf == NULL)) {
		LOG_ERR("Invalid parameters");
		return -EINVAL;
	}

	/* PSM must be odd and lsb of upper byte must be 0 */
	if ((psm & 0x0101) != 0x0001) {
		LOG_ERR("Invalid PSM");
		return -EINVAL;
	}

	LOG_DBG("ACL conn %p buf %p len %u", conn, buf, buf->len);

	if (buf->ref != 1) {
		LOG_WRN("Expecting 1 ref, got %d", buf->ref);
		return -EINVAL;
	}

	if (net_buf_headroom(buf) < BT_L2CAP_CONNLESS_RESERVE) {
		/* Call `net_buf_reserve(buf, BT_L2CAP_CONNLESS_RESERVE)`
		 * when allocating buffers intended for bt_l2cap_br_connless_send().
		 */
		LOG_ERR("Not enough headroom in buf %p", buf);
		return -EINVAL;
	}

	remote_features = bt_l2cap_br_get_remote_features(conn);
	if ((remote_features & L2CAP_FEAT_CONNLESS_MASK) == 0) {
		LOG_ERR("Remote device does not support connectionless reception");
		return -ENOTSUP;
	}

	chan = bt_l2cap_br_lookup_rx_cid(conn, BT_L2CAP_CID_CONNLESS);
	if (chan == NULL) {
		LOG_ERR("Connectionless data channel %u not found", BT_L2CAP_CID_CONNLESS);
		return -ENOTCONN;
	}

	mtu = BR_CHAN(chan)->tx.mtu - sizeof(psm);
	if (buf->len > mtu) {
		LOG_ERR("attempt to send %u bytes on %u MTU chan", buf->len, mtu);
		return -EMSGSIZE;
	}

	net_buf_push_le16(buf, psm);

	err = bt_l2cap_br_send_cb(conn, BT_L2CAP_CID_CONNLESS, buf, NULL, NULL);
	if (err != 0) {
		/* The caller still owns the buffer */
		(void)net_buf_pull_le16(buf);
	}

	return err;
}

static struct bt_l2cap_br_chan bt_l2cap_br_connless_pool[CONFIG_BT_MAX_CONN];

static void l2cap_br_connless_connected(struct bt_l2cap_chan *chan)
{
	LOG_DBG("ch %p cid 0x%04x", BR_CHAN(chan), BR_CHAN(chan)->rx.cid);
}

static void l2cap_br_connless_disconnected(struct bt_l2cap_chan *chan)
{
	LOG_DBG("ch %p cid 0x%04x", BR_CHAN(chan), BR_CHAN(chan)->rx.cid);
}

static int l2cap_br_conless_recv(struct bt_l2cap_chan *chan, struct net_buf *buf)
{
	struct bt_conn *conn;
	uint16_t psm;
	struct bt_l2cap_br_connless_cb *cb;
	struct net_buf_simple_state state;

	if (buf->len < sizeof(psm)) {
		LOG_ERR("Invalid buffer length for connless receive");
		return -EINVAL;
	}

	conn = chan->conn;
	psm = net_buf_pull_le16(buf);
	net_buf_simple_save(&buf->b, &state);

	/* Iterate through registered connless callbacks to find matching PSM */
	SYS_SLIST_FOR_EACH_CONTAINER(&br_connless_cbs, cb, _node) {
		if ((cb->psm == 0) || (cb->psm == psm)) {
			/* Found matching PSM, call registered callback */
			if ((conn->sec_level >= cb->sec_level) && (cb->recv != NULL)) {
				cb->recv(conn, psm, buf);
				/* The next callback gets the data whatever this one pulled */
				net_buf_simple_restore(&buf->b, &state);
			} else {
				LOG_WRN("No matching sec level (%u < %u)", conn->sec_level,
					cb->sec_level);
			}
		} else {
			LOG_DBG("Ignore the received connectionless data, no matching PSM");
		}
	}
	return 0;
}

static int l2cap_br_connless_accept(struct bt_conn *conn, struct bt_l2cap_chan **chan)
{
	struct bt_l2cap_br_chan *br_chan;
	uint8_t index;
	static const struct bt_l2cap_chan_ops ops = {
		.connected = l2cap_br_connless_connected,
		.disconnected = l2cap_br_connless_disconnected,
		.recv = l2cap_br_conless_recv,
	};

	LOG_DBG("conn %p handle %u", conn, conn->handle);

	index = bt_conn_index(conn);
	__ASSERT(index < ARRAY_SIZE(bt_l2cap_br_connless_pool), "Invalid ACL conn index");

	br_chan = &bt_l2cap_br_connless_pool[index];

	if (br_chan->state != BT_L2CAP_DISCONNECTED) {
		LOG_ERR("Connectionless chan %p is not idle (state %u)", br_chan, br_chan->state);
		return -EBUSY;
	}

	br_chan->chan.ops = &ops;
	br_chan->rx.mtu = BT_L2CAP_RX_MTU - BT_L2CAP_CONNLESS_SDU_HDR_SIZE;
	br_chan->tx.mtu = L2CAP_BR_MIN_MTU;
	*chan = &br_chan->chan;
	ARRAY_FOR_EACH(br_chan->flags, i) {
		atomic_clear(&br_chan->flags[i]);
	}
	return 0;
}

BT_L2CAP_BR_CHANNEL_DEFINE(br_fixed_chan_connless, BT_L2CAP_CID_CONNLESS, l2cap_br_connless_accept);
#endif /* CONFIG_BT_L2CAP_CONNLESS */
