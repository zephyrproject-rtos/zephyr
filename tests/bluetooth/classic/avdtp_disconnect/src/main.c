/*
 * Copyright 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <string.h>

#include <zephyr/bluetooth/classic/a2dp.h>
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
int bt_avdtp_l2cap_accept(struct bt_conn *connection, struct bt_l2cap_server *server,
			  struct bt_l2cap_chan **chan);
int a2dp_accept(struct bt_conn *connection, struct bt_avdtp **avdtp);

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
static struct bt_conn *a2dp_conn;
static struct bt_a2dp *a2dp;
static struct bt_avdtp *a2dp_session;
static struct bt_avdtp_sep_info sep_info;
static struct bt_a2dp_discover_param a2dp_discover;
static unsigned int discovery_completed;
static bool pause_discovery_completion;
static bool pause_after_submit;
static bool a2dp_request_running;
static bool connect_inline;
static bool disconnect_inline;
static bool request_from_connected;
static int connect_error;
static unsigned int disconnected_count;
static bool reconnect_from_disconnected;
static struct bt_a2dp *disconnected_reconnect;
static int connected_discovery_result;
static bool fail_pdu;
static bool rediscover;
static int rediscover_result;

NET_BUF_POOL_FIXED_DEFINE(rx_pool, 1, 16, 0, NULL);

static K_SEM_DEFINE(pool_exhausted, 0, 1);
static K_SEM_DEFINE(timeout_entered, 0, 1);
static K_SEM_DEFINE(allow_timeout, 0, 1);
static K_SEM_DEFINE(disconnect_entered, 0, 1);
static K_SEM_DEFINE(discovery_completion_entered, 0, 1);
static K_SEM_DEFINE(allow_discovery_completion, 0, 1);
static K_SEM_DEFINE(submission_returned, 0, 1);
static K_SEM_DEFINE(allow_submission_return, 0, 1);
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
	if (connection == a2dp_conn) {
		a2dp_session = CONTAINER_OF(chan, struct bt_avdtp, br_chan.chan);
		if (connect_inline) {
			a2dp_session->br_chan.state = BT_L2CAP_CONNECTED;
			a2dp_session->br_chan.tx.mtu = BT_L2CAP_TX_MTU;
			bt_avdtp_l2cap_connected(chan);
		}
		if (disconnect_inline) {
			bt_avdtp_l2cap_disconnected(chan);
			chan->conn = NULL;
			a2dp_session->br_chan.state = BT_L2CAP_DISCONNECTED;
		}
		return connect_error;
	}
	zassert_equal(connection, &conn);
	zassert_true(chan == &session.br_chan.chan || chan == &other_session.br_chan.chan);
	return 0;
}

int bt_l2cap_br_chan_send_cb(struct bt_l2cap_chan *chan, struct net_buf *buf, bt_conn_tx_cb_t cb,
			     void *user_data)
{
	zassert_true(chan == &session.br_chan.chan || chan == &other_session.br_chan.chan ||
		     (a2dp_session != NULL && chan == &a2dp_session->br_chan.chan));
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
	if (fail_pdu) {
		fail_pdu = false;
		return NULL;
	}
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

int real_bt_avdtp_discover(struct bt_avdtp *avdtp, struct bt_avdtp_discover_params *param);

int bt_avdtp_discover(struct bt_avdtp *avdtp, struct bt_avdtp_discover_params *param)
{
	int err = real_bt_avdtp_discover(avdtp, param);

	if (avdtp == a2dp_session && pause_after_submit) {
		pause_after_submit = false;
		k_sem_give(&submission_returned);
		k_sem_take(&allow_submission_return, K_FOREVER);
	}

	return err;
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
	discovery_completed = 0;
	pause_discovery_completion = false;
	pause_after_submit = false;
	a2dp_request_running = false;
	connect_inline = false;
	disconnect_inline = false;
	request_from_connected = false;
	connect_error = 0;
	disconnected_count = 0;
	reconnect_from_disconnected = false;
	disconnected_reconnect = NULL;
	connected_discovery_result = 0;
	fail_pdu = false;
	rediscover = false;
	rediscover_result = 0;
	k_sem_reset(&pool_exhausted);
	k_sem_reset(&timeout_entered);
	k_sem_reset(&allow_timeout);
	k_sem_reset(&disconnect_entered);
	k_sem_reset(&discovery_completion_entered);
	k_sem_reset(&allow_discovery_completion);
	k_sem_reset(&submission_returned);
	k_sem_reset(&allow_submission_return);

	connect_session(&session);
}

static void after(void *fixture)
{
	struct k_work_sync sync;

	if (a2dp_request_running) {
		for (size_t i = 0; i < ARRAY_SIZE(held_bufs); i++) {
			if (held_bufs[i] != NULL) {
				net_buf_unref(held_bufs[i]);
				held_bufs[i] = NULL;
			}
		}
		k_sem_give(&allow_discovery_completion);
		k_sem_give(&allow_submission_return);
		zassert_ok(k_thread_join(&request_thread, K_SECONDS(1)));
		a2dp_request_running = false;
	}
	if (a2dp_session != NULL && a2dp_session->br_chan.chan.conn != NULL) {
		disconnect_session(a2dp_session);
	}
	if (a2dp_session != NULL) {
		k_work_cancel_delayable_sync(&a2dp_session->timeout_work, &sync);
	}
	if (a2dp_conn != NULL) {
		bt_conn_unref(a2dp_conn);
		a2dp_conn = NULL;
	}
	a2dp_session = NULL;
	a2dp = NULL;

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

static uint8_t discovery_complete(struct bt_a2dp *instance, struct bt_a2dp_ep_info *info,
				  struct bt_a2dp_ep **ep)
{
	zassert_equal(instance, a2dp);
	zassert_is_null(info);
	zassert_is_null(ep);
	discovery_completed++;

	if (pause_discovery_completion) {
		pause_discovery_completion = false;
		k_sem_give(&discovery_completion_entered);
		k_sem_take(&allow_discovery_completion, K_FOREVER);
	}
	if (rediscover) {
		rediscover = false;
		rediscover_result = bt_a2dp_discover(instance, &a2dp_discover);
	}

	return BT_A2DP_DISCOVER_EP_STOP;
}

static void a2dp_connected_cb(struct bt_a2dp *instance, int err)
{
	zassert_ok(err);
	if (request_from_connected) {
		request_from_connected = false;
		a2dp = instance;
		connected_discovery_result = bt_a2dp_discover(instance, &a2dp_discover);
	}
}

static void a2dp_disconnected_cb(struct bt_a2dp *instance)
{
	disconnected_count++;
	if (reconnect_from_disconnected) {
		reconnect_from_disconnected = false;
		disconnected_reconnect = bt_a2dp_connect(a2dp_conn);
	}
}

static void connect_a2dp(void)
{
	static struct bt_a2dp_cb callbacks = {
		.connected = a2dp_connected_cb,
		.disconnected = a2dp_disconnected_cb,
	};
	static bool registered;
	const bt_addr_t peer = {{1, 2, 3, 4, 5, 6}};

	if (!registered) {
		zassert_ok(bt_a2dp_register_cb(&callbacks));
		registered = true;
	}
	if (a2dp_conn == NULL) {
		a2dp_conn = bt_conn_add_br(&peer);
		zassert_not_null(a2dp_conn);
	}

	a2dp_discover = (struct bt_a2dp_discover_param){
		.cb = discovery_complete,
		.seps_info = &sep_info,
		.sep_count = 1,
	};

	a2dp = bt_a2dp_connect(a2dp_conn);
	zassert_not_null(a2dp);
	zassert_not_null(a2dp_session);
	if (!a2dp_session->connected) {
		a2dp_session->br_chan.state = BT_L2CAP_CONNECTED;
		a2dp_session->br_chan.tx.mtu = BT_L2CAP_TX_MTU;
		bt_avdtp_l2cap_connected(&a2dp_session->br_chan.chan);
	}
}

static void a2dp_discover_thread(void *p1, void *p2, void *p3)
{
	request_result = bt_a2dp_discover(a2dp, &a2dp_discover);
}

static void start_a2dp_discovery(void)
{
	a2dp_request_running = true;
	k_thread_create(&request_thread, request_stack, K_THREAD_STACK_SIZEOF(request_stack),
			a2dp_discover_thread, NULL, NULL, NULL, K_PRIO_COOP(0), 0, K_NO_WAIT);
}

static void release_pool(void)
{
	for (size_t i = 0; i < ARRAY_SIZE(held_bufs); i++) {
		net_buf_unref(held_bufs[i]);
		held_bufs[i] = NULL;
	}
}

ZTEST(avdtp_disconnect, test_a2dp_reuse_waits_for_discovery_unwind)
{
	struct bt_a2dp *reconnected;
	struct bt_l2cap_chan *accepted = NULL;
	int accept_result;

	connect_a2dp();
	exhaust_pool = true;
	start_a2dp_discovery();
	zassert_ok(k_sem_take(&pool_exhausted, K_SECONDS(1)));
	disconnect_session(a2dp_session);

	reconnected = bt_a2dp_connect(a2dp_conn);
	if (reconnected != NULL) {
		a2dp_session->br_chan.tx.mtu = BT_L2CAP_TX_MTU;
		a2dp_session->br_chan.state = BT_L2CAP_CONNECTED;
		bt_avdtp_l2cap_connected(&a2dp_session->br_chan.chan);
	}
	accept_result = bt_avdtp_l2cap_accept(a2dp_conn, NULL, &accepted);
	pause_discovery_completion = reconnected == NULL;
	release_pool();

	if (reconnected == NULL) {
		zassert_ok(k_sem_take(&discovery_completion_entered, K_SECONDS(1)));
		zassert_is_null(bt_a2dp_connect(a2dp_conn),
				"Slot was reused during A2DP error notification");
		k_sem_give(&allow_discovery_completion);
	}

	zassert_ok(k_thread_join(&request_thread, K_SECONDS(1)));
	a2dp_request_running = false;
	drain_workqueue();
	zassert_is_null(reconnected, "Slot was reused while discovery waited for a PDU");
	zassert_equal(accept_result, -ENOMEM);
	zassert_is_null(accepted);
	zassert_equal(request_result, -ENOTCONN);
	zassert_equal(discovery_completed, 1);
	zassert_equal(sent, 0);
	zassert_is_null(a2dp_session->req);
	zassert_equal(k_work_delayable_busy_get(&a2dp_session->timeout_work), 0);

	for (size_t i = 0; i < ARRAY_SIZE(held_bufs); i++) {
		held_bufs[i] = net_buf_alloc(signalling_pool, K_NO_WAIT);
		zassert_not_null(held_bufs[i], "Discovery unwind leaked a PDU");
	}
	release_pool();
	connect_a2dp();
}

ZTEST(avdtp_disconnect, test_a2dp_accept_releases_slot_reservation)
{
	struct bt_l2cap_chan *accepted = NULL;
	struct bt_l2cap_chan *another_chan = NULL;

	connect_a2dp();
	disconnect_session(a2dp_session);
	zassert_ok(bt_avdtp_l2cap_accept(a2dp_conn, NULL, &accepted));
	zassert_equal(accepted, &a2dp_session->br_chan.chan);
	zassert_equal(bt_a2dp_discover(a2dp, &a2dp_discover), -ENOTCONN);
	a2dp_session->br_chan.state = BT_L2CAP_CONNECTED;
	a2dp_session->br_chan.tx.mtu = BT_L2CAP_TX_MTU;
	bt_avdtp_l2cap_connected(accepted);
	zassert_equal(bt_avdtp_l2cap_accept(a2dp_conn, NULL, &another_chan), -ENOMEM);
	zassert_is_null(another_chan);

	zassert_ok(bt_a2dp_discover(a2dp, &a2dp_discover));
	disconnect_session(a2dp_session);
	zassert_equal(discovery_completed, 1);
	connect_a2dp();
}

ZTEST(avdtp_disconnect, test_a2dp_accept_requires_pending_media_sep)
{
	struct bt_avdtp *accepted_session = NULL;
	struct bt_l2cap_chan *accepted = NULL;
	struct bt_avdtp_sep media_sep = {0};

	connect_a2dp();
	zassert_equal(a2dp_accept(a2dp_conn, &accepted_session), -ENOMEM);
	zassert_is_null(accepted_session);
	zassert_equal(bt_avdtp_l2cap_accept(a2dp_conn, NULL, &accepted), -ENOMEM);
	zassert_is_null(accepted);
	zassert_equal(disconnected_count, 0);

	a2dp_session->current_sep = &media_sep;
	zassert_ok(bt_avdtp_l2cap_accept(a2dp_conn, NULL, &accepted));
	zassert_equal(accepted, &media_sep.chan.chan);
	zassert_equal(media_sep.session, a2dp_session);
	zassert_is_null(a2dp_session->current_sep);
	accepted = NULL;
	zassert_equal(bt_avdtp_l2cap_accept(a2dp_conn, NULL, &accepted), -ENOMEM);
	zassert_is_null(accepted);
	zassert_equal(disconnected_count, 0);
	zassert_true(a2dp_session->connected);

	disconnect_session(a2dp_session);
	connect_a2dp();
}

ZTEST(avdtp_disconnect, test_a2dp_accept_failure_before_channel_init_releases_slot)
{
	struct bt_avdtp *accepted_session = NULL;

	connect_a2dp();
	disconnect_session(a2dp_session);
	zassert_ok(a2dp_accept(a2dp_conn, &accepted_session));
	zassert_not_null(accepted_session);
	zassert_is_null(accepted_session->br_chan.chan.conn);

	/* AVDTP can reject the reserved session before initializing its channel. */
	reconnect_from_disconnected = true;
	accepted_session->ops->disconnected(accepted_session);
	zassert_equal(disconnected_count, 2);
	zassert_is_null(disconnected_reconnect, "Slot was reused during failure notification");
	connect_a2dp();
}

ZTEST(avdtp_disconnect, test_a2dp_accept_disconnect_before_connected_releases_slot)
{
	struct bt_l2cap_chan *accepted = NULL;

	connect_a2dp();
	disconnect_session(a2dp_session);
	zassert_ok(bt_avdtp_l2cap_accept(a2dp_conn, NULL, &accepted));
	zassert_equal(accepted, &a2dp_session->br_chan.chan);
	disconnect_session(a2dp_session);
	zassert_equal(disconnected_count, 2);
	connect_a2dp();
}

ZTEST(avdtp_disconnect, test_a2dp_completion_can_chain_before_submit_returns)
{
	struct net_buf *buf;
	uint8_t tid;

	connect_a2dp();
	pause_after_submit = true;
	start_a2dp_discovery();
	zassert_ok(k_sem_take(&submission_returned, K_SECONDS(1)));
	drain_workqueue();
	zassert_equal(sent, 1);
	zassert_not_null(a2dp_session->req);
	tid = a2dp_session->req->tid;

	buf = net_buf_alloc(&rx_pool, K_NO_WAIT);
	zassert_not_null(buf);
	net_buf_add_u8(buf, (tid << 4) | BT_AVDTP_ACCEPT);
	net_buf_add_u8(buf, BT_AVDTP_DISCOVER);
	net_buf_add_u8(buf, 1U << 2);
	net_buf_add_u8(buf, 0);
	zassert_ok(a2dp_session->br_chan.chan.ops->recv(&a2dp_session->br_chan.chan, buf));
	net_buf_unref(buf);
	drain_workqueue();

	zassert_not_null(a2dp_session->req, "Lifecycle pin blocked discovery continuation");
	zassert_equal(a2dp_session->req->sig, BT_AVDTP_GET_CAPABILITIES);
	zassert_equal(sent, 2);
	zassert_equal(discovery_completed, 0);
	k_sem_give(&allow_submission_return);
	zassert_ok(k_thread_join(&request_thread, K_SECONDS(1)));
	a2dp_request_running = false;
	zassert_ok(request_result);

	disconnect_session(a2dp_session);
	zassert_equal(discovery_completed, 1);
}

ZTEST(avdtp_disconnect, test_a2dp_connect_error_releases_slot_reservation)
{
	connect_a2dp();
	disconnect_session(a2dp_session);
	connect_error = -ENOMEM;
	zassert_is_null(bt_a2dp_connect(a2dp_conn));
	connect_error = 0;
	connect_a2dp();

	disconnect_session(a2dp_session);
	disconnect_inline = true;
	connect_error = -ENOMEM;
	zassert_is_null(bt_a2dp_connect(a2dp_conn));
	drain_workqueue();
	disconnect_inline = false;
	connect_error = 0;
	connect_a2dp();
}

ZTEST(avdtp_disconnect, test_a2dp_connected_can_submit_before_connect_returns)
{
	connect_inline = true;
	request_from_connected = true;
	connect_a2dp();
	drain_workqueue();
	zassert_ok(connected_discovery_result);
	zassert_equal(sent, 1);
	disconnect_session(a2dp_session);
	zassert_equal(discovery_completed, 1);
	connect_a2dp();
}

ZTEST(avdtp_disconnect, test_a2dp_discovery_error_callback_can_retry)
{
	connect_a2dp();
	fail_pdu = true;
	rediscover = true;
	zassert_equal(bt_a2dp_discover(a2dp, &a2dp_discover), -ENOMEM);
	zassert_ok(rediscover_result);
	drain_workqueue();
	zassert_equal(discovery_completed, 1);
	zassert_equal(sent, 1);
	zassert_not_null(a2dp_session->req);
	disconnect_session(a2dp_session);
	zassert_equal(discovery_completed, 2);
}

ZTEST_SUITE(avdtp_disconnect, NULL, NULL, before, after, NULL);
