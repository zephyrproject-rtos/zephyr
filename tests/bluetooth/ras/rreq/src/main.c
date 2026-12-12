/*
 * Copyright (c) 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Unit tests of the RAS client (subsys/bluetooth/services/ras/rreq.c): discovery, RAS
 * Features read, subscription, unsubscription and On-demand transfer timeouts.
 */

#include <errno.h>
#include <string.h>

#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/services/ras.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/iterable_sections.h>
#include <zephyr/ztest.h>

#include "ras_internal.h"
#include "kernel_mocks.h"
#include "mocks.h"

#define REASON_REMOTE_USER_TERM 0x13

/* Value handles of the simulated server */
#define H_ONDEMAND 0x14
#define H_CP       0x17
#define H_READY    0x1A

struct cb_stats {
	unsigned int discovered;
	int discovered_err;
	uint32_t features;
	unsigned int subscribed;
	int subscribed_err;
	unsigned int unsubscribed;
	int unsubscribed_err;
	unsigned int data;
	uint16_t data_counter;
	int data_err;
};

static struct cb_stats cb_log;

static void discovered(struct bt_conn *conn, int err, uint32_t features)
{
	ARG_UNUSED(conn);

	cb_log.discovered++;
	cb_log.discovered_err = err;
	cb_log.features = features;
}

static void subscribed(struct bt_conn *conn, int err)
{
	ARG_UNUSED(conn);

	cb_log.subscribed++;
	cb_log.subscribed_err = err;
}

static void unsubscribed(struct bt_conn *conn, int err)
{
	ARG_UNUSED(conn);

	cb_log.unsubscribed++;
	cb_log.unsubscribed_err = err;
}

static void ranging_data(struct bt_conn *conn, uint16_t ranging_counter, const uint8_t *body,
			 uint16_t len, int err)
{
	ARG_UNUSED(conn);
	ARG_UNUSED(body);
	ARG_UNUSED(len);

	cb_log.data++;
	cb_log.data_counter = ranging_counter;
	cb_log.data_err = err;
}

static const struct bt_rreq_cb rreq_cb = {
	.discovered = discovered,
	.subscribed = subscribed,
	.unsubscribed = unsubscribed,
	.ranging_data = ranging_data,
};

static void disconnect(uint8_t ci)
{
	mock_disconnect(ci);

	STRUCT_SECTION_FOREACH(bt_conn_cb, cb) {
		if (cb->disconnected != NULL) {
			cb->disconnected(&mock_conns[ci], REASON_REMOTE_USER_TERM);
		}
	}
}

static void set_features(uint32_t features)
{
	sys_put_le32(features, mock_srv.features);
}

/* Discover RAS on connection 0 and return the discovered() result */
static int discover(void)
{
	memset(&cb_log, 0, sizeof(cb_log));
	zassert_ok(bt_rreq_discover(&mock_conns[0]));
	mock_run();
	zassert_equal(cb_log.discovered, 1U, "discovered() called %u times", cb_log.discovered);

	return cb_log.discovered_err;
}

static void *setup(void)
{
	zassert_ok(uut_init());
	zassert_ok(bt_rreq_cb_register(&rreq_cb));

	return NULL;
}

static void before(void *f)
{
	ARG_UNUSED(f);

	mock_kernel_reset();
	mock_reset();
	memset(&cb_log, 0, sizeof(cb_log));
}

static void after(void *f)
{
	ARG_UNUSED(f);

	disconnect(0);
	disconnect(1);
}

/* Discovery and subscription against a complete RAS */
ZTEST(ras_rreq, test_discover_subscribe)
{
	static const struct mock_ccc_write expected[] = {
		{0x17, 0x18, BT_GATT_CCC_INDICATE},
		{0x14, 0x15, BT_GATT_CCC_NOTIFY},
		{0x1A, 0x1B, BT_GATT_CCC_INDICATE},
		{0x1D, 0x1E, BT_GATT_CCC_INDICATE},
	};

	set_features(RAS_FEAT_ABORT);
	zassert_ok(discover());
	zassert_equal(cb_log.features, RAS_FEAT_ABORT);

	zassert_ok(bt_rreq_subscribe(&mock_conns[0]));
	mock_run();
	zassert_equal(cb_log.subscribed, 1U);
	zassert_ok(cb_log.subscribed_err);
	zassert_equal(mock_ccc_count, ARRAY_SIZE(expected));
	zassert_mem_equal(mock_ccc_log, expected, sizeof(expected));

	zassert_equal(bt_rreq_subscribe(&mock_conns[0]), -EALREADY);
}

/* Every defined RAS Features bit is passed on, the RFU bits are cleared */
ZTEST(ras_rreq, test_features_rfu_cleared)
{
	set_features(0xFFFFFFFFU);
	zassert_ok(discover());
	zassert_equal(cb_log.features,
		      RAS_FEAT_REALTIME | RAS_FEAT_RETRIEVE_LOST | RAS_FEAT_ABORT | RAS_FEAT_FILTER,
		      "features 0x%08x", cb_log.features);

	set_features(0xFFFFFFF0U);
	zassert_ok(discover());
	zassert_equal(cb_log.features, 0U, "features 0x%08x", cb_log.features);
}

/* A value longer than 4 octets: only the first 4 are the RAS Features */
ZTEST(ras_rreq, test_features_long_value)
{
	set_features(RAS_FEAT_RETRIEVE_LOST);
	mock_srv.features[4] = 0xFF;
	mock_srv.features_len = 6;
	zassert_ok(discover());
	zassert_equal(cb_log.features, RAS_FEAT_RETRIEVE_LOST);
}

/* Features read errors are reported and nothing is kept */
ZTEST(ras_rreq, test_features_read_errors)
{
	set_features(RAS_FEAT_FILTER);
	mock_srv.features_len = 0;
	zassert_equal(discover(), -EINVAL);
	zassert_equal(cb_log.features, 0U);

	mock_srv.features_len = 2;
	zassert_equal(discover(), -EINVAL);
	zassert_equal(cb_log.features, 0U);
	zassert_equal(bt_rreq_subscribe(&mock_conns[0]), -ENOTCONN);

	mock_srv.features_len = 4;
	mock_srv.features_err = BT_ATT_ERR_INSUFFICIENT_ENCRYPTION;
	zassert_equal(discover(), -EIO);
	zassert_equal(cb_log.features, 0U);
	zassert_equal(bt_rreq_subscribe(&mock_conns[0]), -ENOTCONN);
}

/* A new discovery replaces the stored value, also after a failed read */
ZTEST(ras_rreq, test_features_rediscover)
{
	set_features(RAS_FEAT_REALTIME | RAS_FEAT_ABORT);
	zassert_ok(discover());

	mock_srv.features_err = BT_ATT_ERR_UNLIKELY;
	zassert_equal(discover(), -EIO);

	mock_srv.features_err = 0;
	set_features(RAS_FEAT_FILTER);
	zassert_ok(discover());
	zassert_equal(cb_log.features, RAS_FEAT_FILTER);
}

/* The stored value does not survive a disconnection */
ZTEST(ras_rreq, test_features_cleared_on_disconnect)
{
	set_features(RAS_FEAT_REALTIME);
	zassert_ok(discover());

	disconnect(0);
	mock_reset();
	zassert_equal(bt_rreq_subscribe(&mock_conns[0]), -ENOTCONN);

	set_features(0);
	zassert_ok(discover());
	zassert_equal(cb_log.features, 0U);
}

/* A discovery that cannot start releases the connection reference */
ZTEST(ras_rreq, test_discover_link_down)
{
	disconnect(0);
	mock_conns[0].refs = 0;

	zassert_equal(bt_rreq_discover(&mock_conns[0]), -ENOTCONN);
	zassert_equal(mock_conns[0].refs, 0, "refs %d", mock_conns[0].refs);

	mock_reset();
	zassert_ok(discover());
	zassert_equal(mock_conns[0].refs, 1, "refs %d", mock_conns[0].refs);
}

/* The service is missing, has no room for characteristics or misses a mandatory one */
ZTEST(ras_rreq, test_discover_missing)
{
	mock_srv.svc_start = 0;
	zassert_equal(discover(), -ENOENT);

	mock_reset();
	mock_srv.chrc_count--;
	zassert_equal(discover(), -ENOENT);

	mock_reset();
	mock_srv.svc_end = mock_srv.svc_start;
	zassert_equal(discover(), -ENOENT);
}

/* Additional and vendor-specific characteristics are ignored */
ZTEST(ras_rreq, test_discover_extra_chrc)
{
	mock_srv.svc_end = 0x24;
	mock_srv.chrc[mock_srv.chrc_count++] =
		(struct mock_chrc){BT_UUID_RAS_REALTIME_RD_VAL, 0x1F, 0x20, 0x21,
				   BT_GATT_CHRC_NOTIFY | BT_GATT_CHRC_INDICATE};
	mock_srv.chrc[mock_srv.chrc_count++] =
		(struct mock_chrc){0xFFF0, 0x22, 0x23, 0x24, BT_GATT_CHRC_NOTIFY};
	zassert_ok(discover());
}

/* A CCC write error is reported */
ZTEST(ras_rreq, test_subscribe_ccc_error)
{
	zassert_ok(discover());
	mock_srv.chrc[3].ccc_err = BT_ATT_ERR_CCC_IMPROPER_CONF;

	zassert_ok(bt_rreq_subscribe(&mock_conns[0]));
	mock_run();
	zassert_equal(cb_log.subscribed, 1U);
	zassert_equal(cb_log.subscribed_err, -EIO);
	zassert_equal(mock_ccc_count, 3U);
}

/* A missing CCC ends the subscription with -ENOENT, the enabled CCCs can be removed */
ZTEST(ras_rreq, test_subscribe_ccc_missing)
{
	zassert_ok(discover());
	/* Overwritten is subscribed last, nothing follows its value handle */
	mock_srv.chrc[4].ccc = 0;

	zassert_ok(bt_rreq_subscribe(&mock_conns[0]));
	mock_run();
	zassert_equal(cb_log.subscribed, 1U);
	zassert_equal(cb_log.subscribed_err, -ENOENT);
	zassert_equal(mock_ccc_count, 3U);
	zassert_equal(bt_rreq_subscribe(&mock_conns[0]), -EALREADY);

	zassert_ok(bt_rreq_unsubscribe(&mock_conns[0]));
	mock_run();
	zassert_equal(cb_log.unsubscribed, 1U);
	zassert_ok(cb_log.unsubscribed_err);
	zassert_equal(mock_ccc_count, 6U);
	zassert_ok(discover());
}

/* Discover and subscribe on connection 0, then announce a procedure: the client writes Get */
static void ready(uint32_t features, uint16_t counter)
{
	uint8_t val[2];

	set_features(features);
	zassert_ok(discover());
	zassert_ok(bt_rreq_subscribe(&mock_conns[0]));
	mock_run();
	zassert_ok(cb_log.subscribed_err);

	sys_put_le16(counter, val);
	mock_notify(0, H_READY, val, sizeof(val));
	mock_kernel_advance_ms(0);
}

static void expect_cp(size_t i, const uint8_t *data, uint16_t len)
{
	zassert_true(i < mock_cp_count, "CP write %zu missing (%zu)", i, mock_cp_count);
	zassert_equal(mock_cp_log[i].len, len);
	zassert_mem_equal(mock_cp_log[i].data, data, len);
}

static void rsp_code(uint8_t code)
{
	const uint8_t rsp[] = {RAS_CP_RSP_CODE, code};

	mock_notify(0, H_CP, rsp, sizeof(rsp));
	mock_kernel_advance_ms(0);
}

static const uint8_t get_5[] = {RAS_CP_GET_RANGING_DATA, 0x05, 0x00};
static const uint8_t ack_5[] = {RAS_CP_ACK_RANGING_DATA, 0x05, 0x00};
static const uint8_t abort_op[] = {RAS_CP_ABORT_OPERATION};

/* RFU Response Codes and an unrequested Complete Lost Segment Response are ignored */
ZTEST(ras_rreq, test_rsp_code_rfu_ignored)
{
	static const uint8_t seg[] = {RAS_SEG_FIRST | RAS_SEG_LAST, 0xAA, 0xBB};
	static const uint8_t lost[] = {RAS_CP_RSP_COMPLETE_LOST_SEGMENT, 0x05, 0x00, 0x00, 0x00};
	static const uint8_t complete[] = {RAS_CP_RSP_COMPLETE_RANGING_DATA, 0x05, 0x00};

	ready(0, 5);
	expect_cp(0, get_5, sizeof(get_5));

	mock_notify(0, H_CP, lost, sizeof(lost));
	rsp_code(0x00);
	mock_notify(0, H_ONDEMAND, seg, sizeof(seg));
	rsp_code(0x09);
	rsp_code(0xFF);
	zassert_equal(cb_log.data, 0U, "transfer ended by an RFU Response Code");

	mock_notify(0, H_CP, complete, sizeof(complete));
	mock_kernel_advance_ms(0);
	zassert_equal(cb_log.data, 1U);
	zassert_ok(cb_log.data_err);
	expect_cp(1, ack_5, sizeof(ack_5));

	/* Also ignored while the ACK response is awaited */
	rsp_code(0x0A);
	zassert_equal(bt_rreq_get(&mock_conns[0], 5), -EBUSY);
	rsp_code(RAS_RSP_SUCCESS);
	zassert_ok(bt_rreq_get(&mock_conns[0], 5));
}

/* A Response Code that ends the Get is reported by class */
ZTEST(ras_rreq, test_rsp_code_classes)
{
	static const struct {
		uint8_t code;
		int err;
	} cases[] = {
		{RAS_RSP_PROCEDURE_NOT_COMPLETED, -EAGAIN},
		{RAS_RSP_NO_RECORDS_FOUND, -ENOENT},
		{RAS_RSP_OP_CODE_NOT_SUPPORTED, -EPROTO},
		{RAS_RSP_INVALID_PARAMETER, -EPROTO},
		{RAS_RSP_SERVER_BUSY, -EPROTO},
		{RAS_RSP_SUCCESS, -EPROTO},
	};

	ready(0, 5);

	for (size_t i = 0; i < ARRAY_SIZE(cases); i++) {
		cb_log.data = 0;
		rsp_code(cases[i].code);
		zassert_equal(cb_log.data, 1U, "code 0x%02x", cases[i].code);
		zassert_equal(cb_log.data_err, cases[i].err, "code 0x%02x", cases[i].code);
		zassert_ok(bt_rreq_get(&mock_conns[0], 5));
		mock_kernel_advance_ms(0);
	}
}

/* No segment after Get: Abort is written when the server supports it, then idle again */
ZTEST(ras_rreq, test_first_segment_timeout_abort)
{
	ready(RAS_FEAT_ABORT, 5);
	expect_cp(0, get_5, sizeof(get_5));

	mock_kernel_advance_ms(CONFIG_BT_RAS_RREQ_FIRST_SEG_TIMEOUT_MS);
	zassert_equal(cb_log.data, 1U);
	zassert_equal(cb_log.data_err, -ETIMEDOUT);
	if (IS_ENABLED(CONFIG_BT_RAS_FEAT_ABORT)) {
		zassert_equal(mock_cp_count, 2U);
		expect_cp(1, abort_op, sizeof(abort_op));
		zassert_equal(bt_rreq_get(&mock_conns[0], 5), -EBUSY);
		rsp_code(RAS_RSP_SUCCESS);
		zassert_equal(cb_log.data, 1U);
	} else {
		zassert_equal(mock_cp_count, 1U);
	}

	zassert_ok(bt_rreq_get(&mock_conns[0], 5));
}

/* No segment after the first one: Abort, and a missing Abort response only ends the wait */
ZTEST(ras_rreq, test_segment_timeout_abort)
{
	const uint8_t seg[] = {RAS_SEG_FIRST, 0xAA, 0xBB};

	ready(RAS_FEAT_ABORT, 5);
	mock_notify(0, H_ONDEMAND, seg, sizeof(seg));

	mock_kernel_advance_ms(CONFIG_BT_RAS_RREQ_SEG_TIMEOUT_MS);
	zassert_equal(cb_log.data, 1U);
	zassert_equal(cb_log.data_err, -ETIMEDOUT);
	if (IS_ENABLED(CONFIG_BT_RAS_FEAT_ABORT)) {
		expect_cp(1, abort_op, sizeof(abort_op));
		mock_kernel_advance_ms(CONFIG_BT_RAS_RREQ_SEG_TIMEOUT_MS);
		zassert_equal(cb_log.data, 1U);
	}

	zassert_ok(bt_rreq_get(&mock_conns[0], 5));
}

/* A server without Abort gets no Abort */
ZTEST(ras_rreq, test_timeout_no_abort_feature)
{
	ready(0, 5);

	mock_kernel_advance_ms(CONFIG_BT_RAS_RREQ_FIRST_SEG_TIMEOUT_MS);
	zassert_equal(cb_log.data_err, -ETIMEDOUT);
	zassert_equal(mock_cp_count, 1U);
	zassert_ok(bt_rreq_get(&mock_conns[0], 5));
}

/* A Get still queued at the timeout is dropped, and no Abort is needed */
ZTEST(ras_rreq, test_timeout_drops_queued_get)
{
	mock_cp_err = -ENOMEM;
	ready(RAS_FEAT_ABORT, 5);
	zassert_equal(mock_cp_count, 0U);

	mock_kernel_advance_ms(CONFIG_BT_RAS_RREQ_FIRST_SEG_TIMEOUT_MS);
	zassert_equal(cb_log.data_err, -ETIMEDOUT);

	mock_cp_err = 0;
	mock_kernel_advance_ms(100);
	zassert_equal(mock_cp_count, 0U, "stale Control Point write sent");
}

/* A second discovery cannot start while the first one runs */
ZTEST(ras_rreq, test_discover_busy)
{
	zassert_ok(bt_rreq_discover(&mock_conns[0]));
	zassert_equal(bt_rreq_discover(&mock_conns[0]), -EBUSY);
	mock_run();
	zassert_equal(cb_log.discovered, 1U);
	zassert_ok(cb_log.discovered_err);

	/* Allowed again once the first one finished */
	zassert_ok(discover());
}

/* No discovery while subscribing or subscribed */
ZTEST(ras_rreq, test_discover_while_subscribed)
{
	zassert_ok(discover());
	zassert_ok(bt_rreq_subscribe(&mock_conns[0]));
	zassert_equal(bt_rreq_discover(&mock_conns[0]), -EBUSY);
	mock_run();
	zassert_ok(cb_log.subscribed_err);
	zassert_equal(bt_rreq_discover(&mock_conns[0]), -EALREADY);
}

/* A second subscription cannot start while the first one runs */
ZTEST(ras_rreq, test_subscribe_busy)
{
	zassert_ok(discover());
	zassert_ok(bt_rreq_subscribe(&mock_conns[0]));
	zassert_equal(bt_rreq_subscribe(&mock_conns[0]), -EBUSY);
	mock_run();
	zassert_equal(cb_log.subscribed, 1U);
	zassert_ok(cb_log.subscribed_err);
	zassert_equal(mock_ccc_count, 4U);
	zassert_equal(bt_rreq_subscribe(&mock_conns[0]), -EALREADY);
}

/* Every CCC is disabled in the reverse order, then discovery and subscription work again */
ZTEST(ras_rreq, test_unsubscribe)
{
	static const uint16_t disabled[] = {0x1E, 0x1B, 0x15, 0x18};

	zassert_ok(discover());
	zassert_ok(bt_rreq_subscribe(&mock_conns[0]));
	mock_run();
	zassert_ok(cb_log.subscribed_err);

	zassert_ok(bt_rreq_unsubscribe(&mock_conns[0]));
	zassert_equal(bt_rreq_unsubscribe(&mock_conns[0]), -EBUSY);
	zassert_equal(bt_rreq_subscribe(&mock_conns[0]), -EBUSY);
	zassert_equal(bt_rreq_discover(&mock_conns[0]), -EBUSY);
	mock_run();
	zassert_equal(cb_log.unsubscribed, 1U);
	zassert_ok(cb_log.unsubscribed_err);
	zassert_equal(mock_ccc_count, 8U);
	for (size_t i = 0; i < ARRAY_SIZE(disabled); i++) {
		zassert_equal(mock_ccc_log[4 + i].ccc_handle, disabled[i]);
		zassert_equal(mock_ccc_log[4 + i].value, 0U);
	}

	zassert_equal(bt_rreq_unsubscribe(&mock_conns[0]), -EALREADY);
	zassert_ok(bt_rreq_subscribe(&mock_conns[0]));
	mock_run();
	zassert_equal(cb_log.subscribed, 2U);
	zassert_ok(cb_log.subscribed_err);
	zassert_equal(mock_ccc_count, 12U);

	zassert_ok(bt_rreq_unsubscribe(&mock_conns[0]));
	mock_run();
	zassert_ok(discover());
}

/* After a failed subscription only the enabled CCCs are disabled */
ZTEST(ras_rreq, test_unsubscribe_partial)
{
	zassert_ok(discover());
	mock_srv.chrc[3].ccc_err = BT_ATT_ERR_CCC_IMPROPER_CONF;
	zassert_ok(bt_rreq_subscribe(&mock_conns[0]));
	mock_run();
	zassert_equal(cb_log.subscribed_err, -EIO);
	zassert_equal(bt_rreq_discover(&mock_conns[0]), -EALREADY);

	zassert_ok(bt_rreq_unsubscribe(&mock_conns[0]));
	mock_run();
	zassert_ok(cb_log.unsubscribed_err);
	zassert_equal(mock_ccc_count, 5U);
	zassert_equal(mock_ccc_log[3].ccc_handle, 0x15);
	zassert_equal(mock_ccc_log[4].ccc_handle, 0x18);
	zassert_ok(discover());
}

/* A CCC write error is reported, the other CCCs are still disabled */
ZTEST(ras_rreq, test_unsubscribe_error)
{
	zassert_ok(discover());
	zassert_ok(bt_rreq_subscribe(&mock_conns[0]));
	mock_run();

	mock_srv.disable_err = BT_ATT_ERR_UNLIKELY;
	zassert_ok(bt_rreq_unsubscribe(&mock_conns[0]));
	mock_run();
	zassert_equal(cb_log.unsubscribed, 1U);
	zassert_equal(cb_log.unsubscribed_err, -EIO);
	zassert_equal(mock_ccc_count, 8U);
	zassert_equal(bt_rreq_unsubscribe(&mock_conns[0]), -EALREADY);
}

/* Not during a transfer, not when not subscribed, not on an unknown connection */
ZTEST(ras_rreq, test_unsubscribe_rejected)
{
	zassert_equal(bt_rreq_unsubscribe(NULL), -EINVAL);
	zassert_equal(bt_rreq_unsubscribe(&mock_conns[1]), -ENOTCONN);

	zassert_ok(discover());
	zassert_equal(bt_rreq_unsubscribe(&mock_conns[0]), -EALREADY);

	ready(0, 5);
	zassert_equal(bt_rreq_unsubscribe(&mock_conns[0]), -EBUSY);
	mock_kernel_advance_ms(CONFIG_BT_RAS_RREQ_FIRST_SEG_TIMEOUT_MS);
	zassert_ok(bt_rreq_unsubscribe(&mock_conns[0]));
}

ZTEST_SUITE(ras_rreq, NULL, setup, before, after, NULL);
