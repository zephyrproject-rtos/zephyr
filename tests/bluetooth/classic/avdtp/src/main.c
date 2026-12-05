/*
 * SPDX-FileCopyrightText: Copyright 2026 NXP
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <string.h>

#include <zephyr/bluetooth/l2cap.h>
#include <zephyr/kernel.h>
#include <zephyr/ztest.h>

#include "host/conn_internal.h"
#include "host/classic/avdtp_internal.h"
#include "host/classic/l2cap_br_internal.h"

static struct bt_avdtp session;
static struct bt_conn conn;
static struct bt_avdtp_discover_params retry_param;
static struct k_work_q workq;
static unsigned int callback_count;
static uint8_t callback_status;
static bool retry_once;
static int retry_err;
static bool timeout_armed_at_submit;
static bool hold_tx;
static struct k_work *held_tx;
static int send_err;
static int response_err;
static unsigned int send_count;
static unsigned int command_count;
static unsigned int fail_on_send;

K_THREAD_STACK_DEFINE(workq_stack, 2048);
K_SEM_DEFINE(completed, 0, 1);
NET_BUF_POOL_FIXED_DEFINE(rx_pool, 1, 16, 0, NULL);

int __wrap_bt_l2cap_chan_connect(struct bt_conn *acl, struct bt_l2cap_chan *chan, uint16_t psm)
{
	return 0;
}

int __wrap_bt_l2cap_br_chan_send_cb(struct bt_l2cap_chan *chan, struct net_buf *buf,
				    bt_conn_tx_cb_t cb, void *user_data)
{
	int err = (buf->data[0] & 0x03) == BT_AVDTP_CMD ? send_err : response_err;

	send_count++;
	if ((buf->data[0] & 0x03) == BT_AVDTP_CMD) {
		command_count++;
	}
	if (fail_on_send != 0 && send_count != fail_on_send) {
		err = 0;
	}

	if (err != 0) {
		memset(net_buf_user_data(buf), 0, buf->user_data_size);
		return err;
	}

	net_buf_unref(buf);
	if (cb != NULL) {
		cb(chan->conn, user_data, 0);
	}

	return 0;
}

int __wrap_bt_work_submit(struct k_work *work)
{
	if (session.req != NULL) {
		timeout_armed_at_submit = k_work_delayable_is_pending(&session.timeout_work);
	}

	if (hold_tx) {
		held_tx = work;
		return 1;
	}

	return k_work_submit_to_queue(&workq, work);
}

int __wrap_bt_work_reschedule(struct k_work_delayable *work, k_timeout_t delay)
{
	return k_work_reschedule_for_queue(&workq, work, delay);
}

static int request_cb(struct bt_avdtp_req *req, struct net_buf *buf)
{
	zassert_is_null(buf);
	zassert_is_null(session.req, "Request must be cleared before the callback");
	callback_count++;
	callback_status = req->status;

	if (retry_once) {
		retry_once = false;
		retry_param.req.status = BT_AVDTP_SUCCESS;
		retry_err = bt_avdtp_discover(&session, &retry_param);
	}

	k_sem_give(&completed);
	return 0;
}

static int response_cb(struct bt_avdtp_req *req, struct net_buf *buf)
{
	zassert_not_null(buf);
	zassert_is_null(session.req);
	callback_count++;
	callback_status = req->status;
	return 0;
}

static int discovery_ind(struct bt_avdtp *avdtp, uint8_t *errcode)
{
	return 0;
}

static void connected(struct bt_avdtp *avdtp)
{
}

static const struct bt_avdtp_ops_cb session_ops = {
	.connected = connected,
	.discovery_ind = discovery_ind,
};

static void *setup(void)
{
	k_work_queue_start(&workq, workq_stack, K_THREAD_STACK_SIZEOF(workq_stack), K_PRIO_COOP(8),
			   NULL);
	return NULL;
}

static void before(void *fixture)
{
	memset(&session, 0, sizeof(session));
	memset(&retry_param, 0, sizeof(retry_param));
	callback_count = 0;
	retry_once = false;
	retry_err = 0;
	timeout_armed_at_submit = false;
	hold_tx = false;
	held_tx = NULL;
	send_err = 0;
	response_err = 0;
	send_count = 0;
	command_count = 0;
	fail_on_send = 0;
	k_sem_reset(&completed);
	zassert_ok(bt_avdtp_connect(&conn, &session));
	session.br_chan.tx.mtu = CONFIG_BT_L2CAP_TX_MTU;
	session.ops = &session_ops;
	session.br_chan.state = BT_L2CAP_CONNECTED;
	session.br_chan.chan.ops->connected(&session.br_chan.chan);
}

static void after(void *fixture)
{
	struct k_work_sync sync;

	k_work_cancel_delayable_sync(&session.timeout_work, &sync);
	k_work_queue_drain(&workq, false);
}

static void expire_request(void)
{
	zassert_true(k_work_reschedule_for_queue(&workq, &session.timeout_work, K_NO_WAIT) >= 0);
	zassert_ok(k_sem_take(&completed, K_SECONDS(1)));
	k_work_queue_drain(&workq, false);
}

static void release_tx(void)
{
	zassert_not_null(held_tx);
	hold_tx = false;
	zassert_true(k_work_submit_to_queue(&workq, held_tx) >= 0);
	k_work_queue_drain(&workq, false);
}

static void receive_discover_cmd(void)
{
	struct net_buf *buf = net_buf_alloc(&rx_pool, K_NO_WAIT);

	zassert_not_null(buf);
	net_buf_add_u8(buf, 0x70);
	net_buf_add_u8(buf, BT_AVDTP_DISCOVER);
	zassert_ok(session.br_chan.chan.ops->recv(&session.br_chan.chan, buf));
	net_buf_unref(buf);
}

ZTEST(avdtp, test_timeout_notifies_all_requests)
{
	const uint8_t signals[] = {
		BT_AVDTP_DISCOVER, BT_AVDTP_GET_ALL_CAPABILITIES, BT_AVDTP_GET_CONFIGURATION,
		BT_AVDTP_ABORT,    BT_AVDTP_DELAYREPORT,
	};
	struct bt_avdtp_req req = {
		.func = request_cb,
	};

	for (size_t i = 0; i < ARRAY_SIZE(signals); i++) {
		req.sig = signals[i];
		req.status = BT_AVDTP_SUCCESS;
		session.req = &req;
		expire_request();
		zassert_equal(callback_status, BT_AVDTP_TIME_OUT);
		zassert_equal(callback_count, i + 1);
	}
}

ZTEST(avdtp, test_timeout_allows_retry_from_callback)
{
	retry_param.req.func = request_cb;
	retry_param.req.sig = BT_AVDTP_DISCOVER;
	session.req = &retry_param.req;
	retry_once = true;

	expire_request();

	zassert_equal(callback_status, BT_AVDTP_TIME_OUT);
	zassert_ok(retry_err);
	zassert_equal(session.req, &retry_param.req);
	zassert_true(k_work_delayable_is_pending(&session.timeout_work));
}

ZTEST(avdtp, test_timeout_without_callback)
{
	struct bt_avdtp_req req = {
		.sig = BT_AVDTP_DISCOVER,
	};

	session.req = &req;
	zassert_true(k_work_reschedule_for_queue(&workq, &session.timeout_work, K_NO_WAIT) >= 0);
	k_work_queue_drain(&workq, false);

	zassert_is_null(session.req);
	zassert_equal(req.status, BT_AVDTP_TIME_OUT);
}

ZTEST(avdtp, test_timeout_is_armed_before_tx_submission)
{
	struct bt_avdtp_discover_params param = {
		.req.func = request_cb,
	};

	zassert_ok(bt_avdtp_discover(&session, &param));
	k_work_queue_drain(&workq, false);

	zassert_true(timeout_armed_at_submit);
	zassert_equal(session.req, &param.req);
	zassert_equal(callback_count, 0);
}

ZTEST(avdtp, test_single_send_failure_notifies_immediately)
{
	struct bt_avdtp_discover_params param = {
		.req.func = request_cb,
	};
	int64_t start = k_uptime_get();

	send_err = -EIO;
	zassert_ok(bt_avdtp_discover(&session, &param));
	zassert_ok(k_sem_take(&completed, K_MSEC(100)));
	zassert_true(k_uptime_get() - start < 100);
	k_work_queue_drain(&workq, false);

	zassert_equal(callback_count, 1);
	zassert_equal(callback_status, BT_AVDTP_TIME_OUT);
	zassert_is_null(session.req);
}

ZTEST(avdtp, test_response_send_failure_preserves_local_request)
{
	struct bt_avdtp_discover_params param = {
		.req.func = request_cb,
	};
	hold_tx = true;
	response_err = -EIO;
	zassert_ok(bt_avdtp_discover(&session, &param));

	receive_discover_cmd();
	release_tx();

	zassert_equal(send_count, 2);
	zassert_equal(callback_count, 0);
	zassert_equal(session.req, &param.req);
	zassert_true(k_work_delayable_is_pending(&session.timeout_work));
}

ZTEST(avdtp, test_timeout_discards_command_before_reusing_request)
{
	hold_tx = true;
	retry_param.req.func = request_cb;
	zassert_ok(bt_avdtp_discover(&session, &retry_param));
	receive_discover_cmd();

	/* The command and response fill the pool. Retry needs the old command freed. */
	retry_once = true;
	expire_request();
	release_tx();

	zassert_ok(retry_err);
	zassert_equal(send_count, 2);
	zassert_equal(command_count, 1);
	zassert_equal(callback_count, 1);
	zassert_equal(callback_status, BT_AVDTP_TIME_OUT);
	zassert_equal(session.req, &retry_param.req);
	zassert_true(k_work_delayable_is_pending(&session.timeout_work));
}

ZTEST(avdtp, test_reject_discards_queued_command)
{
	struct bt_avdtp_discover_params param = {
		.req.func = response_cb,
	};
	struct net_buf *buf = net_buf_alloc(&rx_pool, K_NO_WAIT);

	zassert_not_null(buf);
	hold_tx = true;
	zassert_ok(bt_avdtp_discover(&session, &param));
	net_buf_add_u8(buf, (param.req.tid << 4) | BT_AVDTP_REJECT);
	net_buf_add_u8(buf, BT_AVDTP_DISCOVER);
	net_buf_add_u8(buf, BT_AVDTP_BAD_LENGTH);
	zassert_ok(session.br_chan.chan.ops->recv(&session.br_chan.chan, buf));
	net_buf_unref(buf);
	release_tx();

	zassert_equal(send_count, 0);
	zassert_equal(callback_count, 1);
	zassert_equal(callback_status, BT_AVDTP_BAD_LENGTH);
	zassert_is_null(session.req);
}

ZTEST(avdtp, test_fragment_send_failure_notifies_immediately)
{
	static uint8_t codec_ie[] = {0, 0, 0, 0};
	struct bt_avdtp_sep sep = {
		.state = BT_AVDTP_STREAM_STATE_IDLE,
	};
	struct bt_avdtp_set_configuration_params param = {
		.req.func = request_cb,
		.sep = &sep,
		.acp_stream_ep_id = 1,
		.int_stream_endpoint_id = 2,
		.codec_specific_ie = codec_ie,
		.codec_specific_ie_len = sizeof(codec_ie),
	};
	int64_t start = k_uptime_get();

	session.br_chan.tx.mtu = 8;
	send_err = -EIO;
	fail_on_send = 2;
	zassert_ok(bt_avdtp_set_configuration(&session, &param));
	zassert_ok(k_sem_take(&completed, K_MSEC(100)));
	zassert_true(k_uptime_get() - start < 100);
	k_work_queue_drain(&workq, false);

	zassert_equal(send_count, 2);
	zassert_equal(callback_count, 1);
	zassert_equal(callback_status, BT_AVDTP_TIME_OUT);
	zassert_is_null(session.req);
}

ZTEST_SUITE(avdtp, NULL, setup, before, after, NULL);
