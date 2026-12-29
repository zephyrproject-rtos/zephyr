/*
 * Copyright (c) 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Connection and GATT functions used by the RAS server, so rrsp.c can be tested without the
 * Bluetooth host.
 */

#include <errno.h>
#include <string.h>

#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/uuid.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#include "mocks.h"

/* Characteristic value UUIDs, the index into the subscription table */
static const uint16_t sub_uuids[] = {
	BT_UUID_RAS_ONDEMAND_RD_VAL,
	BT_UUID_RAS_CP_VAL,
	BT_UUID_RAS_RD_READY_VAL,
	BT_UUID_RAS_RD_OVERWRITTEN_VAL,
};

struct mock_pending {
	bool active;
	bool notify;
	struct bt_gatt_notify_params *ntf;
	struct bt_gatt_indicate_params *ind;
};

struct bt_conn mock_conns[MOCK_MAX_CONN] = {
	{.index = 0},
	{.index = 1},
};
struct mock_tx mock_tx_log[MOCK_MAX_TX];
size_t mock_tx_count;
uint16_t mock_mtu = 247;
uint16_t mock_uatt_mtu = 247;
size_t mock_eatt_count;

static uint16_t subs[MOCK_MAX_CONN][ARRAY_SIZE(sub_uuids)];
static bool held[MOCK_MAX_CONN];
static struct mock_pending pending[MOCK_MAX_CONN];

static int sub_index(uint16_t uuid)
{
	for (int i = 0; i < ARRAY_SIZE(sub_uuids); i++) {
		if (sub_uuids[i] == uuid) {
			return i;
		}
	}

	return -1;
}

static uint16_t attr_uuid(const struct bt_gatt_attr *attr)
{
	return BT_UUID_16(attr->uuid)->val;
}

void mock_reset(void)
{
	memset(mock_tx_log, 0, sizeof(mock_tx_log));
	mock_tx_count = 0;
	mock_mtu = 247;
	mock_uatt_mtu = 247;
	mock_eatt_count = 0;
	memset(subs, 0, sizeof(subs));
	memset(held, 0, sizeof(held));
	memset(pending, 0, sizeof(pending));
}

void mock_subscribe_all(uint8_t ci)
{
	mock_set_subscription(ci, BT_UUID_RAS_ONDEMAND_RD_VAL, BT_GATT_CCC_NOTIFY);
	mock_set_subscription(ci, BT_UUID_RAS_CP_VAL, BT_GATT_CCC_INDICATE);
	mock_set_subscription(ci, BT_UUID_RAS_RD_READY_VAL, BT_GATT_CCC_INDICATE);
	mock_set_subscription(ci, BT_UUID_RAS_RD_OVERWRITTEN_VAL, BT_GATT_CCC_INDICATE);
}

void mock_set_subscription(uint8_t ci, uint16_t uuid, uint16_t value)
{
	int i = sub_index(uuid);

	zassert_true(i >= 0, "unknown UUID 0x%04x", uuid);
	subs[ci][i] = value;
}

void mock_hold(uint8_t ci, bool hold)
{
	held[ci] = hold;
}

static void mock_complete(struct bt_conn *conn, struct mock_pending *p)
{
	if (p->notify) {
		p->ntf->func(conn, p->ntf->user_data);
	} else {
		p->ind->func(conn, p->ind, 0);
	}
}

void mock_release(uint8_t ci)
{
	struct mock_pending p = pending[ci];

	zassert_true(p.active, "nothing held on connection %u", ci);
	pending[ci].active = false;
	mock_complete(&mock_conns[ci], &p);
}

static int mock_send(struct bt_conn *conn, const struct bt_gatt_attr *attr, const void *data,
		     uint16_t len, bool notify, struct bt_gatt_notify_params *ntf,
		     struct bt_gatt_indicate_params *ind)
{
	struct mock_pending p = {
		.active = true,
		.notify = notify,
		.ntf = ntf,
		.ind = ind,
	};
	struct mock_tx *t;

	zassert_true(mock_tx_count < ARRAY_SIZE(mock_tx_log), "TX log full");
	zassert_true(len <= MOCK_MAX_TX_DATA, "TX too long");
	zassert_false(pending[conn->index].active, "second TX in flight");

	t = &mock_tx_log[mock_tx_count++];
	t->ci = conn->index;
	t->uuid = attr_uuid(attr);
	t->notify = notify;
	t->len = len;
	memcpy(t->data, data, len);

	if (held[conn->index]) {
		pending[conn->index] = p;
	} else {
		mock_complete(conn, &p);
	}

	return 0;
}

int bt_gatt_notify_cb(struct bt_conn *conn, struct bt_gatt_notify_params *params)
{
	return mock_send(conn, params->attr, params->data, params->len, true, params, NULL);
}

int bt_gatt_indicate(struct bt_conn *conn, struct bt_gatt_indicate_params *params)
{
	return mock_send(conn, params->attr, params->data, params->len, false, NULL, params);
}

bool bt_gatt_is_subscribed(struct bt_conn *conn, const struct bt_gatt_attr *attr, uint16_t ccc_type)
{
	int i = sub_index(attr_uuid(attr));

	return i >= 0 && (subs[conn->index][i] & ccc_type) != 0U;
}

uint16_t bt_gatt_get_mtu(struct bt_conn *conn)
{
	ARG_UNUSED(conn);

	return mock_mtu;
}

uint16_t bt_gatt_get_uatt_mtu(struct bt_conn *conn)
{
	ARG_UNUSED(conn);

	return mock_uatt_mtu;
}

size_t bt_eatt_count(struct bt_conn *conn)
{
	ARG_UNUSED(conn);

	return mock_eatt_count;
}

ssize_t bt_gatt_attr_read(struct bt_conn *conn, const struct bt_gatt_attr *attr, void *buf,
			  uint16_t buf_len, uint16_t offset, const void *value, uint16_t value_len)
{
	uint16_t len;

	ARG_UNUSED(conn);
	ARG_UNUSED(attr);

	if (offset > value_len) {
		return BT_GATT_ERR(BT_ATT_ERR_INVALID_OFFSET);
	}

	len = MIN(buf_len, value_len - offset);
	memcpy(buf, (const uint8_t *)value + offset, len);

	return len;
}

ssize_t bt_gatt_attr_read_service(struct bt_conn *conn, const struct bt_gatt_attr *attr, void *buf,
				  uint16_t len, uint16_t offset)
{
	ARG_UNUSED(conn);
	ARG_UNUSED(attr);
	ARG_UNUSED(buf);
	ARG_UNUSED(len);
	ARG_UNUSED(offset);

	return 0;
}

ssize_t bt_gatt_attr_read_chrc(struct bt_conn *conn, const struct bt_gatt_attr *attr, void *buf,
			       uint16_t len, uint16_t offset)
{
	ARG_UNUSED(conn);
	ARG_UNUSED(attr);
	ARG_UNUSED(buf);
	ARG_UNUSED(len);
	ARG_UNUSED(offset);

	return 0;
}

ssize_t bt_gatt_attr_read_ccc(struct bt_conn *conn, const struct bt_gatt_attr *attr, void *buf,
			      uint16_t len, uint16_t offset)
{
	ARG_UNUSED(conn);
	ARG_UNUSED(attr);
	ARG_UNUSED(buf);
	ARG_UNUSED(len);
	ARG_UNUSED(offset);

	return 0;
}

ssize_t bt_gatt_attr_write_ccc(struct bt_conn *conn, const struct bt_gatt_attr *attr,
			       const void *buf, uint16_t len, uint16_t offset, uint8_t flags)
{
	ARG_UNUSED(conn);
	ARG_UNUSED(attr);
	ARG_UNUSED(buf);
	ARG_UNUSED(offset);
	ARG_UNUSED(flags);

	return len;
}

uint8_t bt_conn_index(const struct bt_conn *conn)
{
	return conn->index;
}

struct bt_conn *bt_conn_ref(struct bt_conn *conn)
{
	return conn;
}

void bt_conn_unref(struct bt_conn *conn)
{
	ARG_UNUSED(conn);
}
