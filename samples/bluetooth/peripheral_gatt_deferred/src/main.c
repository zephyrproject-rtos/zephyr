/*
 * Copyright (c) 2026 Xiaomi Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdint.h>

#include <zephyr/bluetooth/att.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/uuid.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>
#include <zephyr/sys/util.h>

#define DEFERRED_SERVICE_UUID BT_UUID_128_ENCODE(0x3a1c0b00, 0x7f2d, 0x4e51, 0x9c6a, 0x1d8b4f0e2a73)
#define DEFERRED_CHARACTERISTIC_UUID                                                               \
	BT_UUID_128_ENCODE(0x3a1c0b01, 0x7f2d, 0x4e51, 0x9c6a, 0x1d8b4f0e2a73)

/* Stands in for however long the value really takes to fetch or to store */
#define FETCH_TIME K_MSEC(100)

static const struct bt_uuid_128 deferred_service_uuid = BT_UUID_INIT_128(DEFERRED_SERVICE_UUID);
static const struct bt_uuid_128 deferred_characteristic_uuid =
	BT_UUID_INIT_128(DEFERRED_CHARACTERISTIC_UUID);

static uint8_t deferred_value;

/* One slot is enough: this sample has a single bearer and the host serves one
 * request per bearer.
 */
static uint32_t pending_id;
static uint8_t pending_write_value;
static bool pending_is_read;

static void respond(struct k_work *work)
{
	uint32_t id = pending_id;
	uint8_t value = pending_write_value;
	bool is_read = pending_is_read;
	int err;

	ARG_UNUSED(work);

	pending_id = BT_GATT_DEFERRED_REQ_ID_NONE;

	if (is_read) {
		err = bt_gatt_deferred_rsp(id, &deferred_value, sizeof(deferred_value));
	} else {
		deferred_value = value;
		/* A write response carries no value */
		err = bt_gatt_deferred_rsp(id, NULL, 0);
	}

	printk("Responded from the work queue (err %d)\n", err);
}

static K_WORK_DELAYABLE_DEFINE(respond_work, respond);

static int read_deferred(struct bt_conn *conn, uint32_t id, const struct bt_gatt_attr *attr,
			 uint16_t offset, uint16_t max_len)
{
	int err;

	ARG_UNUSED(conn);
	ARG_UNUSED(attr);
	ARG_UNUSED(max_len);

	if (offset != 0U) {
		return BT_GATT_ERR(BT_ATT_ERR_ATTRIBUTE_NOT_LONG);
	}

	if (pending_id != BT_GATT_DEFERRED_REQ_ID_NONE) {
		return BT_GATT_ERR(BT_ATT_ERR_UNLIKELY);
	}

	pending_id = id;
	pending_is_read = true;
	err = k_work_schedule(&respond_work, FETCH_TIME);
	if (err < 0) {
		pending_id = BT_GATT_DEFERRED_REQ_ID_NONE;

		return BT_GATT_ERR(BT_ATT_ERR_UNLIKELY);
	}

	return 0;
}

static int write_deferred(struct bt_conn *conn, uint32_t id, const struct bt_gatt_attr *attr,
			  const void *buf, uint16_t len, uint16_t offset,
			  enum bt_gatt_attr_write_flag flags)
{
	const uint8_t *value = buf;
	int err;

	ARG_UNUSED(conn);
	ARG_UNUSED(attr);
	ARG_UNUSED(flags);

	if (offset != 0U) {
		return BT_GATT_ERR(BT_ATT_ERR_INVALID_OFFSET);
	}

	if (len != sizeof(deferred_value)) {
		return BT_GATT_ERR(BT_ATT_ERR_INVALID_ATTRIBUTE_LEN);
	}

	if (id == BT_GATT_DEFERRED_REQ_ID_NONE) {
		/* An Execute Write that also holds a non-deferred value: write now */
		deferred_value = value[0];
		printk("Write applied right away\n");

		return 0;
	}

	if (pending_id != BT_GATT_DEFERRED_REQ_ID_NONE) {
		return BT_GATT_ERR(BT_ATT_ERR_UNLIKELY);
	}

	pending_id = id;
	pending_write_value = value[0];
	pending_is_read = false;
	err = k_work_schedule(&respond_work, FETCH_TIME);
	if (err < 0) {
		pending_id = BT_GATT_DEFERRED_REQ_ID_NONE;

		return BT_GATT_ERR(BT_ATT_ERR_UNLIKELY);
	}

	printk("Write of 0x%02x deferred\n", value[0]);

	return 0;
}

static void write_cmd(struct bt_conn *conn, const struct bt_gatt_attr *attr, const void *buf,
		      uint16_t len)
{
	const uint8_t *value = buf;

	ARG_UNUSED(conn);
	ARG_UNUSED(attr);

	if (len != sizeof(deferred_value)) {
		return;
	}

	deferred_value = value[0];
	printk("Write Command applied\n");
}

#define DEFERRED_CHARACTERISTIC_PROPS                                                              \
	(BT_GATT_CHRC_READ | BT_GATT_CHRC_WRITE | BT_GATT_CHRC_WRITE_WITHOUT_RESP)

BT_GATT_SERVICE_DEFINE(deferred_svc, BT_GATT_PRIMARY_SERVICE(&deferred_service_uuid),
		       BT_GATT_DEFERRED_CHARACTERISTIC(&deferred_characteristic_uuid.uuid,
						       DEFERRED_CHARACTERISTIC_PROPS,
						       BT_GATT_PERM_READ | BT_GATT_PERM_WRITE,
						       read_deferred, write_deferred, write_cmd,
						       NULL, NULL));

static const struct bt_data ad[] = {
	BT_DATA_BYTES(BT_DATA_FLAGS, (BT_LE_AD_GENERAL | BT_LE_AD_NO_BREDR)),
	BT_DATA_BYTES(BT_DATA_UUID128_ALL, DEFERRED_SERVICE_UUID),
};

static const struct bt_data sd[] = {
	BT_DATA(BT_DATA_NAME_COMPLETE, CONFIG_BT_DEVICE_NAME, sizeof(CONFIG_BT_DEVICE_NAME) - 1),
};

static void start_advertising(void)
{
	int err;

	err = bt_le_adv_start(BT_LE_ADV_CONN_FAST_1, ad, ARRAY_SIZE(ad), sd, ARRAY_SIZE(sd));
	if (err != 0) {
		printk("Advertising failed to start (err %d)\n", err);

		return;
	}

	printk("Advertising as %s\n", CONFIG_BT_DEVICE_NAME);
}

static void recycled(void)
{
	start_advertising();
}

BT_CONN_CB_DEFINE(conn_callbacks) = {
	.recycled = recycled,
};

int main(void)
{
	int err;

	err = bt_enable(NULL);
	if (err != 0) {
		printk("Bluetooth init failed (err %d)\n", err);

		return 0;
	}

	start_advertising();

	return 0;
}
