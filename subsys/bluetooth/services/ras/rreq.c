/*
 * Copyright (c) 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Ranging Profile (RAP v1.0) client, Ranging Requester (RREQ) role, on-demand ranging data.
 *
 * bt_rreq_discover() finds the RAS service and reads RAS Features. bt_rreq_subscribe()
 * enables the Control Point, On-demand Ranging Data, Ranging Data Ready and Ranging Data
 * Overwritten characteristics. Every procedure announced by Ranging Data Ready is then fetched
 * automatically: Get Ranging Data, segment reassembly, Complete Ranging Data Response, ACK
 * Ranging Data. The body is passed to the application through the ranging_data callback.
 *
 * RAP timeouts: CONFIG_BT_RAS_RREQ_FIRST_SEG_TIMEOUT_MS for the first segment after Get, and
 * CONFIG_BT_RAS_RREQ_SEG_TIMEOUT_MS between segments and for the Control Point responses.
 *
 * Control Point writes are sent from a work item so the Bluetooth RX thread never waits for a
 * buffer.
 */

#include <errno.h>
#include <string.h>

#include <zephyr/bluetooth/att.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/services/ras.h>
#include <zephyr/bluetooth/uuid.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

#include "ras_internal.h"

LOG_MODULE_REGISTER(bt_ras_rreq, CONFIG_BT_RAS_LOG_LEVEL);

/* Delay before a Control Point write is retried when the stack is out of buffers */
#define RREQ_RETRY_MS 5

/* RAS Features bits known to this client, the others are RFU */
#define RREQ_FEAT_KNOWN                                                                            \
	(RAS_FEAT_REALTIME | RAS_FEAT_RETRIEVE_LOST | RAS_FEAT_ABORT | RAS_FEAT_FILTER)

enum rreq_chrc {
	CHRC_CP,
	CHRC_ONDEMAND,
	CHRC_READY,
	CHRC_OVERWRITTEN,
	CHRC_FEATURES,
	CHRC_NUM,
};

/* Characteristics with a CCC, subscribed in this order */
#define RREQ_NUM_SUBS CHRC_FEATURES

enum rreq_state {
	RREQ_IDLE,
	/* Get Ranging Data queued or sent, waiting for the first segment */
	RREQ_WAIT_FIRST,
	/* Receiving segments, waiting for more or for Complete Ranging Data Response */
	RREQ_RECEIVING,
	/* ACK Ranging Data queued or sent, waiting for the Response Code */
	RREQ_WAIT_ACK_RSP,
	/* Abort Operation queued or sent after a timeout, waiting for the Response Code */
	RREQ_WAIT_ABORT_RSP,
};

/* Discovery and subscription progress of a connection */
enum rreq_setup {
	SETUP_NONE,
	SETUP_DISCOVERING,
	SETUP_DISCOVERED,
	SETUP_SUBSCRIBING,
	SETUP_SUBSCRIBED,
	SETUP_UNSUBSCRIBING,
};

struct rreq_conn {
	struct bt_conn *conn;

	uint16_t svc_start;
	uint16_t svc_end;
	uint16_t handle[CHRC_NUM];
	uint8_t props[CHRC_NUM];
	/* RAS Features of the server, RFU bits cleared */
	uint32_t features;
	enum rreq_setup setup;
	/* Subscriptions held in the host, also the next one to subscribe */
	uint8_t sub_next;
	int unsub_err;

	struct bt_gatt_discover_params disc;
	struct bt_gatt_read_params read;
	struct bt_gatt_subscribe_params sub[RREQ_NUM_SUBS];
	struct bt_gatt_discover_params sub_disc;

	enum rreq_state state;
	uint16_t counter;
	/* Ranging Data Ready received during a transfer, fetched afterwards */
	bool pending_valid;
	uint16_t pending_counter;
	/* Complete Ranging Data Response received while segments are still missing */
	bool complete_rcvd;

	/* Control Point command waiting to be written */
	uint8_t cp_cmd[RAS_CP_GET_LEN];
	uint8_t cp_cmd_len;

	struct ras_reasm reasm;
	uint8_t buf[CONFIG_BT_RAS_RREQ_BUF_SIZE];

	struct k_work_delayable cp_work;
	struct k_work_delayable timeout_work;
};

static struct rreq_conn conns[CONFIG_BT_MAX_CONN];
static const struct bt_rreq_cb *rreq_cb;
static K_MUTEX_DEFINE(rreq_lock);

static const struct bt_uuid *const chrc_uuid[CHRC_NUM] = {
	[CHRC_CP] = BT_UUID_RAS_CP,
	[CHRC_ONDEMAND] = BT_UUID_RAS_ONDEMAND_RD,
	[CHRC_READY] = BT_UUID_RAS_RD_READY,
	[CHRC_OVERWRITTEN] = BT_UUID_RAS_RD_OVERWRITTEN,
	[CHRC_FEATURES] = BT_UUID_RAS_FEATURES,
};

static struct rreq_conn *conn_get(struct bt_conn *conn)
{
	uint8_t ci = bt_conn_index(conn);

	if (ci >= ARRAY_SIZE(conns) || conns[ci].conn != conn) {
		return NULL;
	}

	return &conns[ci];
}

static void conn_reset(struct rreq_conn *s)
{
	memset(s->handle, 0, sizeof(s->handle));
	memset(s->props, 0, sizeof(s->props));
	s->svc_start = 0;
	s->svc_end = 0;
	s->features = 0;
	s->setup = SETUP_NONE;
	s->sub_next = 0;
	s->state = RREQ_IDLE;
	s->pending_valid = false;
	s->complete_rcvd = false;
	s->cp_cmd_len = 0;
}

/* Callbacks to the application, called without rreq_lock held */

static void report_discovered(struct bt_conn *conn, int err, uint32_t features)
{
	if (rreq_cb != NULL && rreq_cb->discovered != NULL) {
		rreq_cb->discovered(conn, err, features);
	}
}

static void report_subscribed(struct bt_conn *conn, int err)
{
	if (rreq_cb != NULL && rreq_cb->subscribed != NULL) {
		rreq_cb->subscribed(conn, err);
	}
}

static void report_unsubscribed(struct bt_conn *conn, int err)
{
	if (rreq_cb != NULL && rreq_cb->unsubscribed != NULL) {
		rreq_cb->unsubscribed(conn, err);
	}
}

static void report_data(struct bt_conn *conn, uint16_t counter, const uint8_t *body, size_t len,
			int err)
{
	if (rreq_cb != NULL && rreq_cb->ranging_data != NULL) {
		rreq_cb->ranging_data(conn, counter, body, (uint16_t)len, err);
	}
}

/* Transfer state machine, called with rreq_lock held */

static void queue_cp(struct rreq_conn *s, const uint8_t *cmd, size_t len)
{
	memcpy(s->cp_cmd, cmd, len);
	s->cp_cmd_len = (uint8_t)len;
	(void)k_work_reschedule(&s->cp_work, K_NO_WAIT);
}

static void start_get(struct rreq_conn *s, uint16_t counter)
{
	uint8_t cmd[RAS_CP_GET_LEN];

	s->state = RREQ_WAIT_FIRST;
	s->complete_rcvd = false;
	s->counter = counter & RAS_RANGING_COUNTER_MASK;
	ras_reasm_init(&s->reasm, s->buf, sizeof(s->buf));
	queue_cp(s, cmd, ras_cp_encode_get(s->counter, cmd));
	(void)k_work_reschedule(&s->timeout_work, K_MSEC(CONFIG_BT_RAS_RREQ_FIRST_SEG_TIMEOUT_MS));
	LOG_DBG("Get %u", s->counter);
}

/* Ends the transfer; fetches the next announced procedure, if any */
static void xfer_done(struct rreq_conn *s)
{
	(void)k_work_cancel_delayable(&s->timeout_work);
	s->state = RREQ_IDLE;
	s->complete_rcvd = false;

	if (s->pending_valid) {
		s->pending_valid = false;
		start_get(s, s->pending_counter);
	}
}

/* Drops a Control Point command that was not written yet */
static void cp_drop(struct rreq_conn *s)
{
	s->cp_cmd_len = 0;
	(void)k_work_cancel_delayable(&s->cp_work);
}

/* Work items */

static void cp_work_handler(struct k_work *work)
{
	struct k_work_delayable *dw = k_work_delayable_from_work(work);
	struct rreq_conn *s = CONTAINER_OF(dw, struct rreq_conn, cp_work);
	int err;

	k_mutex_lock(&rreq_lock, K_FOREVER);
	if (s->conn == NULL || s->cp_cmd_len == 0U) {
		k_mutex_unlock(&rreq_lock);
		return;
	}

	err = bt_gatt_write_without_response_cb(s->conn, s->handle[CHRC_CP], s->cp_cmd,
						s->cp_cmd_len, false, NULL, NULL);
	if (err == -ENOMEM || err == -EAGAIN) {
		(void)k_work_reschedule(&s->cp_work, K_MSEC(RREQ_RETRY_MS));
	} else {
		if (err != 0) {
			LOG_WRN("Control Point write failed (%d)", err);
		}

		s->cp_cmd_len = 0;
	}
	k_mutex_unlock(&rreq_lock);
}

static void timeout_work_handler(struct k_work *work)
{
	struct k_work_delayable *dw = k_work_delayable_from_work(work);
	struct rreq_conn *s = CONTAINER_OF(dw, struct rreq_conn, timeout_work);
	struct bt_conn *conn = NULL;
	bool report = false;
	uint16_t counter;

	k_mutex_lock(&rreq_lock, K_FOREVER);
	if (s->conn != NULL && s->state != RREQ_IDLE) {
		/* The Get was written if it is no longer queued */
		bool get_sent = s->cp_cmd_len == 0U;

		LOG_WRN("ranging counter %u: timeout in state %d", s->counter, s->state);
		/* A missing ACK or Abort response does not invalidate the data already reported */
		report = s->state != RREQ_WAIT_ACK_RSP && s->state != RREQ_WAIT_ABORT_RSP;
		counter = s->counter;
		conn = bt_conn_ref(s->conn);
		if (report) {
			cp_drop(s);
		}

		if (report && get_sent && (s->features & RAS_FEAT_ABORT) != 0U) {
			uint8_t cmd = RAS_CP_ABORT_OPERATION;

			s->state = RREQ_WAIT_ABORT_RSP;
			queue_cp(s, &cmd, sizeof(cmd));
			(void)k_work_reschedule(&s->timeout_work,
						K_MSEC(CONFIG_BT_RAS_RREQ_SEG_TIMEOUT_MS));
		} else {
			xfer_done(s);
		}
	}
	k_mutex_unlock(&rreq_lock);

	if (conn != NULL) {
		if (report) {
			report_data(conn, counter, NULL, 0, -ETIMEDOUT);
		}

		bt_conn_unref(conn);
	}
}

/* Notifications and indications */

/* NULL data: the subscription ended; during subscribe the CCC was not found or not written */
static uint8_t sub_ended(struct bt_conn *conn, struct bt_gatt_subscribe_params *params)
{
	struct rreq_conn *s;
	bool report = false;

	k_mutex_lock(&rreq_lock, K_FOREVER);
	s = conn_get(conn);
	if (s != NULL && s->setup == SETUP_SUBSCRIBING && params == &s->sub[s->sub_next]) {
		LOG_WRN("subscription %u failed (no CCC)", s->sub_next);
		s->setup = SETUP_DISCOVERED;
		report = true;
	}
	k_mutex_unlock(&rreq_lock);

	if (report) {
		report_subscribed(conn, -ENOENT);
	}

	return BT_GATT_ITER_STOP;
}

/* Acknowledges the procedure and reports the body, releases rreq_lock */
static void complete_finish(struct bt_conn *conn, struct rreq_conn *s, uint16_t counter)
{
	uint8_t cmd[RAS_CP_ACK_LEN];
	size_t len;
	int err;

	s->complete_rcvd = false;

	/*
	 * Retrieve Lost Segments is not supported: an incomplete body is reported as an error.
	 * The data is acknowledged in both cases so the server can free it.
	 */
	err = ras_reasm_complete(&s->reasm) ? 0 : -EIO;
	len = (err == 0) ? ras_reasm_body_len(&s->reasm) : 0U;

	s->state = RREQ_WAIT_ACK_RSP;
	queue_cp(s, cmd, ras_cp_encode_ack(counter, cmd));
	(void)k_work_reschedule(&s->timeout_work, K_MSEC(CONFIG_BT_RAS_RREQ_SEG_TIMEOUT_MS));
	k_mutex_unlock(&rreq_lock);

	if (err != 0) {
		LOG_WRN("ranging counter %u: segments missing", counter);
	}

	/*
	 * s->buf is not written again before the next Get, which can only start after the ACK
	 * response, so the body stays valid during the callback.
	 */
	report_data(conn, counter, (err == 0) ? s->buf : NULL, len, err);
}

static uint8_t ondemand_notify(struct bt_conn *conn, struct bt_gatt_subscribe_params *params,
			       const void *data, uint16_t length)
{
	struct rreq_conn *s;
	int err;

	if (data == NULL) {
		return sub_ended(conn, params);
	}

	k_mutex_lock(&rreq_lock, K_FOREVER);
	s = conn_get(conn);
	if (s == NULL || (s->state != RREQ_WAIT_FIRST && s->state != RREQ_RECEIVING)) {
		k_mutex_unlock(&rreq_lock);
		return BT_GATT_ITER_CONTINUE;
	}

	err = ras_reasm_add(&s->reasm, data, length);
	if (err == 0) {
		s->state = RREQ_RECEIVING;
		(void)k_work_reschedule(&s->timeout_work,
					K_MSEC(CONFIG_BT_RAS_RREQ_SEG_TIMEOUT_MS));
	} else if (err != -EALREADY) {
		LOG_WRN("segment dropped (%d)", err);
	}

	/* The segments that the Complete Ranging Data Response overtook have arrived */
	if (s->complete_rcvd && ras_reasm_complete(&s->reasm)) {
		complete_finish(conn, s, s->counter);
	} else {
		k_mutex_unlock(&rreq_lock);
	}

	return BT_GATT_ITER_CONTINUE;
}

static void handle_complete(struct bt_conn *conn, struct rreq_conn *s, uint16_t counter)
{
	if (s->state != RREQ_RECEIVING && s->state != RREQ_WAIT_FIRST) {
		k_mutex_unlock(&rreq_lock);
		return;
	}

	if (counter != s->counter) {
		LOG_WRN("Complete for counter %u, expected %u", counter, s->counter);
		k_mutex_unlock(&rreq_lock);
		return;
	}

	/*
	 * With EATT the response can overtake the last segments. Indications are confirmed, so
	 * the missing segments are awaited until the segment timeout (RAP 4.5.2.1).
	 */
	if (!ras_reasm_complete(&s->reasm) && IS_ENABLED(CONFIG_BT_EATT) &&
	    s->sub[CHRC_ONDEMAND].value == BT_GATT_CCC_INDICATE && bt_eatt_count(conn) > 0U) {
		s->complete_rcvd = true;
		(void)k_work_reschedule(&s->timeout_work,
					K_MSEC(CONFIG_BT_RAS_RREQ_SEG_TIMEOUT_MS));
		k_mutex_unlock(&rreq_lock);
		return;
	}

	complete_finish(conn, s, counter);
}

/* Error reported for a Response Code that ends a Get */
static int rsp_code_err(uint8_t code)
{
	switch (code) {
	case RAS_RSP_PROCEDURE_NOT_COMPLETED:
		return -EAGAIN;
	case RAS_RSP_NO_RECORDS_FOUND:
		return -ENOENT;
	default:
		/* The other error codes need the link to be closed */
		return -EPROTO;
	}
}

static void handle_rsp_code(struct bt_conn *conn, struct rreq_conn *s, uint8_t code)
{
	enum rreq_state state = s->state;
	uint16_t counter = s->counter;

	if (state == RREQ_IDLE) {
		k_mutex_unlock(&rreq_lock);
		return;
	}

	/* An RFU Response Code is ignored, the procedure goes on */
	if (code == 0x00U || code > RAS_RSP_NO_RECORDS_FOUND) {
		LOG_WRN("RFU Response Code 0x%02x ignored", code);
		k_mutex_unlock(&rreq_lock);
		return;
	}

	if ((state == RREQ_WAIT_ACK_RSP || state == RREQ_WAIT_ABORT_RSP) &&
	    code != RAS_RSP_SUCCESS) {
		LOG_WRN("%s of %u answered with 0x%02x",
			(state == RREQ_WAIT_ACK_RSP) ? "ACK" : "Abort", counter, code);
	}

	xfer_done(s);
	k_mutex_unlock(&rreq_lock);

	if (state != RREQ_WAIT_ACK_RSP && state != RREQ_WAIT_ABORT_RSP) {
		/* A Response Code instead of the data: the Get failed */
		LOG_WRN("Get %u answered with 0x%02x", counter, code);
		report_data(conn, counter, NULL, 0, rsp_code_err(code));
	}
}

static uint8_t cp_indicate(struct bt_conn *conn, struct bt_gatt_subscribe_params *params,
			   const void *data, uint16_t length)
{
	const uint8_t *p = data;
	struct rreq_conn *s;

	if (data == NULL) {
		return sub_ended(conn, params);
	}

	k_mutex_lock(&rreq_lock, K_FOREVER);
	s = conn_get(conn);
	if (s == NULL || length < 1U) {
		k_mutex_unlock(&rreq_lock);
		return BT_GATT_ITER_CONTINUE;
	}

	/* The handlers release rreq_lock */
	if (p[0] == RAS_CP_RSP_COMPLETE_RANGING_DATA && length == RAS_CP_COMPLETE_LEN) {
		handle_complete(conn, s, sys_get_le16(&p[1]) & RAS_RANGING_COUNTER_MASK);
	} else if (p[0] == RAS_CP_RSP_CODE && length == RAS_CP_RSP_CODE_LEN) {
		handle_rsp_code(conn, s, p[1]);
	} else {
		LOG_WRN("unexpected Control Point indication 0x%02x (%u bytes)", p[0], length);
		k_mutex_unlock(&rreq_lock);
	}

	return BT_GATT_ITER_CONTINUE;
}

static uint8_t ready_indicate(struct bt_conn *conn, struct bt_gatt_subscribe_params *params,
			      const void *data, uint16_t length)
{
	struct rreq_conn *s;
	uint16_t counter;

	if (data == NULL) {
		return sub_ended(conn, params);
	}

	if (length != sizeof(uint16_t)) {
		return BT_GATT_ITER_CONTINUE;
	}

	counter = sys_get_le16(data) & RAS_RANGING_COUNTER_MASK;

	k_mutex_lock(&rreq_lock, K_FOREVER);
	s = conn_get(conn);
	if (s != NULL && s->setup == SETUP_SUBSCRIBED) {
		LOG_DBG("ranging counter %u ready", counter);
		if (s->state == RREQ_IDLE) {
			start_get(s, counter);
		} else {
			/* Only the latest announced procedure is kept */
			s->pending_valid = true;
			s->pending_counter = counter;
		}
	}
	k_mutex_unlock(&rreq_lock);

	return BT_GATT_ITER_CONTINUE;
}

static uint8_t overwritten_indicate(struct bt_conn *conn, struct bt_gatt_subscribe_params *params,
				    const void *data, uint16_t length)
{
	struct rreq_conn *s;
	uint16_t counter;

	if (data == NULL) {
		return sub_ended(conn, params);
	}

	if (length != sizeof(uint16_t)) {
		return BT_GATT_ITER_CONTINUE;
	}

	counter = sys_get_le16(data) & RAS_RANGING_COUNTER_MASK;

	k_mutex_lock(&rreq_lock, K_FOREVER);
	s = conn_get(conn);
	if (s != NULL && s->pending_valid && s->pending_counter == counter) {
		s->pending_valid = false;
	}
	k_mutex_unlock(&rreq_lock);

	LOG_DBG("ranging counter %u overwritten", counter);
	if (s != NULL && rreq_cb != NULL && rreq_cb->overwritten != NULL) {
		rreq_cb->overwritten(conn, counter);
	}

	return BT_GATT_ITER_CONTINUE;
}

static const bt_gatt_notify_func_t sub_func[RREQ_NUM_SUBS] = {
	[CHRC_CP] = cp_indicate,
	[CHRC_ONDEMAND] = ondemand_notify,
	[CHRC_READY] = ready_indicate,
	[CHRC_OVERWRITTEN] = overwritten_indicate,
};

/* Subscription */

static int subscribe_next(struct rreq_conn *s);

/* Unsubscribes in the reverse order, the next one after a CCC write completed */
static void unsubscribe_cb(struct bt_conn *conn, struct rreq_conn *s, uint8_t err)
{
	int ret;

	if (err != 0U) {
		LOG_WRN("unsubscription %u failed (ATT error 0x%02x)", s->sub_next - 1U, err);
		s->unsub_err = -EIO;
	}

	s->sub_next--;
	/* On error the remaining ones stay subscribed, a new call continues from there */
	ret = (s->sub_next > 0U) ? bt_gatt_unsubscribe(conn, &s->sub[s->sub_next - 1U]) : 0;

	if (s->sub_next == 0U || ret != 0) {
		ret = (ret != 0) ? ret : s->unsub_err;
		s->setup = SETUP_DISCOVERED;
		k_mutex_unlock(&rreq_lock);
		report_unsubscribed(conn, ret);
		return;
	}

	k_mutex_unlock(&rreq_lock);
}

static void subscribe_cb(struct bt_conn *conn, uint8_t err, struct bt_gatt_subscribe_params *params)
{
	struct rreq_conn *s;
	int ret = 0;
	bool done = false;

	ARG_UNUSED(params);

	k_mutex_lock(&rreq_lock, K_FOREVER);
	s = conn_get(conn);
	if (s == NULL) {
		k_mutex_unlock(&rreq_lock);
		return;
	}

	/* Releases rreq_lock */
	if (s->setup == SETUP_UNSUBSCRIBING) {
		unsubscribe_cb(conn, s, err);
		return;
	}

	if (err != 0U) {
		LOG_WRN("subscription %u failed (ATT error 0x%02x)", s->sub_next, err);
		ret = -EIO;
		done = true;
	} else {
		s->sub_next++;
		if (s->sub_next >= RREQ_NUM_SUBS) {
			done = true;
		} else {
			ret = subscribe_next(s);
			done = ret != 0;
		}
	}

	if (done) {
		/* On error the first sub_next ones stay subscribed, unsubscribe removes them */
		s->setup = (ret == 0) ? SETUP_SUBSCRIBED : SETUP_DISCOVERED;
	}
	k_mutex_unlock(&rreq_lock);

	if (done) {
		report_subscribed(conn, ret);
	}
}

static int subscribe_next(struct rreq_conn *s)
{
	struct bt_gatt_subscribe_params *p = &s->sub[s->sub_next];
	uint8_t props = s->props[s->sub_next];

	memset(p, 0, sizeof(*p));
	p->notify = sub_func[s->sub_next];
	p->subscribe = subscribe_cb;
	p->value_handle = s->handle[s->sub_next];
	p->ccc_handle = BT_GATT_AUTO_DISCOVER_CCC_HANDLE;
	p->end_handle = s->svc_end;
	p->disc_params = &s->sub_disc;
	atomic_set_bit(p->flags, BT_GATT_SUBSCRIBE_FLAG_VOLATILE);

	if (s->sub_next == CHRC_CP) {
		p->value = BT_GATT_CCC_INDICATE;
	} else {
		/* Notify by default, indicate if preferred or the only one supported */
		bool notify = (props & BT_GATT_CHRC_NOTIFY) != 0U;
		bool indicate = (props & BT_GATT_CHRC_INDICATE) != 0U;

		if (indicate && (IS_ENABLED(CONFIG_BT_RAS_RREQ_PREFER_INDICATE) || !notify)) {
			p->value = BT_GATT_CCC_INDICATE;
		} else {
			p->value = BT_GATT_CCC_NOTIFY;
		}
	}

	return bt_gatt_subscribe(s->conn, p);
}

/* Discovery */

static uint8_t features_read_cb(struct bt_conn *conn, uint8_t err,
				struct bt_gatt_read_params *params, const void *data,
				uint16_t length)
{
	struct rreq_conn *s;
	uint32_t features = 0;
	int ret = 0;

	ARG_UNUSED(params);

	if (err != 0U) {
		LOG_WRN("Features read failed (ATT error 0x%02x)", err);
		ret = -EIO;
	} else if (data != NULL && length >= sizeof(uint32_t)) {
		features = sys_get_le32(data) & RREQ_FEAT_KNOWN;
	} else {
		ret = -EINVAL;
	}

	k_mutex_lock(&rreq_lock, K_FOREVER);
	s = conn_get(conn);
	if (s != NULL) {
		s->setup = (ret == 0) ? SETUP_DISCOVERED : SETUP_NONE;
		if (ret == 0) {
			s->features = features;
		}
	}
	k_mutex_unlock(&rreq_lock);

	report_discovered(conn, ret, features);

	return BT_GATT_ITER_STOP;
}

static int read_features(struct rreq_conn *s)
{
	memset(&s->read, 0, sizeof(s->read));
	s->read.func = features_read_cb;
	s->read.handle_count = 1;
	s->read.single.handle = s->handle[CHRC_FEATURES];
	s->read.single.offset = 0;

	return bt_gatt_read(s->conn, &s->read);
}

static uint8_t discover_cb(struct bt_conn *conn, const struct bt_gatt_attr *attr,
			   struct bt_gatt_discover_params *params)
{
	struct rreq_conn *s;
	int err = 0;

	k_mutex_lock(&rreq_lock, K_FOREVER);
	s = conn_get(conn);
	if (s == NULL) {
		k_mutex_unlock(&rreq_lock);
		return BT_GATT_ITER_STOP;
	}

	if (params->type == BT_GATT_DISCOVER_PRIMARY) {
		if (attr == NULL) {
			err = -ENOENT;
			goto fail;
		}

		const struct bt_gatt_service_val *svc = attr->user_data;

		s->svc_start = attr->handle;
		s->svc_end = svc->end_handle;

		if (s->svc_end <= s->svc_start) {
			err = -ENOENT;
			goto fail;
		}

		params->uuid = NULL;
		params->start_handle = s->svc_start + 1U;
		params->end_handle = s->svc_end;
		params->type = BT_GATT_DISCOVER_CHARACTERISTIC;
		err = bt_gatt_discover(conn, params);
		if (err != 0) {
			goto fail;
		}

		k_mutex_unlock(&rreq_lock);
		return BT_GATT_ITER_STOP;
	}

	if (attr != NULL) {
		const struct bt_gatt_chrc *chrc = attr->user_data;

		for (int i = 0; i < CHRC_NUM; i++) {
			if (bt_uuid_cmp(chrc->uuid, chrc_uuid[i]) == 0) {
				s->handle[i] = chrc->value_handle;
				s->props[i] = chrc->properties;
			}
		}

		k_mutex_unlock(&rreq_lock);
		return BT_GATT_ITER_CONTINUE;
	}

	/* End of the characteristic discovery: every mandatory characteristic must be there */
	for (int i = 0; i < CHRC_NUM; i++) {
		if (s->handle[i] == 0U) {
			LOG_WRN("RAS characteristic %d not found", i);
			err = -ENOENT;
			goto fail;
		}
	}

	err = read_features(s);
	if (err != 0) {
		goto fail;
	}

	k_mutex_unlock(&rreq_lock);
	return BT_GATT_ITER_STOP;

fail:
	s->setup = SETUP_NONE;
	k_mutex_unlock(&rreq_lock);
	report_discovered(conn, err, 0);

	return BT_GATT_ITER_STOP;
}

/* Connection events */

static void rreq_disconnected(struct bt_conn *conn, uint8_t reason)
{
	struct rreq_conn *s;

	ARG_UNUSED(reason);

	k_mutex_lock(&rreq_lock, K_FOREVER);
	s = conn_get(conn);
	if (s != NULL) {
		(void)k_work_cancel_delayable(&s->cp_work);
		(void)k_work_cancel_delayable(&s->timeout_work);
		conn_reset(s);
		bt_conn_unref(s->conn);
		s->conn = NULL;
	}
	k_mutex_unlock(&rreq_lock);
}

BT_CONN_CB_DEFINE(bt_ras_rreq_conn_cb) = {
	.disconnected = rreq_disconnected,
};

/* Public API */

int bt_rreq_cb_register(const struct bt_rreq_cb *cb)
{
	if (cb == NULL) {
		return -EINVAL;
	}

	if (rreq_cb != NULL) {
		return -EALREADY;
	}

	rreq_cb = cb;

	return 0;
}

int bt_rreq_discover(struct bt_conn *conn)
{
	struct rreq_conn *s;
	bool new_ref;
	uint8_t ci;
	int err;

	if (conn == NULL) {
		return -EINVAL;
	}

	ci = bt_conn_index(conn);
	if (ci >= ARRAY_SIZE(conns)) {
		return -EINVAL;
	}

	k_mutex_lock(&rreq_lock, K_FOREVER);
	s = &conns[ci];
	if (s->conn != NULL && s->conn != conn) {
		k_mutex_unlock(&rreq_lock);
		return -EINVAL;
	}

	if (s->setup == SETUP_DISCOVERING || s->setup == SETUP_SUBSCRIBING ||
	    s->setup == SETUP_UNSUBSCRIBING) {
		k_mutex_unlock(&rreq_lock);
		return -EBUSY;
	}

	/* The subscription parameters are still held by the host */
	if (s->sub_next != 0U) {
		k_mutex_unlock(&rreq_lock);
		return -EALREADY;
	}

	new_ref = s->conn == NULL;
	if (new_ref) {
		s->conn = bt_conn_ref(conn);
	}

	conn_reset(s);

	memset(&s->disc, 0, sizeof(s->disc));
	s->disc.uuid = BT_UUID_RAS;
	s->disc.func = discover_cb;
	s->disc.start_handle = BT_ATT_FIRST_ATTRIBUTE_HANDLE;
	s->disc.end_handle = BT_ATT_LAST_ATTRIBUTE_HANDLE;
	s->disc.type = BT_GATT_DISCOVER_PRIMARY;

	err = bt_gatt_discover(conn, &s->disc);
	if (err == 0) {
		s->setup = SETUP_DISCOVERING;
	} else if (new_ref) {
		/* Not started: no disconnected callback will release it */
		bt_conn_unref(s->conn);
		s->conn = NULL;
	}
	k_mutex_unlock(&rreq_lock);

	return err;
}

int bt_rreq_subscribe(struct bt_conn *conn)
{
	struct rreq_conn *s;
	int err;

	if (conn == NULL) {
		return -EINVAL;
	}

	k_mutex_lock(&rreq_lock, K_FOREVER);
	s = conn_get(conn);
	if (s == NULL || s->setup == SETUP_NONE || s->setup == SETUP_DISCOVERING) {
		k_mutex_unlock(&rreq_lock);
		return -ENOTCONN;
	}

	if (s->setup == SETUP_SUBSCRIBING || s->setup == SETUP_UNSUBSCRIBING) {
		k_mutex_unlock(&rreq_lock);
		return -EBUSY;
	}

	if (s->setup == SETUP_SUBSCRIBED || s->sub_next != 0U) {
		k_mutex_unlock(&rreq_lock);
		return -EALREADY;
	}

	err = subscribe_next(s);
	if (err == 0) {
		s->setup = SETUP_SUBSCRIBING;
	}
	k_mutex_unlock(&rreq_lock);

	return err;
}

int bt_rreq_unsubscribe(struct bt_conn *conn)
{
	struct rreq_conn *s;
	int err;

	if (conn == NULL) {
		return -EINVAL;
	}

	k_mutex_lock(&rreq_lock, K_FOREVER);
	s = conn_get(conn);
	if (s == NULL) {
		err = -ENOTCONN;
	} else if (s->setup == SETUP_SUBSCRIBING || s->setup == SETUP_UNSUBSCRIBING ||
		   s->state != RREQ_IDLE) {
		err = -EBUSY;
	} else if (s->sub_next == 0U) {
		err = -EALREADY;
	} else {
		err = bt_gatt_unsubscribe(conn, &s->sub[s->sub_next - 1U]);
		if (err == 0) {
			/* No new transfer starts from now on */
			s->pending_valid = false;
			s->setup = SETUP_UNSUBSCRIBING;
			s->unsub_err = 0;
		}
	}
	k_mutex_unlock(&rreq_lock);

	return err;
}

int bt_rreq_get(struct bt_conn *conn, uint16_t ranging_counter)
{
	struct rreq_conn *s;
	int err = 0;

	if (conn == NULL) {
		return -EINVAL;
	}

	k_mutex_lock(&rreq_lock, K_FOREVER);
	s = conn_get(conn);
	if (s == NULL || s->setup != SETUP_SUBSCRIBED) {
		err = -ENOTCONN;
	} else if (s->state != RREQ_IDLE) {
		err = -EBUSY;
	} else {
		start_get(s, ranging_counter);
	}
	k_mutex_unlock(&rreq_lock);

	return err;
}

static int bt_ras_rreq_init(void)
{
	for (int i = 0; i < ARRAY_SIZE(conns); i++) {
		k_work_init_delayable(&conns[i].cp_work, cp_work_handler);
		k_work_init_delayable(&conns[i].timeout_work, timeout_work_handler);
		conn_reset(&conns[i]);
	}

	return 0;
}

SYS_INIT(bt_ras_rreq_init, APPLICATION, CONFIG_APPLICATION_INIT_PRIORITY);
