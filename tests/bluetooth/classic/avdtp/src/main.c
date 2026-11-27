/*
 * SPDX-FileCopyrightText: Copyright 2026 NXP
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>

#include <zephyr/bluetooth/l2cap.h>
#include <zephyr/kernel.h>
#include <zephyr/ztest.h>

#include "host/conn_internal.h"
#include "host/classic/avdtp_internal.h"

static struct bt_avdtp session;
static struct bt_conn conn;
static struct bt_avdtp_discover_params retry_param;
static struct k_work_q workq;
static unsigned int callback_count;
static uint8_t callback_status;
static bool retry_once;
static int retry_err;
static bool timeout_armed_at_submit;

K_THREAD_STACK_DEFINE(workq_stack, 2048);
K_SEM_DEFINE(completed, 0, 1);

int __wrap_bt_l2cap_chan_connect(struct bt_conn *acl, struct bt_l2cap_chan *chan, uint16_t psm)
{
	return 0;
}

int __wrap_bt_l2cap_br_chan_send_cb(struct bt_l2cap_chan *chan, struct net_buf *buf,
				   bt_conn_tx_cb_t cb, void *user_data)
{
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

static void *setup(void)
{
	k_work_queue_start(&workq, workq_stack, K_THREAD_STACK_SIZEOF(workq_stack),
			   K_PRIO_COOP(8), NULL);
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
	k_sem_reset(&completed);
	zassert_ok(bt_avdtp_connect(&conn, &session));
	session.br_chan.tx.mtu = CONFIG_BT_L2CAP_TX_MTU;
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

ZTEST(avdtp, test_timeout_notifies_all_requests)
{
	const uint8_t signals[] = {
		BT_AVDTP_DISCOVER,
		BT_AVDTP_GET_ALL_CAPABILITIES,
		BT_AVDTP_GET_CONFIGURATION,
		BT_AVDTP_ABORT,
		BT_AVDTP_DELAYREPORT,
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

ZTEST_SUITE(avdtp, NULL, setup, before, after, NULL);
