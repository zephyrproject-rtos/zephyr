/*
 * SPDX-FileCopyrightText: 2026 Swapneel Thakor
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdint.h>

#include <zephyr/bluetooth/att.h>
#include <zephyr/bluetooth/audio/vcp.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/uuid.h>
#include <zephyr/ztest.h>

#include "audio/vcp_internal.h"

#define INITIAL_VOLUME 100U

static const struct bt_gatt_attr *control_point;
static const struct bt_gatt_attr *state_attr;
/* State when the test started */
static struct vcs_state before;

/* The renderer state is private to vcp_vol_rend.c, so read it as a client would */
static struct vcs_state get_state(void)
{
	struct vcs_state state;
	const ssize_t ret = state_attr->read(NULL, state_attr, &state, sizeof(state), 0U);

	zassert_equal(ret, sizeof(state), "Unexpected return value %zd", ret);

	return state;
}

static void *vcp_vol_rend_setup(void)
{
	struct bt_vcp_vol_rend_register_param param = {
		.step = 1U,
		.mute = BT_VCP_STATE_UNMUTED,
		.volume = INITIAL_VOLUME,
	};

	if (control_point == NULL) {
		zassert_ok(bt_vcp_vol_rend_register(&param));

		control_point = bt_gatt_find_by_uuid(NULL, 0U, BT_UUID_VCS_CONTROL);
		zassert_not_null(control_point);

		state_attr = bt_gatt_find_by_uuid(NULL, 0U, BT_UUID_VCS_STATE);
		zassert_not_null(state_attr);
	}

	return NULL;
}

static void vcp_vol_rend_before(void *fixture)
{
	struct vcs_control_vol set_vol = {
		.cp = {.opcode = BT_VCP_OPCODE_SET_ABS_VOL},
		.volume = INITIAL_VOLUME,
	};
	struct vcs_control unmute = {.opcode = BT_VCP_OPCODE_UNMUTE};
	struct vcs_state state;

	ARG_UNUSED(fixture);

	state = get_state();
	set_vol.cp.counter = state.change_counter;
	zassert_equal(control_point->write(NULL, control_point, &set_vol, sizeof(set_vol), 0U, 0U),
		      sizeof(set_vol));

	state = get_state();
	unmute.counter = state.change_counter;
	zassert_equal(control_point->write(NULL, control_point, &unmute, sizeof(unmute), 0U, 0U),
		      sizeof(unmute));

	before = get_state();
	zassert_equal(before.volume, INITIAL_VOLUME);
	zassert_equal(before.mute, BT_VCP_STATE_UNMUTED);
}

ZTEST_SUITE(vcp_vol_rend, NULL, vcp_vol_rend_setup, vcp_vol_rend_before, NULL, NULL);

static ZTEST(vcp_vol_rend, test_set_abs_vol_without_operand)
{
	/* Invalid: 2 bytes, Set Absolute Volume needs 3 */
	const struct vcs_control cp = {
		.opcode = BT_VCP_OPCODE_SET_ABS_VOL,
		.counter = before.change_counter,
	};
	const ssize_t ret = control_point->write(NULL, control_point, &cp, sizeof(cp), 0U, 0U);
	const struct vcs_state after = get_state();

	zassert_equal(ret, BT_GATT_ERR(BT_ATT_ERR_INVALID_ATTRIBUTE_LEN),
		      "Unexpected return value %zd", ret);
	zassert_mem_equal(&after, &before, sizeof(before));
}

static ZTEST(vcp_vol_rend, test_mute_with_operand)
{
	/* Invalid: 3 bytes, Mute takes 2 */
	const struct vcs_control_vol cp = {
		.cp = {.opcode = BT_VCP_OPCODE_MUTE, .counter = before.change_counter},
	};
	const ssize_t ret = control_point->write(NULL, control_point, &cp, sizeof(cp), 0U, 0U);
	const struct vcs_state after = get_state();

	zassert_equal(ret, BT_GATT_ERR(BT_ATT_ERR_INVALID_ATTRIBUTE_LEN),
		      "Unexpected return value %zd", ret);
	zassert_mem_equal(&after, &before, sizeof(before));
}

static ZTEST(vcp_vol_rend, test_set_abs_vol)
{
	/* Valid: 3 bytes */
	const struct vcs_control_vol cp = {
		.cp = {.opcode = BT_VCP_OPCODE_SET_ABS_VOL, .counter = before.change_counter},
		.volume = 42U,
	};
	const ssize_t ret = control_point->write(NULL, control_point, &cp, sizeof(cp), 0U, 0U);
	const struct vcs_state after = get_state();

	zassert_equal(ret, sizeof(cp), "Unexpected return value %zd", ret);
	zassert_equal(after.volume, cp.volume);
	zassert_equal(after.change_counter, (uint8_t)(before.change_counter + 1U));
}

static ZTEST(vcp_vol_rend, test_mute)
{
	/* Valid: 2 bytes */
	const struct vcs_control cp = {
		.opcode = BT_VCP_OPCODE_MUTE,
		.counter = before.change_counter,
	};
	const ssize_t ret = control_point->write(NULL, control_point, &cp, sizeof(cp), 0U, 0U);
	const struct vcs_state after = get_state();

	zassert_equal(ret, sizeof(cp), "Unexpected return value %zd", ret);
	zassert_equal(after.mute, BT_VCP_STATE_MUTED);
	zassert_equal(after.change_counter, (uint8_t)(before.change_counter + 1U));
}
