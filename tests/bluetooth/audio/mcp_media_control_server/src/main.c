/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/bluetooth/audio/ccid.h>
#include <zephyr/bluetooth/audio/mcp.h>
#include <zephyr/bluetooth/audio/mcs.h>
#include <zephyr/bluetooth/services/ots.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

static void *setup(void)
{
	uint8_t ccid;

	zassert_equal(bt_mcp_media_control_server_get_ccid(&ccid), -ENODEV);
	zassert_ok(bt_mcp_media_control_server_register());

	return NULL;
}

ZTEST(mcp_server, test_registration)
{
	uint8_t ccid;

	zassert_equal(bt_mcp_media_control_server_register(), -EALREADY);
	zassert_ok(bt_mcp_media_control_server_get_ccid(&ccid));
	zassert_not_null(bt_ccid_find_attr(ccid));
}

ZTEST(mcp_server, test_player_name)
{
	char name[CONFIG_BT_MCP_MEDIA_CONTROL_SERVER_MEDIA_PLAYER_NAME_MAX];
	char oversized[sizeof(name) + 1U];

	zassert_ok(bt_mcp_media_control_server_get_player_name(name, sizeof(name)));
	zassert_str_equal(name, CONFIG_BT_MCP_MEDIA_CONTROL_SERVER_MEDIA_PLAYER_NAME);
	zassert_equal(bt_mcp_media_control_server_set_player_name(NULL), -EINVAL);
	zassert_ok(bt_mcp_media_control_server_set_player_name("Test"));

	memset(oversized, 'a', sizeof(oversized) - 1U);
	oversized[sizeof(oversized) - 1U] = '\0';
	zassert_equal(bt_mcp_media_control_server_set_player_name(oversized), -ENOMEM);

	/* The buffer must also fit the terminating NUL. */
	zassert_equal(bt_mcp_media_control_server_get_player_name(name, strlen("Test")), -ENOMEM);
	zassert_ok(bt_mcp_media_control_server_get_player_name(name, sizeof("Test")));
	zassert_str_equal(name, "Test");
	zassert_ok(bt_mcp_media_control_server_set_player_name(
		CONFIG_BT_MCP_MEDIA_CONTROL_SERVER_MEDIA_PLAYER_NAME));
}

ZTEST(mcp_server, test_metadata)
{
	char url[CONFIG_BT_MCP_MEDIA_CONTROL_SERVER_ICON_URL_MAX];
	char title[CONFIG_BT_MCP_MEDIA_CONTROL_SERVER_TRACK_TITLE_MAX];

	zassert_ok(bt_mcp_media_control_server_get_icon_url(url, sizeof(url)));
	zassert_str_equal(url, CONFIG_BT_MCP_MEDIA_CONTROL_SERVER_ICON_URL);
	zassert_equal(bt_mcp_media_control_server_get_icon_url(url, strlen(url)), -ENOMEM);

	zassert_ok(bt_mcp_media_control_server_get_track_title(title, sizeof(title)));
	zassert_not_equal(title[0], '\0');
	zassert_equal(bt_mcp_media_control_server_get_track_title(title, strlen(title)), -ENOMEM);
}

ZTEST(mcp_server, test_track_position)
{
	const struct bt_mcs_cmd move = {
		.opcode = BT_MCS_OPC_MOVE_RELATIVE,
		.use_param = true,
		.param = -1,
	};
	int32_t duration;
	int32_t position;

	zassert_ok(bt_mcp_media_control_server_get_track_duration(&duration));
	zassert_true(duration > 1);

	/* Negative positions count back from the end of the track. */
	zassert_ok(bt_mcp_media_control_server_set_track_position(-1));
	zassert_ok(bt_mcp_media_control_server_get_track_position(&position));
	zassert_equal(position, duration - 1);
	zassert_ok(bt_mcp_media_control_server_command(&move));
	zassert_ok(bt_mcp_media_control_server_get_track_position(&position));
	zassert_equal(position, duration - 2);

	zassert_ok(bt_mcp_media_control_server_set_track_position(INT32_MAX));
	zassert_ok(bt_mcp_media_control_server_get_track_position(&position));
	zassert_equal(position, duration);
	zassert_ok(bt_mcp_media_control_server_set_track_position(INT32_MIN));
	zassert_ok(bt_mcp_media_control_server_get_track_position(&position));
	zassert_equal(position, 0);
}

ZTEST(mcp_server, test_playback_speed)
{
	int8_t speed;

	zassert_ok(bt_mcp_media_control_server_set_playback_speed(BT_MCS_PLAYBACK_SPEED_DOUBLE));
	zassert_ok(bt_mcp_media_control_server_get_playback_speed(&speed));
	zassert_equal(speed, BT_MCS_PLAYBACK_SPEED_DOUBLE);
	zassert_ok(bt_mcp_media_control_server_set_playback_speed(BT_MCS_PLAYBACK_SPEED_UNITY));
	zassert_ok(bt_mcp_media_control_server_get_playback_speed(&speed));
	zassert_equal(speed, BT_MCS_PLAYBACK_SPEED_UNITY);
}

ZTEST(mcp_server, test_playing_order)
{
	uint16_t supported;
	uint8_t order;

	zassert_ok(bt_mcp_media_control_server_get_playing_orders_supported(&supported));
	zassert_true((supported & BT_MCS_PLAYING_ORDERS_SUPPORTED_INORDER_ONCE) != 0U);
	zassert_ok(
		bt_mcp_media_control_server_set_playing_order(BT_MCS_PLAYING_ORDER_INORDER_ONCE));
	zassert_ok(bt_mcp_media_control_server_get_playing_order(&order));
	zassert_equal(order, BT_MCS_PLAYING_ORDER_INORDER_ONCE);
	zassert_ok(
		bt_mcp_media_control_server_set_playing_order(BT_MCS_PLAYING_ORDER_INORDER_REPEAT));
}

static void send_command(uint8_t opcode, uint8_t expected_state)
{
	const struct bt_mcs_cmd cmd = {.opcode = opcode};
	uint8_t state;

	zassert_ok(bt_mcp_media_control_server_command(&cmd));
	zassert_ok(bt_mcp_media_control_server_get_media_state(&state));
	zassert_equal(state, expected_state);
}

ZTEST(mcp_server, test_playback_commands)
{
	const uint32_t commands = BT_MCS_OPC_SUP_PLAY | BT_MCS_OPC_SUP_FAST_FORWARD |
				  BT_MCS_OPC_SUP_PAUSE | BT_MCS_OPC_SUP_STOP;
	uint32_t supported;
	int32_t position;
	int8_t speed;

	zassert_equal(bt_mcp_media_control_server_command(NULL), -EINVAL);
	zassert_ok(bt_mcp_media_control_server_get_commands_supported(&supported));
	zassert_equal(supported & commands, commands);

	send_command(BT_MCS_OPC_PLAY, BT_MCS_MEDIA_STATE_PLAYING);
	send_command(BT_MCS_OPC_FAST_FORWARD, BT_MCS_MEDIA_STATE_SEEKING);
	zassert_ok(bt_mcp_media_control_server_get_seeking_speed(&speed));
	zassert_true(speed > 0);
	send_command(BT_MCS_OPC_PAUSE, BT_MCS_MEDIA_STATE_PAUSED);
	zassert_ok(bt_mcp_media_control_server_get_seeking_speed(&speed));
	zassert_equal(speed, BT_MCS_SEEKING_SPEED_FACTOR_ZERO);

	zassert_ok(bt_mcp_media_control_server_set_track_position(1));
	send_command(BT_MCS_OPC_STOP, BT_MCS_MEDIA_STATE_PAUSED);
	zassert_ok(bt_mcp_media_control_server_get_track_position(&position));
	zassert_equal(position, 0);
}

#if defined(CONFIG_BT_MCP_MEDIA_CONTROL_SERVER_OBJECTS)
ZTEST(mcp_server, test_object_ids)
{
	uint64_t id;

	zassert_ok(bt_mcp_media_control_server_get_icon_id(&id));
	zassert_true(IN_RANGE(id, BT_OTS_OBJ_ID_MIN, BT_OTS_OBJ_ID_MAX));
	zassert_ok(bt_mcp_media_control_server_get_track_segments_id(&id));
	zassert_true(IN_RANGE(id, BT_OTS_OBJ_ID_MIN, BT_OTS_OBJ_ID_MAX));
	zassert_ok(bt_mcp_media_control_server_get_parent_group_id(&id));
	zassert_true(IN_RANGE(id, BT_OTS_OBJ_ID_MIN, BT_OTS_OBJ_ID_MAX));
	zassert_ok(bt_mcp_media_control_server_get_current_group_id(&id));
	zassert_true(IN_RANGE(id, BT_OTS_OBJ_ID_MIN, BT_OTS_OBJ_ID_MAX));
	zassert_equal(bt_mcp_media_control_server_set_current_group_id(0U), -EINVAL);
	zassert_equal(bt_mcp_media_control_server_set_current_track_id(0U), -EINVAL);
	zassert_equal(bt_mcp_media_control_server_set_next_track_id(UINT64_MAX), -EINVAL);
}

ZTEST(mcp_server, test_next_track)
{
	uint64_t first;
	uint64_t next;
	uint64_t id;

	zassert_ok(bt_mcp_media_control_server_get_current_track_id(&first));
	zassert_ok(bt_mcp_media_control_server_get_next_track_id(&next));
	zassert_not_equal(next, BT_MCP_NO_TRACK_ID);
	zassert_not_equal(next, first);

	zassert_ok(bt_mcp_media_control_server_set_current_track_id(next));
	zassert_ok(bt_mcp_media_control_server_get_current_track_id(&id));
	zassert_equal(id, next);

	zassert_ok(bt_mcp_media_control_server_set_next_track_id(first));
	zassert_ok(bt_mcp_media_control_server_get_next_track_id(&id));
	zassert_equal(id, first);
	send_command(BT_MCS_OPC_NEXT_TRACK, BT_MCS_MEDIA_STATE_PAUSED);
	zassert_ok(bt_mcp_media_control_server_get_current_track_id(&id));
	zassert_equal(id, first);
	zassert_ok(bt_mcp_media_control_server_get_next_track_id(&id));
	zassert_equal(id, next);
}

ZTEST(mcp_server, test_search)
{
	struct bt_mcs_search search = {
		.len = BT_MCS_SEARCH_LEN_MIN,
		.search = {1U, BT_MCS_SEARCH_TYPE_ONLY_TRACKS},
	};
	uint64_t id;

	zassert_equal(bt_mcp_media_control_server_search_command(NULL), -EINVAL);
	zassert_ok(bt_mcp_media_control_server_search_command(&search));
	zassert_ok(bt_mcp_media_control_server_get_search_results_id(&id));
	zassert_true(IN_RANGE(id, BT_OTS_OBJ_ID_MIN, BT_OTS_OBJ_ID_MAX));
	search.len = BT_MCS_SEARCH_LEN_MIN - 1U;
	zassert_equal(bt_mcp_media_control_server_search_command(&search), -EINVAL);
	search.len = BT_MCS_SEARCH_LEN_MAX + 1U;
	zassert_equal(bt_mcp_media_control_server_search_command(&search), -EINVAL);
}
#endif /* CONFIG_BT_MCP_MEDIA_CONTROL_SERVER_OBJECTS */

ZTEST_SUITE(mcp_server, NULL, setup, NULL, NULL, NULL);
