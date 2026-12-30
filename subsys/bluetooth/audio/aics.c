/*
 * Copyright (c) 2020 Bose Corporation
 * Copyright (c) 2020-2026 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/types.h>

#include <zephyr/autoconf.h>
#include <zephyr/bluetooth/att.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/audio/aics.h>
#include <zephyr/bluetooth/uuid.h>
#include <zephyr/device.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>
#include <zephyr/sys/util_macro.h>
#include <zephyr/sys/util_utf8.h>
#include <zephyr/sys/clock.h>
#include <zephyr/sys/zassert.h>
#include <zephyr/toolchain.h>

#include "aics_internal.h"
#include "audio_internal.h"

#define LOG_LEVEL CONFIG_BT_AICS_LOG_LEVEL
#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(bt_aics);

ZASSERT_MODULE(DEFAULT); /* for BT_AUDIO_LOCK_ASSERT */

#define VALID_AICS_OPCODE(opcode)                                              \
	((opcode) >= BT_AICS_OPCODE_SET_GAIN && (opcode) <= BT_AICS_OPCODE_SET_AUTO)

#define AICS_CP_LEN                 0x02U
#define AICS_CP_SET_GAIN_LEN        0x03U

/* Mutex that should guard all access to aics_insts and the individual instances in that array */
static K_MUTEX_DEFINE(aics_mutex);

#if defined(CONFIG_BT_AICS)

static ssize_t write_description(struct bt_conn *conn,
				 const struct bt_gatt_attr *attr,
				 const void *buf, uint16_t len, uint16_t offset,
				 uint8_t flags);

static ssize_t write_aics_control(struct bt_conn *conn,
				  const struct bt_gatt_attr *attr,
				  const void *buf, uint16_t len,
				  uint16_t offset, uint8_t flags);

static void aics_state_cfg_changed(const struct bt_gatt_attr *attr,
				   uint16_t value);
static ssize_t read_aics_state(struct bt_conn *conn,
			       const struct bt_gatt_attr *attr,
			       void *buf, uint16_t len, uint16_t offset);
static ssize_t read_aics_gain_settings(struct bt_conn *conn,
				       const struct bt_gatt_attr *attr,
				       void *buf, uint16_t len,
				       uint16_t offset);
static ssize_t read_type(struct bt_conn *conn, const struct bt_gatt_attr *attr,
			 void *buf, uint16_t len, uint16_t offset);
static void aics_input_status_cfg_changed(const struct bt_gatt_attr *attr,
					  uint16_t value);
static ssize_t read_input_status(struct bt_conn *conn,
				 const struct bt_gatt_attr *attr,
				 void *buf, uint16_t len, uint16_t offset);
static void aics_description_cfg_changed(const struct bt_gatt_attr *attr,
					 uint16_t value);
static ssize_t read_description(struct bt_conn *conn,
				const struct bt_gatt_attr *attr, void *buf,
				uint16_t len, uint16_t offset);

#define BT_AICS_SERVICE_DEFINITION(_aics) {                                    \
	BT_GATT_SECONDARY_SERVICE(BT_UUID_AICS),                               \
	BT_AUDIO_CHRC(BT_UUID_AICS_STATE,                                      \
		      BT_GATT_CHRC_READ | BT_GATT_CHRC_NOTIFY,                 \
		      BT_GATT_PERM_READ_ENCRYPT,                               \
		      read_aics_state, NULL, &_aics),                          \
	BT_AUDIO_CCC(aics_state_cfg_changed),                                  \
	BT_AUDIO_CHRC(BT_UUID_AICS_GAIN_SETTINGS,                              \
		      BT_GATT_CHRC_READ,                                       \
		      BT_GATT_PERM_READ_ENCRYPT,                               \
		      read_aics_gain_settings, NULL, &_aics),                  \
	BT_AUDIO_CHRC(BT_UUID_AICS_INPUT_TYPE,                                 \
		      BT_GATT_CHRC_READ,                                       \
		      BT_GATT_PERM_READ_ENCRYPT,                               \
		      read_type, NULL, &_aics),                                \
	BT_AUDIO_CHRC(BT_UUID_AICS_INPUT_STATUS,                               \
		      BT_GATT_CHRC_READ | BT_GATT_CHRC_NOTIFY,                 \
		      BT_GATT_PERM_READ_ENCRYPT,                               \
		      read_input_status, NULL, &_aics),                        \
	BT_AUDIO_CCC(aics_input_status_cfg_changed),                           \
	BT_AUDIO_CHRC(BT_UUID_AICS_CONTROL,                                    \
		      BT_GATT_CHRC_WRITE,                                      \
		      BT_GATT_PERM_WRITE_ENCRYPT,                              \
		      NULL, write_aics_control, &_aics),                       \
	BT_AUDIO_CHRC(BT_UUID_AICS_DESCRIPTION,                                \
		      BT_GATT_CHRC_READ | BT_GATT_CHRC_NOTIFY,                 \
		      BT_GATT_PERM_READ_ENCRYPT,                               \
		      read_description, write_description, &_aics),            \
	BT_AUDIO_CCC(aics_description_cfg_changed)                             \
	}


static struct bt_aics aics_insts[CONFIG_BT_AICS_MAX_INSTANCE_COUNT];
static uint32_t instance_cnt;
BT_GATT_SERVICE_INSTANCE_DEFINE(aics_service_list, aics_insts,
				CONFIG_BT_AICS_MAX_INSTANCE_COUNT,
				BT_AICS_SERVICE_DEFINITION);

static void aics_state_cfg_changed(const struct bt_gatt_attr *attr,
				   uint16_t value)
{
	ARG_UNUSED(attr);

	LOG_DBG("value 0x%04x", value);
}

static ssize_t read_aics_state(struct bt_conn *conn,
			       const struct bt_gatt_attr *attr, void *buf,
			       uint16_t len, uint16_t offset)
{
	struct bt_aics *inst = BT_AUDIO_CHRC_USER_DATA(attr);
	ssize_t ret;

	bt_audio_mutex_lock_forever(&aics_mutex);

	LOG_DBG("gain %d, mute %u, gain_mode %s (0x%02X), counter %u", inst->srv.state.gain,
		inst->srv.state.mute, bt_aics_mode_to_str(inst->srv.state.gain_mode),
		inst->srv.state.gain_mode, inst->srv.state.change_counter);

	ret = bt_gatt_attr_read(conn, attr, buf, len, offset, &inst->srv.state,
				sizeof(inst->srv.state));

	bt_audio_mutex_unlock(&aics_mutex);

	return ret;
}

static ssize_t read_aics_gain_settings(struct bt_conn *conn,
				       const struct bt_gatt_attr *attr,
				       void *buf, uint16_t len, uint16_t offset)
{
	struct bt_aics *inst = BT_AUDIO_CHRC_USER_DATA(attr);
	ssize_t ret;

	bt_audio_mutex_lock_forever(&aics_mutex);

	LOG_DBG("units %u, min %d, max %d", inst->srv.gain_settings.units,
		inst->srv.gain_settings.minimum, inst->srv.gain_settings.maximum);

	ret = bt_gatt_attr_read(conn, attr, buf, len, offset, &inst->srv.gain_settings,
				sizeof(inst->srv.gain_settings));

	bt_audio_mutex_unlock(&aics_mutex);

	return ret;
}

static ssize_t read_type(struct bt_conn *conn, const struct bt_gatt_attr *attr,
			 void *buf, uint16_t len, uint16_t offset)
{
	struct bt_aics *inst = BT_AUDIO_CHRC_USER_DATA(attr);
	ssize_t ret;

	bt_audio_mutex_lock_forever(&aics_mutex);

	LOG_DBG("%u", inst->srv.type);

	ret = bt_gatt_attr_read(conn, attr, buf, len, offset, &inst->srv.type,
				sizeof(inst->srv.type));

	bt_audio_mutex_unlock(&aics_mutex);

	return ret;
}

static void aics_input_status_cfg_changed(const struct bt_gatt_attr *attr,
					  uint16_t value)
{
	ARG_UNUSED(attr);

	LOG_DBG("value 0x%04x", value);
}

static ssize_t read_input_status(struct bt_conn *conn,
				 const struct bt_gatt_attr *attr, void *buf,
				 uint16_t len, uint16_t offset)
{
	struct bt_aics *inst = BT_AUDIO_CHRC_USER_DATA(attr);
	ssize_t ret;

	bt_audio_mutex_lock_forever(&aics_mutex);

	LOG_DBG("%u", inst->srv.status);

	ret = bt_gatt_attr_read(conn, attr, buf, len, offset, &inst->srv.status,
				sizeof(inst->srv.status));

	bt_audio_mutex_unlock(&aics_mutex);

	return ret;
}

static const char *aics_notify_str(enum bt_aics_notify notify)
{
	switch (notify) {
	case AICS_NOTIFY_STATE:
		return "state";
	case AICS_NOTIFY_DESCRIPTION:
		return "description";
	case AICS_NOTIFY_STATUS:
		return "status";
	default:
		return "unknown";
	}
}

static void aics_disconnected(struct bt_conn *conn, uint8_t reason)
{
	ARG_UNUSED(reason);

	if (!bt_conn_is_type(conn, BT_CONN_TYPE_LE)) {
		return;
	}

	for (size_t i = 0U; i < ARRAY_SIZE(aics_insts); i++) {
		atomic_clear(aics_insts[i].srv.notify_conn[bt_conn_index(conn)]);
	}
}

BT_CONN_CB_DEFINE(aics_conn_callbacks) = {
	.disconnected = aics_disconnected,
};

static bool notify_conn(struct bt_conn *conn, struct bt_aics *inst, enum bt_aics_notify notify,
			const struct bt_uuid *uuid, const void *data, uint16_t len)
{
	const struct bt_gatt_attr *attr;
	int err;

	BT_AUDIO_LOCK_ASSERT(&aics_mutex);

	attr = bt_gatt_find_by_uuid(inst->srv.service_p->attrs, inst->srv.service_p->attr_count,
				    uuid);
	if (attr == NULL || !bt_gatt_is_subscribed(conn, attr, BT_GATT_CCC_NOTIFY)) {
		return false;
	}

	if (notify == AICS_NOTIFY_DESCRIPTION) {
		int max_ntf_size = bt_att_get_max_notify_size(conn, BT_ATT_CHAN_OPT_NONE);

		if (max_ntf_size < 0) {
			__ASSERT(max_ntf_size != -EINVAL, "Unexpected -EINVAL");
			LOG_DBG("Failed to get max notification size for %p: %d", (void *)conn,
				max_ntf_size);
			return false;
		}

		if (len > (uint16_t)max_ntf_size) {
			LOG_DBG("Truncating %s notification to %d (was %u) for %p",
				aics_notify_str(notify), max_ntf_size, len, (void *)conn);
			len = (uint16_t)max_ntf_size;
		}
	}

	err = bt_gatt_notify(conn, attr, data, len);
	if (err == -ENOMEM) {
		atomic_set_bit(inst->srv.notify_conn[bt_conn_index(conn)], notify);
		return true;
	} else if (err < 0 && err != -ENOTCONN) {
		LOG_ERR("Notify %s err %d", aics_notify_str(notify), err);
	} else {
		/* Notification sent successfully or peer disconnected */
	}

	return false;
}

struct aics_work_ctx {
	struct bt_aics *inst;
	bool state_changed;
	bool desc_changed;
	bool status_changed;
	bool retry;
};

static void notify_conn_cb(struct bt_conn *conn, void *user_data)
{
	struct aics_work_ctx *ctx = user_data;
	struct bt_aics *inst = ctx->inst;
	struct bt_conn_info info;
	uint8_t idx;
	int err;

	err = bt_conn_get_info(conn, &info);
	if (err != 0 || info.state != BT_CONN_STATE_CONNECTED) {
		return;
	}

	idx = bt_conn_index(conn);

	if (ctx->state_changed) {
		atomic_set_bit(inst->srv.notify_conn[idx], AICS_NOTIFY_STATE);
	}
	if (atomic_test_and_clear_bit(inst->srv.notify_conn[idx], AICS_NOTIFY_STATE)) {
		if (notify_conn(conn, inst, AICS_NOTIFY_STATE, BT_UUID_AICS_STATE, &inst->srv.state,
				sizeof(inst->srv.state))) {
			ctx->retry = true;
		}
	}

	if (ctx->desc_changed) {
		atomic_set_bit(inst->srv.notify_conn[idx], AICS_NOTIFY_DESCRIPTION);
	}
	if (atomic_test_and_clear_bit(inst->srv.notify_conn[idx], AICS_NOTIFY_DESCRIPTION)) {
		if (notify_conn(conn, inst, AICS_NOTIFY_DESCRIPTION, BT_UUID_AICS_DESCRIPTION,
				&inst->srv.description, strlen(inst->srv.description))) {
			ctx->retry = true;
		}
	}

	if (ctx->status_changed) {
		atomic_set_bit(inst->srv.notify_conn[idx], AICS_NOTIFY_STATUS);
	}
	if (atomic_test_and_clear_bit(inst->srv.notify_conn[idx], AICS_NOTIFY_STATUS)) {
		if (notify_conn(conn, inst, AICS_NOTIFY_STATUS, BT_UUID_AICS_INPUT_STATUS,
				&inst->srv.status, sizeof(inst->srv.status))) {
			ctx->retry = true;
		}
	}
}

static void notify_work_handler(struct k_work *work)
{
	struct k_work_delayable *d_work = k_work_delayable_from_work(work);
	struct bt_aics *inst = CONTAINER_OF(d_work, struct bt_aics, srv.notify_work);
	struct aics_work_ctx ctx = {
		.inst = inst,
		.retry = false,
	};
	int err;

	err = k_mutex_lock(&aics_mutex, K_NO_WAIT);
	if (err != 0) {
		LOG_DBG("Mutex lock failed (%d), rescheduling", err);
		err = k_work_reschedule(d_work, K_USEC(BT_AUDIO_NOTIFY_RETRY_DELAY_US));
		if (err < 0) {
			LOG_ERR("Failed to reschedule notification err %d", err);
		}

		return;
	}

	ctx.state_changed = atomic_test_and_clear_bit(inst->srv.notify, AICS_NOTIFY_STATE);
	ctx.desc_changed = atomic_test_and_clear_bit(inst->srv.notify, AICS_NOTIFY_DESCRIPTION);
	ctx.status_changed = atomic_test_and_clear_bit(inst->srv.notify, AICS_NOTIFY_STATUS);

	bt_conn_foreach(BT_CONN_TYPE_LE, notify_conn_cb, &ctx);

	if (ctx.retry) {
		err = k_work_schedule(d_work, K_USEC(BT_AUDIO_NOTIFY_RETRY_DELAY_US));
		if (err < 0) {
			LOG_ERR("Failed to reschedule notification err %d", err);
		}
	}

	bt_audio_mutex_unlock(&aics_mutex);
}

static void value_changed(struct bt_aics *inst, enum bt_aics_notify notify)
{
	int err;

	atomic_set_bit(inst->srv.notify, notify);

	err = k_work_reschedule(&inst->srv.notify_work, K_NO_WAIT);
	if (err < 0) {
		LOG_ERR("Failed to reschedule %s notification err %d", aics_notify_str(notify),
			err);
	}
}
#else
#define value_changed(...)
#endif /* CONFIG_BT_AICS */

static uint8_t valid_control_point_write(uint16_t len, uint16_t offset,
					 const struct bt_aics_gain_control *cp,
					 uint8_t change_counter)
{
	if (offset != 0U) {
		LOG_DBG("Invalid offset: %u", offset);
		return BT_ATT_ERR_INVALID_OFFSET;
	}

	if (len == 0U || cp == NULL) {
		LOG_DBG("Invalid length (%u) or NULL data (%p)", len, cp);
		return BT_ATT_ERR_INVALID_ATTRIBUTE_LEN;
	}

	/* Check opcode before length */
	if (!VALID_AICS_OPCODE(cp->cp.opcode)) {
		LOG_DBG("Invalid opcode %u", cp->cp.opcode);
		return BT_AICS_ERR_OP_NOT_SUPPORTED;
	}

	const uint16_t expected_len =
		(cp->cp.opcode == BT_AICS_OPCODE_SET_GAIN) ? AICS_CP_SET_GAIN_LEN : AICS_CP_LEN;

	if (len != expected_len) {
		LOG_DBG("Invalid length: %u", len);
		return BT_ATT_ERR_INVALID_ATTRIBUTE_LEN;
	}

	LOG_DBG("Opcode %u, counter %u", cp->cp.opcode, cp->cp.counter);
	if (cp->cp.counter != change_counter) {
		LOG_DBG("Invalid counter: %u != %u", cp->cp.counter, change_counter);
		return BT_AICS_ERR_INVALID_COUNTER;
	}

	return BT_ATT_ERR_SUCCESS;
}

static uint8_t handle_set_gain_op(struct bt_aics *inst, const struct bt_aics_gain_control *cp,
				  bool *state_change)
{
	BT_AUDIO_LOCK_ASSERT(&aics_mutex);

	LOG_DBG("Set gain %d", cp->gain_setting);
	if (cp->gain_setting < inst->srv.gain_settings.minimum ||
	    cp->gain_setting > inst->srv.gain_settings.maximum) {
		return BT_AICS_ERR_OUT_OF_RANGE;
	}

	if (inst->srv.state.gain != cp->gain_setting) {
		inst->srv.state.gain = cp->gain_setting;
		*state_change = true;
	}

	return BT_ATT_ERR_SUCCESS;
}

static uint8_t handle_unmute_op(struct bt_aics *inst, bool *state_change)
{
	BT_AUDIO_LOCK_ASSERT(&aics_mutex);

	LOG_DBG("Unmute");
	if (inst->srv.state.mute == BT_AICS_STATE_MUTE_DISABLED) {
		return BT_AICS_ERR_MUTE_DISABLED;
	}
	if (inst->srv.state.mute != BT_AICS_STATE_UNMUTED) {
		inst->srv.state.mute = BT_AICS_STATE_UNMUTED;
		*state_change = true;
	}

	return BT_ATT_ERR_SUCCESS;
}

static uint8_t handle_mute_op(struct bt_aics *inst, bool *state_change)
{
	BT_AUDIO_LOCK_ASSERT(&aics_mutex);

	LOG_DBG("Mute");

	if (inst->srv.state.mute == BT_AICS_STATE_MUTE_DISABLED) {
		return BT_AICS_ERR_MUTE_DISABLED;
	}

	if (inst->srv.state.mute != BT_AICS_STATE_MUTED) {
		inst->srv.state.mute = BT_AICS_STATE_MUTED;
		*state_change = true;
	}

	return BT_ATT_ERR_SUCCESS;
}

static uint8_t handle_set_manual_mode_op(struct bt_aics *inst, bool *state_change)
{
	BT_AUDIO_LOCK_ASSERT(&aics_mutex);

	LOG_DBG("Set manual mode");

	if (BT_AICS_INPUT_MODE_IMMUTABLE(inst->srv.state.gain_mode)) {
		return BT_AICS_ERR_GAIN_MODE_NOT_ALLOWED;
	}

	if (inst->srv.state.gain_mode != BT_AICS_MODE_MANUAL) {
		inst->srv.state.gain_mode = BT_AICS_MODE_MANUAL;
		*state_change = true;
	}

	return BT_ATT_ERR_SUCCESS;
}
static uint8_t handle_set_automatic_mode_op(struct bt_aics *inst, bool *state_change)
{
	BT_AUDIO_LOCK_ASSERT(&aics_mutex);

	LOG_DBG("Set automatic mode");

	if (BT_AICS_INPUT_MODE_IMMUTABLE(inst->srv.state.gain_mode)) {
		return BT_AICS_ERR_GAIN_MODE_NOT_ALLOWED;
	}

	if (inst->srv.state.gain_mode != BT_AICS_MODE_AUTO) {
		inst->srv.state.gain_mode = BT_AICS_MODE_AUTO;
		*state_change = true;
	}

	return BT_ATT_ERR_SUCCESS;
}

static ssize_t aics_control_write(struct bt_aics *inst, const void *buf, uint16_t len,
				  uint16_t offset, bool *state_change)
{
	const struct bt_aics_gain_control *cp = buf;
	int ret;

	BT_AUDIO_LOCK_ASSERT(&aics_mutex);

	ret = valid_control_point_write(len, offset, cp, inst->srv.state.change_counter);
	if (ret != BT_ATT_ERR_SUCCESS) {
		return BT_GATT_ERR(ret);
	}

	switch (cp->cp.opcode) {
	case BT_AICS_OPCODE_SET_GAIN:
		ret = handle_set_gain_op(inst, cp, state_change);
		break;
	case BT_AICS_OPCODE_UNMUTE:
		ret = handle_unmute_op(inst, state_change);
		break;
	case BT_AICS_OPCODE_MUTE:
		ret = handle_mute_op(inst, state_change);
		break;
	case BT_AICS_OPCODE_SET_MANUAL:
		ret = handle_set_manual_mode_op(inst, state_change);
		break;
	case BT_AICS_OPCODE_SET_AUTO:
		ret = handle_set_automatic_mode_op(inst, state_change);
		break;
	default:
		ret = BT_AICS_ERR_OP_NOT_SUPPORTED;
	}

	if (ret != BT_ATT_ERR_SUCCESS) {
		return BT_GATT_ERR(ret);
	}

	if (*state_change) {
		inst->srv.state.change_counter++; /* May overflow which is OK */

		LOG_DBG("New state: gain %d, mute %u, gain_mode %s (0x%02X), counter %u",
			inst->srv.state.gain, inst->srv.state.mute,
			bt_aics_mode_to_str(inst->srv.state.gain_mode), inst->srv.state.gain_mode,
			inst->srv.state.change_counter);

		value_changed(inst, AICS_NOTIFY_STATE);
	}

	return len;
}

static void clear_cb_pending(struct bt_aics *inst)
{
	bt_audio_mutex_lock_forever(&aics_mutex);
	inst->srv.cb_pending = false;
	bt_audio_mutex_unlock(&aics_mutex);
}

#if defined(CONFIG_BT_AICS)
static ssize_t write_aics_control(struct bt_conn *conn, const struct bt_gatt_attr *attr,
				  const void *buf, uint16_t len, uint16_t offset, uint8_t flags)
{
	struct bt_aics *inst = BT_AUDIO_CHRC_USER_DATA(attr);
	bt_aics_state_cb state_cb = NULL;
	bool state_change = false;
	uint8_t gain_mode = 0U;
	uint8_t mute = 0U;
	bool has_callback;
	int8_t gain = 0;
	ssize_t ret;

	ARG_UNUSED(flags);

	bt_audio_mutex_lock_forever(&aics_mutex);

	has_callback = inst->srv.cb != NULL && inst->srv.cb->state != NULL;
	if (has_callback && inst->srv.cb_pending) {
		LOG_DBG("Remote write on inst %p rejected for conn %p because callback is pending",
			inst, conn);
		bt_audio_mutex_unlock(&aics_mutex);

		return BT_GATT_ERR(BT_ATT_ERR_UNLIKELY);
	}

	ret = aics_control_write(inst, buf, len, offset, &state_change);

	if (state_change && has_callback) {
		state_cb = inst->srv.cb->state;
		gain = inst->srv.state.gain;
		mute = inst->srv.state.mute;
		gain_mode = inst->srv.state.gain_mode;
		inst->srv.cb_pending = true;
	}

	bt_audio_mutex_unlock(&aics_mutex);

	if (state_cb != NULL) {
		state_cb(inst, 0, gain, mute, gain_mode);
		clear_cb_pending(inst);
	}

	return ret;
}

static void aics_description_cfg_changed(const struct bt_gatt_attr *attr,
					 uint16_t value)
{
	ARG_UNUSED(attr);

	LOG_DBG("value 0x%04x", value);
}
#endif /* CONFIG_BT_AICS */

static ssize_t aics_description_write(struct bt_aics *inst, const void *buf, uint16_t len,
				      uint16_t offset, bool *state_change)
{
	BT_AUDIO_LOCK_ASSERT(&aics_mutex);

	if (offset != 0U) {
		return BT_GATT_ERR(BT_ATT_ERR_INVALID_OFFSET);
	}

	if (len >= sizeof(inst->srv.description)) {
		LOG_DBG("Output desc was clipped from length %u to %zu", len,
			sizeof(inst->srv.description) - 1);
		/* We just clip the string value if it's too long */
		len = (uint16_t)sizeof(inst->srv.description) - 1;
	}

	if (memcmp(buf, inst->srv.description, len)) {
		memcpy(inst->srv.description, buf, len);
		inst->srv.description[len] = '\0';

		value_changed(inst, AICS_NOTIFY_DESCRIPTION);

		*state_change = true;
	}

	LOG_DBG("%s", inst->srv.description);

	return len;
}

#if defined(CONFIG_BT_AICS)
static ssize_t write_description(struct bt_conn *conn,
				 const struct bt_gatt_attr *attr,
				 const void *buf, uint16_t len, uint16_t offset,
				 uint8_t flags)
{
	struct bt_aics *inst = BT_AUDIO_CHRC_USER_DATA(attr);
	bt_aics_description_cb description_cb = NULL;
	char description[sizeof(inst->srv.description)];
	bool state_change = false;
	bool has_callback;
	ssize_t ret;

	ARG_UNUSED(conn);
	ARG_UNUSED(flags);

	bt_audio_mutex_lock_forever(&aics_mutex);

	has_callback = inst->srv.cb != NULL && inst->srv.cb->description != NULL;
	if (has_callback && inst->srv.cb_pending) {
		LOG_DBG("Remote write on inst %p rejected for conn %p because callback is pending",
			inst, conn);
		bt_audio_mutex_unlock(&aics_mutex);

		return BT_GATT_ERR(BT_ATT_ERR_UNLIKELY);
	}

	ret = aics_description_write(inst, buf, len, offset, &state_change);

	if (state_change && has_callback) {
		description_cb = inst->srv.cb->description;
		(void)strcpy(description, inst->srv.description);
		inst->srv.cb_pending = true;
	}

	bt_audio_mutex_unlock(&aics_mutex);

	if (description_cb != NULL) {
		description_cb(inst, 0, description);
		clear_cb_pending(inst);
	}

	return ret;
}
#endif /* CONFIG_BT_AICS */

static int aics_local_control_write(struct bt_aics *inst, struct bt_aics_gain_control *cp,
				    uint16_t len)
{
	bt_aics_state_cb state_cb = NULL;
	bool state_change = false;
	uint8_t gain_mode = 0U;
	uint8_t mute = 0U;
	bool has_callback;
	int8_t gain = 0;
	ssize_t ret;

	bt_audio_mutex_lock_forever(&aics_mutex);

	has_callback = inst->srv.cb != NULL && inst->srv.cb->state != NULL;
	if (has_callback && inst->srv.cb_pending) {
		LOG_DBG("Local write on inst %p rejected because callback is pending", inst);
		bt_audio_mutex_unlock(&aics_mutex);

		return -EBUSY;
	}

	cp->cp.counter = inst->srv.state.change_counter;
	ret = aics_control_write(inst, cp, len, 0U, &state_change);

	if (state_change && has_callback) {
		state_cb = inst->srv.cb->state;
		gain = inst->srv.state.gain;
		mute = inst->srv.state.mute;
		gain_mode = inst->srv.state.gain_mode;
		inst->srv.cb_pending = true;
	}

	bt_audio_mutex_unlock(&aics_mutex);

	if (state_cb != NULL) {
		state_cb(inst, 0, gain, mute, gain_mode);
		clear_cb_pending(inst);
	}

	if (ret < 0) {
		return (int)ret;
	}

	return 0;
}

#if defined(CONFIG_BT_AICS)
static ssize_t read_description(struct bt_conn *conn,
				const struct bt_gatt_attr *attr, void *buf,
				uint16_t len, uint16_t offset)
{
	struct bt_aics *inst = BT_AUDIO_CHRC_USER_DATA(attr);
	ssize_t ret;

	bt_audio_mutex_lock_forever(&aics_mutex);

	LOG_DBG("%s", inst->srv.description);

	ret = bt_gatt_attr_read(conn, attr, buf, len, offset, &inst->srv.description,
				strlen(inst->srv.description));

	bt_audio_mutex_unlock(&aics_mutex);

	return ret;
}

/************************ PUBLIC API ************************/
void *bt_aics_svc_decl_get(struct bt_aics *aics)
{
	void *ret;

	if (!aics) {
		LOG_DBG("NULL instance");
		return NULL;
	}

	bt_audio_mutex_lock_forever(&aics_mutex);
	if (aics->srv.service_p == NULL) {
		ret = NULL;
	} else {
		ret = aics->srv.service_p->attrs;
	}
	bt_audio_mutex_unlock(&aics_mutex);

	return ret;
}

static void prepare_aics_instances(void)
{
	BT_AUDIO_LOCK_ASSERT(&aics_mutex);

	for (int i = 0; i < ARRAY_SIZE(aics_insts); i++) {
		aics_insts[i].srv.service_p = &aics_service_list[i];
	}
}

int bt_aics_register(struct bt_aics *aics, struct bt_aics_register_param *param)
{
	int err;
	static bool instance_prepared;

	if (!aics) {
		LOG_DBG("NULL aics pointer");
		return -ENOTCONN;
	}

	if (!param) {
		LOG_DBG("NULL param");
		return -EINVAL;
	}

	if (param->mute > BT_AICS_STATE_MUTE_DISABLED) {
		LOG_DBG("Invalid AICS mute value: %u", param->mute);
		return -EINVAL;
	}

	if (param->gain_mode > BT_AICS_MODE_AUTO) {
		LOG_DBG("Invalid AICS mode value: %u", param->gain_mode);
		return -EINVAL;
	}

	if (param->type > BT_AICS_INPUT_TYPE_AMBIENT) {
		LOG_DBG("Invalid AICS input type value: %u", param->type);
		return -EINVAL;
	}

	if (param->units == 0) {
		LOG_DBG("AICS units value shall not be 0");
		return -EINVAL;
	}

	if (!(param->min_gain <= param->max_gain)) {
		LOG_DBG("AICS min gain (%d) shall be lower than or equal to max gain (%d)",
			param->min_gain, param->max_gain);
		return -EINVAL;
	}

	if (param->gain < param->min_gain || param->gain > param->max_gain) {
		LOG_DBG("AICS gain (%d) shall be not lower than min gain (%d) "
		       "or higher than max gain (%d)",
		       param->gain, param->min_gain, param->max_gain);
		return -EINVAL;
	}

	bt_audio_mutex_lock_forever(&aics_mutex);

	if (!instance_prepared) {
		prepare_aics_instances();
		instance_prepared = true;
	}

	if (aics->srv.initialized) {
		bt_audio_mutex_unlock(&aics_mutex);

		return -EALREADY;
	}

	aics->srv.state.gain = param->gain;
	aics->srv.state.mute = param->mute;
	aics->srv.state.gain_mode = param->gain_mode;
	aics->srv.gain_settings.units = param->units;
	aics->srv.gain_settings.minimum = param->min_gain;
	aics->srv.gain_settings.maximum = param->max_gain;
	aics->srv.type = param->type;
	aics->srv.status = param->status ? BT_AICS_STATUS_ACTIVE : BT_AICS_STATUS_INACTIVE;
	aics->srv.cb = param->cb;

	atomic_clear(aics->srv.notify);
	for (size_t i = 0U; i < ARRAY_SIZE(aics->srv.notify_conn); i++) {
		atomic_clear(aics->srv.notify_conn[i]);
	}
	k_work_init_delayable(&aics->srv.notify_work, notify_work_handler);

	if (param->description) {
		(void)utf8_lcpy(aics->srv.description, param->description,
				sizeof(aics->srv.description));
		if (IS_ENABLED(CONFIG_BT_AICS_LOG_LEVEL_DBG) &&
		    strcmp(aics->srv.description, param->description)) {
			LOG_DBG("Input desc clipped to %s", aics->srv.description);
		}
	}

	/* Iterate over the attributes in AICS (starting from i = 1 to skip the
	 * service declaration) to find the BT_UUID_AICS_DESCRIPTION and update
	 * the characteristic value (at [i]), update that with the write
	 * permission and callback, and also update the characteristic
	 * declaration (always found at [i - 1]) with the
	 * BT_GATT_CHRC_WRITE_WITHOUT_RESP property.
	 */
	if (param->desc_writable) {
		for (int i = 1; i < aics->srv.service_p->attr_count; i++) {
			struct bt_gatt_attr *attr;

			attr = &aics->srv.service_p->attrs[i];

			if (!bt_uuid_cmp(attr->uuid, BT_UUID_AICS_DESCRIPTION)) {
				/* Update attr and chrc to be writable */
				struct bt_gatt_chrc *chrc;

				chrc = aics->srv.service_p->attrs[i - 1].user_data;
				attr->perm |= BT_GATT_PERM_WRITE_ENCRYPT;
				chrc->properties |= BT_GATT_CHRC_WRITE_WITHOUT_RESP;

				break;
			}
		}
	}

	err = bt_gatt_service_register(aics->srv.service_p);
	if (err != 0) {
		LOG_DBG("Could not register AICS service");
		bt_audio_mutex_unlock(&aics_mutex);

		return err;
	}

	aics->srv.initialized = true;

	bt_audio_mutex_unlock(&aics_mutex);

	return 0;
}

struct bt_aics *bt_aics_free_instance_get(void)
{
	struct bt_aics *inst = NULL;

	bt_audio_mutex_lock_forever(&aics_mutex);

	if (instance_cnt < CONFIG_BT_AICS_MAX_INSTANCE_COUNT) {
		inst = &aics_insts[instance_cnt];
		instance_cnt++;
	}

	bt_audio_mutex_unlock(&aics_mutex);

	return inst;
}

int bt_aics_deactivate(struct bt_aics *inst)
{
	bt_aics_status_cb status_cb = NULL;
	bool has_callback;

	if (!inst) {
		LOG_DBG("NULL instance");
		return -EINVAL;
	}

	if (IS_ENABLED(CONFIG_BT_AICS_CLIENT) && inst->client_instance) {
		return -ENOTSUP;
	}

	bt_audio_mutex_lock_forever(&aics_mutex);

	has_callback = inst->srv.cb != NULL && inst->srv.cb->status != NULL;
	if (has_callback && inst->srv.cb_pending) {
		LOG_DBG("Local write on inst %p rejected because callback is pending", inst);
		bt_audio_mutex_unlock(&aics_mutex);

		return -EBUSY;
	}

	if (inst->srv.status == BT_AICS_STATUS_ACTIVE) {
		inst->srv.status = BT_AICS_STATUS_INACTIVE;
		LOG_DBG("Instance %p: Status was set to inactive", inst);

		value_changed(inst, AICS_NOTIFY_STATUS);

		if (has_callback) {
			status_cb = inst->srv.cb->status;
			inst->srv.cb_pending = true;
		} else {
			LOG_DBG("Callback not registered for instance %p", inst);
		}
	}

	bt_audio_mutex_unlock(&aics_mutex);

	if (status_cb != NULL) {
		status_cb(inst, 0, false);
		clear_cb_pending(inst);
	}

	return 0;
}

int bt_aics_activate(struct bt_aics *inst)
{
	bt_aics_status_cb status_cb = NULL;
	bool has_callback;

	if (!inst) {
		LOG_DBG("NULL instance");
		return -EINVAL;
	}

	if (IS_ENABLED(CONFIG_BT_AICS_CLIENT) && inst->client_instance) {
		return -ENOTSUP;
	}

	bt_audio_mutex_lock_forever(&aics_mutex);

	has_callback = inst->srv.cb != NULL && inst->srv.cb->status != NULL;
	if (has_callback && inst->srv.cb_pending) {
		LOG_DBG("Local write on inst %p rejected because callback is pending", inst);
		bt_audio_mutex_unlock(&aics_mutex);

		return -EBUSY;
	}

	if (inst->srv.status == BT_AICS_STATUS_INACTIVE) {
		inst->srv.status = BT_AICS_STATUS_ACTIVE;
		LOG_DBG("Instance %p: Status was set to active", inst);

		value_changed(inst, AICS_NOTIFY_STATUS);

		if (has_callback) {
			status_cb = inst->srv.cb->status;
			inst->srv.cb_pending = true;
		} else {
			LOG_DBG("Callback not registered for instance %p", inst);
		}
	}

	bt_audio_mutex_unlock(&aics_mutex);

	if (status_cb != NULL) {
		status_cb(inst, 0, true);
		clear_cb_pending(inst);
	}

	return 0;
}

#endif /* CONFIG_BT_AICS */
int bt_aics_gain_set_manual_only(struct bt_aics *inst)
{
	if (!inst) {
		LOG_DBG("NULL instance");
		return -EINVAL;
	}

	bt_audio_mutex_lock_forever(&aics_mutex);

	inst->srv.state.gain_mode = BT_AICS_MODE_MANUAL_ONLY;
	value_changed(inst, AICS_NOTIFY_STATE);

	bt_audio_mutex_unlock(&aics_mutex);

	return 0;
}

int bt_aics_gain_set_auto_only(struct bt_aics *inst)
{
	if (!inst) {
		LOG_DBG("NULL instance");
		return -EINVAL;
	}

	bt_audio_mutex_lock_forever(&aics_mutex);

	inst->srv.state.gain_mode = BT_AICS_MODE_AUTO_ONLY;
	value_changed(inst, AICS_NOTIFY_STATE);

	bt_audio_mutex_unlock(&aics_mutex);

	return 0;
}

int bt_aics_state_get(struct bt_aics *inst)
{
	if (!inst) {
		LOG_DBG("NULL instance");
		return -EINVAL;
	}

	if (IS_ENABLED(CONFIG_BT_AICS_CLIENT) && inst->client_instance) {
		return bt_aics_client_state_get(inst);
	} else if (IS_ENABLED(CONFIG_BT_AICS) && !inst->client_instance) {
		bt_aics_state_cb state_cb = NULL;
		uint8_t gain_mode = 0U;
		bool has_callback;
		uint8_t mute = 0U;
		int8_t gain = 0;

		bt_audio_mutex_lock_forever(&aics_mutex);

		has_callback = inst->srv.cb != NULL && inst->srv.cb->state != NULL;
		if (has_callback && inst->srv.cb_pending) {
			LOG_DBG("Local read on inst %p rejected because callback is pending", inst);
			bt_audio_mutex_unlock(&aics_mutex);

			return -EBUSY;
		}

		if (has_callback) {
			state_cb = inst->srv.cb->state;
			gain = inst->srv.state.gain;
			mute = inst->srv.state.mute;
			gain_mode = inst->srv.state.gain_mode;
			inst->srv.cb_pending = true;
		} else {
			LOG_DBG("Callback not registered for instance %p", inst);
		}

		bt_audio_mutex_unlock(&aics_mutex);

		if (state_cb != NULL) {
			state_cb(inst, 0, gain, mute, gain_mode);
			clear_cb_pending(inst);
		}

		return 0;
	}

	return -ENOTSUP;
}

int bt_aics_gain_setting_get(struct bt_aics *inst)
{
	if (!inst) {
		LOG_DBG("NULL instance");
		return -EINVAL;
	}

	if (IS_ENABLED(CONFIG_BT_AICS_CLIENT) && inst->client_instance) {
		return bt_aics_client_gain_setting_get(inst);
	} else if (IS_ENABLED(CONFIG_BT_AICS) && !inst->client_instance) {
		bt_aics_gain_setting_cb setting_cb = NULL;
		int8_t minimum = 0;
		int8_t maximum = 0;
		uint8_t units = 0U;
		bool has_callback;

		bt_audio_mutex_lock_forever(&aics_mutex);

		has_callback = inst->srv.cb != NULL && inst->srv.cb->gain_setting != NULL;
		if (has_callback && inst->srv.cb_pending) {
			LOG_DBG("Local read on inst %p rejected because callback is pending", inst);
			bt_audio_mutex_unlock(&aics_mutex);

			return -EBUSY;
		}

		if (has_callback) {
			setting_cb = inst->srv.cb->gain_setting;
			units = inst->srv.gain_settings.units;
			minimum = inst->srv.gain_settings.minimum;
			maximum = inst->srv.gain_settings.maximum;
			inst->srv.cb_pending = true;
		} else {
			LOG_DBG("Callback not registered for instance %p", inst);
		}

		bt_audio_mutex_unlock(&aics_mutex);

		if (setting_cb != NULL) {
			setting_cb(inst, 0, units, minimum, maximum);
			clear_cb_pending(inst);
		}

		return 0;
	}

	return -ENOTSUP;
}

int bt_aics_type_get(struct bt_aics *inst)
{
	if (!inst) {
		LOG_DBG("NULL instance");
		return -EINVAL;
	}

	if (IS_ENABLED(CONFIG_BT_AICS_CLIENT) && inst->client_instance) {
		return bt_aics_client_type_get(inst);
	} else if (IS_ENABLED(CONFIG_BT_AICS) && !inst->client_instance) {
		bt_aics_type_cb type_cb = NULL;
		uint8_t type = 0U;
		bool has_callback;

		bt_audio_mutex_lock_forever(&aics_mutex);

		has_callback = inst->srv.cb != NULL && inst->srv.cb->type != NULL;
		if (has_callback && inst->srv.cb_pending) {
			LOG_DBG("Local read on inst %p rejected because callback is pending", inst);
			bt_audio_mutex_unlock(&aics_mutex);

			return -EBUSY;
		}

		if (has_callback) {
			type_cb = inst->srv.cb->type;
			type = inst->srv.type;
			inst->srv.cb_pending = true;
		} else {
			LOG_DBG("Callback not registered for instance %p", inst);
		}

		bt_audio_mutex_unlock(&aics_mutex);

		if (type_cb != NULL) {
			type_cb(inst, 0, type);
			clear_cb_pending(inst);
		}

		return 0;
	}

	return -ENOTSUP;
}

int bt_aics_status_get(struct bt_aics *inst)
{
	if (!inst) {
		LOG_DBG("NULL instance");
		return -EINVAL;
	}

	if (IS_ENABLED(CONFIG_BT_AICS_CLIENT) && inst->client_instance) {
		return bt_aics_client_status_get(inst);
	} else if (IS_ENABLED(CONFIG_BT_AICS) && !inst->client_instance) {
		bt_aics_status_cb status_cb = NULL;
		bool active = false;
		bool has_callback;

		bt_audio_mutex_lock_forever(&aics_mutex);

		has_callback = inst->srv.cb != NULL && inst->srv.cb->status != NULL;
		if (has_callback && inst->srv.cb_pending) {
			LOG_DBG("Local read on inst %p rejected because callback is pending", inst);
			bt_audio_mutex_unlock(&aics_mutex);

			return -EBUSY;
		}

		if (has_callback) {
			status_cb = inst->srv.cb->status;
			active = inst->srv.status == BT_AICS_STATUS_ACTIVE;
			inst->srv.cb_pending = true;
		} else {
			LOG_DBG("Callback not registered for instance %p", inst);
		}

		bt_audio_mutex_unlock(&aics_mutex);

		if (status_cb != NULL) {
			status_cb(inst, 0, active);
			clear_cb_pending(inst);
		}

		return 0;
	}

	return -ENOTSUP;
}

int bt_aics_disable_mute(struct bt_aics *inst)
{
	if (!inst) {
		LOG_DBG("NULL instance");
		return -EINVAL;
	}

	bt_audio_mutex_lock_forever(&aics_mutex);

	inst->srv.state.mute = BT_AICS_STATE_MUTE_DISABLED;
	value_changed(inst, AICS_NOTIFY_STATE);

	bt_audio_mutex_unlock(&aics_mutex);

	return 0;
}

int bt_aics_unmute(struct bt_aics *inst)
{
	if (!inst) {
		LOG_DBG("NULL instance");
		return -EINVAL;
	}

	if (IS_ENABLED(CONFIG_BT_AICS_CLIENT) && inst->client_instance) {
		return bt_aics_client_unmute(inst);
	} else if (IS_ENABLED(CONFIG_BT_AICS) && !inst->client_instance) {
		struct bt_aics_gain_control cp = {
			.cp.opcode = BT_AICS_OPCODE_UNMUTE,
		};

		return aics_local_control_write(inst, &cp, AICS_CP_LEN);
	}

	return -ENOTSUP;
}

int bt_aics_mute(struct bt_aics *inst)
{
	if (!inst) {
		LOG_DBG("NULL instance");
		return -EINVAL;
	}

	if (IS_ENABLED(CONFIG_BT_AICS_CLIENT) && inst->client_instance) {
		return bt_aics_client_mute(inst);
	} else if (IS_ENABLED(CONFIG_BT_AICS) && !inst->client_instance) {
		struct bt_aics_gain_control cp = {
			.cp.opcode = BT_AICS_OPCODE_MUTE,
		};

		return aics_local_control_write(inst, &cp, AICS_CP_LEN);
	}

	return -ENOTSUP;
}

int bt_aics_manual_gain_set(struct bt_aics *inst)
{
	if (!inst) {
		LOG_DBG("NULL instance");
		return -EINVAL;
	}

	if (IS_ENABLED(CONFIG_BT_AICS_CLIENT) && inst->client_instance) {
		return bt_aics_client_manual_gain_set(inst);
	} else if (IS_ENABLED(CONFIG_BT_AICS) && !inst->client_instance) {
		struct bt_aics_gain_control cp = {
			.cp.opcode = BT_AICS_OPCODE_SET_MANUAL,
		};

		return aics_local_control_write(inst, &cp, AICS_CP_LEN);
	}

	return -ENOTSUP;
}

int bt_aics_automatic_gain_set(struct bt_aics *inst)
{
	if (!inst) {
		LOG_DBG("NULL instance");
		return -EINVAL;
	}

	if (IS_ENABLED(CONFIG_BT_AICS_CLIENT) && inst->client_instance) {
		return bt_aics_client_automatic_gain_set(inst);
	} else if (IS_ENABLED(CONFIG_BT_AICS) && !inst->client_instance) {
		struct bt_aics_gain_control cp = {
			.cp.opcode = BT_AICS_OPCODE_SET_AUTO,
		};

		return aics_local_control_write(inst, &cp, AICS_CP_LEN);
	}

	return -ENOTSUP;
}

int bt_aics_gain_set(struct bt_aics *inst, int8_t gain)
{
	if (!inst) {
		LOG_DBG("NULL instance");
		return -EINVAL;
	}

	if (IS_ENABLED(CONFIG_BT_AICS_CLIENT) && inst->client_instance) {
		return bt_aics_client_gain_set(inst, gain);
	} else if (IS_ENABLED(CONFIG_BT_AICS) && !inst->client_instance) {
		struct bt_aics_gain_control cp = {
			.cp.opcode = BT_AICS_OPCODE_SET_GAIN,
			.gain_setting = gain,
		};

		return aics_local_control_write(inst, &cp, AICS_CP_SET_GAIN_LEN);
	}

	return -ENOTSUP;
}

int bt_aics_description_get(struct bt_aics *inst)
{
	if (!inst) {
		LOG_DBG("NULL instance");
		return -EINVAL;
	}

	if (IS_ENABLED(CONFIG_BT_AICS_CLIENT) && inst->client_instance) {
		return bt_aics_client_description_get(inst);
	} else if (IS_ENABLED(CONFIG_BT_AICS) && !inst->client_instance) {
		bt_aics_description_cb description_cb = NULL;
		char description[sizeof(inst->srv.description)];
		bool has_callback;

		bt_audio_mutex_lock_forever(&aics_mutex);

		has_callback = inst->srv.cb != NULL && inst->srv.cb->description != NULL;
		if (has_callback && inst->srv.cb_pending) {
			LOG_DBG("Local read on inst %p rejected because callback is pending", inst);
			bt_audio_mutex_unlock(&aics_mutex);

			return -EBUSY;
		}

		if (has_callback) {
			description_cb = inst->srv.cb->description;
			(void)strcpy(description, inst->srv.description);
			inst->srv.cb_pending = true;
		} else {
			LOG_DBG("Callback not registered for instance %p", inst);
		}

		bt_audio_mutex_unlock(&aics_mutex);

		if (description_cb != NULL) {
			description_cb(inst, 0, description);
			clear_cb_pending(inst);
		}

		return 0;
	}

	return -ENOTSUP;
}

int bt_aics_description_set(struct bt_aics *inst, const char *description)
{
	if (!inst) {
		LOG_DBG("NULL instance");
		return -EINVAL;
	}

	if (!description) {
		LOG_DBG("NULL description");
		return -EINVAL;
	}

	if (IS_ENABLED(CONFIG_BT_AICS_CLIENT) && inst->client_instance) {
		return bt_aics_client_description_set(inst, description);
	} else if (IS_ENABLED(CONFIG_BT_AICS) && !inst->client_instance) {
		bt_aics_description_cb description_cb = NULL;
		char desc[BT_AICS_DESC_BUF_SIZE];
		bool state_change = false;
		bool has_callback;
		ssize_t ret;

		bt_audio_mutex_lock_forever(&aics_mutex);

		has_callback = inst->srv.cb != NULL && inst->srv.cb->description != NULL;
		if (has_callback && inst->srv.cb_pending) {
			LOG_DBG("Local write on inst %p rejected because callback is pending",
				inst);
			bt_audio_mutex_unlock(&aics_mutex);

			return -EBUSY;
		}

		ret = aics_description_write(inst, description, strlen(description), 0U,
					     &state_change);

		if (state_change && has_callback) {
			description_cb = inst->srv.cb->description;
			(void)strcpy(desc, inst->srv.description);
			inst->srv.cb_pending = true;
		}

		bt_audio_mutex_unlock(&aics_mutex);

		if (description_cb != NULL) {
			description_cb(inst, 0, desc);
			clear_cb_pending(inst);
		}

		return ret < 0 ? (int)ret : 0;
	}

	return -ENOTSUP;
}
