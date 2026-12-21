/* btp_sensor.c - Mesh Sensor Models Tester */

/*
 * Copyright (c) 2026 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdint.h>

#include "btp_sensor.h"

/* Message Opcode, 0x52: Sensor Status */
#define MSG_OPCODE_SENSOR_STATUS		    BT_MESH_MODEL_OP_1(0x52)
/* Message Opcode, 0x58: Sensor Settings Status */
#define MSG_OPCODE_SENSOR_SETTINGS_STATUS   BT_MESH_MODEL_OP_1(0x58)

/* Message Opcode, 0x8231: Sensor Get */
#define MSG_OPCODE_SENSOR_GET           BT_MESH_MODEL_OP_2(0x82, 0x31)
/* Message Opcode, 0x8235: Sensor Settings Get */
#define MSG_OPCODE_SENSOR_SETTINGS_GET  BT_MESH_MODEL_OP_2(0x82, 0x35)

/* MPID field: zero length of data (0xFE) and Format B (0x01). */
#define MPID_FIELD_FMT_B_NO_DATA    ((0x7F << 1) | BIT(0))

static int opcode_sensor_get_handler(const struct bt_mesh_model *model,
				     struct bt_mesh_msg_ctx *ctx,
				     struct net_buf_simple *buf)
{
	BT_MESH_MODEL_BUF_DEFINE(msg, MSG_OPCODE_SENSOR_STATUS, 3);

	bt_mesh_model_msg_init(&msg, MSG_OPCODE_SENSOR_STATUS);
	/* The Property ID value is optional.
	 * If it is presented, the Sensor Status message should carry the Property
	 * ID of this sensor, without data (zero length).
	 * If the Property ID is not presented, then nothing to carry, and the
	 * Sensor Status should be empty.
	 */
	if (buf->len >= 2) {
		net_buf_simple_add_u8(&msg, MPID_FIELD_FMT_B_NO_DATA);
		net_buf_simple_add_le16(&msg, net_buf_simple_pull_le16(buf));
	}

	return bt_mesh_model_send(model, ctx, &msg, NULL, NULL);
}

static int opcode_sensor_settings_get_handler(const struct bt_mesh_model *model,
					      struct bt_mesh_msg_ctx *ctx,
					      struct net_buf_simple *buf)
{
	BT_MESH_MODEL_BUF_DEFINE(msg, MSG_OPCODE_SENSOR_SETTINGS_STATUS, 2);

	bt_mesh_model_msg_init(&msg, MSG_OPCODE_SENSOR_SETTINGS_STATUS);
	/* The IUT has no sensor, nothing compares to requested Property ID.
	 * In this case, the Status Message should carry the Property ID of
	 * requested sensor, but without a list of Sensor Setting Property IDs.
	 */
	net_buf_simple_add_le16(&msg, net_buf_simple_pull_le16(buf));

	return bt_mesh_model_send(model, ctx, &msg, NULL, NULL);
}

const struct bt_mesh_model_op tester_sensor_srv_op[] = {
	/* Sensor Get handler */
	{ MSG_OPCODE_SENSOR_GET, BT_MESH_LEN_MIN(0), opcode_sensor_get_handler },
	/* Opcode handlers end */
	BT_MESH_MODEL_OP_END,
};

const struct bt_mesh_model_op tester_sensor_setup_srv_op[] = {
	/* Sensor Settings Get handler */
	{ MSG_OPCODE_SENSOR_SETTINGS_GET, BT_MESH_LEN_EXACT(2),
	opcode_sensor_settings_get_handler },
	/* Opcode handlers end */
	BT_MESH_MODEL_OP_END,
};
