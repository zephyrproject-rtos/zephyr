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
#include "sdp_internal.h"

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
 * Part C 15.4 requires a record for every GATT-based service supported on
 * BR/EDR. The GATT server publishes a record for every primary service,
 * including the ones that do not support BR/EDR yet; excluding those is a
 * follow-up.
 */
enum att_br_sdp_state {
	ATT_BR_SDP_FREE,
	ATT_BR_SDP_REGISTERED,
	ATT_BR_SDP_KEPT,
	ATT_BR_SDP_PENDING,
};

enum sdp_record_attr_index {
	SDP_RECORD_ATTR_HANDLE,
	SDP_RECORD_ATTR_SVCLASS_ID_LIST,
	SDP_RECORD_ATTR_PROTO_DESC_LIST,
	SDP_RECORD_ATTR_BROWSE_GRP_LIST,
	SDP_RECORD_ATTR_COUNT,
};

enum sdp_record_proto_index {
	SDP_RECORD_PROTO_L2CAP,
	SDP_RECORD_PROTO_ATT,
	SDP_RECORD_PROTO_COUNT,
};

enum sdp_record_att_proto_index {
	SDP_RECORD_ATT_PROTO_UUID,
	SDP_RECORD_ATT_PROTO_START_HANDLE,
	SDP_RECORD_ATT_PROTO_END_HANDLE,
	SDP_RECORD_ATT_PROTO_COUNT,
};

enum sdp_record_l2cap_proto_index {
	SDP_RECORD_L2CAP_PROTO_UUID,
	SDP_RECORD_L2CAP_PROTO_PSM,
	SDP_RECORD_L2CAP_PROTO_COUNT,
};

struct att_br_sdp_record {
	struct bt_sdp_record record;
	struct bt_sdp_attribute attrs[SDP_RECORD_ATTR_COUNT];
	struct bt_sdp_data_elem svclass_id;
	struct bt_sdp_data_elem proto_list[SDP_RECORD_PROTO_COUNT];
	struct bt_sdp_data_elem att_proto[SDP_RECORD_ATT_PROTO_COUNT];
	uint32_t record_handle;
	uint16_t start_handle;
	uint16_t end_handle;
	union {
		uint16_t u16;
		uint32_t u32;
		uint8_t u128[BT_UUID_SIZE_128];
	} uuid;
	uint8_t uuid_type;
	uint8_t state;
};

static struct att_br_sdp_record sdp_records[CONFIG_BT_ATT_BR_SDP_RECORDS];

/* How long to wait for an open SDP session to close before the next rebuild */
#define SDP_UPDATE_RETRY K_SECONDS(1)

static bool sdp_record_init(struct att_br_sdp_record *rec, const struct bt_uuid *uuid,
			    uint16_t start_handle, uint16_t end_handle)
{
	/* The same in every record, so static */
	static const uint16_t l2cap_uuid = BT_SDP_PROTO_L2CAP;
	static const uint16_t att_psm = BT_ATT_PSM;
	static const uint16_t att_uuid = BT_SDP_PROTO_ATT;
	static const uint16_t browse_group = BT_SDP_PUBLIC_BROWSE_GROUP;
	static const struct bt_sdp_data_elem sdp_l2cap_proto[SDP_RECORD_L2CAP_PROTO_COUNT] = {
		{BT_SDP_TYPE_SIZE(BT_SDP_UUID16), &l2cap_uuid},
		{BT_SDP_TYPE_SIZE(BT_SDP_UINT16), &att_psm},
	};
	static const struct bt_sdp_data_elem sdp_browse_group = {
		BT_SDP_TYPE_SIZE(BT_SDP_UUID16), &browse_group,
	};
	struct bt_sdp_data_elem *class_id = &rec->svclass_id;
	uint32_t l2cap_proto_len;
	uint32_t att_proto_len;
	uint32_t proto_list_len;

	if (uuid->type != BT_UUID_TYPE_16 && uuid->type != BT_UUID_TYPE_32 &&
	    uuid->type != BT_UUID_TYPE_128) {
		LOG_WRN("Unsupported UUID type %u", uuid->type);
		return false;
	}

	(void)memset(rec, 0, sizeof(*rec));
	rec->uuid_type = uuid->type;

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
	case BT_UUID_TYPE_128:
		(void)memcpy(rec->uuid.u128, BT_UUID_128(uuid)->val, sizeof(rec->uuid.u128));
		*class_id =
			(struct bt_sdp_data_elem){BT_SDP_TYPE_SIZE(BT_SDP_UUID128), rec->uuid.u128};
		break;
	default:
		return false;
	}

	rec->start_handle = start_handle;
	rec->end_handle = end_handle;

	rec->att_proto[SDP_RECORD_ATT_PROTO_UUID] =
		(struct bt_sdp_data_elem){BT_SDP_TYPE_SIZE(BT_SDP_UUID16), &att_uuid};
	rec->att_proto[SDP_RECORD_ATT_PROTO_START_HANDLE] =
		(struct bt_sdp_data_elem){BT_SDP_TYPE_SIZE(BT_SDP_UINT16), &rec->start_handle};
	rec->att_proto[SDP_RECORD_ATT_PROTO_END_HANDLE] =
		(struct bt_sdp_data_elem){BT_SDP_TYPE_SIZE(BT_SDP_UINT16), &rec->end_handle};

	l2cap_proto_len = sdp_l2cap_proto[SDP_RECORD_L2CAP_PROTO_UUID].total_size +
			  sdp_l2cap_proto[SDP_RECORD_L2CAP_PROTO_PSM].total_size;
	att_proto_len = rec->att_proto[SDP_RECORD_ATT_PROTO_UUID].total_size +
			rec->att_proto[SDP_RECORD_ATT_PROTO_START_HANDLE].total_size +
			rec->att_proto[SDP_RECORD_ATT_PROTO_END_HANDLE].total_size;
	rec->proto_list[SDP_RECORD_PROTO_L2CAP] = (struct bt_sdp_data_elem){
		BT_SDP_TYPE_SIZE_VAR(BT_SDP_SEQ8, l2cap_proto_len), sdp_l2cap_proto};
	rec->proto_list[SDP_RECORD_PROTO_ATT] = (struct bt_sdp_data_elem){
		BT_SDP_TYPE_SIZE_VAR(BT_SDP_SEQ8, att_proto_len), rec->att_proto};
	proto_list_len = rec->proto_list[SDP_RECORD_PROTO_L2CAP].total_size +
			 rec->proto_list[SDP_RECORD_PROTO_ATT].total_size;

	/* Attributes in ascending ID order, the record handle first */
	rec->attrs[SDP_RECORD_ATTR_HANDLE] = (struct bt_sdp_attribute){
		BT_SDP_ATTR_RECORD_HANDLE, {BT_SDP_TYPE_SIZE(BT_SDP_UINT32), &rec->record_handle}};
	rec->attrs[SDP_RECORD_ATTR_SVCLASS_ID_LIST] = (struct bt_sdp_attribute){
		BT_SDP_ATTR_SVCLASS_ID_LIST,
		{BT_SDP_TYPE_SIZE_VAR(BT_SDP_SEQ8, class_id->total_size), &rec->svclass_id}};
	rec->attrs[SDP_RECORD_ATTR_PROTO_DESC_LIST] = (struct bt_sdp_attribute){
		BT_SDP_ATTR_PROTO_DESC_LIST,
		{BT_SDP_TYPE_SIZE_VAR(BT_SDP_SEQ8, proto_list_len), rec->proto_list}};
	rec->attrs[SDP_RECORD_ATTR_BROWSE_GRP_LIST] = (struct bt_sdp_attribute){
		BT_SDP_ATTR_BROWSE_GRP_LIST,
		{BT_SDP_TYPE_SIZE_VAR(BT_SDP_SEQ8, sdp_browse_group.total_size),
		 &sdp_browse_group}};

	rec->record.attrs = rec->attrs;
	rec->record.attr_count = ARRAY_SIZE(rec->attrs);

	return true;
}

static bool sdp_record_matches(const struct att_br_sdp_record *rec,
			       const struct bt_uuid *uuid, uint16_t start_handle,
			       uint16_t end_handle)
{
	if (rec->start_handle != start_handle || rec->end_handle != end_handle ||
	    rec->uuid_type != uuid->type) {
		return false;
	}

	switch (uuid->type) {
	case BT_UUID_TYPE_16:
		return rec->uuid.u16 == BT_UUID_16(uuid)->val;
	case BT_UUID_TYPE_32:
		return rec->uuid.u32 == BT_UUID_32(uuid)->val;
	case BT_UUID_TYPE_128:
		return memcmp(rec->uuid.u128, BT_UUID_128(uuid)->val,
			      sizeof(rec->uuid.u128)) == 0;
	default:
		return false;
	}
}

static bool sdp_service_gap_or_gatt(const struct bt_uuid *uuid)
{
	return (bt_uuid_cmp(uuid, BT_UUID_GAP) == 0) || (bt_uuid_cmp(uuid, BT_UUID_GATT) == 0);
}

struct sdp_service_data {
	bool gap_gatt;
	void (*cb)(const struct bt_uuid *uuid, uint16_t start_handle, uint16_t end_handle,
		   void *user_data);
	void *user_data;
	const struct bt_uuid *cur_uuid;
	uint16_t cur_start;
	uint16_t cur_end;
	bool in_service;
};

static void sdp_service_finish(struct sdp_service_data *data)
{
	if (!data->in_service) {
		return;
	}

	data->in_service = false;
	if (sdp_service_gap_or_gatt(data->cur_uuid) == data->gap_gatt) {
		data->cb(data->cur_uuid, data->cur_start, data->cur_end, data->user_data);
	}
}

static uint8_t sdp_build_cb(const struct bt_gatt_attr *attr, uint16_t handle, void *user_data)
{
	struct sdp_service_data *data = user_data;

	if (bt_uuid_cmp(attr->uuid, BT_UUID_GATT_PRIMARY) == 0) {
		sdp_service_finish(data);
		data->in_service = true;
		data->cur_uuid = attr->user_data;
		data->cur_start = handle;
		data->cur_end = handle;
		return BT_GATT_ITER_CONTINUE;
	}

	if (bt_uuid_cmp(attr->uuid, BT_UUID_GATT_SECONDARY) == 0) {
		/* A secondary service ends the group of the previous service */
		sdp_service_finish(data);
		return BT_GATT_ITER_CONTINUE;
	}

	if (data->in_service) {
		data->cur_end = handle;
	}

	return BT_GATT_ITER_CONTINUE;
}

static void sdp_foreach_service(bool gap_gatt,
				void (*cb)(const struct bt_uuid *uuid, uint16_t start_handle,
					   uint16_t end_handle, void *user_data),
				void *user_data)
{
	struct sdp_service_data data = {
		.gap_gatt = gap_gatt,
		.cb = cb,
		.user_data = user_data,
	};

	bt_gatt_foreach_attr(BT_ATT_FIRST_ATTRIBUTE_HANDLE, BT_ATT_LAST_ATTRIBUTE_HANDLE,
			     sdp_build_cb, &data);
	sdp_service_finish(&data);
}

/* Build the GAP and GATT records first, so that they always fit */
static void sdp_foreach_service_all(void (*cb)(const struct bt_uuid *uuid, uint16_t start_handle,
					       uint16_t end_handle, void *user_data),
				    void *user_data)
{
	sdp_foreach_service(true, cb, user_data);
	sdp_foreach_service(false, cb, user_data);
}

struct sdp_build_data {
	size_t count;
	size_t dropped;
};

static void sdp_mark_kept_cb(const struct bt_uuid *uuid, uint16_t start_handle,
			     uint16_t end_handle, void *user_data)
{
	ARG_UNUSED(user_data);

	ARRAY_FOR_EACH_PTR(sdp_records, rec) {
		if (rec->state != ATT_BR_SDP_REGISTERED) {
			continue;
		}

		if (sdp_record_matches(rec, uuid, start_handle, end_handle)) {
			rec->state = ATT_BR_SDP_KEPT;
			return;
		}
	}
}

static void sdp_build_pending_cb(const struct bt_uuid *uuid, uint16_t start_handle,
				 uint16_t end_handle, void *user_data)
{
	struct sdp_build_data *data = user_data;

	ARRAY_FOR_EACH_PTR(sdp_records, rec) {
		if (rec->state == ATT_BR_SDP_KEPT &&
		    sdp_record_matches(rec, uuid, start_handle, end_handle)) {
			data->count++;
			return;
		}
	}

	ARRAY_FOR_EACH_PTR(sdp_records, rec) {
		if (rec->state != ATT_BR_SDP_FREE) {
			continue;
		}

		if (!sdp_record_init(rec, uuid, start_handle, end_handle)) {
			data->dropped++;
			return;
		}

		rec->state = ATT_BR_SDP_PENDING;
		data->count++;
		return;
	}

	data->dropped++;
}

static void sdp_update_handler(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct sdp_build_data data = {0};
	static bool sdp_update_busy_logged;

	ARRAY_FOR_EACH_PTR(sdp_records, rec) {
		if (rec->state == ATT_BR_SDP_KEPT) {
			rec->state = ATT_BR_SDP_REGISTERED;
		}
	}

	/* The records can only be removed when no SDP session is open */
	if (bt_sdp_has_active_channel()) {
		if (!sdp_update_busy_logged) {
			LOG_WRN("SDP record update waits for an active SDP session to close");
			sdp_update_busy_logged = true;
		}

		/* Retry once the SDP session has been closed */
		(void)bt_work_reschedule(dwork, SDP_UPDATE_RETRY);
		return;
	}

	sdp_update_busy_logged = false;

	/* Keep the records of the services that did not change */
	bt_dev_lock();
	sdp_foreach_service_all(sdp_mark_kept_cb, NULL);
	bt_dev_unlock();

	ARRAY_FOR_EACH_PTR(sdp_records, rec) {
		int err;

		if (rec->state != ATT_BR_SDP_REGISTERED) {
			continue;
		}

		err = bt_sdp_unregister_service(&rec->record);
		if (err == 0 || err == -ENOENT) {
			rec->state = ATT_BR_SDP_FREE;
			continue;
		}

		if (err == -EBUSY) {
			/* Retry once the SDP session has been closed */
			(void)bt_work_reschedule(dwork, SDP_UPDATE_RETRY);
			return;
		}

		LOG_WRN("Failed to unregister SDP record (err %d)", err);
		(void)bt_work_reschedule(dwork, SDP_UPDATE_RETRY);
		return;
	}

	/* bt_gatt_service_register() and bt_gatt_service_unregister() change the
	 * attribute database under the host lock
	 */
	bt_dev_lock();

	sdp_foreach_service_all(sdp_build_pending_cb, &data);

	ARRAY_FOR_EACH_PTR(sdp_records, rec) {
		if (rec->state == ATT_BR_SDP_KEPT) {
			rec->state = ATT_BR_SDP_REGISTERED;
		}
	}

	bt_dev_unlock();

	if (data.dropped > 0U) {
		LOG_WRN("%zu of %zu services not published in SDP, increase "
			"CONFIG_BT_ATT_BR_SDP_RECORDS",
			data.dropped, data.count + data.dropped);
	}

	ARRAY_FOR_EACH_PTR(sdp_records, rec) {
		int err;

		if (rec->state != ATT_BR_SDP_PENDING) {
			continue;
		}

		err = bt_sdp_register_service(&rec->record);
		if (err != 0) {
			LOG_ERR("Failed to register SDP record for handle 0x%04x (err %d)",
				rec->start_handle, err);
			rec->state = ATT_BR_SDP_FREE;
			continue;
		}

		rec->state = ATT_BR_SDP_REGISTERED;

		LOG_DBG("SDP record 0x%08x for handles 0x%04x-0x%04x", rec->record_handle,
			rec->start_handle, rec->end_handle);
	}
}

void bt_att_br_db_changed(void)
{
	static K_WORK_DELAYABLE_DEFINE(sdp_update_work, sdp_update_handler);

	(void)bt_work_reschedule(&sdp_update_work, K_NO_WAIT);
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

	/* Like the later rebuilds, so that they never run concurrently */
	bt_att_br_db_changed();
}
