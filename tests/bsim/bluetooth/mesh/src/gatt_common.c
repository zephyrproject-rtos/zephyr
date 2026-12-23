/*
 * Copyright (c) 2023 Nordic Semiconductor
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "gatt_common.h"

#include <stdbool.h>

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(gatt_common);

#if defined(CONFIG_BT_MESH_GATT_PROXY)
#include <zephyr/bluetooth/att.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/sys/byteorder.h>

#include <testlib/att_read.h>
#include <testlib/att_write.h>
#endif

void bt_mesh_test_parse_mesh_gatt_preamble(struct net_buf_simple *buf)
{
	ASSERT_EQUAL(0x0201, net_buf_simple_pull_be16(buf));
	/* flags */
	(void)net_buf_simple_pull_u8(buf);
	ASSERT_EQUAL(0x0303, net_buf_simple_pull_be16(buf));
}

void bt_mesh_test_parse_mesh_pb_gatt_service(struct net_buf_simple *buf)
{
	/* MshPRT Figure 7.1: PB-GATT Advertising Data */
	/* mesh provisioning service */
	ASSERT_EQUAL(0x2718, net_buf_simple_pull_be16(buf));
	ASSERT_EQUAL(0x1516, net_buf_simple_pull_be16(buf));
	/* mesh provisioning service */
	ASSERT_EQUAL(0x2718, net_buf_simple_pull_be16(buf));
}

void bt_mesh_test_parse_mesh_proxy_service(struct net_buf_simple *buf)
{
	/* MshPRT Figure 7.2: Advertising with Network ID (Identification Type 0x00) */
	/* mesh proxy service */
	ASSERT_EQUAL(0x2818, net_buf_simple_pull_be16(buf));
	ASSERT_EQUAL(0x0c16, net_buf_simple_pull_be16(buf));
	/* mesh proxy service */
	ASSERT_EQUAL(0x2818, net_buf_simple_pull_be16(buf));
	/* network ID */
	ASSERT_EQUAL(0x00, net_buf_simple_pull_u8(buf));
}

#if defined(CONFIG_BT_MESH_GATT_PROXY)
int bt_mesh_test_gatt_discover(struct bt_conn *conn, const struct bt_uuid *svc_uuid,
			       const struct bt_uuid *data_in_uuid,
			       const struct bt_uuid *data_out_uuid, bool subscribe,
			       uint16_t *data_in, uint16_t *ccc)
{
	const uint8_t ccc_write[] = {BT_BYTES_LIST_LE16(BT_GATT_CCC_NOTIFY)};
	uint16_t svc_start, svc_end, in_handle, out_handle, ccc_handle;
	int err;

	err = bt_testlib_gatt_discover_primary(&svc_start, &svc_end, conn, svc_uuid,
					       BT_ATT_FIRST_ATTRIBUTE_HANDLE,
					       BT_ATT_LAST_ATTRIBUTE_HANDLE);
	if (err != 0) {
		return err;
	}

	err = bt_testlib_gatt_discover_characteristic(&in_handle, NULL, NULL, conn, data_in_uuid,
						      svc_start, svc_end);
	if (err != 0) {
		return err;
	}

	err = bt_testlib_gatt_discover_characteristic(&out_handle, NULL, NULL, conn,
						      data_out_uuid, svc_start, svc_end);
	if (err != 0) {
		return err;
	}

	err = bt_testlib_att_read_by_type_sync(NULL, NULL, &ccc_handle, NULL, conn,
					       BT_ATT_CHAN_OPT_NONE, BT_UUID_GATT_CCC,
					       out_handle + 1, svc_end);
	if (err != 0) {
		return err;
	}

	if (subscribe) {
		err = bt_testlib_att_write(conn, BT_ATT_CHAN_OPT_NONE, ccc_handle, ccc_write,
					   sizeof(ccc_write));
		if (err != 0) {
			return err;
		}
	}

	if (data_in) {
		*data_in = in_handle;
	}

	if (ccc) {
		*ccc = ccc_handle;
	}

	return 0;
}
#endif
