/* rfcomm.c - RFCOMM handling */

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
#include <zephyr/sys/util.h>
#include <zephyr/sys/crc.h>
#include <zephyr/debug/stack.h>
#include <zephyr/random/random.h>

#include <zephyr/bluetooth/hci.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/l2cap.h>

#include <zephyr/bluetooth/classic/rfcomm.h>

#include <host/hci_core.h>
#include <host/conn_internal.h>
#include "l2cap_br_internal.h"
#include "rfcomm_internal.h"

#define LOG_LEVEL CONFIG_BT_RFCOMM_LOG_LEVEL
#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(bt_rfcomm);

#define RFCOMM_CHANNEL_START	0x01
#define RFCOMM_CHANNEL_END	0x1e

#define RFCOMM_MIN_MTU		BT_RFCOMM_SIG_MIN_MTU
#define RFCOMM_DEFAULT_MTU	127

#define RFCOMM_MAX_RX_CREDITS 255

#define RFCOMM_MAX_CREDITS (MIN((BT_BUF_ACL_RX_COUNT - 1), RFCOMM_MAX_RX_CREDITS))

#define RFCOMM_DLC_CREDITS_MAX(_dlc) ((_dlc)->rx_credit_limit)

#define _RFCOMM_DLC_CREDITS_THRESHOLD(_dlc) (RFCOMM_DLC_CREDITS_MAX(_dlc) / 2)
#define RFCOMM_DLC_CREDITS_THRESHOLD(_dlc) MAX(_RFCOMM_DLC_CREDITS_THRESHOLD(_dlc), 1)

#define RFCOMM_CONN_TIMEOUT     K_SECONDS(60)
#define RFCOMM_DISC_TIMEOUT     K_SECONDS(20)
#define RFCOMM_IDLE_TIMEOUT     K_SECONDS(2)

#define DLC_RTX(_w) CONTAINER_OF(k_work_delayable_from_work(_w), struct bt_rfcomm_dlc, rtx_work)
#define DLC_TX(_w) CONTAINER_OF(k_work_delayable_from_work(_w), struct bt_rfcomm_dlc, tx_work)
#define DLC_RETRY_TIMEOUT(_w) CONTAINER_OF(k_work_delayable_from_work(_w), \
					   struct bt_rfcomm_dlc, retry_timeout_work)

#define SESSION_RTX(_w) CONTAINER_OF(k_work_delayable_from_work(_w), \
				     struct bt_rfcomm_session, rtx_work)
#define SESSION_RETRY(_w) CONTAINER_OF(k_work_delayable_from_work(_w), \
				       struct bt_rfcomm_session, retry_work)
#define SESSION_RETRY_TIMEOUT(_w) CONTAINER_OF(k_work_delayable_from_work(_w), \
					       struct bt_rfcomm_session, retry_timeout_work)

static sys_slist_t servers = SYS_SLIST_STATIC_INIT(&servers);

/* Protects rx_credit_inprogress, rx_callback_buf, and RFCOMM_FLAG_RX_CALLBACK_COMPLETED. */
static struct k_spinlock rfcomm_rx_lock;

#define RFCOMM_SESSION(_ch) CONTAINER_OF(_ch, \
					 struct bt_rfcomm_session, br_chan.chan)

static struct bt_rfcomm_session bt_rfcomm_pool[CONFIG_BT_MAX_CONN];

#define RFCOMM_RETRY_INTERVAL_MAX 100
#define RFCOMM_RETRY_INTERVAL (K_MSEC((sys_rand32_get() % RFCOMM_RETRY_INTERVAL_MAX)))

#define RFCOMM_RETRY_TIMEOUT (K_SECONDS(5))

#define RFCOMM_CRC_POLY CRC8_REFLECT_POLY
#define RFCOMM_CRC_INIT 0xff
#define RFCOMM_CRC_REVD true

static uint8_t rfcomm_calc_fcs(uint16_t len, const uint8_t *data)
{
	uint8_t fcs;

	fcs = crc8(data, len, RFCOMM_CRC_POLY, RFCOMM_CRC_INIT, RFCOMM_CRC_REVD);

	/* Ones compliment */
	fcs = (0xff - fcs);

	return fcs;
}

static bool rfcomm_check_fcs(uint16_t len, const uint8_t *data, uint8_t recvd_fcs)
{
	uint8_t fcs;

	fcs = rfcomm_calc_fcs(len, data);

	return (fcs == recvd_fcs);
}

static struct bt_rfcomm_dlc *rfcomm_dlcs_lookup_dlci(struct bt_rfcomm_session *session,
						     uint8_t dlci)
{
	struct bt_rfcomm_dlc *dlc, *tmp;

	if (session == NULL) {
		return NULL;
	}

	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&session->dlcs, dlc, tmp, _node) {
		if (dlc->dlci == dlci) {
			return dlc;
		}
	}

	return NULL;
}

static struct bt_rfcomm_dlc *rfcomm_dlcs_remove_dlci(struct bt_rfcomm_session *session,
						     uint8_t dlci)
{
	struct bt_rfcomm_dlc *tmp;
	bool found;

	tmp = rfcomm_dlcs_lookup_dlci(session, dlci);
	if (tmp == NULL) {
		return NULL;
	}

	found = sys_slist_find_and_remove(&session->dlcs, &tmp->_node);
	if (!found) {
		LOG_WRN("DLC %p has been removed", tmp);
	}
	return tmp;
}

static struct bt_rfcomm_server *rfcomm_server_lookup_channel(uint8_t channel)
{
	struct bt_rfcomm_server *server;
	struct bt_rfcomm_server *next;

	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&servers, server, next, node) {
		if (server->channel == channel) {
			return server;
		}
	}

	return NULL;
}

static struct bt_rfcomm_session *
rfcomm_sessions_lookup_bt_conn(struct bt_conn *conn)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(bt_rfcomm_pool); i++) {
		struct bt_rfcomm_session *session = &bt_rfcomm_pool[i];

		if (session->br_chan.chan.conn == conn) {
			return session;
		}
	}

	return NULL;
}

int bt_rfcomm_server_register(struct bt_rfcomm_server *server)
{
	if (server->channel > RFCOMM_CHANNEL_END || !server->accept) {
		return -EINVAL;
	}

	if (!server->channel) {
		uint8_t chan = (uint8_t)BT_RFCOMM_CHAN_DYNAMIC_START;

		for (; chan <= RFCOMM_CHANNEL_END; chan++) {
			/* Check if given channel is already in use */
			if (!rfcomm_server_lookup_channel(chan)) {
				server->channel = chan;
				LOG_DBG("Allocated channel 0x%02x for new server", chan);
				break;
			}
		}

		if (!server->channel) {
			LOG_WRN("No free dynamic rfcomm channels available");
			return -EADDRNOTAVAIL;
		}
	} else {
		/* Check if given channel is already in use */
		if (rfcomm_server_lookup_channel(server->channel)) {
			LOG_WRN("Channel already registered");
			return -EADDRINUSE;
		}
	}

	LOG_DBG("Channel 0x%02x", server->channel);

	sys_slist_prepend(&servers, &server->node);

	return 0;
}

int bt_rfcomm_server_unregister(struct bt_rfcomm_server *server)
{
	if (!sys_slist_find_and_remove(&servers, &server->node)) {
		return -ENOENT;
	}

	return 0;
}

static void rfcomm_dlc_tx_trigger(struct bt_rfcomm_dlc *dlc)
{
	int err;

	if ((dlc == NULL) || (dlc->tx_work.work.handler == NULL)) {
		return;
	}

	LOG_DBG("DLC %p TX trigger", dlc);

	err = bt_work_reschedule(&dlc->tx_work, K_NO_WAIT);
	if (err < 0) {
		LOG_ERR("Failed to reschedule tx work: %d", err);
	}
}

static void rfcomm_dlcs_tx_trigger(struct bt_rfcomm_session *session)
{
	struct bt_rfcomm_dlc *dlc, *tmp;

	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&session->dlcs, dlc, tmp, _node) {
		rfcomm_dlc_tx_trigger(dlc);
	}
}

static void rfcomm_dlc_tx_give_credits(struct bt_rfcomm_dlc *dlc,
				       uint8_t credits)
{
	LOG_DBG("dlc %p credits %u", dlc, credits);

	while (credits--) {
		k_sem_give(&dlc->tx_credits);
		rfcomm_dlc_tx_trigger(dlc);
	}

	LOG_DBG("dlc %p updated credits %u", dlc, k_sem_count_get(&dlc->tx_credits));
}

static void rfcomm_dlc_destroy(struct bt_rfcomm_dlc *dlc)
{
	LOG_DBG("dlc %p", dlc);

	k_work_cancel_delayable(&dlc->rtx_work);
	k_work_cancel_delayable(&dlc->tx_work);
	k_work_cancel_delayable(&dlc->retry_timeout_work);

	dlc->state = BT_RFCOMM_STATE_IDLE;
	dlc->session = NULL;

	if (dlc->ops && dlc->ops->disconnected) {
		dlc->ops->disconnected(dlc);
	}
}

static void rfcomm_dlc_disconnect(struct bt_rfcomm_dlc *dlc)
{
	uint8_t old_state = dlc->state;

	LOG_DBG("dlc %p", dlc);

	if (dlc->state == BT_RFCOMM_STATE_DISCONNECTED) {
		return;
	}

	dlc->state = BT_RFCOMM_STATE_DISCONNECTED;

	switch (old_state) {
	case BT_RFCOMM_STATE_CONNECTED:
		rfcomm_dlc_tx_trigger(dlc);
		break;
	default:
		rfcomm_dlc_destroy(dlc);
		break;
	}
}

static void rfcomm_session_disconnected(struct bt_rfcomm_session *session)
{
	struct bt_rfcomm_dlc *dlc, *tmp;

	LOG_DBG("Session %p", session);

	if (session->state == BT_RFCOMM_STATE_DISCONNECTED) {
		return;
	}

	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&session->dlcs, dlc, tmp, _node) {
		rfcomm_dlc_disconnect(dlc);
	}

	sys_slist_init(&session->dlcs);
	/*
	 * If the function is called, it means the session disconnection process has been requested
	 * by peer device. Or the L2CAP connection has been closed (it is not counted in the case).
	 * While, if the session is in disconnecting state, it means the disconnection process has
	 * been started by the local device.
	 * In this case, only set the session to disconnected state if the local session is not in
	 * disconnecting state.
	 * It is used to avoid the race condition where the disconnection process is triggered by
	 * both the local and peer devices at the same time.
	 * Without performing the check, the race condition might cause the session state to be
	 * set to disconnected on both sides, and the disconnection process will not complete. And
	 * the l2cap connection of session will not be released.
	 * As a result, the rfcomm channel connection request will not work properly.
	 */
	if (session->state != BT_RFCOMM_STATE_DISCONNECTING) {
		session->state = BT_RFCOMM_STATE_DISCONNECTED;
	}
}

struct net_buf *bt_rfcomm_create_pdu(struct net_buf_pool *pool)
{
	/* Length in RFCOMM header can be 2 bytes depending on length of user
	 * data
	 */
	return bt_conn_create_pdu(pool,
				  sizeof(struct bt_l2cap_hdr) +
				  sizeof(struct bt_rfcomm_hdr) + 1);
}

static int rfcomm_send(struct bt_rfcomm_session *session, struct net_buf *buf)
{
	int err;

	err = bt_l2cap_br_chan_send(&session->br_chan.chan, buf);
	if (err < 0) {
		net_buf_unref(buf);
	}

	return err;
}

static struct net_buf *rfcomm_create_pdu(uint16_t len)
{
	struct net_buf *buf;

	buf = bt_l2cap_create_pdu_timeout(NULL, 0, K_NO_WAIT);
	if (buf == NULL) {
		LOG_WRN("net buffer allocation failure");
		return NULL;
	}

	if (net_buf_tailroom(buf) < len) {
		LOG_WRN("Tail room too small (%zu < %u)", net_buf_tailroom(buf), len);
		net_buf_unref(buf);
		return NULL;
	}

	return buf;
}

static int rfcomm_send_sabm(struct bt_rfcomm_session *session, uint8_t dlci)
{
	struct bt_rfcomm_hdr *hdr;
	struct net_buf *buf;
	uint8_t cr, fcs;

	buf = rfcomm_create_pdu(sizeof(*hdr) + sizeof(fcs));
	if (buf == NULL) {
		return -ENOBUFS;
	}

	hdr = net_buf_add(buf, sizeof(*hdr));
	cr = BT_RFCOMM_CMD_CR(session->role);
	hdr->address = BT_RFCOMM_SET_ADDR(dlci, cr);
	hdr->control = BT_RFCOMM_SET_CTRL(BT_RFCOMM_SABM, BT_RFCOMM_PF_NON_UIH);
	hdr->length = BT_RFCOMM_SET_LEN_8(0);

	fcs = rfcomm_calc_fcs(BT_RFCOMM_FCS_LEN_NON_UIH, buf->data);
	net_buf_add_u8(buf, fcs);

	return rfcomm_send(session, buf);
}

static int rfcomm_send_disc(struct bt_rfcomm_session *session, uint8_t dlci)
{
	struct bt_rfcomm_hdr *hdr;
	struct net_buf *buf;
	uint8_t fcs, cr;

	LOG_DBG("dlci %d", dlci);

	buf = rfcomm_create_pdu(sizeof(*hdr) + sizeof(fcs));
	if (buf == NULL) {
		return -ENOBUFS;
	}

	hdr = net_buf_add(buf, sizeof(*hdr));
	cr = BT_RFCOMM_CMD_CR(session->role);
	hdr->address = BT_RFCOMM_SET_ADDR(dlci, cr);
	hdr->control = BT_RFCOMM_SET_CTRL(BT_RFCOMM_DISC, BT_RFCOMM_PF_NON_UIH);
	hdr->length = BT_RFCOMM_SET_LEN_8(0);
	fcs = rfcomm_calc_fcs(BT_RFCOMM_FCS_LEN_NON_UIH, buf->data);
	net_buf_add_u8(buf, fcs);

	return rfcomm_send(session, buf);
}

static void rfcomm_session_disconnect(struct bt_rfcomm_session *session)
{
	int err;

	if (!sys_slist_is_empty(&session->dlcs)) {
		return;
	}

	session->state = BT_RFCOMM_STATE_DISCONNECTING;
	err = rfcomm_send_disc(session, 0);
	if (err == 0) {
		bt_work_reschedule(&session->rtx_work, RFCOMM_DISC_TIMEOUT);
	} else {
		LOG_ERR("Failed to send disc on session %p (%d)", session, err);
		bt_work_reschedule(&session->rtx_work, K_NO_WAIT);
	}
}

static struct net_buf *rfcomm_make_uih_msg(struct bt_rfcomm_session *session, uint8_t cr,
					   uint8_t type, uint8_t len)
{
	struct bt_rfcomm_hdr *hdr;
	struct bt_rfcomm_msg_hdr *msg_hdr;
	struct net_buf *buf;
	uint16_t total_len;
	uint8_t hdr_cr;

	total_len = len + sizeof(*hdr) + sizeof(*msg_hdr) + sizeof(uint8_t);

	buf = rfcomm_create_pdu(total_len);
	if (buf == NULL) {
		return NULL;
	}

	hdr = net_buf_add(buf, sizeof(*hdr));
	hdr_cr = BT_RFCOMM_UIH_CR(session->role);
	hdr->address = BT_RFCOMM_SET_ADDR(0, hdr_cr);
	hdr->control = BT_RFCOMM_SET_CTRL(BT_RFCOMM_UIH, BT_RFCOMM_PF_UIH);
	hdr->length = BT_RFCOMM_SET_LEN_8(sizeof(*msg_hdr) + len);

	msg_hdr = net_buf_add(buf, sizeof(*msg_hdr));
	msg_hdr->type = BT_RFCOMM_SET_MSG_TYPE(type, cr);
	msg_hdr->len = BT_RFCOMM_SET_LEN_8(len);

	return buf;
}

static void rfcomm_session_disconn_req(struct bt_rfcomm_session *session)
{
	int err;

	if (session->br_chan.chan.conn == NULL) {
		/* The underlying connection is already gone; there is nothing
		 * left for the timeout to act on.
		 */
		return;
	}

	err = bt_l2cap_chan_disconnect(&session->br_chan.chan);
	if (err == 0) {
		k_work_cancel_delayable(&session->retry_timeout_work);
		return;
	}

	LOG_ERR("Failed to disconnect RFCOMM session %p (%d)", session, err);

	if (err == -ENOBUFS) {
		atomic_set_bit(&session->flags, RFCOMM_SESSION_FLAG_DISCONN_REQ);
		bt_work_schedule(&session->retry_timeout_work, RFCOMM_RETRY_TIMEOUT);
		bt_work_schedule(&session->retry_work, RFCOMM_RETRY_INTERVAL);
		return;
	}

	bt_work_reschedule(&session->rtx_work, K_NO_WAIT);
}

static void rfcomm_connected(struct bt_l2cap_chan *chan)
{
	struct bt_rfcomm_session *session = RFCOMM_SESSION(chan);
	int err;

	LOG_DBG("Session %p", session);

	/* Take the minimum value supported by both ends. */
	session->mtu = MIN(session->br_chan.rx.mtu, session->br_chan.tx.mtu);

	if (session->mtu < (BT_RFCOMM_OVERHEAD_SIZE + RFCOMM_MIN_MTU)) {
		LOG_ERR("Invalid RFCOMM session MTU %u < %u", session->mtu,
			BT_RFCOMM_OVERHEAD_SIZE + RFCOMM_MIN_MTU);

		goto disconnect;
	}

	/* Discount the overhead size from the L2CAP MTU.
	 *
	 * The overhead size of RFCOMM includes the maximum header size, FCS size, and credits size.
	 *
	 * For the field credits size, in the CFC supported case, the space of credits should be
	 * discounted from the maximum frame size. It is used to avoid the SDU length exceeding the
	 * maximum frame size if the credits field is included.
	 */
	session->mtu -= BT_RFCOMM_OVERHEAD_SIZE;

	if (session->state == BT_RFCOMM_STATE_CONNECTING) {
		err = rfcomm_send_sabm(session, 0);
		if (err != 0) {
			LOG_ERR("Failed to send sabm on session %p (%d)", session, err);
			goto disconnect;
		}
	}
	return;

disconnect:
	rfcomm_session_disconn_req(session);
}

static void rfcomm_disconnected(struct bt_l2cap_chan *chan)
{
	struct bt_rfcomm_session *session = RFCOMM_SESSION(chan);

	LOG_DBG("Session %p", session);

	k_work_cancel_delayable(&session->rtx_work);
	k_work_cancel_delayable(&session->retry_work);
	k_work_cancel_delayable(&session->retry_timeout_work);
	rfcomm_session_disconnected(session);
	session->state = BT_RFCOMM_STATE_IDLE;
}

static void rfcomm_dlc_rtx_timeout(struct k_work *work)
{
	struct bt_rfcomm_dlc *dlc = DLC_RTX(work);
	struct bt_rfcomm_session *session = dlc->session;

	if (session == NULL) {
		LOG_WRN("dlc %p timeout but session already gone", dlc);
		return;
	}

	LOG_WRN("dlc %p state %d timeout", dlc, dlc->state);

	rfcomm_dlcs_remove_dlci(session, dlc->dlci);
	rfcomm_dlc_disconnect(dlc);
	rfcomm_session_disconnect(session);
}

static void rfcomm_dlc_retry_timeout(struct k_work *work)
{
	struct bt_rfcomm_dlc *dlc = DLC_RETRY_TIMEOUT(work);

	LOG_WRN("dlc %p state %d retry timeout", dlc, dlc->state);

	bt_work_reschedule(&dlc->rtx_work, K_NO_WAIT);
}

static void rfcomm_dlc_tx_worker(struct k_work *work);

static void rfcomm_dlc_init(struct bt_rfcomm_dlc *dlc,
			    struct bt_rfcomm_session *session,
			    uint8_t dlci,
			    bt_rfcomm_role_t role)
{
	struct k_work_sync sync;
	k_spinlock_key_t key;

	LOG_DBG("dlc %p", dlc);

	if (dlc->tx_work.work.handler != NULL) {
		/* Make sure the tx_work is cancelled before reinitializing */
		k_work_cancel_delayable_sync(&dlc->tx_work, &sync);
		/* Reset the work handler to NULL before the DLC connected */
		dlc->tx_work.work.handler = NULL;
	}

	dlc->dlci = dlci;
	dlc->session = session;
	if (dlc->rx_credit_limit == 0) {
		dlc->rx_credit_limit = RFCOMM_MAX_CREDITS;
	} else {
		dlc->rx_credit_limit = MIN(dlc->rx_credit_limit, RFCOMM_MAX_CREDITS);
	}
	dlc->rx_credit = dlc->rx_credit_limit;
	key = k_spin_lock(&rfcomm_rx_lock);
	dlc->rx_credit_inprogress = 0U;
	dlc->rx_callback_buf = NULL;
	atomic_clear(&dlc->flags);
	k_spin_unlock(&rfcomm_rx_lock, key);
	dlc->state = BT_RFCOMM_STATE_INIT;
	dlc->role = role;
	k_work_init_delayable(&dlc->rtx_work, rfcomm_dlc_rtx_timeout);
	k_work_init_delayable(&dlc->tx_work, rfcomm_dlc_tx_worker);
	k_work_init_delayable(&dlc->retry_timeout_work, rfcomm_dlc_retry_timeout);

	/* Start a conn timer which includes auth as well */
	bt_work_schedule(&dlc->rtx_work, RFCOMM_CONN_TIMEOUT);

	sys_slist_prepend(&session->dlcs, &dlc->_node);
}

static struct bt_rfcomm_dlc *rfcomm_dlc_accept(struct bt_rfcomm_session *session,
					       uint8_t dlci)
{
	struct bt_rfcomm_server *server;
	struct bt_rfcomm_dlc *dlc;
	uint8_t channel;

	channel = BT_RFCOMM_GET_CHANNEL(dlci);
	server = rfcomm_server_lookup_channel(channel);
	if (!server) {
		LOG_ERR("Server Channel not registered");
		return NULL;
	}

	if (server->accept(session->br_chan.chan.conn, server, &dlc) < 0) {
		LOG_DBG("Incoming connection rejected");
		return NULL;
	}

	if (!BT_RFCOMM_CHECK_MTU(dlc->mtu)) {
		rfcomm_dlc_destroy(dlc);
		return NULL;
	}

	rfcomm_dlc_init(dlc, session, dlci, BT_RFCOMM_ROLE_ACCEPTOR);
	dlc->mtu = MIN(dlc->mtu, session->mtu);

	return dlc;
}

static int rfcomm_send_dm(struct bt_rfcomm_session *session, uint8_t dlci)
{
	struct bt_rfcomm_hdr *hdr;
	struct net_buf *buf;
	uint8_t fcs, cr;

	LOG_DBG("dlci %d", dlci);

	buf = rfcomm_create_pdu(sizeof(*hdr) + sizeof(fcs));
	if (buf == NULL) {
		return -ENOBUFS;
	}

	hdr = net_buf_add(buf, sizeof(*hdr));
	cr = BT_RFCOMM_RESP_CR(session->role);
	hdr->address = BT_RFCOMM_SET_ADDR(dlci, cr);
	/* For DM PF bit is not relevant, we set it 1 */
	hdr->control = BT_RFCOMM_SET_CTRL(BT_RFCOMM_DM, BT_RFCOMM_PF_NON_UIH);
	hdr->length = BT_RFCOMM_SET_LEN_8(0);
	fcs = rfcomm_calc_fcs(BT_RFCOMM_FCS_LEN_NON_UIH, buf->data);
	net_buf_add_u8(buf, fcs);

	return rfcomm_send(session, buf);
}

static bool rfcomm_check_fc(struct bt_rfcomm_dlc *dlc)
{
	int err;

	LOG_DBG("Wait for credits or MSC FC %p", dlc);
	/* Wait for credits or MSC FC */
	err = k_sem_take(&dlc->tx_credits, K_NO_WAIT);
	if (err != 0) {
		LOG_DBG("Credits not available");
		return false;
	}

	LOG_DBG("Credits available");
	if (dlc->session->cfc == BT_RFCOMM_CFC_SUPPORTED) {
		LOG_DBG("Credits available");
		return true;
	}

	err = k_sem_take(&dlc->session->fc, K_NO_WAIT);
	if (err != 0) {
		k_sem_give(&dlc->tx_credits);
		LOG_DBG("Flow control not available");
		return false;
	}

	/* Give the sems immediately so that sem will be available for all
	 * the bufs in the queue. It will be blocked only once all the bufs
	 * are sent (which will preempt this thread) and FCOFF / FC bit
	 * with 1, is received.
	 */
	k_sem_give(&dlc->session->fc);
	k_sem_give(&dlc->tx_credits);

	LOG_DBG("Flow control available");
	return true;
}

static void bt_rfcomm_tx_destroy(struct bt_rfcomm_dlc *dlc, struct net_buf *buf)
{
	LOG_DBG("dlc %p, buf %p", dlc, buf);

	if ((buf == NULL) || (buf->len == 0)) {
		return;
	}

	if (dlc && dlc->ops && dlc->ops->sent) {
		dlc->ops->sent(dlc, -ESHUTDOWN);
	}
}

static void rfcomm_sent(struct bt_conn *conn, void *user_data, int err)
{
	struct bt_rfcomm_dlc *dlc;

	LOG_DBG("conn %p", conn);

	if (user_data == NULL)	{
		return;
	}

	dlc = (struct bt_rfcomm_dlc *)user_data;

	rfcomm_dlc_tx_trigger(dlc);

	if (dlc && dlc->ops && dlc->ops->sent) {
		dlc->ops->sent(dlc, err);
	}
}

static int rfcomm_send_ua(struct bt_rfcomm_session *session, uint8_t dlci)
{
	struct bt_rfcomm_hdr *hdr;
	struct net_buf *buf;
	uint8_t cr, fcs;

	buf = rfcomm_create_pdu(sizeof(*hdr) + sizeof(fcs));
	if (buf == NULL) {
		return -ENOBUFS;
	}

	hdr = net_buf_add(buf, sizeof(*hdr));
	cr = BT_RFCOMM_RESP_CR(session->role);
	hdr->address = BT_RFCOMM_SET_ADDR(dlci, cr);
	hdr->control = BT_RFCOMM_SET_CTRL(BT_RFCOMM_UA, BT_RFCOMM_PF_NON_UIH);
	hdr->length = BT_RFCOMM_SET_LEN_8(0);

	fcs = rfcomm_calc_fcs(BT_RFCOMM_FCS_LEN_NON_UIH, buf->data);
	net_buf_add_u8(buf, fcs);

	return rfcomm_send(session, buf);
}

static int rfcomm_send_msc(struct bt_rfcomm_dlc *dlc, uint8_t cr,
			   uint8_t v24_signal)
{
	struct bt_rfcomm_msc *msc;
	struct net_buf *buf;
	uint8_t fcs;

	buf = rfcomm_make_uih_msg(dlc->session, cr, BT_RFCOMM_MSC, sizeof(*msc));
	if (buf == NULL) {
		return -ENOBUFS;
	}

	msc = net_buf_add(buf, sizeof(*msc));
	/* cr bit should be always 1 in MSC */
	msc->dlci = BT_RFCOMM_SET_ADDR(dlc->dlci, 1);
	msc->v24_signal = v24_signal;

	fcs = rfcomm_calc_fcs(BT_RFCOMM_FCS_LEN_UIH, buf->data);
	net_buf_add_u8(buf, fcs);

	return rfcomm_send(dlc->session, buf);
}

static int rfcomm_send_rls(struct bt_rfcomm_dlc *dlc, uint8_t cr,
			   uint8_t line_status)
{
	struct bt_rfcomm_rls *rls;
	struct net_buf *buf;
	uint8_t fcs;

	buf = rfcomm_make_uih_msg(dlc->session, cr, BT_RFCOMM_RLS, sizeof(*rls));
	if (buf == NULL) {
		return -ENOBUFS;
	}

	rls = net_buf_add(buf, sizeof(*rls));
	/* cr bit should be always 1 in RLS */
	rls->dlci = BT_RFCOMM_SET_ADDR(dlc->dlci, 1);
	rls->line_status = line_status;

	fcs = rfcomm_calc_fcs(BT_RFCOMM_FCS_LEN_UIH, buf->data);
	net_buf_add_u8(buf, fcs);

	return rfcomm_send(dlc->session, buf);
}

#define RFCOMM_RLS_MASK GENMASK(3, 0)
#define RFCOMM_RLS_ERROR_FLAG_MASK BIT(0)
#define RFCOMM_RLS_ERROR_CODE_MASK GENMASK(3, 1)

#define RFCOMM_RLS_VALID(line_status) \
	(((line_status) & ~RFCOMM_RLS_MASK) == 0 && \
	 (((line_status) & RFCOMM_RLS_ERROR_FLAG_MASK) == 0 || \
	  ((line_status) & RFCOMM_RLS_ERROR_CODE_MASK) != 0))

int bt_rfcomm_send_rls_cmd(struct bt_rfcomm_dlc *dlc, uint8_t line_status)
{
	if (dlc == NULL) {
		return -EINVAL;
	}

	if (!RFCOMM_RLS_VALID(line_status)) {
		LOG_ERR("Invalid line status: 0x%02x", line_status);
		return -EINVAL;
	}

	if (dlc->session == NULL || dlc->state != BT_RFCOMM_STATE_CONNECTED) {
		LOG_ERR("dlc %p not connected", dlc);
		return -ENOTCONN;
	}

	LOG_DBG("dlc %p sending RLS(0x%02x) on session %p", dlc, line_status, dlc->session);

	/* Send the RLS command */
	return rfcomm_send_rls(dlc, BT_RFCOMM_MSG_CMD_CR, line_status);
}

static int rfcomm_send_rpn(struct bt_rfcomm_session *session, uint8_t cr,
			   struct bt_rfcomm_rpn *rpn)
{
	struct net_buf *buf;
	uint8_t fcs;

	buf = rfcomm_make_uih_msg(session, cr, BT_RFCOMM_RPN, sizeof(*rpn));
	if (buf == NULL) {
		return -ENOBUFS;
	}

	net_buf_add_mem(buf, rpn, sizeof(*rpn));

	fcs = rfcomm_calc_fcs(BT_RFCOMM_FCS_LEN_UIH, buf->data);
	net_buf_add_u8(buf, fcs);

	return rfcomm_send(session, buf);
}

int bt_rfcomm_send_rpn_cmd(struct bt_rfcomm_dlc *dlc, struct bt_rfcomm_rpn *rpn)
{
	struct bt_rfcomm_session *session;

	if (!dlc || !rpn) {
		return -EINVAL;
	}

	/* Validate baud rate */
	if (rpn->baud_rate > BT_RFCOMM_RPN_BAUD_RATE_230400) {
		LOG_ERR("Invalid baud rate: %u", rpn->baud_rate);
		return -EINVAL;
	}

	session = dlc->session;
	if (!session) {
		return -ENOTCONN;
	}

	if (dlc->state != BT_RFCOMM_STATE_CONNECTED) {
		return -ENOTCONN;
	}

	LOG_DBG("dlc %p", dlc);

	/* Set DLCI in the RPN command */
	rpn->dlci = BT_RFCOMM_SET_ADDR(dlc->dlci, 1);

	/* Send the RPN command */
	return rfcomm_send_rpn(session, BT_RFCOMM_MSG_CMD_CR, rpn);
}

static int rfcomm_send_test(struct bt_rfcomm_session *session, uint8_t cr, uint8_t *pattern,
			    uint8_t len)
{
	struct net_buf *buf;
	uint8_t fcs;

	buf = rfcomm_make_uih_msg(session, cr, BT_RFCOMM_TEST, len);
	if (buf == NULL) {
		return -ENOBUFS;
	}

	net_buf_add_mem(buf, pattern, len);

	fcs = rfcomm_calc_fcs(BT_RFCOMM_FCS_LEN_UIH, buf->data);
	net_buf_add_u8(buf, fcs);

	return rfcomm_send(session, buf);
}

static int rfcomm_send_nsc(struct bt_rfcomm_session *session, uint8_t cmd_type)
{
	struct net_buf *buf;
	uint8_t fcs;

	buf = rfcomm_make_uih_msg(session, BT_RFCOMM_MSG_RESP_CR, BT_RFCOMM_NSC, sizeof(cmd_type));
	if (buf == NULL) {
		return -ENOBUFS;
	}

	net_buf_add_u8(buf, cmd_type);

	fcs = rfcomm_calc_fcs(BT_RFCOMM_FCS_LEN_UIH, buf->data);
	net_buf_add_u8(buf, fcs);

	return rfcomm_send(session, buf);
}

static int rfcomm_send_fcon(struct bt_rfcomm_session *session, uint8_t cr)
{
	struct net_buf *buf;
	uint8_t fcs;

	buf = rfcomm_make_uih_msg(session, cr, BT_RFCOMM_FCON, 0);
	if (buf == NULL) {
		return -ENOBUFS;
	}

	fcs = rfcomm_calc_fcs(BT_RFCOMM_FCS_LEN_UIH, buf->data);
	net_buf_add_u8(buf, fcs);

	return rfcomm_send(session, buf);
}

static int rfcomm_send_fcoff(struct bt_rfcomm_session *session, uint8_t cr)
{
	struct net_buf *buf;
	uint8_t fcs;

	buf = rfcomm_make_uih_msg(session, cr, BT_RFCOMM_FCOFF, 0);
	if (buf == NULL) {
		return -ENOBUFS;
	}

	fcs = rfcomm_calc_fcs(BT_RFCOMM_FCS_LEN_UIH, buf->data);
	net_buf_add_u8(buf, fcs);

	return rfcomm_send(session, buf);
}

enum security_result {
	RFCOMM_SECURITY_PASSED,
	RFCOMM_SECURITY_REJECT,
	RFCOMM_SECURITY_PENDING
};

static enum security_result rfcomm_dlc_security(struct bt_rfcomm_dlc *dlc)
{
	struct bt_conn *conn = dlc->session->br_chan.chan.conn;

	LOG_DBG("dlc %p", dlc);

	/* If current security level is greater than or equal to required
	 * security level  then return SUCCESS.
	 * For SSP devices the current security will be at least MEDIUM
	 * since L2CAP is enforcing it
	 */
	if (conn->sec_level >= dlc->required_sec_level) {
		return RFCOMM_SECURITY_PASSED;
	}

	if (!bt_conn_set_security(conn, dlc->required_sec_level)) {
		/*
		 * General Bonding refers to the process of performing bonding
		 * during connection setup or channel establishment procedures
		 * as a precursor to accessing a service.
		 * For current case, it is dedicated bonding.
		 */
		atomic_set_bit(conn->flags, BT_CONN_BR_GENERAL_BONDING);
		/* If Security elevation is initiated or in progress */
		return RFCOMM_SECURITY_PENDING;
	}

	/* Security request failed */
	return RFCOMM_SECURITY_REJECT;
}

static void rfcomm_dlc_drop(struct bt_rfcomm_dlc *dlc)
{
	LOG_DBG("dlc %p", dlc);

	(void)rfcomm_dlcs_remove_dlci(dlc->session, dlc->dlci);
	rfcomm_dlc_destroy(dlc);
}

static void rfcomm_dlc_disconn(struct bt_rfcomm_dlc *dlc)
{
	int err;

	dlc->state = BT_RFCOMM_STATE_DISCONNECTING;
	err = rfcomm_send_disc(dlc->session, dlc->dlci);
	if (err == 0) {
		k_work_cancel_delayable(&dlc->retry_timeout_work);
		bt_work_reschedule(&dlc->rtx_work, RFCOMM_DISC_TIMEOUT);
	} else if (err == -ENOBUFS) {
		bt_work_schedule(&dlc->retry_timeout_work, RFCOMM_RETRY_TIMEOUT);
		bt_work_schedule(&dlc->tx_work, RFCOMM_RETRY_INTERVAL);
	} else {
		LOG_ERR("Failed to send disc on DLC %p (%d)", dlc, err);
		bt_work_reschedule(&dlc->rtx_work, K_NO_WAIT);
	}
}

static int rfcomm_dlc_send_dm(struct bt_rfcomm_dlc *dlc)
{
	int err;

	if (dlc->session == NULL) {
		return -ENOTCONN;
	}

	if (dlc->state != BT_RFCOMM_STATE_SECURITY_PENDING &&
	    dlc->state != BT_RFCOMM_STATE_SECURITY_FAILED) {
		return -EINVAL;
	}

	if (dlc->role != BT_RFCOMM_ROLE_ACCEPTOR) {
		return -EINVAL;
	}

	err = rfcomm_send_dm(dlc->session, dlc->dlci);
	if (err == 0) {
		k_work_cancel_delayable(&dlc->retry_timeout_work);
		rfcomm_dlc_drop(dlc);
		return 0;
	}

	if (err == -ENOBUFS) {
		atomic_set_bit(&dlc->flags, RFCOMM_FLAG_DM);
		bt_work_schedule(&dlc->retry_timeout_work, RFCOMM_RETRY_TIMEOUT);
		bt_work_schedule(&dlc->tx_work, RFCOMM_RETRY_INTERVAL);
		return 0;
	}

	LOG_ERR("Failed to send dm on DLC %p (%d)", dlc, err);
	return err;

}

static int rfcomm_dlc_close(struct bt_rfcomm_dlc *dlc)
{
	int err;

	LOG_DBG("dlc %p", dlc);

	switch (dlc->state) {
	case BT_RFCOMM_STATE_SECURITY_PENDING:
		if (dlc->role == BT_RFCOMM_ROLE_ACCEPTOR) {
			err = rfcomm_dlc_send_dm(dlc);
			if (err == 0) {
				return 0;
			}
			LOG_ERR("Failed to send dm on DLC %p (%d)", dlc, err);
		}
		__fallthrough;
	case BT_RFCOMM_STATE_SECURITY_FAILED:
	case BT_RFCOMM_STATE_INIT:
		rfcomm_dlc_drop(dlc);
		break;
	case BT_RFCOMM_STATE_CONNECTING:
	case BT_RFCOMM_STATE_CONFIG:
		dlc->state = BT_RFCOMM_STATE_DISCONNECTING;
		rfcomm_dlc_disconn(dlc);
		break;
	case BT_RFCOMM_STATE_CONNECTED:
		dlc->state = BT_RFCOMM_STATE_DISCONNECTING;
		rfcomm_dlc_tx_trigger(dlc);
		break;
	case BT_RFCOMM_STATE_DISCONNECTING:
	case BT_RFCOMM_STATE_DISCONNECTED:
		break;
	case BT_RFCOMM_STATE_IDLE:
	default:
		return -EINVAL;
	}

	return 0;
}

#define RFCOMM_PN_MAX_RX_CREDITS 7

static int rfcomm_send_pn(struct bt_rfcomm_dlc *dlc, uint8_t cr)
{
	struct bt_rfcomm_pn *pn;
	struct net_buf *buf;
	uint8_t fcs;

	buf = rfcomm_make_uih_msg(dlc->session, cr, BT_RFCOMM_PN, sizeof(*pn));
	if (buf == NULL) {
		return -ENOBUFS;
	}

	LOG_DBG("mtu %x", dlc->mtu);

	pn = net_buf_add(buf, sizeof(*pn));
	pn->dlci = dlc->dlci;
	pn->mtu = sys_cpu_to_le16(dlc->mtu);
	if (dlc->state == BT_RFCOMM_STATE_CONFIG &&
	    (dlc->session->cfc == BT_RFCOMM_CFC_UNKNOWN ||
	     dlc->session->cfc == BT_RFCOMM_CFC_SUPPORTED)) {
		pn->credits = MIN(dlc->rx_credit_limit, RFCOMM_PN_MAX_RX_CREDITS);
		/* The peer only gets what fits in the PN, so count that. The rest
		 * is sent in a credit frame once the DLC is connected.
		 */
		dlc->rx_credit = pn->credits;
		if (cr) {
			pn->flow_ctrl = BT_RFCOMM_PN_CFC_CMD;
		} else {
			pn->flow_ctrl = BT_RFCOMM_PN_CFC_RESP;
		}
	} else {
		/* If PN comes in already opened dlc or cfc not supported
		 * these should be 0
		 */
		pn->credits = 0U;
		pn->flow_ctrl = 0U;
	}
	pn->max_retrans = 0U;
	pn->ack_timer = 0U;
	pn->priority = 0U;

	fcs = rfcomm_calc_fcs(BT_RFCOMM_FCS_LEN_UIH, buf->data);
	net_buf_add_u8(buf, fcs);

	return rfcomm_send(dlc->session, buf);
}

static int rfcomm_send_credit(struct bt_rfcomm_dlc *dlc, uint8_t credits)
{
	struct bt_rfcomm_hdr *hdr;
	struct net_buf *buf;
	uint8_t fcs, cr;

	LOG_DBG("Dlc %p credits %d", dlc, credits);

	buf = rfcomm_create_pdu(sizeof(*hdr) + sizeof(credits) + sizeof(fcs));
	if (buf == NULL) {
		return -ENOBUFS;
	}

	hdr = net_buf_add(buf, sizeof(*hdr));
	cr = BT_RFCOMM_UIH_CR(dlc->session->role);
	hdr->address = BT_RFCOMM_SET_ADDR(dlc->dlci, cr);
	hdr->control = BT_RFCOMM_SET_CTRL(BT_RFCOMM_UIH,
					  BT_RFCOMM_PF_UIH_CREDIT);
	hdr->length = BT_RFCOMM_SET_LEN_8(0);
	net_buf_add_u8(buf, credits);
	fcs = rfcomm_calc_fcs(BT_RFCOMM_FCS_LEN_UIH, buf->data);
	net_buf_add_u8(buf, fcs);

	return rfcomm_send(dlc->session, buf);
}

static int rfcomm_dlc_send_pn_req(struct bt_rfcomm_dlc *dlc)
{
	int err;
	uint8_t state;

	if (dlc->session == NULL) {
		return -EINVAL;
	}

	if (dlc->role != BT_RFCOMM_ROLE_INITIATOR) {
		return -EINVAL;
	}

	if (dlc->state != BT_RFCOMM_STATE_INIT && dlc->state != BT_RFCOMM_STATE_SECURITY_PENDING) {
		return -EINVAL;
	}

	dlc->mtu = MIN(dlc->mtu, dlc->session->mtu);
	state = dlc->state;
	dlc->state = BT_RFCOMM_STATE_CONFIG;
	err = rfcomm_send_pn(dlc, BT_RFCOMM_MSG_CMD_CR);
	if (err == 0) {
		k_work_cancel_delayable(&dlc->retry_timeout_work);
		return 0;
	}

	dlc->state = state;

	if (err == -ENOBUFS) {
		atomic_set_bit(&dlc->flags, RFCOMM_FLAG_PN_REQ);
		bt_work_schedule(&dlc->retry_timeout_work, RFCOMM_RETRY_TIMEOUT);
		bt_work_schedule(&dlc->tx_work, RFCOMM_RETRY_INTERVAL);
		return 0;
	}

	LOG_ERR("Failed to send pn on DLC %p (%d)", dlc, err);
	return err;
}

static int rfcomm_dlc_send_pn_rsp(struct bt_rfcomm_dlc *dlc)
{
	int err;

	if (dlc->session == NULL) {
		return -EINVAL;
	}

	if (dlc->role != BT_RFCOMM_ROLE_ACCEPTOR) {
		return -EINVAL;
	}

	if (dlc->state != BT_RFCOMM_STATE_CONFIG) {
		return -EINVAL;
	}

	err = rfcomm_send_pn(dlc, BT_RFCOMM_MSG_RESP_CR);
	if (err == 0) {
		k_work_cancel_delayable(&dlc->retry_timeout_work);
		return 0;
	}

	if (err == -ENOBUFS) {
		atomic_set_bit(&dlc->flags, RFCOMM_FLAG_PN_RSP);
		bt_work_schedule(&dlc->retry_timeout_work, RFCOMM_RETRY_TIMEOUT);
		bt_work_schedule(&dlc->tx_work, RFCOMM_RETRY_INTERVAL);
		return 0;
	}

	LOG_ERR("Failed to send pn rsp on DLC %p (%d)", dlc, err);
	return err;
}

static int rfcomm_dlc_start(struct bt_rfcomm_dlc *dlc)
{
	enum security_result result;

	LOG_DBG("dlc %p", dlc);

	result = rfcomm_dlc_security(dlc);
	switch (result) {
	case RFCOMM_SECURITY_PASSED:
		return rfcomm_dlc_send_pn_req(dlc);
	case RFCOMM_SECURITY_PENDING:
		dlc->state = BT_RFCOMM_STATE_SECURITY_PENDING;
		break;
	case RFCOMM_SECURITY_REJECT:
	default:
		return -EIO;
	}

	return 0;
}

static inline uint8_t rfcomm_dlc_get_available_credits(struct bt_rfcomm_dlc *dlc)
{
	uint8_t max_credits = RFCOMM_DLC_CREDITS_MAX(dlc);
	k_spinlock_key_t key;
	uint16_t inprogress_credits;

	key = k_spin_lock(&rfcomm_rx_lock);
	inprogress_credits = dlc->rx_credit_inprogress;
	k_spin_unlock(&rfcomm_rx_lock, key);

	__ASSERT(inprogress_credits <= max_credits, "Inprogress credits exceeds max");

	return max_credits - inprogress_credits;
}

static void rfcomm_session_send_fc_on_req(struct bt_rfcomm_session *session)
{
	int err;

	if (session->cfc != BT_RFCOMM_CFC_NOT_SUPPORTED) {
		return;
	}

	if (atomic_test_and_set_bit(&session->flags, RFCOMM_SESSION_FLAG_FC_ON)) {
		return;
	}

	err = rfcomm_send_fcon(session, BT_RFCOMM_MSG_CMD_CR);
	if (err == 0) {
		k_work_cancel_delayable(&session->retry_timeout_work);
		return;
	}

	atomic_clear_bit(&session->flags, RFCOMM_SESSION_FLAG_FC_ON);
	atomic_set_bit(&session->flags, RFCOMM_SESSION_FLAG_FC_ON_REQ);
	LOG_ERR("Failed to send fcon command on session %p (%d)", session, err);

	if (err == -ENOBUFS) {
		/* Retry. */
		bt_work_schedule(&session->retry_timeout_work, RFCOMM_RETRY_TIMEOUT);
		bt_work_schedule(&session->retry_work, RFCOMM_RETRY_INTERVAL);
		return;
	}

	rfcomm_session_disconn_req(session);
}

static void rfcomm_session_send_fc_on_rsp(struct bt_rfcomm_session *session)
{
	int err;

	if (session->cfc != BT_RFCOMM_CFC_NOT_SUPPORTED) {
		return;
	}

	err = rfcomm_send_fcon(session, BT_RFCOMM_MSG_RESP_CR);
	if (err == 0) {
		/* Give the sem so that it will unblock the waiting dlc threads
		 * of this session in sem_take().
		 */
		k_sem_give(&session->fc);
		k_work_cancel_delayable(&session->retry_timeout_work);
		return;
	}

	atomic_set_bit(&session->flags, RFCOMM_SESSION_FLAG_FC_ON_RSP);
	LOG_ERR("Failed to send fcon rsp on session %p (%d)", session, err);

	if (err == -ENOBUFS) {
		/* Retry. */
		bt_work_schedule(&session->retry_timeout_work, RFCOMM_RETRY_TIMEOUT);
		bt_work_schedule(&session->retry_work, RFCOMM_RETRY_INTERVAL);
		return;
	}

	rfcomm_session_disconn_req(session);
}

static void rfcomm_session_send_fc_off_rsp(struct bt_rfcomm_session *session)
{
	int err;

	if (session->cfc != BT_RFCOMM_CFC_NOT_SUPPORTED) {
		return;
	}

	err = rfcomm_send_fcoff(session, BT_RFCOMM_MSG_RESP_CR);
	if (err == 0) {
		k_work_cancel_delayable(&session->retry_timeout_work);
		return;
	}

	atomic_set_bit(&session->flags, RFCOMM_SESSION_FLAG_FC_OFF_RSP);
	LOG_ERR("Failed to send fcoff rsp on session %p (%d)", session, err);

	if (err == -ENOBUFS) {
		/* Retry. */
		bt_work_schedule(&session->retry_timeout_work, RFCOMM_RETRY_TIMEOUT);
		bt_work_schedule(&session->retry_work, RFCOMM_RETRY_INTERVAL);
		return;
	}

	rfcomm_session_disconn_req(session);
}

static void rfcomm_dlc_fc_check_and_on(struct bt_rfcomm_dlc *dlc)
{
	uint8_t v24_signals = BT_RFCOMM_DEFAULT_V24_SIG;
	bool initial_requested = atomic_test_bit(&dlc->flags, RFCOMM_FLAG_MSC_INITIAL_REQ);
	k_spinlock_key_t key;
	bool clear_requested;
	bool paused;
	int err;

	/* A previous buffer can complete while recv retains a new one. */
	key = k_spin_lock(&rfcomm_rx_lock);
	clear_requested = atomic_test_and_clear_bit(&dlc->flags, RFCOMM_FLAG_MSC_FC_CLEAR_REQ);
	paused = dlc->session->cfc != BT_RFCOMM_CFC_SUPPORTED && dlc->rx_credit_inprogress > 0U;
	k_spin_unlock(&rfcomm_rx_lock, key);

	if (!initial_requested && !clear_requested) {
		return;
	}

	if (paused && !initial_requested) {
		/* UA for DISC shares this timeout with the connected DLC's resume request. */
		if (dlc->state == BT_RFCOMM_STATE_CONNECTED &&
		    !atomic_test_bit(&dlc->flags, RFCOMM_FLAG_UA_FOR_DISC)) {
			k_work_cancel_delayable(&dlc->retry_timeout_work);
		}
		return;
	}

	if (!initial_requested && atomic_test_bit(&dlc->flags, RFCOMM_FLAG_MSC_FC_CLEARED)) {
		return;
	}

	/* Send the initial MSC even if receive flow is already paused. */
	if (paused) {
		v24_signals = BT_RFCOMM_V24_SIGNALS_SET_FC(v24_signals);
	}

	err = rfcomm_send_msc(dlc, BT_RFCOMM_MSG_CMD_CR, v24_signals);
	if (err == 0) {
		atomic_clear_bit(&dlc->flags, RFCOMM_FLAG_MSC_INITIAL_REQ);
		if (!paused) {
			atomic_set_bit(&dlc->flags, RFCOMM_FLAG_MSC_FC_CLEARED);
		}
		if (!atomic_test_bit(&dlc->flags, RFCOMM_FLAG_UA_FOR_DISC)) {
			k_work_cancel_delayable(&dlc->retry_timeout_work);
		}
		return;
	}

	if (err == -ENOBUFS) {
		if (!initial_requested) {
			atomic_set_bit(&dlc->flags, RFCOMM_FLAG_MSC_FC_CLEAR_REQ);
		}
		bt_work_schedule(&dlc->retry_timeout_work, RFCOMM_RETRY_TIMEOUT);
		bt_work_schedule(&dlc->tx_work, RFCOMM_RETRY_INTERVAL);
	} else {
		LOG_ERR("Failed to send MSC command on DLC %p (%d)", dlc, err);
		rfcomm_dlc_close(dlc);
	}
}

static void rfcomm_dlc_update_credits(struct bt_rfcomm_dlc *dlc)
{
	uint8_t credits;
	uint8_t credit_available;
	int err;

	if (dlc->session->cfc == BT_RFCOMM_CFC_NOT_SUPPORTED ||
	    atomic_test_bit(&dlc->flags, RFCOMM_FLAG_MSC_INITIAL_REQ)) {
		rfcomm_dlc_fc_check_and_on(dlc);
		/* Do not let a successful credit send cancel a pending initial MSC retry. */
		if (dlc->state != BT_RFCOMM_STATE_CONNECTED ||
		    dlc->session->cfc == BT_RFCOMM_CFC_NOT_SUPPORTED ||
		    atomic_test_bit(&dlc->flags, RFCOMM_FLAG_MSC_INITIAL_REQ)) {
			return;
		}
	}

	LOG_DBG("dlc %p credits %u", dlc, dlc->rx_credit);

	/* Only give more credits if it went below the defined threshold, or
	 * if credits are requested: the rest of the window after the PN, or
	 * a retry of a credit frame that could not be sent.
	 */
	if ((dlc->rx_credit > RFCOMM_DLC_CREDITS_THRESHOLD(dlc)) &&
	    !atomic_test_bit(&dlc->flags, RFCOMM_FLAG_CREDITS_REQ)) {
		return;
	}

	/* Restore credits */
	credit_available = rfcomm_dlc_get_available_credits(dlc);
	if (credit_available <= dlc->rx_credit) {
		/* Nothing to give, as after a PN that carried the whole window */
		atomic_clear_bit(&dlc->flags, RFCOMM_FLAG_CREDITS_REQ);
		return;
	}

	credits = credit_available - dlc->rx_credit;
	dlc->rx_credit += credits;
	err = rfcomm_send_credit(dlc, credits);
	if (err == 0) {
		atomic_clear_bit(&dlc->flags, RFCOMM_FLAG_CREDITS_REQ);
		k_work_cancel_delayable(&dlc->retry_timeout_work);
		return;
	}

	LOG_ERR("Failed to send credit (%d)", err);
	dlc->rx_credit -= credits;

	/* Retry. */
	if (err == -ENOBUFS) {
		/* The retry from the TX work must send these credits even
		 * when the count is above the threshold, as it is after the
		 * PN, or the retry timeout ends the DLC.
		 */
		atomic_set_bit(&dlc->flags, RFCOMM_FLAG_CREDITS_REQ);
		bt_work_schedule(&dlc->retry_timeout_work, RFCOMM_RETRY_TIMEOUT);
		bt_work_schedule(&dlc->tx_work, RFCOMM_RETRY_INTERVAL);
	} else {
		/* Disconnected*/
		rfcomm_dlc_close(dlc);
	}
}

static void rfcomm_dlc_connected(struct bt_rfcomm_dlc *dlc)
{
	dlc->state = BT_RFCOMM_STATE_CONNECTED;

	atomic_set_bit(&dlc->flags, RFCOMM_FLAG_MSC_INITIAL_REQ);
	rfcomm_dlc_fc_check_and_on(dlc);

	if (dlc->session->cfc == BT_RFCOMM_CFC_UNKNOWN) {
		/* This means PN negotiation is not done for this session and
		 * can happen only for 1.0b device.
		 */
		dlc->session->cfc = BT_RFCOMM_CFC_NOT_SUPPORTED;
	}

	if (dlc->session->cfc == BT_RFCOMM_CFC_NOT_SUPPORTED) {
		LOG_DBG("CFC not supported %p", dlc);
		rfcomm_session_send_fc_on_req(dlc->session);
		/* Use tx_credits as binary sem for MSC FC */
		k_sem_init(&dlc->tx_credits, 0, 1);
	}

	/* Cancel conn timer */
	k_work_cancel_delayable(&dlc->rtx_work);

	k_fifo_init(&dlc->tx_queue);

	if (dlc->state != BT_RFCOMM_STATE_CONNECTED) {
		/* Sending the MSC above failed and the DLC is being closed. As
		 * for any other failed connection, the application only gets
		 * disconnected().
		 */
		LOG_DBG("DLC %p closed while connecting", dlc);
		return;
	}

	if (dlc->session->cfc == BT_RFCOMM_CFC_SUPPORTED) {
		/* The PN carried at most 7 credits, let the TX work give the
		 * rest of the window.
		 */
		atomic_set_bit(&dlc->flags, RFCOMM_FLAG_CREDITS_REQ);
		rfcomm_dlc_tx_trigger(dlc);
	}

	if (dlc->ops != NULL && dlc->ops->connected != NULL) {
		dlc->ops->connected(dlc);
	}
}

static int rfcomm_dlc_send_ua_for_sabm(struct bt_rfcomm_dlc *dlc)
{
	int err;

	if (dlc->session == NULL) {
		return -EINVAL;
	}

	if (dlc->role != BT_RFCOMM_ROLE_ACCEPTOR) {
		return -EINVAL;
	}

	if (dlc->state != BT_RFCOMM_STATE_INIT && dlc->state != BT_RFCOMM_STATE_SECURITY_PENDING &&
	    dlc->state != BT_RFCOMM_STATE_CONFIG) {
		return -EINVAL;
	}

	err = rfcomm_send_ua(dlc->session, dlc->dlci);
	if (err == 0) {
		k_work_cancel_delayable(&dlc->retry_timeout_work);
		/* Cancel idle timer if any */
		k_work_cancel_delayable(&dlc->session->rtx_work);
		rfcomm_dlc_connected(dlc);
		return 0;
	}

	if (err == -ENOBUFS) {
		atomic_set_bit(&dlc->flags, RFCOMM_FLAG_UA_FOR_SABM);
		bt_work_schedule(&dlc->retry_timeout_work, RFCOMM_RETRY_TIMEOUT);
		bt_work_schedule(&dlc->tx_work, RFCOMM_RETRY_INTERVAL);
		return 0;
	}

	LOG_ERR("Failed to send UA for SABM on DLC %p (%d)", dlc, err);
	return err;
}

static void rfcomm_dlc_process_disc(struct bt_rfcomm_dlc *dlc)
{
	struct bt_rfcomm_session *session;
	int err;

	if (dlc->session == NULL) {
		return;
	}

	session = dlc->session;

	err = rfcomm_send_ua(session, dlc->dlci);
	if (err == 0) {
		k_work_cancel_delayable(&dlc->retry_timeout_work);
		goto done;
	}

	if (err == -ENOBUFS) {
		atomic_set_bit(&dlc->flags, RFCOMM_FLAG_UA_FOR_DISC);
		bt_work_schedule(&dlc->retry_timeout_work, RFCOMM_RETRY_TIMEOUT);
		bt_work_schedule(&dlc->tx_work, RFCOMM_RETRY_INTERVAL);
		return;
	}

	LOG_ERR("Failed to send UA for DISC on DLC %p (%d)", dlc, err);
done:
	rfcomm_dlc_disconnect(dlc);

	if (sys_slist_is_empty(&session->dlcs)) {
		/* Start a session idle timer */
		bt_work_reschedule(&session->rtx_work, RFCOMM_IDLE_TIMEOUT);
	}
}

static void rfcomm_dlc_reprocess_disc(struct bt_rfcomm_dlc *dlc)
{
	if (atomic_test_and_clear_bit(&dlc->flags, RFCOMM_FLAG_UA_FOR_DISC)) {
		rfcomm_dlc_process_disc(dlc);
	}
}

static void rfcomm_dlc_retry(struct bt_rfcomm_dlc *dlc)
{
	int err = 0;

	if (atomic_test_and_clear_bit(&dlc->flags, RFCOMM_FLAG_PN_RSP)) {
		err = rfcomm_dlc_send_pn_rsp(dlc);
		if (err != 0) {
			goto failed;
		}
	}

	if (atomic_test_and_clear_bit(&dlc->flags, RFCOMM_FLAG_PN_REQ)) {
		err = rfcomm_dlc_send_pn_req(dlc);
		if (err != 0) {
			goto failed;
		}
	}

	if (atomic_test_and_clear_bit(&dlc->flags, RFCOMM_FLAG_UA_FOR_SABM)) {
		err = rfcomm_dlc_send_ua_for_sabm(dlc);
		if (err != 0) {
			goto failed;
		}
	}

	if (atomic_test_and_clear_bit(&dlc->flags, RFCOMM_FLAG_DM)) {
		err = rfcomm_dlc_send_dm(dlc);
		if (err != 0) {
			goto failed;
		}
	}

failed:
	if (err != 0) {
		rfcomm_dlc_drop(dlc);
	}
}

static void rfcomm_dlc_tx_worker(struct k_work *work)
{
	struct bt_rfcomm_dlc *dlc = DLC_TX(work);
	struct net_buf *buf;

	LOG_DBG("Work for dlc %p state %u", dlc, dlc->state);

	rfcomm_dlc_reprocess_disc(dlc);

	if (dlc->state < BT_RFCOMM_STATE_CONNECTED) {
		rfcomm_dlc_retry(dlc);
		return;
	}

	if (dlc->state == BT_RFCOMM_STATE_CONNECTED ||
	    dlc->state == BT_RFCOMM_STATE_USER_DISCONNECT) {
		int err;

		if (k_fifo_is_empty(&dlc->tx_queue) == true) {
			goto user_disconnect;
		}

		if (rfcomm_check_fc(dlc) == false) {
			LOG_DBG("FC or credit not available");
			goto user_disconnect;
		}

		buf = k_fifo_get(&dlc->tx_queue, K_NO_WAIT);
		LOG_DBG("Tx buf %p", buf);
		err = bt_l2cap_br_chan_send_cb(&dlc->session->br_chan.chan, buf, rfcomm_sent, dlc);
		if (err < 0) {
			/* This fails only if channel is disconnected */
			dlc->state = BT_RFCOMM_STATE_DISCONNECTED;
			bt_rfcomm_tx_destroy(dlc, buf);
			net_buf_unref(buf);
			LOG_ERR("Failed to send buffer, disconnected");
			goto disconnect;
		}

		if (k_fifo_is_empty(&dlc->tx_queue) == false) {
			rfcomm_dlc_tx_trigger(dlc);
			return;
		}

user_disconnect:
		if (dlc->state == BT_RFCOMM_STATE_USER_DISCONNECT) {
			LOG_DBG("Process user disconnect");
			goto disconnect;
		}

		/* Update RX credits*/
		rfcomm_dlc_update_credits(dlc);

		return;
	}

disconnect:
	LOG_DBG("dlc %p disconnected - cleaning up", dlc);

	/* Give back any allocated buffers */
	while ((buf = k_fifo_get(&dlc->tx_queue, K_NO_WAIT))) {
		bt_rfcomm_tx_destroy(dlc, buf);
		net_buf_unref(buf);
	}

	if (dlc->state == BT_RFCOMM_STATE_USER_DISCONNECT) {
		dlc->state = BT_RFCOMM_STATE_DISCONNECTING;
	}

	if (dlc->state == BT_RFCOMM_STATE_DISCONNECTING) {
		rfcomm_dlc_disconn(dlc);
	} else {
		rfcomm_dlc_destroy(dlc);
	}

	LOG_DBG("dlc %p exiting", dlc);
}

static void rfcomm_session_send_ua_for_sabm(struct bt_rfcomm_session *session)
{
	int err;

	err = rfcomm_send_ua(session, 0);
	if (err == 0) {
		session->state = BT_RFCOMM_STATE_CONNECTED;
		k_work_cancel_delayable(&session->retry_timeout_work);
		return;
	}

	LOG_ERR("Failed to send UA for SABM to DLCI0 (%d)", err);

	if (err == -ENOBUFS) {
		atomic_set_bit(&session->flags, RFCOMM_SESSION_FLAG_UA_FOR_SABM);
		bt_work_schedule(&session->retry_timeout_work, RFCOMM_RETRY_TIMEOUT);
		bt_work_schedule(&session->retry_work, RFCOMM_RETRY_INTERVAL);
		return;
	}

	rfcomm_session_disconn_req(session);
}

static void rfcomm_handle_sabm(struct bt_rfcomm_session *session, uint8_t dlci)
{
	int err;

	if (dlci == 0) {
		rfcomm_session_send_ua_for_sabm(session);
	} else {
		struct bt_rfcomm_dlc *dlc;
		enum security_result result;

		dlc = rfcomm_dlcs_lookup_dlci(session, dlci);
		if (dlc == NULL) {
			dlc = rfcomm_dlc_accept(session, dlci);
		}

		if (dlc == NULL) {
			err = rfcomm_send_dm(session, dlci);
			if (err != 0) {
				LOG_ERR("Failed to send dm to %u (%d)", dlci, err);
			}
			return;
		}

		if (dlc->state == BT_RFCOMM_STATE_CONNECTED) {
			err = rfcomm_send_ua(dlc->session, dlc->dlci);
			if (err != 0) {
				LOG_ERR("Failed to send UA for SABM on DLC %p (%d)", dlc, err);
			}
			/* Just ignore the error if the DLC has been established. */
			return;
		}

		result = rfcomm_dlc_security(dlc);
		switch (result) {
		case RFCOMM_SECURITY_PENDING:
			dlc->state = BT_RFCOMM_STATE_SECURITY_PENDING;
			return;
		case RFCOMM_SECURITY_PASSED:
			break;
		case RFCOMM_SECURITY_REJECT:
		default:
			dlc->state = BT_RFCOMM_STATE_SECURITY_FAILED;
			err = rfcomm_dlc_send_dm(dlc);
			if (err != 0) {
				rfcomm_dlc_drop(dlc);
				LOG_ERR("Failed to send dm on DLC %p (%d)", dlc, err);
			}
			return;
		}

		err = rfcomm_dlc_send_ua_for_sabm(dlc);
		if (err != 0) {
			rfcomm_dlc_close(dlc);
		}
	}
}

static void rfcomm_session_control_channel_connected(struct bt_rfcomm_session *session)
{
	struct bt_rfcomm_dlc *dlc, *next;
	int err;

	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&session->dlcs, dlc, next, _node) {
		if (dlc->role == BT_RFCOMM_ROLE_INITIATOR && dlc->state == BT_RFCOMM_STATE_INIT) {
			err = rfcomm_dlc_start(dlc);
			if (err != 0) {
				LOG_ERR("Failed to start DLC %p (%d)", dlc, err);
				rfcomm_dlc_drop(dlc);
			}
		}
	}
}

static void rfcomm_handle_ua(struct bt_rfcomm_session *session, uint8_t dlci)
{
	struct bt_rfcomm_dlc *dlc;

	if (!dlci) {
		switch (session->state) {
		case BT_RFCOMM_STATE_CONNECTING:
			session->state = BT_RFCOMM_STATE_CONNECTED;
			rfcomm_session_control_channel_connected(session);
			/* Disconnect session if there is no dlcs left */
			rfcomm_session_disconnect(session);
			break;
		case BT_RFCOMM_STATE_DISCONNECTING:
			/* Cancel disc timer */
			k_work_cancel_delayable(&session->rtx_work);
			rfcomm_session_disconn_req(session);
			break;
		default:
			break;
		}
	} else {
		dlc = rfcomm_dlcs_lookup_dlci(session, dlci);
		if (dlc == NULL) {
			return;
		}

		switch (dlc->state) {
		case BT_RFCOMM_STATE_CONNECTING:
			rfcomm_dlc_connected(dlc);
			break;
		case BT_RFCOMM_STATE_DISCONNECTING:
			rfcomm_dlc_drop(dlc);
			rfcomm_session_disconnect(session);
			break;
		default:
			break;
		}
	}
}

static void rfcomm_handle_dm(struct bt_rfcomm_session *session, uint8_t dlci)
{
	struct bt_rfcomm_dlc *dlc;

	LOG_DBG("dlci %d", dlci);

	dlc = rfcomm_dlcs_remove_dlci(session, dlci);
	if (dlc == NULL) {
		return;
	}

	rfcomm_dlc_disconnect(dlc);
	rfcomm_session_disconnect(session);
}

static void rfcomm_handle_msc(struct bt_rfcomm_session *session,
			      struct net_buf *buf, uint8_t cr)
{
	struct bt_rfcomm_msc *msc;
	struct bt_rfcomm_dlc *dlc;
	uint8_t dlci;
	int err;

	if (buf->len < sizeof(*msc)) {
		LOG_WRN("Malformed MSC command %u < %zu", buf->len, sizeof(*msc));
		return;
	}

	msc = net_buf_pull_mem(buf, sizeof(*msc));
	dlci = BT_RFCOMM_GET_DLCI(msc->dlci);

	LOG_DBG("dlci %d", dlci);

	dlc = rfcomm_dlcs_lookup_dlci(session, dlci);
	if (dlc == NULL) {
		return;
	}

	if (cr == BT_RFCOMM_MSG_RESP_CR) {
		return;
	}

	if (dlc->session->cfc == BT_RFCOMM_CFC_NOT_SUPPORTED) {
		/* Only FC bit affects the flow on RFCOMM level */
		if (BT_RFCOMM_V24_SIGNALS_GET_FC(msc->v24_signal)) {
			/* If FC bit is 1 the device is unable to accept frames.
			 * Take the semaphore with timeout K_NO_WAIT so that
			 * dlc thread will be blocked when it tries sem_take
			 * before sending the data. K_NO_WAIT timeout will make
			 * sure that RX thread will not be blocked while taking
			 * the semaphore.
			 */
			k_sem_take(&dlc->tx_credits, K_NO_WAIT);
		} else {
			/* Give the sem so that it will unblock the waiting dlc
			 * thread in sem_take().
			 */
			k_sem_give(&dlc->tx_credits);
			rfcomm_dlc_tx_trigger(dlc);
		}
	}

	err = rfcomm_send_msc(dlc, BT_RFCOMM_MSG_RESP_CR, msc->v24_signal);
	if (err != 0) {
		LOG_ERR("Failed to send msc on DLC %p (%d)", dlc, err);
	}
}

static void rfcomm_handle_rls(struct bt_rfcomm_session *session,
			      struct net_buf *buf, uint8_t cr)
{
	struct bt_rfcomm_rls *rls;
	uint8_t dlci;
	struct bt_rfcomm_dlc *dlc;
	int err;

	if (buf->len < sizeof(*rls)) {
		LOG_WRN("Malformed RLS command %u < %zu", buf->len, sizeof(*rls));
		return;
	}

	rls = net_buf_pull_mem(buf, sizeof(*rls));
	dlci = BT_RFCOMM_GET_DLCI(rls->dlci);

	LOG_DBG("dlci %d", dlci);

	if (!cr) {
		/* Ignore if its a response */
		return;
	}

	dlc = rfcomm_dlcs_lookup_dlci(session, dlci);
	if (dlc == NULL) {
		return;
	}

	/* As per the ETSI same line status has to returned in the response */
	err = rfcomm_send_rls(dlc, BT_RFCOMM_MSG_RESP_CR, rls->line_status);
	if (err != 0) {
		LOG_ERR("Failed to send rls on DLC %p (%d)", dlc, err);
	}
}

static void rfcomm_handle_rpn(struct bt_rfcomm_session *session,
			      struct net_buf *buf, uint8_t cr)
{
	struct bt_rfcomm_rpn rsp;
	uint8_t dlci;
	uint8_t data_bits, stop_bits, parity_bits;
	int err;

	if (!cr) {
		/* Ignore if its a response */
		return;
	}

	if (buf->len == sizeof(struct bt_rfcomm_rpn)) {
		struct bt_rfcomm_rpn *rpn;

		rpn = net_buf_pull_mem(buf, sizeof(*rpn));
		dlci = BT_RFCOMM_GET_DLCI(rpn->dlci);

		LOG_DBG("Set RPN setting: dlci %d", dlci);

		rsp = *rpn;
		/* Accept all the values proposed by the sender */
		rsp.param_mask = sys_cpu_to_le16(BT_RFCOMM_RPN_PARAM_MASK_ALL);
		err = rfcomm_send_rpn(session, BT_RFCOMM_MSG_RESP_CR, &rsp);
		if (err != 0) {
			LOG_ERR("Failed to send rpn setting rsp (%d)", err);
		}
		return;
	}

	if (buf->len != sizeof(dlci)) {
		LOG_WRN("Invalid RPN command");
		return;
	}

	dlci = BT_RFCOMM_GET_DLCI(net_buf_pull_u8(buf));

	LOG_DBG("Get RPN setting: dlci %d", dlci);

	/* If only one value byte then current port settings has to be returned
	 * We will send default values
	 */
	rsp.dlci = BT_RFCOMM_SET_ADDR(dlci, 1);
	rsp.baud_rate = BT_RFCOMM_RPN_BAUD_RATE_9600;
	rsp.flow_control = BT_RFCOMM_RPN_FLOW_NONE;
	rsp.xoff_char = BT_RFCOMM_RPN_XOFF_CHAR;
	rsp.xon_char = BT_RFCOMM_RPN_XON_CHAR;
	data_bits = BT_RFCOMM_RPN_DATA_BITS_8;
	stop_bits = BT_RFCOMM_RPN_STOP_BITS_1;
	parity_bits = BT_RFCOMM_RPN_PARITY_NONE;
	rsp.line_settings = BT_RFCOMM_SET_LINE_SETTINGS(data_bits, stop_bits, parity_bits);
	rsp.param_mask = sys_cpu_to_le16(BT_RFCOMM_RPN_PARAM_MASK_ALL);

	err = rfcomm_send_rpn(session, BT_RFCOMM_MSG_RESP_CR, &rsp);
	if (err != 0) {
		LOG_ERR("Failed to send rpn getting rsp (%d)", err);
	}
}

static void rfcomm_handle_test(struct bt_rfcomm_session *session, struct net_buf *buf, uint8_t cr)
{
	int err;

	if (!cr) {
		return;
	}

	if (buf->len > UINT8_MAX) {
		LOG_WRN("TEST command too long %u > %u", buf->len, UINT8_MAX);
		return;
	}

	err = rfcomm_send_test(session, BT_RFCOMM_MSG_RESP_CR, buf->data, buf->len);
	if (err != 0) {
		LOG_ERR("Failed to send test rsp on session %p (%d)", session, err);
	}
}

static void rfcomm_dlc_connect(struct bt_rfcomm_session *session, struct bt_rfcomm_dlc *dlc)
{
	int err;
	uint8_t state;

	state = dlc->state;
	dlc->state = BT_RFCOMM_STATE_CONNECTING;
	err = rfcomm_send_sabm(session, dlc->dlci);
	if (err == 0) {
		return;
	}

	LOG_ERR("Failed to send sabm on DLC %p (%d)", dlc, err);

	dlc->state = state;
	err = rfcomm_dlc_close(dlc);
	if (err != 0) {
		LOG_ERR("Failed to close DLC %p state %u (%d)", dlc, state, err);
	}
}

static void rfcomm_handle_pn(struct bt_rfcomm_session *session,
			     struct net_buf *buf, uint8_t cr)
{
	struct bt_rfcomm_pn *pn;
	struct bt_rfcomm_dlc *dlc;
	int err;

	if (buf->len < sizeof(*pn)) {
		LOG_WRN("Malformed PN command %u < %zu", buf->len, sizeof(*pn));
		return;
	}

	pn = net_buf_pull_mem(buf, sizeof(*pn));
	dlc = rfcomm_dlcs_lookup_dlci(session, pn->dlci);
	if (dlc == NULL) {
		/*  Ignore if it is a response */
		if (!cr) {
			return;
		}

		if (!BT_RFCOMM_CHECK_MTU(pn->mtu)) {
			LOG_ERR("Invalid mtu %d", pn->mtu);
			err = rfcomm_send_dm(session, pn->dlci);
			if (err != 0) {
				LOG_ERR("Failed to send dm to %u (%d)", pn->dlci, err);
			}
			return;
		}

		dlc = rfcomm_dlc_accept(session, pn->dlci);
		if (dlc == NULL) {
			err = rfcomm_send_dm(session, pn->dlci);
			if (err != 0) {
				LOG_ERR("Failed to send dm to %u (%d)", pn->dlci, err);
			}
			return;
		}

		LOG_DBG("Incoming connection accepted dlc %p", dlc);

		dlc->mtu = MIN(dlc->mtu, sys_le16_to_cpu(pn->mtu));

		if (pn->flow_ctrl == BT_RFCOMM_PN_CFC_CMD) {
			if (session->cfc == BT_RFCOMM_CFC_UNKNOWN) {
				session->cfc = BT_RFCOMM_CFC_SUPPORTED;
			}
			k_sem_init(&dlc->tx_credits, 0, K_SEM_MAX_LIMIT);
			rfcomm_dlc_tx_give_credits(dlc, pn->credits);
		} else {
			session->cfc = BT_RFCOMM_CFC_NOT_SUPPORTED;
		}

		dlc->state = BT_RFCOMM_STATE_CONFIG;
		err = rfcomm_dlc_send_pn_rsp(dlc);
		if (err != 0) {
			LOG_ERR("Failed to send pn rsp on DLC %p (%d)", dlc, err);
			rfcomm_dlc_drop(dlc);
		}
		/* Cancel idle timer if any */
		k_work_cancel_delayable(&session->rtx_work);
	} else {
		/* If its a command */
		if (cr) {
			if (!BT_RFCOMM_CHECK_MTU(pn->mtu)) {
				LOG_ERR("Invalid mtu %d", pn->mtu);
				rfcomm_dlc_close(dlc);
				return;
			}
			dlc->mtu = MIN(dlc->mtu, sys_le16_to_cpu(pn->mtu));
			err = rfcomm_send_pn(dlc, BT_RFCOMM_MSG_RESP_CR);
			if (err != 0) {
				LOG_ERR("Failed to send pn rsp on DLC %p (%d)", dlc, err);
			}
		} else {
			if (dlc->state != BT_RFCOMM_STATE_CONFIG) {
				return;
			}

			dlc->mtu = MIN(dlc->mtu, sys_le16_to_cpu(pn->mtu));
			if (pn->flow_ctrl == BT_RFCOMM_PN_CFC_RESP) {
				if (session->cfc == BT_RFCOMM_CFC_UNKNOWN) {
					session->cfc = BT_RFCOMM_CFC_SUPPORTED;
				}
				k_sem_init(&dlc->tx_credits, 0, K_SEM_MAX_LIMIT);
				rfcomm_dlc_tx_give_credits(dlc, pn->credits);
			} else {
				session->cfc = BT_RFCOMM_CFC_NOT_SUPPORTED;
			}

			rfcomm_dlc_connect(session, dlc);
		}
	}
}

static void rfcomm_session_send_ua_for_disc(struct bt_rfcomm_session *session)
{
	int err;

	err = rfcomm_send_ua(session, 0);
	if (err == 0) {
		goto disconnected;
	}

	LOG_ERR("Failed to send ua to DLCI0 (%d)", err);

	if (err == -ENOBUFS) {
		atomic_set_bit(&session->flags, RFCOMM_SESSION_FLAG_UA_FOR_DISC);
		bt_work_schedule(&session->retry_timeout_work, RFCOMM_RETRY_TIMEOUT);
		bt_work_schedule(&session->retry_work, RFCOMM_RETRY_INTERVAL);
		return;
	}

disconnected:
	k_work_cancel_delayable(&session->retry_timeout_work);
	rfcomm_session_disconnected(session);
}

static void rfcomm_handle_disc(struct bt_rfcomm_session *session, uint8_t dlci)
{
	struct bt_rfcomm_dlc *dlc;
	int err;

	LOG_DBG("Dlci %d", dlci);

	if (dlci) {
		dlc = rfcomm_dlcs_remove_dlci(session, dlci);
		if (dlc == NULL) {
			err = rfcomm_send_dm(session, dlci);
			if (err != 0) {
				LOG_ERR("Failed to send dm to %u (%d)", dlci, err);
			}
			return;
		}

		rfcomm_dlc_process_disc(dlc);
	} else {
		/* Cancel idle timer */
		k_work_cancel_delayable(&session->rtx_work);
		rfcomm_session_send_ua_for_disc(session);
	}
}

static void rfcomm_handle_msg(struct bt_rfcomm_session *session, struct net_buf *buf)
{
	struct bt_rfcomm_msg_hdr *hdr;
	uint8_t msg_type, len, cr;
	int err;

	if (buf->len < sizeof(*hdr)) {
		LOG_ERR("Too small RFCOMM message");
		return;
	}

	hdr = net_buf_pull_mem(buf, sizeof(*hdr));
	msg_type = BT_RFCOMM_GET_MSG_TYPE(hdr->type);
	cr = BT_RFCOMM_GET_MSG_CR(hdr->type);
	len = BT_RFCOMM_GET_LEN(hdr->len);

	LOG_DBG("msg type %x cr %x", msg_type, cr);

	if (buf->len < len) {
		LOG_WRN("Invalid message length %u < %u", buf->len, len);
		return;
	}

	switch (msg_type) {
	case BT_RFCOMM_PN:
		rfcomm_handle_pn(session, buf, cr);
		break;
	case BT_RFCOMM_MSC:
		rfcomm_handle_msc(session, buf, cr);
		break;
	case BT_RFCOMM_RLS:
		rfcomm_handle_rls(session, buf, cr);
		break;
	case BT_RFCOMM_RPN:
		rfcomm_handle_rpn(session, buf, cr);
		break;
	case BT_RFCOMM_TEST:
		rfcomm_handle_test(session, buf, cr);
		break;
	case BT_RFCOMM_FCON:
		if (session->cfc == BT_RFCOMM_CFC_SUPPORTED) {
			LOG_ERR("FCON received when CFC is supported ");
			return;
		}

		if (!cr) {
			break;
		}

		atomic_clear_bit(&session->flags, RFCOMM_SESSION_FLAG_FC_OFF_RSP);
		rfcomm_session_send_fc_on_rsp(session);
		rfcomm_dlcs_tx_trigger(session);
		break;
	case BT_RFCOMM_FCOFF:
		if (session->cfc == BT_RFCOMM_CFC_SUPPORTED) {
			LOG_ERR("FCOFF received when CFC is supported ");
			return;
		}

		if (!cr) {
			break;
		}

		atomic_clear_bit(&session->flags, RFCOMM_SESSION_FLAG_FC_ON_RSP);
		/* Take the semaphore with timeout K_NO_WAIT so that all the
		 * dlc threads in this session will be blocked when it tries
		 * sem_take before sending the data. K_NO_WAIT timeout will
		 * make sure that RX thread will not be blocked while taking
		 * the semaphore.
		 */
		k_sem_take(&session->fc, K_NO_WAIT);
		rfcomm_session_send_fc_off_rsp(session);
		break;
	default:
		LOG_WRN("Unknown/Unsupported RFCOMM Msg type 0x%02x", msg_type);
		err = rfcomm_send_nsc(session, hdr->type);
		if (err != 0) {
			LOG_ERR("Failed to send nsc rsp on session %p (%d)", session, err);
		}
		break;
	}
}

static int rfcomm_handle_recv_inprogress(struct bt_rfcomm_dlc *dlc)
{
	k_spinlock_key_t key;
	int err = 0;
	uint8_t v24_signals = BT_RFCOMM_DEFAULT_V24_SIG;

	if (dlc->session->cfc == BT_RFCOMM_CFC_SUPPORTED) {
		return 0;
	}

	/* An early-completed buffer can return -EINPROGRESS without being held. */
	key = k_spin_lock(&rfcomm_rx_lock);
	if (dlc->rx_credit_inprogress == 0U) {
		k_spin_unlock(&rfcomm_rx_lock, key);
		return 0;
	}
	k_spin_unlock(&rfcomm_rx_lock, key);

	if (atomic_test_and_clear_bit(&dlc->flags, RFCOMM_FLAG_MSC_FC_CLEARED)) {
		v24_signals = BT_RFCOMM_V24_SIGNALS_SET_FC(v24_signals);
		err = rfcomm_send_msc(dlc, BT_RFCOMM_MSG_CMD_CR, v24_signals);
		if (err != 0) {
			atomic_set_bit(&dlc->flags, RFCOMM_FLAG_MSC_FC_CLEARED);
			LOG_ERR("Failed to send MSC with FC set (%d)", err);
		}
	}
	return err;
}

static void rfcomm_handle_data(struct bt_rfcomm_session *session, struct net_buf *buf, uint8_t dlci,
			       uint8_t pf)
{
	struct bt_rfcomm_dlc *dlc;
	int err = 0;

	LOG_DBG("dlci %d, pf %d", dlci, pf);

	dlc = rfcomm_dlcs_lookup_dlci(session, dlci);
	if (dlc == NULL) {
		LOG_ERR("Data recvd in non existing DLC");
		err = rfcomm_send_dm(session, dlci);
		if (err != 0) {
			LOG_ERR("Failed to send dm to %u (%d)", dlci, err);
		}
		return;
	}

	LOG_DBG("dlc %p rx credit %u", dlc, dlc->rx_credit);

	if (dlc->state != BT_RFCOMM_STATE_CONNECTED) {
		return;
	}

	if (pf == BT_RFCOMM_PF_UIH_CREDIT) {
		if (buf->len == 0) {
			LOG_WRN("Data recvd is invalid");
			return;
		}
		rfcomm_dlc_tx_give_credits(dlc, net_buf_pull_u8(buf));
	}

	if (buf->len == 0) {
		LOG_DBG("Credit frame only, no payload");
		return;
	}

	if (dlc->session->cfc == BT_RFCOMM_CFC_SUPPORTED && dlc->rx_credit == 0) {
		LOG_ERR("Data recvd when rx credit is 0");
		rfcomm_dlc_close(dlc);
		return;
	}

	if (dlc->ops != NULL && dlc->ops->recv != NULL) {
		k_spinlock_key_t key;
		bool completed;

		buf = net_buf_ref(buf);
		key = k_spin_lock(&rfcomm_rx_lock);
		dlc->rx_callback_buf = buf;
		atomic_clear_bit(&dlc->flags, RFCOMM_FLAG_RX_CALLBACK_COMPLETED);
		k_spin_unlock(&rfcomm_rx_lock, key);

		err = dlc->ops->recv(dlc, buf);

		key = k_spin_lock(&rfcomm_rx_lock);
		completed = atomic_test_and_clear_bit(&dlc->flags,
						      RFCOMM_FLAG_RX_CALLBACK_COMPLETED);
		if (err == -EINPROGRESS && !completed) {
			dlc->rx_credit_inprogress++;
		}
		dlc->rx_callback_buf = NULL;
		k_spin_unlock(&rfcomm_rx_lock, key);

		if (err != -EINPROGRESS || completed) {
			net_buf_unref(buf);
		}
		if (completed && err != -EINPROGRESS) {
			LOG_ERR("DLC recv completed without returning -EINPROGRESS (%d)", err);
			if (err == 0) {
				err = -EINVAL;
			}
		}
	}

	if (err != 0 && err != -EINPROGRESS) {
		LOG_ERR("DLC data recvd error (%d)", err);
		rfcomm_dlc_close(dlc);
		return;
	}

	if (err == -EINPROGRESS) {
		err = rfcomm_handle_recv_inprogress(dlc);
		if (err != 0) {
			/* The buffer should not be released here, because the rfcomm does not
			 * own the buffer reference any more.
			 */
			rfcomm_dlc_close(dlc);
			return;
		}
	}

	if (dlc->session->cfc == BT_RFCOMM_CFC_SUPPORTED) {
		dlc->rx_credit--;
	}
	rfcomm_dlc_update_credits(dlc);
}

int bt_rfcomm_dlc_send(struct bt_rfcomm_dlc *dlc, struct net_buf *buf)
{
	uint8_t fcs, cr;
	uint16_t len;

	if (!buf) {
		return -EINVAL;
	}

	LOG_DBG("dlc %p tx credit %d", dlc, k_sem_count_get(&dlc->tx_credits));

	if (dlc->state != BT_RFCOMM_STATE_CONNECTED) {
		return -ENOTCONN;
	}

	if (buf->len > dlc->mtu) {
		return -EMSGSIZE;
	}

	/* length */
	if (buf->len > BT_RFCOMM_MAX_LEN_8) {
		/* Length is 2 byte */
		net_buf_push_le16(buf, BT_RFCOMM_SET_LEN_16(buf->len));
	} else {
		net_buf_push_u8(buf, BT_RFCOMM_SET_LEN_8(buf->len));
	}

	/* control */
	net_buf_push_u8(buf, BT_RFCOMM_SET_CTRL(BT_RFCOMM_UIH,
					BT_RFCOMM_PF_UIH_NO_CREDIT));
	/* address */
	cr = BT_RFCOMM_UIH_CR(dlc->session->role);
	net_buf_push_u8(buf, BT_RFCOMM_SET_ADDR(dlc->dlci, cr));

	fcs = rfcomm_calc_fcs(BT_RFCOMM_FCS_LEN_UIH, buf->data);
	net_buf_add_u8(buf, fcs);

	/* The TX work may send and free the buffer before this function returns */
	len = buf->len;

	k_fifo_put(&dlc->tx_queue, net_buf_take(&buf));
	rfcomm_dlc_tx_trigger(dlc);

	return len;
}

static int rfcomm_recv(struct bt_l2cap_chan *chan, struct net_buf *buf)
{
	struct bt_rfcomm_session *session = RFCOMM_SESSION(chan);
	struct bt_rfcomm_hdr *hdr = (void *)buf->data;
	struct bt_rfcomm_hdr_ext *hdr_ext = (void *)buf->data;
	uint8_t dlci, frame_type, fcs, fcs_len;
	uint16_t msg_len;
	uint16_t hdr_len;

	/* Need to consider FCS also*/
	if (buf->len < (sizeof(*hdr) + sizeof(fcs))) {
		LOG_ERR("Too small RFCOMM Frame");
		return 0;
	}

	dlci = BT_RFCOMM_GET_DLCI(hdr->address);
	frame_type = BT_RFCOMM_GET_FRAME_TYPE(hdr->control);

	LOG_DBG("session %p dlci %x type %x", session, dlci, frame_type);

	if (BT_RFCOMM_LEN_EXTENDED(hdr->length)) {
		msg_len = BT_RFCOMM_GET_LEN_EXTENDED(hdr_ext->hdr.length, hdr_ext->second_length);
		hdr_len = sizeof(*hdr_ext);
	} else {
		msg_len = BT_RFCOMM_GET_LEN(hdr->length);
		hdr_len = sizeof(*hdr);
	}

	if (buf->len < (hdr_len + msg_len + sizeof(fcs))) {
		LOG_ERR("Too small RFCOMM information (%u < %zu)", buf->len,
			hdr_len + msg_len + sizeof(fcs));
		return 0;
	}

	fcs_len = (frame_type == BT_RFCOMM_UIH) ? BT_RFCOMM_FCS_LEN_UIH : hdr_len;
	fcs = *(net_buf_tail(buf) - sizeof(fcs));
	if (!rfcomm_check_fcs(fcs_len, buf->data, fcs)) {
		LOG_ERR("FCS check failed");
		return 0;
	}

	net_buf_pull(buf, hdr_len);
	net_buf_remove_mem(buf, sizeof(fcs));

	switch (frame_type) {
	case BT_RFCOMM_SABM:
		rfcomm_handle_sabm(session, dlci);
		break;
	case BT_RFCOMM_UIH:
		if (!dlci) {
			rfcomm_handle_msg(session, buf);
		} else {
			rfcomm_handle_data(session, buf, dlci, BT_RFCOMM_GET_PF(hdr->control));
		}
		break;
	case BT_RFCOMM_DISC:
		rfcomm_handle_disc(session, dlci);
		break;
	case BT_RFCOMM_UA:
		rfcomm_handle_ua(session, dlci);
		break;
	case BT_RFCOMM_DM:
		rfcomm_handle_dm(session, dlci);
		break;
	default:
		LOG_WRN("Unknown/Unsupported RFCOMM Frame type 0x%02x", frame_type);
		break;
	}

	return 0;
}

static void rfcomm_encrypt_change(struct bt_l2cap_chan *chan,
				  uint8_t hci_status)
{
	struct bt_rfcomm_session *session = RFCOMM_SESSION(chan);
	struct bt_conn *conn = chan->conn;
	struct bt_rfcomm_dlc *dlc, *tmp;
	int err;

	LOG_DBG("session %p status 0x%02x encr 0x%02x", session, hci_status, conn->encrypt);

	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&session->dlcs, dlc, tmp, _node) {
		if (dlc->state != BT_RFCOMM_STATE_SECURITY_PENDING) {
			continue;
		}

		if (hci_status || !conn->encrypt || conn->sec_level < dlc->required_sec_level) {
			rfcomm_dlc_close(dlc);
			continue;
		}

		if (dlc->role == BT_RFCOMM_ROLE_ACCEPTOR) {
			err = rfcomm_dlc_send_ua_for_sabm(dlc);
		} else {
			err = rfcomm_dlc_send_pn_req(dlc);
		}

		if (err != 0) {
			rfcomm_dlc_close(dlc);
		}
	}
}

static void rfcomm_session_rtx_timeout(struct k_work *work)
{
	struct bt_rfcomm_session *session = SESSION_RTX(work);

	if (session->br_chan.chan.conn == NULL) {
		/* The underlying connection is already gone; there is nothing
		 * left for the timeout to act on.
		 */
		return;
	}

	LOG_WRN("session %p state %d timeout", session, session->state);

	switch (session->state) {
	case BT_RFCOMM_STATE_CONNECTED:
		rfcomm_session_disconnect(session);
		break;
	case BT_RFCOMM_STATE_DISCONNECTING:
		session->state = BT_RFCOMM_STATE_DISCONNECTED;
		if (bt_l2cap_chan_disconnect(&session->br_chan.chan) < 0) {
			LOG_ERR("Failed to disconnect RFCOMM session %p", session);
			session->state = BT_RFCOMM_STATE_IDLE;
		}
		break;
	}
}

static void rfcomm_session_retry_handler(struct k_work *work)
{
	struct bt_rfcomm_session *session = SESSION_RETRY(work);

	if (session->br_chan.chan.conn == NULL) {
		/* The underlying connection is already gone; there is nothing
		 * left for the timeout to act on.
		 */
		return;
	}

	if (atomic_test_and_clear_bit(&session->flags, RFCOMM_SESSION_FLAG_FC_ON_REQ)) {
		rfcomm_session_send_fc_on_req(session);
	}

	if (atomic_test_and_clear_bit(&session->flags, RFCOMM_SESSION_FLAG_FC_ON_RSP)) {
		rfcomm_session_send_fc_on_rsp(session);
	}

	if (atomic_test_and_clear_bit(&session->flags, RFCOMM_SESSION_FLAG_FC_OFF_RSP)) {
		rfcomm_session_send_fc_off_rsp(session);
	}

	if (atomic_test_and_clear_bit(&session->flags, RFCOMM_SESSION_FLAG_UA_FOR_SABM)) {
		rfcomm_session_send_ua_for_sabm(session);
	}

	if (atomic_test_and_clear_bit(&session->flags, RFCOMM_SESSION_FLAG_UA_FOR_DISC)) {
		rfcomm_session_send_ua_for_disc(session);
	}

	if (atomic_test_and_clear_bit(&session->flags, RFCOMM_SESSION_FLAG_DISCONN_REQ)) {
		rfcomm_session_disconn_req(session);
	}
}

static void rfcomm_session_retry_timeout(struct k_work *work)
{
	struct bt_rfcomm_session *session = SESSION_RETRY_TIMEOUT(work);

	if (session->br_chan.chan.conn == NULL) {
		/* The underlying connection is already gone; there is nothing
		 * left for the timeout to act on.
		 */
		return;
	}

	bt_work_reschedule(&session->rtx_work, K_NO_WAIT);
}

static struct bt_rfcomm_session *rfcomm_session_new(bt_rfcomm_role_t role)
{
	static const struct bt_l2cap_chan_ops ops = {
		.connected = rfcomm_connected,
		.disconnected = rfcomm_disconnected,
		.recv = rfcomm_recv,
		.encrypt_change = rfcomm_encrypt_change,
	};

	ARRAY_FOR_EACH(bt_rfcomm_pool, i) {
		struct bt_rfcomm_session *session = &bt_rfcomm_pool[i];

		if (session->br_chan.chan.conn != NULL) {
			continue;
		}

		LOG_DBG("session %p initialized", session);

		session->br_chan.chan.ops = &ops;
		session->br_chan.rx.mtu	= CONFIG_BT_RFCOMM_L2CAP_MTU;
		session->state = BT_RFCOMM_STATE_INIT;
		session->role = role;
		session->cfc = BT_RFCOMM_CFC_UNKNOWN;
		sys_slist_init(&session->dlcs);
		k_work_init_delayable(&session->rtx_work, rfcomm_session_rtx_timeout);
		k_work_init_delayable(&session->retry_work, rfcomm_session_retry_handler);
		k_work_init_delayable(&session->retry_timeout_work, rfcomm_session_retry_timeout);
		k_sem_init(&session->fc, 0, 1);
		atomic_clear(&session->flags);
		return session;
	}

	return NULL;
}

int bt_rfcomm_dlc_connect(struct bt_conn *conn, struct bt_rfcomm_dlc *dlc,
			  uint8_t channel)
{
	struct bt_rfcomm_session *session;
	struct bt_l2cap_chan *chan;
	uint8_t dlci;
	int ret;

	LOG_DBG("conn %p dlc %p channel %d", conn, dlc, channel);

	if (!dlc) {
		return -EINVAL;
	}

	if (!conn || conn->state != BT_CONN_CONNECTED) {
		return -ENOTCONN;
	}

	if (channel < RFCOMM_CHANNEL_START || channel > RFCOMM_CHANNEL_END) {
		return -EINVAL;
	}

	if (!BT_RFCOMM_CHECK_MTU(dlc->mtu)) {
		return -EINVAL;
	}

	session = rfcomm_sessions_lookup_bt_conn(conn);
	if (!session) {
		session = rfcomm_session_new(BT_RFCOMM_ROLE_INITIATOR);
		if (!session) {
			return -ENOMEM;
		}
	}

	dlci = BT_RFCOMM_DLCI(session->role, channel);

	if (rfcomm_dlcs_lookup_dlci(session, dlci) != NULL) {
		return -EBUSY;
	}

	rfcomm_dlc_init(dlc, session, dlci, BT_RFCOMM_ROLE_INITIATOR);

	switch (session->state) {
	case BT_RFCOMM_STATE_INIT:
		if (session->role == BT_RFCOMM_ROLE_ACCEPTOR) {
			/* There is an ongoing incoming conn */
			break;
		}
		chan = &session->br_chan.chan;
		BR_CHAN(chan)->required_sec_level = dlc->required_sec_level;
		ret = bt_l2cap_chan_connect(conn, chan, BT_L2CAP_PSM_RFCOMM);
		if (ret < 0) {
			session->state = BT_RFCOMM_STATE_IDLE;
			goto fail;
		}
		session->state = BT_RFCOMM_STATE_CONNECTING;
		break;
	case BT_RFCOMM_STATE_CONNECTING:
		break;
	case BT_RFCOMM_STATE_CONNECTED:
		ret = rfcomm_dlc_start(dlc);
		if (ret < 0) {
			goto fail;
		}
		/* Cancel idle timer if any */
		k_work_cancel_delayable(&session->rtx_work);
		break;
	default:
		LOG_ERR("Invalid session state %d", session->state);
		ret = -EINVAL;
		goto fail;
	}

	return 0;

fail:
	/* rfcomm_dlc_init() armed the RTX timer; it would otherwise fire long
	 * after this failure, with dlc->session already cleared below.
	 */
	(void)k_work_cancel_delayable(&dlc->rtx_work);
	(void)rfcomm_dlcs_remove_dlci(session, dlc->dlci);
	dlc->state = BT_RFCOMM_STATE_IDLE;
	dlc->session = NULL;
	return ret;
}

int bt_rfcomm_dlc_disconnect(struct bt_rfcomm_dlc *dlc)
{
	LOG_DBG("dlc %p", dlc);

	if (!dlc) {
		return -EINVAL;
	}

	if (dlc->state == BT_RFCOMM_STATE_CONNECTED) {
		/* This is to handle user initiated disconnect to send pending
		 * bufs in the queue before disconnecting
		 * Queue a dummy buffer (in case if queue is empty) to wake up
		 * and stop the tx thread.
		 */
		dlc->state = BT_RFCOMM_STATE_USER_DISCONNECT;
		rfcomm_dlc_tx_trigger(dlc);
		bt_work_reschedule(&dlc->rtx_work, RFCOMM_DISC_TIMEOUT);

		return 0;
	}

	return rfcomm_dlc_close(dlc);
}

static int rfcomm_accept(struct bt_conn *conn, struct bt_l2cap_server *server,
			 struct bt_l2cap_chan **chan)
{
	struct bt_rfcomm_session *session;

	LOG_DBG("conn %p", conn);

	session = rfcomm_session_new(BT_RFCOMM_ROLE_ACCEPTOR);
	if (session) {
		*chan = &session->br_chan.chan;
		return 0;
	}

	LOG_ERR("No available RFCOMM context for conn %p", conn);

	return -ENOMEM;
}

void bt_rfcomm_init(void)
{
	__maybe_unused int err;

	static bool initialized;
	static struct bt_l2cap_server server = {
		.psm       = BT_L2CAP_PSM_RFCOMM,
		.accept    = rfcomm_accept,
		.sec_level = BT_SECURITY_L1,
	};

	if (initialized) {
		return;
	}

	err = bt_l2cap_br_server_register(&server);
	if ((err != 0) && (err != -EEXIST)) {
		LOG_ERR("Failed to register L2CAP server for RFCOMM (err %d)", err);
		return;
	}

	initialized = true;
}

int bt_rfcomm_dlc_recv_complete(struct bt_rfcomm_dlc *dlc, struct net_buf *buf)
{
	struct bt_rfcomm_session *session;
	uint16_t old_rx_credit_inprogress;
	k_spinlock_key_t key;

	if (dlc == NULL || buf == NULL) {
		return -EINVAL;
	}

	key = k_spin_lock(&rfcomm_rx_lock);
	if (dlc->rx_callback_buf == buf) {
		/* Commit the completion only after recv confirms the handoff. */
		if (atomic_test_and_set_bit(&dlc->flags, RFCOMM_FLAG_RX_CALLBACK_COMPLETED)) {
			k_spin_unlock(&rfcomm_rx_lock, key);
			LOG_ERR("Buffer %p already completed during recv on dlc %p", buf, dlc);
			return -EALREADY;
		}
		k_spin_unlock(&rfcomm_rx_lock, key);
		return 0;
	}
	k_spin_unlock(&rfcomm_rx_lock, key);

	net_buf_unref(buf);

	session = dlc->session;
	if (session == NULL) {
		LOG_ERR("Invalid session of dlc %p", dlc);
		return -ENOTCONN;
	}

	if (dlc->state != BT_RFCOMM_STATE_CONNECTED) {
		LOG_ERR("Invalid state %u for dlc %p", dlc->state, dlc);
		return -ENOTCONN;
	}

	if (session->cfc != BT_RFCOMM_CFC_NOT_SUPPORTED &&
	    session->cfc != BT_RFCOMM_CFC_SUPPORTED) {
		LOG_ERR("Invalid CFC state UNKNOWN for dlc %p", dlc);
		return -EINVAL;
	}

	key = k_spin_lock(&rfcomm_rx_lock);
	old_rx_credit_inprogress = dlc->rx_credit_inprogress;
	if (old_rx_credit_inprogress == 0U) {
		k_spin_unlock(&rfcomm_rx_lock, key);
		LOG_ERR("rx_credit_inprogress underflow for dlc %p", dlc);
		return -EINVAL;
	}
	dlc->rx_credit_inprogress--;

	if (session->cfc == BT_RFCOMM_CFC_NOT_SUPPORTED) {
		if (old_rx_credit_inprogress > 1U) {
			k_spin_unlock(&rfcomm_rx_lock, key);
			LOG_DBG("Only clear FC bit at the last time for DLC %p", dlc);
			return 0;
		}

		atomic_set_bit(&dlc->flags, RFCOMM_FLAG_MSC_FC_CLEAR_REQ);
	}
	k_spin_unlock(&rfcomm_rx_lock, key);

	rfcomm_dlc_tx_trigger(dlc);

	return 0;
}
