/*
 * Copyright 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <string.h>

#include <zephyr/bluetooth/l2cap.h>
#include <zephyr/kernel.h>
#include <zephyr/net_buf.h>
#include <zephyr/sys/slist.h>
#include <zephyr/ztest.h>

#include "host/conn_internal.h"
#include "host/hci_core.h"
#include "host/classic/avdtp_internal.h"
#include "host/classic/l2cap_br_internal.h"

void bt_avdtp_l2cap_connected(struct bt_l2cap_chan *chan);
void bt_avdtp_l2cap_disconnected(struct bt_l2cap_chan *chan);

extern sys_slist_t avdtp_tx_list;

static struct bt_conn conn;
static struct bt_avdtp session;
static struct bt_avdtp other_session;
static struct bt_avdtp *disconnect_target;
static struct bt_avdtp_discover_params discover;
static struct bt_avdtp_discover_params another;
static struct net_buf *held_bufs[CONFIG_BT_MAX_CONN * 2];
static struct net_buf_pool *signalling_pool;
static bool exhaust_pool;
static bool pause_timeout;
static bool request_in_disconnect;
static int request_result;
static int reentrant_result;
static unsigned int sent;
static unsigned int completed;
static uint8_t completion_status;
static bool hold_tx;
static struct k_work *held_tx;
static bool tx_empty_at_completion;

NET_BUF_POOL_FIXED_DEFINE(rx_pool, 1, 16, 0, NULL);

static K_SEM_DEFINE(pool_exhausted, 0, 1);
static K_SEM_DEFINE(timeout_entered, 0, 1);
static K_SEM_DEFINE(allow_timeout, 0, 1);
static K_SEM_DEFINE(disconnect_entered, 0, 1);
static struct k_thread request_thread;
static K_THREAD_STACK_DEFINE(request_stack, 2048);

/* Use real work items and buffers, substituting only the transport and the
 * host queue so this test does not need an HCI controller.
 */
int bt_work_submit(struct k_work *work)
{
	if (hold_tx) {
		held_tx = work;
		return 1;
	}

	return k_work_submit(work);
}

int bt_work_reschedule(struct k_work_delayable *work, k_timeout_t delay)
{
	if (pause_timeout) {
		pause_timeout = false;
		k_sem_give(&timeout_entered);
		k_sem_take(&allow_timeout, K_FOREVER);
	}

	return k_work_reschedule(work, delay);
}

int bt_l2cap_chan_connect(struct bt_conn *connection, struct bt_l2cap_chan *chan, uint16_t psm)
{
	zassert_equal(connection, &conn);
	zassert_true(chan == &session.br_chan.chan || chan == &other_session.br_chan.chan);
	return 0;
}

int bt_l2cap_br_chan_send_cb(struct bt_l2cap_chan *chan, struct net_buf *buf, bt_conn_tx_cb_t cb,
			     void *user_data)
{
	zassert_true(chan == &session.br_chan.chan || chan == &other_session.br_chan.chan);
	sent++;
	net_buf_unref(buf);
	return 0;
}

struct net_buf *real_bt_l2cap_create_pdu_timeout(struct net_buf_pool *pool, size_t reserve,
						 k_timeout_t timeout);

struct net_buf *bt_l2cap_create_pdu_timeout(struct net_buf_pool *pool, size_t reserve,
					    k_timeout_t timeout)
{
	signalling_pool = pool;
	if (exhaust_pool) {
		exhaust_pool = false;
		for (size_t i = 0; i < ARRAY_SIZE(held_bufs); i++) {
			held_bufs[i] = real_bt_l2cap_create_pdu_timeout(pool, reserve, K_NO_WAIT);
			zassert_not_null(held_bufs[i]);
		}

		k_sem_give(&pool_exhausted);
	}

	return real_bt_l2cap_create_pdu_timeout(pool, reserve, timeout);
}

static int request_complete(struct bt_avdtp_req *req, struct net_buf *buf)
{
	zassert_equal(req, &discover.req);
	zassert_is_null(buf);
	zassert_is_null(session.req);
	tx_empty_at_completion = sys_slist_is_empty(&avdtp_tx_list);
	completed++;
	completion_status = req->status;
	return 0;
}

static void connected(struct bt_avdtp *avdtp)
{
	zassert_true(avdtp == &session || avdtp == &other_session);
}

static void disconnected(struct bt_avdtp *avdtp)
{
	zassert_true(avdtp == &session || avdtp == &other_session);
	if (avdtp == &session && request_in_disconnect) {
		/* L2CAP clears conn and state only after this callback returns. */
		zassert_not_null(avdtp->br_chan.chan.conn);
		zassert_equal(avdtp->br_chan.state, BT_L2CAP_CONNECTED);
		reentrant_result = bt_avdtp_discover(avdtp, &another);
	}
}

static int discovery_ind(struct bt_avdtp *avdtp, uint8_t *errcode)
{
	return 0;
}

static const struct bt_avdtp_ops_cb ops = {
	.connected = connected,
	.disconnected = disconnected,
	.discovery_ind = discovery_ind,
};

static void disconnect_handler(struct k_work *work)
{
	k_sem_give(&disconnect_entered);
	bt_avdtp_l2cap_disconnected(&disconnect_target->br_chan.chan);
	disconnect_target->br_chan.chan.conn = NULL;
	disconnect_target->br_chan.state = BT_L2CAP_DISCONNECTED;
}

static K_WORK_DEFINE(disconnect_work, disconnect_handler);

static void drain_handler(struct k_work *work)
{
}

static K_WORK_DEFINE(drain_work, drain_handler);

static void drain_workqueue(void)
{
	struct k_work_sync sync;

	k_work_submit(&drain_work);
	k_work_flush(&drain_work, &sync);
}

static void disconnect_session(struct bt_avdtp *avdtp)
{
	struct k_work_sync sync;

	disconnect_target = avdtp;
	k_work_submit(&disconnect_work);
	k_work_flush(&disconnect_work, &sync);
	drain_workqueue();
}

static void connect_session(struct bt_avdtp *avdtp)
{
	avdtp->ops = &ops;
	zassert_ok(bt_avdtp_connect(&conn, avdtp));
	avdtp->br_chan.state = BT_L2CAP_CONNECTED;
	avdtp->br_chan.tx.mtu = BT_L2CAP_TX_MTU;
	bt_avdtp_l2cap_connected(&avdtp->br_chan.chan);
}

static void before(void *fixture)
{
	memset(&session, 0, sizeof(session));
	memset(&other_session, 0, sizeof(other_session));
	memset(&discover, 0, sizeof(discover));
	memset(&another, 0, sizeof(another));
	disconnect_target = &session;
	discover.req.func = request_complete;
	exhaust_pool = false;
	pause_timeout = false;
	request_in_disconnect = false;
	sent = 0;
	completed = 0;
	reentrant_result = 0;
	hold_tx = false;
	held_tx = NULL;
	tx_empty_at_completion = false;
	k_sem_reset(&pool_exhausted);
	k_sem_reset(&timeout_entered);
	k_sem_reset(&allow_timeout);
	k_sem_reset(&disconnect_entered);

	connect_session(&session);
}

static void after(void *fixture)
{
	struct k_work_sync sync;

	if (session.br_chan.chan.conn != NULL) {
		disconnect_session(&session);
	}
	if (other_session.br_chan.chan.conn != NULL) {
		disconnect_session(&other_session);
	}

	k_work_cancel_delayable_sync(&session.timeout_work, &sync);
}

static void release_tx(void)
{
	zassert_not_null(held_tx);
	hold_tx = false;
	zassert_true(k_work_submit(held_tx) >= 0);
	drain_workqueue();
}

static void receive_discover_cmd(struct bt_avdtp *avdtp)
{
	struct net_buf *buf = net_buf_alloc(&rx_pool, K_NO_WAIT);

	zassert_not_null(buf);
	net_buf_add_u8(buf, 0x70);
	net_buf_add_u8(buf, BT_AVDTP_DISCOVER);
	zassert_ok(avdtp->br_chan.chan.ops->recv(&avdtp->br_chan.chan, buf));
	net_buf_unref(buf);
}

static void discover_thread(void *p1, void *p2, void *p3)
{
	request_result = bt_avdtp_discover(&session, &discover);
}

ZTEST(avdtp_disconnect, test_disconnect_during_pdu_wait)
{
	exhaust_pool = true;
	k_thread_create(&request_thread, request_stack, K_THREAD_STACK_SIZEOF(request_stack),
			discover_thread, NULL, NULL, NULL, K_PRIO_COOP(0), 0, K_NO_WAIT);

	/* The cooperative requester cannot be preempted after giving this
	 * semaphore; it runs until the real, exhausted PDU pool blocks it.
	 */
	zassert_ok(k_sem_take(&pool_exhausted, K_SECONDS(1)));
	zassert_is_null(session.req);
	disconnect_session(&session);

	for (size_t i = 0; i < ARRAY_SIZE(held_bufs); i++) {
		net_buf_unref(held_bufs[i]);
		held_bufs[i] = NULL;
	}
	zassert_ok(k_thread_join(&request_thread, K_SECONDS(1)));
	drain_workqueue();

	zassert_equal(request_result, -ENOTCONN);
	zassert_is_null(session.req);
	zassert_equal(k_work_delayable_busy_get(&session.timeout_work), 0);
	zassert_equal(sent, 0);
	zassert_equal(completed, 0);

	for (size_t i = 0; i < ARRAY_SIZE(held_bufs); i++) {
		held_bufs[i] = net_buf_alloc(signalling_pool, K_NO_WAIT);
		zassert_not_null(held_bufs[i], "Rejected request leaked a PDU");
	}
	for (size_t i = 0; i < ARRAY_SIZE(held_bufs); i++) {
		net_buf_unref(held_bufs[i]);
		held_bufs[i] = NULL;
	}
}

ZTEST(avdtp_disconnect, test_disconnect_during_timeout_start)
{
	struct k_work_sync sync;
	unsigned int completed_before_timeout;

	pause_timeout = true;
	k_thread_create(&request_thread, request_stack, K_THREAD_STACK_SIZEOF(request_stack),
			discover_thread, NULL, NULL, NULL, K_PRIO_COOP(0), 0, K_NO_WAIT);
	zassert_ok(k_sem_take(&timeout_entered, K_SECONDS(1)));

	/* Attempt disconnect after publication but before the timer is armed.
	 * Cleanup must wait, otherwise the sender re-arms a cancelled timer.
	 */
	k_work_submit(&disconnect_work);
	zassert_ok(k_sem_take(&disconnect_entered, K_SECONDS(1)));
	completed_before_timeout = completed;
	k_sem_give(&allow_timeout);

	zassert_ok(k_thread_join(&request_thread, K_SECONDS(1)));
	k_work_flush(&disconnect_work, &sync);
	drain_workqueue();

	zassert_ok(request_result);
	zassert_equal(completed_before_timeout, 0);
	zassert_equal(completed, 1);
	zassert_equal(completion_status, BT_AVDTP_BAD_STATE);
	zassert_is_null(session.req);
	zassert_equal(k_work_delayable_busy_get(&session.timeout_work), 0);
	zassert_equal(sent, 1);
}

ZTEST(avdtp_disconnect, test_disconnect_clears_pending_request)
{
	zassert_ok(bt_avdtp_discover(&session, &discover));
	drain_workqueue();
	zassert_equal(sent, 1);
	zassert_equal(session.req, &discover.req);
	zassert_true(k_work_delayable_is_pending(&session.timeout_work));

	request_in_disconnect = true;
	disconnect_session(&session);

	zassert_equal(reentrant_result, -ENOTCONN);
	zassert_is_null(session.req);
	zassert_equal(k_work_delayable_busy_get(&session.timeout_work), 0);
	zassert_equal(completed, 1);
	zassert_equal(completion_status, BT_AVDTP_BAD_STATE);
	zassert_equal(sent, 1);
}

ZTEST(avdtp_disconnect, test_busy_keeps_pending_request)
{
	zassert_ok(bt_avdtp_discover(&session, &discover));
	zassert_equal(bt_avdtp_discover(&session, &another), -EBUSY);
	drain_workqueue();

	zassert_equal(session.req, &discover.req);
	zassert_equal(sent, 1);
	disconnect_session(&session);
	zassert_equal(completed, 1);
}

ZTEST(avdtp_disconnect, test_request_after_disconnect)
{
	disconnect_session(&session);
	zassert_equal(bt_avdtp_discover(&session, &discover), -ENOTCONN);
	drain_workqueue();

	zassert_is_null(session.req);
	zassert_equal(k_work_delayable_busy_get(&session.timeout_work), 0);
	zassert_equal(sent, 0);
	zassert_equal(completed, 0);
}

ZTEST(avdtp_disconnect, test_disconnect_discards_commands_and_responses_before_callback)
{
	hold_tx = true;
	zassert_ok(bt_avdtp_discover(&session, &discover));
	receive_discover_cmd(&session);
	disconnect_session(&session);
	release_tx();

	zassert_true(tx_empty_at_completion, "Queued packets outlived request completion");
	zassert_equal(completed, 1);
	zassert_equal(completion_status, BT_AVDTP_BAD_STATE);
	zassert_is_null(session.req);
	zassert_equal(sent, 0);
}

ZTEST(avdtp_disconnect, test_disconnect_discards_response_without_request)
{
	hold_tx = true;
	receive_discover_cmd(&session);
	disconnect_session(&session);
	release_tx();

	zassert_is_null(session.req);
	zassert_equal(completed, 0);
	zassert_equal(sent, 0);
}

ZTEST(avdtp_disconnect, test_disconnect_preserves_other_session_response)
{
	connect_session(&other_session);
	hold_tx = true;
	zassert_ok(bt_avdtp_discover(&session, &discover));
	receive_discover_cmd(&other_session);
	disconnect_session(&session);
	release_tx();

	zassert_equal(completed, 1);
	zassert_equal(completion_status, BT_AVDTP_BAD_STATE);
	zassert_is_null(session.req);
	zassert_equal(sent, 1);
}

ZTEST_SUITE(avdtp_disconnect, NULL, NULL, before, after, NULL);
