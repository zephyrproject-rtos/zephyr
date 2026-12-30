/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Nordic Semiconductor ASA
 * SPDX-FileCopyrightText: 2026 Swapneel Thakor
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/types.h>

#include <zephyr/bluetooth/att.h>
#include <zephyr/bluetooth/audio/aics.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/uuid.h>
#include <zephyr/toolchain.h>
#include <zephyr/ztest.h>

#include "audio/aics_internal.h"

#define INITIAL_DESCRIPTION "Initial"

static struct bt_aics *aics;
static const struct bt_gatt_attr *control_point;
static const struct bt_gatt_attr *description_attr;

/* Number of callbacks received */
static size_t cb_count;
/* API call performed from the next callback, while the callback is pending */
static int (*nested_call)(struct bt_aics *inst);
/* Return value of nested_call */
static int nested_ret;
/* State restored before each test */
static const struct bt_aics_state initial = {
	.gain = 0,
	.mute = BT_AICS_STATE_UNMUTED,
	.gain_mode = BT_AICS_MODE_MANUAL,
};

static void cb_received(struct bt_aics *inst)
{
	int (*call)(struct bt_aics *inst) = nested_call;

	zassert_equal(inst, aics);

	cb_count++;

	if (call != NULL) {
		nested_call = NULL;
		nested_ret = call(inst);
	}
}

static void state_cb(struct bt_aics *inst, int err, int8_t gain, uint8_t mute, uint8_t mode)
{
	zassert_ok(err);
	cb_received(inst);
}

static void gain_setting_cb(struct bt_aics *inst, int err, uint8_t units, int8_t minimum,
			    int8_t maximum)
{
	zassert_ok(err);
	cb_received(inst);
}

static void type_cb(struct bt_aics *inst, int err, uint8_t type)
{
	zassert_ok(err);
	cb_received(inst);
}

static void status_cb(struct bt_aics *inst, int err, bool active)
{
	zassert_ok(err);
	cb_received(inst);
}

static void description_cb(struct bt_aics *inst, int err, char *description)
{
	zassert_ok(err);
	cb_received(inst);
}

static void *aics_setup(void)
{
	static struct bt_aics_cb aics_cb = {
		.state = state_cb,
		.gain_setting = gain_setting_cb,
		.type = type_cb,
		.status = status_cb,
		.description = description_cb,
	};
	struct bt_aics_register_param param = {
		.gain = initial.gain,
		.mute = initial.mute,
		.gain_mode = initial.gain_mode,
		.units = 1U,
		.min_gain = -10,
		.max_gain = 10,
		.type = BT_AICS_INPUT_TYPE_UNSPECIFIED,
		.status = true,
		.desc_writable = true,
		.description = INITIAL_DESCRIPTION,
		.cb = &aics_cb,
	};

	if (aics == NULL) {
		aics = bt_aics_free_instance_get();
		zassert_not_null(aics);
		zassert_ok(bt_aics_register(aics, &param));

		control_point = bt_gatt_find_by_uuid(NULL, 0U, BT_UUID_AICS_CONTROL);
		zassert_not_null(control_point);

		description_attr = bt_gatt_find_by_uuid(NULL, 0U, BT_UUID_AICS_DESCRIPTION);
		zassert_not_null(description_attr);
	}

	return NULL;
}

static void aics_before(void *fixture)
{
	ARG_UNUSED(fixture);

	aics->srv.state = initial;
	aics->srv.status = BT_AICS_STATUS_ACTIVE;
	(void)strcpy(aics->srv.description, INITIAL_DESCRIPTION);
	aics->srv.cb_pending = false;

	cb_count = 0U;
	nested_call = NULL;
	nested_ret = 0;
}

ZTEST_SUITE(aics, NULL, aics_setup, aics_before, NULL, NULL);

static ZTEST(aics, test_set_gain_without_operand)
{
	/* Invalid: 2 bytes, Set Gain Setting needs 3 */
	const struct bt_aics_control cp = {
		.opcode = BT_AICS_OPCODE_SET_GAIN,
		.counter = initial.change_counter,
	};
	const ssize_t ret = control_point->write(NULL, control_point, &cp, sizeof(cp), 0U, 0U);

	zassert_equal(ret, BT_GATT_ERR(BT_ATT_ERR_INVALID_ATTRIBUTE_LEN),
		      "Unexpected return value %zd", ret);
	zassert_mem_equal(&aics->srv.state, &initial, sizeof(initial));
}

static ZTEST(aics, test_mute_with_operand)
{
	/* Invalid: 3 bytes, Mute takes 2 */
	const struct bt_aics_gain_control cp = {
		.cp = {.opcode = BT_AICS_OPCODE_MUTE, .counter = initial.change_counter},
	};
	const ssize_t ret = control_point->write(NULL, control_point, &cp, sizeof(cp), 0U, 0U);

	zassert_equal(ret, BT_GATT_ERR(BT_ATT_ERR_INVALID_ATTRIBUTE_LEN),
		      "Unexpected return value %zd", ret);
	zassert_mem_equal(&aics->srv.state, &initial, sizeof(initial));
}

static ZTEST(aics, test_set_gain)
{
	/* Valid: 3 bytes */
	const struct bt_aics_gain_control cp = {
		.cp = {.opcode = BT_AICS_OPCODE_SET_GAIN, .counter = initial.change_counter},
		.gain_setting = 5,
	};
	const ssize_t ret = control_point->write(NULL, control_point, &cp, sizeof(cp), 0U, 0U);

	zassert_equal(ret, sizeof(cp), "Unexpected return value %zd", ret);
	zassert_equal(aics->srv.state.gain, cp.gain_setting);
	zassert_equal(aics->srv.state.change_counter, (uint8_t)(initial.change_counter + 1U));
}

static ZTEST(aics, test_mute)
{
	/* Valid: 2 bytes */
	const struct bt_aics_control cp = {
		.opcode = BT_AICS_OPCODE_MUTE,
		.counter = initial.change_counter,
	};
	const ssize_t ret = control_point->write(NULL, control_point, &cp, sizeof(cp), 0U, 0U);

	zassert_equal(ret, sizeof(cp), "Unexpected return value %zd", ret);
	zassert_equal(aics->srv.state.mute, BT_AICS_STATE_MUTED);
	zassert_equal(aics->srv.state.change_counter, (uint8_t)(initial.change_counter + 1U));
}

static int gain_set_5(struct bt_aics *inst)
{
	return bt_aics_gain_set(inst, 5);
}

static int description_set_new(struct bt_aics *inst)
{
	return bt_aics_description_set(inst, "New");
}

static int remote_mute(struct bt_aics *inst)
{
	const struct bt_aics_control cp = {
		.opcode = BT_AICS_OPCODE_MUTE,
		.counter = inst->srv.state.change_counter,
	};

	return (int)control_point->write(NULL, control_point, &cp, sizeof(cp), 0U, 0U);
}

static int remote_description_write(struct bt_aics *inst)
{
	static const char desc[] = "Remote";

	ARG_UNUSED(inst);

	return (int)description_attr->write(NULL, description_attr, desc, strlen(desc), 0U, 0U);
}

/* Calls @p call, which triggers a callback from which @p nested is called and is expected to
 * return @p nested_expected_ret. Then verifies that @p nested succeeds once the callback has
 * returned.
 */
static void call_with_nested(int (*call)(struct bt_aics *inst), int (*nested)(struct bt_aics *inst),
			     int nested_expected_ret)
{
	int ret;

	nested_call = nested;
	ret = call(aics);
	zassert_true(ret >= 0, "Unexpected return value %d", ret);
	zassert_equal(cb_count, 1U);
	zassert_is_null(nested_call, "Callback was not called");
	zassert_equal(nested_ret, nested_expected_ret, "Unexpected nested return value %d",
		      nested_ret);

	ret = nested(aics);
	zassert_true(ret >= 0, "Unexpected return value %d", ret);
	zassert_equal(cb_count, 2U);
}

static ZTEST(aics, test_state_get)
{
	call_with_nested(bt_aics_state_get, bt_aics_state_get, -EBUSY);
}

static ZTEST(aics, test_gain_setting_get)
{
	call_with_nested(bt_aics_gain_setting_get, bt_aics_gain_setting_get, -EBUSY);
}

static ZTEST(aics, test_type_get)
{
	call_with_nested(bt_aics_type_get, bt_aics_type_get, -EBUSY);
}

static ZTEST(aics, test_status_get)
{
	call_with_nested(bt_aics_status_get, bt_aics_status_get, -EBUSY);
}

static ZTEST(aics, test_description_get)
{
	call_with_nested(bt_aics_description_get, bt_aics_description_get, -EBUSY);
}

static ZTEST(aics, test_local_mute)
{
	call_with_nested(bt_aics_state_get, bt_aics_mute, -EBUSY);
	zassert_equal(aics->srv.state.mute, BT_AICS_STATE_MUTED);
}

static ZTEST(aics, test_local_unmute)
{
	aics->srv.state.mute = BT_AICS_STATE_MUTED;

	call_with_nested(bt_aics_state_get, bt_aics_unmute, -EBUSY);
	zassert_equal(aics->srv.state.mute, BT_AICS_STATE_UNMUTED);
}

static ZTEST(aics, test_local_gain_set)
{
	call_with_nested(bt_aics_state_get, gain_set_5, -EBUSY);
	zassert_equal(aics->srv.state.gain, 5);
}

static ZTEST(aics, test_local_automatic_gain_set)
{
	call_with_nested(bt_aics_state_get, bt_aics_automatic_gain_set, -EBUSY);
	zassert_equal(aics->srv.state.gain_mode, BT_AICS_MODE_AUTO);
}

static ZTEST(aics, test_local_manual_gain_set)
{
	aics->srv.state.gain_mode = BT_AICS_MODE_AUTO;

	call_with_nested(bt_aics_state_get, bt_aics_manual_gain_set, -EBUSY);
	zassert_equal(aics->srv.state.gain_mode, BT_AICS_MODE_MANUAL);
}

static ZTEST(aics, test_local_control_from_state_change)
{
	call_with_nested(bt_aics_mute, gain_set_5, -EBUSY);
	zassert_equal(aics->srv.state.mute, BT_AICS_STATE_MUTED);
	zassert_equal(aics->srv.state.gain, 5);
}

static ZTEST(aics, test_deactivate_activate)
{
	call_with_nested(bt_aics_deactivate, bt_aics_activate, -EBUSY);
	zassert_equal(aics->srv.status, BT_AICS_STATUS_ACTIVE);
}

static ZTEST(aics, test_activate_deactivate)
{
	aics->srv.status = BT_AICS_STATUS_INACTIVE;

	call_with_nested(bt_aics_activate, bt_aics_deactivate, -EBUSY);
	zassert_equal(aics->srv.status, BT_AICS_STATUS_INACTIVE);
}

static ZTEST(aics, test_description_set)
{
	call_with_nested(bt_aics_description_get, description_set_new, -EBUSY);
	zassert_str_equal(aics->srv.description, "New");
}

static ZTEST(aics, test_local_control_from_remote_write)
{
	call_with_nested(remote_mute, bt_aics_unmute, -EBUSY);
	zassert_equal(aics->srv.state.mute, BT_AICS_STATE_UNMUTED);
}

static ZTEST(aics, test_remote_control_write_from_local_callback)
{
	call_with_nested(bt_aics_state_get, remote_mute, BT_GATT_ERR(BT_ATT_ERR_UNLIKELY));
	zassert_equal(aics->srv.state.mute, BT_AICS_STATE_MUTED);
}

static ZTEST(aics, test_remote_description_write_from_local_callback)
{
	call_with_nested(bt_aics_description_get, remote_description_write,
			 BT_GATT_ERR(BT_ATT_ERR_UNLIKELY));
	zassert_str_equal(aics->srv.description, "Remote");
}
