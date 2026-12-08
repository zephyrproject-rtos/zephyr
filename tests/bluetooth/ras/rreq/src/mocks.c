/*
 * Copyright (c) 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * GATT client and connection functions used by the RAS client, so rreq.c can be tested
 * without the Bluetooth host. Requests are queued and answered by mock_run(), like the host
 * answers them from its RX thread.
 */

#include <errno.h>
#include <string.h>

#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/uuid.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#include "mocks.h"

#define MOCK_MAX_QUEUE 8
#define MOCK_MAX_SUBS  8

enum mock_op {
	OP_DISCOVER,
	OP_READ,
	OP_CCC_DISCOVER,
	OP_CCC_WRITE,
	OP_CCC_DISABLE,
};

struct mock_req {
	enum mock_op op;
	struct bt_conn *conn;
	void *params;
};

struct bt_conn mock_conns[MOCK_MAX_CONN] = {
	{.index = 0},
	{.index = 1},
};

struct mock_server mock_srv;
struct mock_ccc_write mock_ccc_log[MOCK_MAX_WRITE];
size_t mock_ccc_count;
struct mock_cp_write mock_cp_log[MOCK_MAX_WRITE];
size_t mock_cp_count;
int mock_cp_err;

static struct mock_req queue[MOCK_MAX_QUEUE];
static size_t queue_len;
static struct bt_gatt_subscribe_params *subs[MOCK_MAX_CONN][MOCK_MAX_SUBS];
static size_t subs_len[MOCK_MAX_CONN];

/* RAS at 0x10-0x1E: declaration, value and CCC of each characteristic */
static const struct mock_chrc default_chrc[] = {
	{BT_UUID_RAS_FEATURES_VAL, 0x11, 0x12, 0x00, BT_GATT_CHRC_READ},
	{BT_UUID_RAS_ONDEMAND_RD_VAL, 0x13, 0x14, 0x15,
	 BT_GATT_CHRC_NOTIFY | BT_GATT_CHRC_INDICATE},
	{BT_UUID_RAS_CP_VAL, 0x16, 0x17, 0x18,
	 BT_GATT_CHRC_WRITE_WITHOUT_RESP | BT_GATT_CHRC_INDICATE},
	{BT_UUID_RAS_RD_READY_VAL, 0x19, 0x1A, 0x1B,
	 BT_GATT_CHRC_READ | BT_GATT_CHRC_NOTIFY | BT_GATT_CHRC_INDICATE},
	{BT_UUID_RAS_RD_OVERWRITTEN_VAL, 0x1C, 0x1D, 0x1E,
	 BT_GATT_CHRC_READ | BT_GATT_CHRC_NOTIFY | BT_GATT_CHRC_INDICATE},
};

void mock_reset(void)
{
	memset(&mock_srv, 0, sizeof(mock_srv));
	mock_srv.svc_start = 0x10;
	mock_srv.svc_end = 0x1E;
	memcpy(mock_srv.chrc, default_chrc, sizeof(default_chrc));
	mock_srv.chrc_count = ARRAY_SIZE(default_chrc);
	mock_srv.features_len = sizeof(uint32_t);

	memset(mock_ccc_log, 0, sizeof(mock_ccc_log));
	mock_ccc_count = 0;
	memset(mock_cp_log, 0, sizeof(mock_cp_log));
	mock_cp_count = 0;
	mock_cp_err = 0;
	queue_len = 0;
	memset(subs, 0, sizeof(subs));
	memset(subs_len, 0, sizeof(subs_len));

	for (size_t i = 0; i < ARRAY_SIZE(mock_conns); i++) {
		mock_conns[i].connected = true;
		mock_conns[i].refs = 0;
	}
}

static int push(enum mock_op op, struct bt_conn *conn, void *params)
{
	zassert_true(queue_len < ARRAY_SIZE(queue), "GATT queue full");
	queue[queue_len++] = (struct mock_req){.op = op, .conn = conn, .params = params};

	return 0;
}

static int sub_find(uint8_t ci, const struct bt_gatt_subscribe_params *p)
{
	for (size_t i = 0; i < subs_len[ci]; i++) {
		if (subs[ci][i] == p) {
			return (int)i;
		}
	}

	return -1;
}

static void sub_remove(struct bt_conn *conn, struct bt_gatt_subscribe_params *p)
{
	uint8_t ci = conn->index;
	int i = sub_find(ci, p);

	if (i < 0) {
		return;
	}

	memmove(&subs[ci][i], &subs[ci][i + 1], (subs_len[ci] - i - 1) * sizeof(subs[ci][0]));
	subs_len[ci]--;
	p->notify(conn, p, NULL, 0);
}

void mock_disconnect(uint8_t ci)
{
	struct bt_conn *conn = &mock_conns[ci];

	conn->connected = false;
	while (subs_len[ci] > 0U) {
		sub_remove(conn, subs[ci][0]);
	}

	queue_len = 0;
}

int bt_gatt_discover(struct bt_conn *conn, struct bt_gatt_discover_params *params)
{
	if (!conn->connected) {
		return -ENOTCONN;
	}

	/* The host asserts on an empty range */
	zassert_true(params->start_handle != 0U && params->start_handle <= params->end_handle,
		     "invalid range 0x%04x-0x%04x", params->start_handle, params->end_handle);

	return push(params->type == BT_GATT_DISCOVER_DESCRIPTOR ? OP_CCC_DISCOVER : OP_DISCOVER,
		    conn, params);
}

int bt_gatt_read(struct bt_conn *conn, struct bt_gatt_read_params *params)
{
	if (!conn->connected) {
		return -ENOTCONN;
	}

	return push(OP_READ, conn, params);
}

/* Same rules as the host: one entry per params, CCC found from the value handle when 0 */
int bt_gatt_subscribe(struct bt_conn *conn, struct bt_gatt_subscribe_params *params)
{
	uint8_t ci = conn->index;

	if (!conn->connected) {
		return -ENOTCONN;
	}

	if (sub_find(ci, params) >= 0) {
		return -EALREADY;
	}

	if (params->ccc_handle == BT_GATT_AUTO_DISCOVER_CCC_HANDLE) {
		struct bt_gatt_discover_params *d = params->disc_params;

		memset(d, 0, sizeof(*d));
		d->sub_params = params;
		d->type = BT_GATT_DISCOVER_DESCRIPTOR;
		d->start_handle = params->value_handle;
		d->end_handle = params->end_handle;

		return push(OP_CCC_DISCOVER, conn, d);
	}

	zassert_true(subs_len[ci] < MOCK_MAX_SUBS, "too many subscriptions");
	subs[ci][subs_len[ci]++] = params;

	return push(OP_CCC_WRITE, conn, params);
}

/* Same rules as the host: removed at once, the CCC write completes later */
int bt_gatt_unsubscribe(struct bt_conn *conn, struct bt_gatt_subscribe_params *params)
{
	uint8_t ci = conn->index;
	int i;

	if (!conn->connected) {
		return -ENOTCONN;
	}

	i = sub_find(ci, params);
	if (i < 0) {
		return -EINVAL;
	}

	memmove(&subs[ci][i], &subs[ci][i + 1], (subs_len[ci] - i - 1) * sizeof(subs[ci][0]));
	subs_len[ci]--;
	params->value = 0;

	return push(OP_CCC_DISABLE, conn, params);
}

int bt_gatt_write_without_response_cb(struct bt_conn *conn, uint16_t handle, const void *data,
				      uint16_t length, bool sign, bt_gatt_complete_func_t func,
				      void *user_data)
{
	ARG_UNUSED(handle);
	ARG_UNUSED(sign);
	ARG_UNUSED(func);
	ARG_UNUSED(user_data);

	if (!conn->connected) {
		return -ENOTCONN;
	}

	if (mock_cp_err != 0) {
		return mock_cp_err;
	}

	zassert_true(mock_cp_count < ARRAY_SIZE(mock_cp_log), "CP log full");
	zassert_true(length <= sizeof(mock_cp_log[0].data));
	memcpy(mock_cp_log[mock_cp_count].data, data, length);
	mock_cp_log[mock_cp_count++].len = length;

	return 0;
}

void mock_notify(uint8_t ci, uint16_t value_handle, const void *data, uint16_t len)
{
	for (size_t i = 0; i < subs_len[ci]; i++) {
		if (subs[ci][i]->value_handle == value_handle) {
			(void)subs[ci][i]->notify(&mock_conns[ci], subs[ci][i], data, len);
			return;
		}
	}

	zassert_unreachable("no subscription for handle 0x%04x", value_handle);
}

uint16_t bt_gatt_get_mtu(struct bt_conn *conn)
{
	ARG_UNUSED(conn);

	return 247;
}

size_t bt_eatt_count(struct bt_conn *conn)
{
	ARG_UNUSED(conn);

	return 0;
}

static void run_discover(struct bt_conn *conn, struct bt_gatt_discover_params *p)
{
	if (p->type == BT_GATT_DISCOVER_PRIMARY) {
		/* The host reports the UUID of the request */
		struct bt_gatt_service_val val = {.uuid = p->uuid, .end_handle = mock_srv.svc_end};
		struct bt_gatt_attr attr = {.handle = mock_srv.svc_start, .user_data = &val};

		if (mock_srv.svc_start != 0U && p->func(conn, &attr, p) == BT_GATT_ITER_STOP) {
			return;
		}

		p->func(conn, NULL, p);
		return;
	}

	for (size_t i = 0; i < mock_srv.chrc_count; i++) {
		const struct mock_chrc *c = &mock_srv.chrc[i];
		struct bt_uuid_16 uuid = BT_UUID_INIT_16(c->uuid);
		struct bt_gatt_chrc chrc = {
			.uuid = &uuid.uuid,
			.value_handle = c->value,
			.properties = c->props,
		};
		struct bt_gatt_attr attr = {.handle = c->decl, .user_data = &chrc};

		if (c->decl < p->start_handle || c->decl > p->end_handle) {
			continue;
		}

		if (p->func(conn, &attr, p) == BT_GATT_ITER_STOP) {
			return;
		}
	}

	p->func(conn, NULL, p);
}

static void run_read(struct bt_conn *conn, struct bt_gatt_read_params *p)
{
	if (mock_srv.features_err != 0U || mock_srv.features_len == 0U) {
		p->func(conn, mock_srv.features_err, p, NULL, 0);
		return;
	}

	if (p->func(conn, 0, p, mock_srv.features, mock_srv.features_len) == BT_GATT_ITER_STOP) {
		return;
	}

	p->func(conn, 0, p, NULL, 0);
}

/* First CCC after the value handle, like Find Information up to end_handle */
static void run_ccc_discover(struct bt_conn *conn, struct bt_gatt_discover_params *d)
{
	struct bt_gatt_subscribe_params *sp = d->sub_params;
	uint16_t found = 0;

	for (size_t i = 0; i < mock_srv.chrc_count; i++) {
		uint16_t ccc = mock_srv.chrc[i].ccc;

		if (ccc > d->start_handle && ccc <= d->end_handle && (found == 0U || ccc < found)) {
			found = ccc;
		}
	}

	memset(d, 0, sizeof(*d));
	if (found == 0U) {
		sp->notify(conn, sp, NULL, 0);
		return;
	}

	sp->ccc_handle = found;
	if (bt_gatt_subscribe(conn, sp) != 0) {
		sp->notify(conn, sp, NULL, 0);
	}
}

static void run_ccc_write(struct bt_conn *conn, struct bt_gatt_subscribe_params *p)
{
	uint8_t err = 0;

	zassert_true(mock_ccc_count < ARRAY_SIZE(mock_ccc_log), "CCC log full");
	mock_ccc_log[mock_ccc_count++] = (struct mock_ccc_write){
		.value_handle = p->value_handle,
		.ccc_handle = p->ccc_handle,
		.value = p->value,
	};

	for (size_t i = 0; i < mock_srv.chrc_count; i++) {
		if (mock_srv.chrc[i].ccc == p->ccc_handle) {
			err = mock_srv.chrc[i].ccc_err;
		}
	}

	p->subscribe(conn, err, p);
	if (err != 0U) {
		sub_remove(conn, p);
	}
}

static void run_ccc_disable(struct bt_conn *conn, struct bt_gatt_subscribe_params *p)
{
	zassert_true(mock_ccc_count < ARRAY_SIZE(mock_ccc_log), "CCC log full");
	mock_ccc_log[mock_ccc_count++] = (struct mock_ccc_write){
		.value_handle = p->value_handle,
		.ccc_handle = p->ccc_handle,
		.value = 0,
	};

	p->subscribe(conn, mock_srv.disable_err, p);
	if (mock_srv.disable_err == 0U) {
		p->notify(conn, p, NULL, 0);
	}
}

void mock_run(void)
{
	while (queue_len > 0U) {
		struct mock_req r = queue[0];

		memmove(&queue[0], &queue[1], (queue_len - 1U) * sizeof(queue[0]));
		queue_len--;

		switch (r.op) {
		case OP_DISCOVER:
			run_discover(r.conn, r.params);
			break;
		case OP_READ:
			run_read(r.conn, r.params);
			break;
		case OP_CCC_DISCOVER:
			run_ccc_discover(r.conn, r.params);
			break;
		case OP_CCC_WRITE:
			run_ccc_write(r.conn, r.params);
			break;
		case OP_CCC_DISABLE:
			run_ccc_disable(r.conn, r.params);
			break;
		default:
			break;
		}
	}
}

int bt_uuid_cmp(const struct bt_uuid *u1, const struct bt_uuid *u2)
{
	zassert_equal(u1->type, BT_UUID_TYPE_16);
	zassert_equal(u2->type, BT_UUID_TYPE_16);

	return (int)BT_UUID_16(u1)->val - (int)BT_UUID_16(u2)->val;
}

uint8_t bt_conn_index(const struct bt_conn *conn)
{
	return conn->index;
}

struct bt_conn *bt_conn_ref(struct bt_conn *conn)
{
	conn->refs++;

	return conn;
}

void bt_conn_unref(struct bt_conn *conn)
{
	conn->refs--;
}
