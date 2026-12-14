/* att_br.c - Attribute Protocol bearer over BR/EDR */

/*
 * Copyright 2026 Xiaomi Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <string.h>

#include <zephyr/bluetooth/att.h>
#include <zephyr/bluetooth/classic/sdp.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/l2cap.h>
#include <zephyr/bluetooth/uuid.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>

#include "host/att_internal.h"
#include "host/conn_internal.h"
#include "host/hci_core.h"

#define LOG_LEVEL CONFIG_BT_ATT_LOG_LEVEL
LOG_MODULE_REGISTER(bt_att_br);

static int att_br_accept(struct bt_conn *conn, struct bt_l2cap_server *server,
			 struct bt_l2cap_chan **chan)
{
	ARG_UNUSED(server);

	LOG_DBG("conn %p", conn);

	return bt_att_br_chan_alloc(conn, chan);
}

/* Core v6.2 Vol 3 Part G 5.1.2: the channel shall be encrypted */
static struct bt_l2cap_server att_br_server = {
	.psm = BT_ATT_PSM,
	.sec_level = BT_SECURITY_L2,
	.accept = att_br_accept,
};

int bt_att_br_connect(struct bt_conn *conn)
{
	if (conn == NULL || !bt_conn_is_br(conn)) {
		return -EINVAL;
	}

	if (conn->state != BT_CONN_CONNECTED) {
		return -ENOTCONN;
	}

	return bt_att_br_chan_connect(conn);
}

int bt_att_br_disconnect(struct bt_conn *conn)
{
	if (conn == NULL || !bt_conn_is_br(conn)) {
		return -EINVAL;
	}

	return bt_att_br_chan_disconnect(conn);
}

/* SDP record of a primary service, Core v7.0 Vol 3 Part G 9 and Part C 15.4:
 * ServiceClassIDList with the service UUID, ProtocolDescriptorList with
 * L2CAP (ATT PSM) and ATT (service handle range), and the public browse group.
 */
struct att_br_sdp_record {
	struct bt_sdp_record record;
	struct bt_sdp_attribute attrs[4];
	struct bt_sdp_data_elem class_list[1];
	struct bt_sdp_data_elem proto_list[2];
	struct bt_sdp_data_elem att_proto[3];
	uint32_t record_handle;
	uint16_t start_handle;
	uint16_t end_handle;
	union {
		uint16_t u16;
		uint32_t u32;
		uint8_t u128[BT_UUID_SIZE_128];
	} uuid;
};

/* The GAP and GATT services */
static struct att_br_sdp_record sdp_records[2];

static void sdp_record_init(struct att_br_sdp_record *rec, const struct bt_uuid *uuid,
			    uint16_t handle)
{
	/* The same in every record, so static */
	static const uint16_t l2cap_uuid = BT_SDP_PROTO_L2CAP;
	static const uint16_t att_psm = BT_ATT_PSM;
	static const uint16_t att_uuid = BT_SDP_PROTO_ATT;
	static const uint16_t browse_group = BT_SDP_PUBLIC_BROWSE_GROUP;
	static const struct bt_sdp_data_elem sdp_l2cap_proto[] = {
		{BT_SDP_TYPE_SIZE(BT_SDP_UUID16), &l2cap_uuid},
		{BT_SDP_TYPE_SIZE(BT_SDP_UINT16), &att_psm},
	};
	static const struct bt_sdp_data_elem sdp_browse_group[] = {
		{BT_SDP_TYPE_SIZE(BT_SDP_UUID16), &browse_group},
	};
	struct bt_sdp_data_elem *class_id = &rec->class_list[0];

	(void)memset(rec, 0, sizeof(*rec));

	switch (uuid->type) {
	case BT_UUID_TYPE_16:
		rec->uuid.u16 = BT_UUID_16(uuid)->val;
		*class_id =
			(struct bt_sdp_data_elem){BT_SDP_TYPE_SIZE(BT_SDP_UUID16), &rec->uuid.u16};
		break;
	case BT_UUID_TYPE_32:
		rec->uuid.u32 = BT_UUID_32(uuid)->val;
		*class_id =
			(struct bt_sdp_data_elem){BT_SDP_TYPE_SIZE(BT_SDP_UUID32), &rec->uuid.u32};
		break;
	default:
		(void)memcpy(rec->uuid.u128, BT_UUID_128(uuid)->val, sizeof(rec->uuid.u128));
		*class_id =
			(struct bt_sdp_data_elem){BT_SDP_TYPE_SIZE(BT_SDP_UUID128), rec->uuid.u128};
		break;
	}

	rec->start_handle = handle;
	rec->end_handle = handle;

	rec->att_proto[0] = (struct bt_sdp_data_elem){BT_SDP_TYPE_SIZE(BT_SDP_UUID16), &att_uuid};
	rec->att_proto[1] =
		(struct bt_sdp_data_elem){BT_SDP_TYPE_SIZE(BT_SDP_UINT16), &rec->start_handle};
	rec->att_proto[2] =
		(struct bt_sdp_data_elem){BT_SDP_TYPE_SIZE(BT_SDP_UINT16), &rec->end_handle};

	rec->proto_list[0] = (struct bt_sdp_data_elem){
		BT_SDP_TYPE_SIZE_VAR(BT_SDP_SEQ8,
				     sdp_l2cap_proto[0].total_size + sdp_l2cap_proto[1].total_size),
		sdp_l2cap_proto};
	rec->proto_list[1] = (struct bt_sdp_data_elem){
		BT_SDP_TYPE_SIZE_VAR(BT_SDP_SEQ8, rec->att_proto[0].total_size +
							  rec->att_proto[1].total_size +
							  rec->att_proto[2].total_size),
		rec->att_proto};

	/* Attributes in ascending ID order, the record handle first */
	rec->attrs[0] = (struct bt_sdp_attribute){
		BT_SDP_ATTR_RECORD_HANDLE, {BT_SDP_TYPE_SIZE(BT_SDP_UINT32), &rec->record_handle}};
	rec->attrs[1] = (struct bt_sdp_attribute){
		BT_SDP_ATTR_SVCLASS_ID_LIST,
		{BT_SDP_TYPE_SIZE_VAR(BT_SDP_SEQ8, class_id->total_size), rec->class_list}};
	rec->attrs[2] = (struct bt_sdp_attribute){
		BT_SDP_ATTR_PROTO_DESC_LIST,
		{BT_SDP_TYPE_SIZE_VAR(BT_SDP_SEQ8, rec->proto_list[0].total_size +
							   rec->proto_list[1].total_size),
		 rec->proto_list}};
	rec->attrs[3] = (struct bt_sdp_attribute){
		BT_SDP_ATTR_BROWSE_GRP_LIST,
		{BT_SDP_TYPE_SIZE_VAR(BT_SDP_SEQ8, sdp_browse_group[0].total_size),
		 sdp_browse_group}};

	rec->record.attrs = rec->attrs;
	rec->record.attr_count = ARRAY_SIZE(rec->attrs);
}

static bool sdp_service_gap_or_gatt(const struct bt_uuid *uuid)
{
	return (bt_uuid_cmp(uuid, BT_UUID_GAP) == 0) || (bt_uuid_cmp(uuid, BT_UUID_GATT) == 0);
}

struct sdp_build_data {
	struct att_br_sdp_record *cur;
	size_t count;
};

static uint8_t sdp_build_cb(const struct bt_gatt_attr *attr, uint16_t handle, void *user_data)
{
	struct sdp_build_data *data = user_data;

	if (bt_uuid_cmp(attr->uuid, BT_UUID_GATT_PRIMARY) == 0) {
		data->cur = NULL;

		if (!sdp_service_gap_or_gatt(attr->user_data) ||
		    (data->count == ARRAY_SIZE(sdp_records))) {
			return BT_GATT_ITER_CONTINUE;
		}

		data->cur = &sdp_records[data->count];
		data->count++;
		sdp_record_init(data->cur, attr->user_data, handle);

		return BT_GATT_ITER_CONTINUE;
	}

	if (bt_uuid_cmp(attr->uuid, BT_UUID_GATT_SECONDARY) == 0) {
		/* A secondary service ends the group of the previous service */
		data->cur = NULL;
		return BT_GATT_ITER_CONTINUE;
	}

	if (data->cur != NULL) {
		data->cur->end_handle = handle;
	}

	return BT_GATT_ITER_CONTINUE;
}

static void sdp_publish(void)
{
	static bool sdp_published;
	struct sdp_build_data data = {0};

	/* bt_disable() keeps the SDP database, so the records exist after the
	 * first bt_enable()
	 */
	if (sdp_published) {
		return;
	}

	sdp_published = true;

	bt_dev_lock();
	bt_gatt_foreach_attr(BT_ATT_FIRST_ATTRIBUTE_HANDLE, BT_ATT_LAST_ATTRIBUTE_HANDLE,
			     sdp_build_cb, &data);
	bt_dev_unlock();

	for (size_t i = 0U; i < data.count; i++) {
		struct att_br_sdp_record *rec = &sdp_records[i];
		int err;

		err = bt_sdp_register_service(&rec->record);
		if (err != 0) {
			LOG_ERR("Failed to register SDP record for handle 0x%04x (err %d)",
				rec->start_handle, err);
			continue;
		}

		LOG_DBG("SDP record 0x%08x for handles 0x%04x-0x%04x", rec->record_handle,
			rec->start_handle, rec->end_handle);
	}
}

void bt_att_br_init(void)
{
	int err;

	/* bt_disable() keeps the BR/EDR L2CAP servers, so it exists after the
	 * first bt_enable()
	 */
	err = bt_l2cap_br_server_register(&att_br_server);
	if ((err != 0) && (err != -EEXIST)) {
		LOG_ERR("ATT L2CAP server register failed (%d)", err);
		return;
	}

	sdp_publish();
}
