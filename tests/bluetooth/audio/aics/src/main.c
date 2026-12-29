/*
 * SPDX-FileCopyrightText: 2026 Swapneel Thakor
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdint.h>

#include <zephyr/bluetooth/att.h>
#include <zephyr/bluetooth/audio/aics.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/uuid.h>
#include <zephyr/ztest.h>

#include "audio/aics_internal.h"

static struct bt_aics *aics;
static const struct bt_gatt_attr *control_point;
/* State restored before each test */
static const struct bt_aics_state initial = {
	.gain = 0,
	.mute = BT_AICS_STATE_UNMUTED,
	.gain_mode = BT_AICS_MODE_MANUAL,
};

static void *aics_setup(void)
{
	struct bt_aics_register_param param = {
		.gain = initial.gain,
		.mute = initial.mute,
		.gain_mode = initial.gain_mode,
		.units = 1U,
		.min_gain = -10,
		.max_gain = 10,
		.type = BT_AICS_INPUT_TYPE_UNSPECIFIED,
		.status = true,
	};

	if (aics == NULL) {
		aics = bt_aics_free_instance_get();
		zassert_not_null(aics);
		zassert_ok(bt_aics_register(aics, &param));

		control_point = bt_gatt_find_by_uuid(NULL, 0U, BT_UUID_AICS_CONTROL);
		zassert_not_null(control_point);
	}

	return NULL;
}

static void aics_before(void *fixture)
{
	ARG_UNUSED(fixture);

	aics->srv.state = initial;
}

ZTEST_SUITE(aics, NULL, aics_setup, aics_before, NULL, NULL);

static ZTEST(aics, test_unregistered_instance)
{
	static struct bt_aics *inst;

	if (inst == NULL) {
		inst = bt_aics_free_instance_get();
		zassert_not_null(inst);
	}

	zassert_equal(bt_aics_gain_setting_get(inst), -EAGAIN);
	zassert_equal(bt_aics_state_get(inst), -EAGAIN);
	zassert_equal(bt_aics_status_get(inst), -EAGAIN);
	zassert_equal(bt_aics_type_get(inst), -EAGAIN);
	zassert_equal(bt_aics_description_get(inst), -EAGAIN);
	zassert_is_null(bt_aics_svc_decl_get(inst));

	zassert_equal(bt_aics_activate(inst), -EAGAIN);
	zassert_equal(bt_aics_deactivate(inst), -EAGAIN);
	zassert_equal(bt_aics_mute(inst), -EAGAIN);
	zassert_equal(bt_aics_unmute(inst), -EAGAIN);
	zassert_equal(bt_aics_disable_mute(inst), -EAGAIN);
	zassert_equal(bt_aics_gain_set_manual_only(inst), -EAGAIN);
	zassert_equal(bt_aics_gain_set_auto_only(inst), -EAGAIN);
	zassert_equal(bt_aics_manual_gain_set(inst), -EAGAIN);
	zassert_equal(bt_aics_automatic_gain_set(inst), -EAGAIN);
	zassert_equal(bt_aics_gain_set(inst, 1), -EAGAIN);
	zassert_equal(bt_aics_description_set(inst, "Mic"), -EAGAIN);

	zassert_not_null(bt_aics_svc_decl_get(aics));
	zassert_ok(bt_aics_gain_setting_get(aics));
}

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
