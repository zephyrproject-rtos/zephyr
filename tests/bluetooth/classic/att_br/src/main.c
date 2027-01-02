/*
 * Copyright (c) 2026 Xiaomi Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * GATT test service for the ATT bearer over BR/EDR. The pytest harness drives
 * the Bluetooth shell; this file only adds static services with known UUIDs:
 * a service with a readable, writable and notifiable value with a CCC and a
 * value that needs an authenticated link to be read, and a second service
 * with a readable value.
 */

#include <stdint.h>
#include <string.h>

#include <zephyr/bluetooth/att.h>
#include <zephyr/bluetooth/classic/sdp.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/uuid.h>
#include <zephyr/shell/shell.h>

#define TEST_SVC_UUID                                                                              \
	BT_UUID_DECLARE_128(BT_UUID_128_ENCODE(0x9b0a0000U, 0x7c1e, 0x4c64, 0x9a3b, 0x5f2d1e8c0a01))
#define TEST_VAL_UUID                                                                              \
	BT_UUID_DECLARE_128(BT_UUID_128_ENCODE(0x9b0a0001U, 0x7c1e, 0x4c64, 0x9a3b, 0x5f2d1e8c0a01))
#define TEST_AUTH_UUID                                                                             \
	BT_UUID_DECLARE_128(BT_UUID_128_ENCODE(0x9b0a0002U, 0x7c1e, 0x4c64, 0x9a3b, 0x5f2d1e8c0a01))
#define TEST_SVC2_UUID                                                                             \
	BT_UUID_DECLARE_128(BT_UUID_128_ENCODE(0x9b0a0010U, 0x7c1e, 0x4c64, 0x9a3b, 0x5f2d1e8c0a01))
#define TEST_SVC2_VAL_UUID                                                                         \
	BT_UUID_DECLARE_128(BT_UUID_128_ENCODE(0x9b0a0011U, 0x7c1e, 0x4c64, 0x9a3b, 0x5f2d1e8c0a01))

static uint8_t test_value[16] = "att_br";
static size_t test_value_len = sizeof("att_br") - 1U;

static ssize_t read_value(struct bt_conn *conn, const struct bt_gatt_attr *attr, void *buf,
			  uint16_t len, uint16_t offset)
{
	return bt_gatt_attr_read(conn, attr, buf, len, offset, test_value, test_value_len);
}

static ssize_t write_value(struct bt_conn *conn, const struct bt_gatt_attr *attr, const void *buf,
			   uint16_t len, uint16_t offset, uint8_t flags)
{
	if (offset != 0U) {
		return BT_GATT_ERR(BT_ATT_ERR_INVALID_OFFSET);
	}

	if (len > sizeof(test_value)) {
		return BT_GATT_ERR(BT_ATT_ERR_INVALID_ATTRIBUTE_LEN);
	}

	(void)memcpy(test_value, buf, len);
	test_value_len = len;

	return len;
}

static ssize_t read_auth(struct bt_conn *conn, const struct bt_gatt_attr *attr, void *buf,
			 uint16_t len, uint16_t offset)
{
	static const uint8_t auth_value[] = {0x01};

	return bt_gatt_attr_read(conn, attr, buf, len, offset, auth_value, sizeof(auth_value));
}

BT_GATT_SERVICE_DEFINE(test_svc,
	BT_GATT_PRIMARY_SERVICE(TEST_SVC_UUID),
	BT_GATT_CHARACTERISTIC(TEST_VAL_UUID,
			       BT_GATT_CHRC_READ | BT_GATT_CHRC_WRITE | BT_GATT_CHRC_NOTIFY,
			       BT_GATT_PERM_READ | BT_GATT_PERM_WRITE, read_value, write_value,
			       NULL),
	BT_GATT_CCC(NULL, BT_GATT_PERM_READ | BT_GATT_PERM_WRITE),
	BT_GATT_CHARACTERISTIC(TEST_AUTH_UUID, BT_GATT_CHRC_READ, BT_GATT_PERM_READ_AUTHEN,
			       read_auth, NULL, NULL),
);

/* A second static service, with its own SDP record */
BT_GATT_SERVICE_DEFINE(test_svc2,
	BT_GATT_PRIMARY_SERVICE(TEST_SVC2_UUID),
	BT_GATT_CHARACTERISTIC(TEST_SVC2_VAL_UUID, BT_GATT_CHRC_READ, BT_GATT_PERM_READ,
			       read_value, NULL, NULL),
);

/* An application SDP record, to check that the GATT SDP records keep their
 * handles when they are rebuilt behind it.
 */
#define APP_SDP_SVC_UUID 0x9999

static struct bt_sdp_attribute app_sdp_attrs[] = {
	BT_SDP_NEW_SERVICE,
	BT_SDP_LIST(
		BT_SDP_ATTR_SVCLASS_ID_LIST,
		BT_SDP_TYPE_SIZE_VAR(BT_SDP_SEQ8, 3),
		BT_SDP_DATA_ELEM_LIST(
		{
			BT_SDP_TYPE_SIZE(BT_SDP_UUID16),
			BT_SDP_ARRAY_16(APP_SDP_SVC_UUID),
		},
		)
	),
};

static struct bt_sdp_record app_sdp_record = BT_SDP_RECORD(app_sdp_attrs);

static int cmd_app_sdp_register(const struct shell *sh, size_t argc, char **argv)
{
	int err;

	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	err = bt_sdp_register_service(&app_sdp_record);
	if (err != 0) {
		shell_error(sh, "Failed to register application SDP record (%d)", err);
		return err;
	}

	shell_print(sh, "Registered application SDP record");
	return 0;
}

static int cmd_app_sdp_unregister(const struct shell *sh, size_t argc, char **argv)
{
	int err;

	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	err = bt_sdp_unregister_service(&app_sdp_record);
	if (err != 0) {
		shell_error(sh, "Failed to unregister application SDP record (%d)", err);
		return err;
	}

	shell_print(sh, "Unregistered application SDP record");
	return 0;
}

SHELL_CMD_REGISTER(app_sdp_register, NULL, "Register an application SDP record",
		   cmd_app_sdp_register);
SHELL_CMD_REGISTER(app_sdp_unregister, NULL, "Unregister the application SDP record",
		   cmd_app_sdp_unregister);
