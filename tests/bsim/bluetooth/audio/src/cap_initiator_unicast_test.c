/*
 * Copyright (c) 2022-2026 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/autoconf.h>
#include <zephyr/bluetooth/addr.h>
#include <zephyr/bluetooth/assigned_numbers.h>
#include <zephyr/bluetooth/audio/ascs.h>
#include <zephyr/bluetooth/audio/audio.h>
#include <zephyr/bluetooth/audio/bap_lc3_preset.h>
#include <zephyr/bluetooth/audio/cap.h>
#include <zephyr/bluetooth/audio/bap.h>
#include <zephyr/bluetooth/audio/csip.h>
#include <zephyr/bluetooth/audio/lc3.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/byteorder.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gap.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/hci_types.h>
#include <zephyr/bluetooth/iso.h>
#include <zephyr/bluetooth/uuid.h>
#include <zephyr/kernel.h>
#include <zephyr/net_buf.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>
#include <zephyr/sys/util_macro.h>
#include <zephyr/sys/clock.h>
#include <zephyr/toolchain.h>

#include "bap_stream_tx.h"
#include "bap_stream_rx.h"
#include "bstests.h"
#include "common.h"
#include "bap_common.h"

LOG_MODULE_REGISTER(cap_initiator_unicast_test);

#if defined(CONFIG_BT_CAP_INITIATOR_UNICAST)
#define UNICAST_SINK_SUPPORTED (CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK_COUNT > 0)
#define UNICAST_SRC_SUPPORTED  (CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC_COUNT > 0)

#define CAP_AC_MAX_CONN   2U
#define CAP_AC_MAX_SNK    (2U * CAP_AC_MAX_CONN)
#define CAP_AC_MAX_SRC    (2U * CAP_AC_MAX_CONN)
#define CAP_AC_MAX_PAIR   MAX(CAP_AC_MAX_SNK, CAP_AC_MAX_SRC)
#define CAP_AC_MAX_STREAM (CAP_AC_MAX_SNK + CAP_AC_MAX_SRC)

#define CONTEXT  (BT_AUDIO_CONTEXT_TYPE_UNSPECIFIED)
#define LOCATION (BT_AUDIO_LOCATION_FRONT_LEFT | BT_AUDIO_LOCATION_FRONT_RIGHT)

struct cap_unicast_ac_cis_param {
	bool has_snk;
	bool has_src;
	enum bt_audio_location snk_loc;
	enum bt_audio_location src_loc;
};

struct cap_unicast_ac_conn_param {
	size_t cis_cnt;
	struct cap_unicast_ac_cis_param cis_param[CAP_AC_MAX_PAIR];
};

struct cap_unicast_ac_param {
	char *name;
	size_t conn_cnt;
	struct cap_unicast_ac_conn_param conn_param[CAP_AC_MAX_CONN];
	const struct named_lc3_preset *snk_named_preset;
	const struct named_lc3_preset *src_named_preset;
};

extern enum bst_result_t bst_result;

static struct bt_bap_lc3_preset unicast_preset_16_2_1 = BT_BAP_LC3_UNICAST_PRESET_16_2_1(
	BT_AUDIO_LOCATION_FRONT_LEFT, BT_AUDIO_CONTEXT_TYPE_UNSPECIFIED);

static struct audio_test_stream
	unicast_client_sink_streams[CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK_COUNT];
static struct audio_test_stream
	unicast_client_source_streams[CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC_COUNT];
static struct bt_bap_ep
	*unicast_sink_eps[CONFIG_BT_MAX_CONN][CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK_COUNT];
static struct bt_bap_ep
	*unicast_source_eps[CONFIG_BT_MAX_CONN][CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK_COUNT];
static struct unicast_stream unicast_streams[CAP_AC_MAX_STREAM];
static struct bt_conn *connected_conns[CAP_AC_MAX_CONN];
static size_t connected_conn_cnt;
static const struct named_lc3_preset *snk_named_preset;
static const struct named_lc3_preset *src_named_preset;
static struct bt_cap_stream *non_idle_streams[CONFIG_BT_BAP_UNICAST_CLIENT_GROUP_CIS_COUNT];
static size_t non_idle_streams_cnt;

CREATE_FLAG(flag_discovered);
CREATE_FLAG(flag_codec_found);
CREATE_FLAG(flag_endpoint_found);
CREATE_FLAG(flag_started);
CREATE_FLAG(flag_start_failed);
CREATE_FLAG(flag_start_cancelled);
CREATE_FLAG(flag_start_codec_configured_subproc);
CREATE_FLAG(flag_start_qos_configured_subproc);
CREATE_FLAG(flag_start_enabled_subproc);
CREATE_FLAG(flag_start_connected_subproc);
CREATE_FLAG(flag_start_started_subproc);
CREATE_FLAG(flag_updated);
CREATE_FLAG(flag_stopped);
CREATE_FLAG(flag_stop_disabled_subproc);
CREATE_FLAG(flag_stop_stopped_subproc);
CREATE_FLAG(flag_stop_released_subproc);
CREATE_FLAG(flag_mtu_exchanged);
CREATE_FLAG(flag_sink_discovered);
CREATE_FLAG(flag_source_discovered);
CREATE_FLAG(flag_cancel_in_enabled);

static const struct named_lc3_preset lc3_unicast_presets[] = {
	{"8_1_1", BT_BAP_LC3_UNICAST_PRESET_8_1_1(LOCATION, CONTEXT)},
	{"8_2_1", BT_BAP_LC3_UNICAST_PRESET_8_2_1(LOCATION, CONTEXT)},
	{"16_1_1", BT_BAP_LC3_UNICAST_PRESET_16_1_1(LOCATION, CONTEXT)},
	{"16_2_1", BT_BAP_LC3_UNICAST_PRESET_16_2_1(LOCATION, CONTEXT)},
	{"24_1_1", BT_BAP_LC3_UNICAST_PRESET_24_1_1(LOCATION, CONTEXT)},
	{"24_2_1", BT_BAP_LC3_UNICAST_PRESET_24_2_1(LOCATION, CONTEXT)},
	{"32_1_1", BT_BAP_LC3_UNICAST_PRESET_32_1_1(LOCATION, CONTEXT)},
	{"32_2_1", BT_BAP_LC3_UNICAST_PRESET_32_2_1(LOCATION, CONTEXT)},
	{"441_1_1", BT_BAP_LC3_UNICAST_PRESET_441_1_1(LOCATION, CONTEXT)},
	{"441_2_1", BT_BAP_LC3_UNICAST_PRESET_441_2_1(LOCATION, CONTEXT)},
	{"48_1_1", BT_BAP_LC3_UNICAST_PRESET_48_1_1(LOCATION, CONTEXT)},
	{"48_2_1", BT_BAP_LC3_UNICAST_PRESET_48_2_1(LOCATION, CONTEXT)},
	{"48_3_1", BT_BAP_LC3_UNICAST_PRESET_48_3_1(LOCATION, CONTEXT)},
	{"48_4_1", BT_BAP_LC3_UNICAST_PRESET_48_4_1(LOCATION, CONTEXT)},
	{"48_5_1", BT_BAP_LC3_UNICAST_PRESET_48_5_1(LOCATION, CONTEXT)},
	{"48_6_1", BT_BAP_LC3_UNICAST_PRESET_48_6_1(LOCATION, CONTEXT)},
	/* High-reliability presets */
	{"8_1_2", BT_BAP_LC3_UNICAST_PRESET_8_1_2(LOCATION, CONTEXT)},
	{"8_2_2", BT_BAP_LC3_UNICAST_PRESET_8_2_2(LOCATION, CONTEXT)},
	{"16_1_2", BT_BAP_LC3_UNICAST_PRESET_16_1_2(LOCATION, CONTEXT)},
	{"16_2_2", BT_BAP_LC3_UNICAST_PRESET_16_2_2(LOCATION, CONTEXT)},
	{"24_1_2", BT_BAP_LC3_UNICAST_PRESET_24_1_2(LOCATION, CONTEXT)},
	{"24_2_2", BT_BAP_LC3_UNICAST_PRESET_24_2_2(LOCATION, CONTEXT)},
	{"32_1_2", BT_BAP_LC3_UNICAST_PRESET_32_1_2(LOCATION, CONTEXT)},
	{"32_2_2", BT_BAP_LC3_UNICAST_PRESET_32_2_2(LOCATION, CONTEXT)},
	{"441_1_2", BT_BAP_LC3_UNICAST_PRESET_441_1_2(LOCATION, CONTEXT)},
	{"441_2_2", BT_BAP_LC3_UNICAST_PRESET_441_2_2(LOCATION, CONTEXT)},
	{"48_1_2", BT_BAP_LC3_UNICAST_PRESET_48_1_2(LOCATION, CONTEXT)},
	{"48_2_2", BT_BAP_LC3_UNICAST_PRESET_48_2_2(LOCATION, CONTEXT)},
	{"48_3_2", BT_BAP_LC3_UNICAST_PRESET_48_3_2(LOCATION, CONTEXT)},
	{"48_4_2", BT_BAP_LC3_UNICAST_PRESET_48_4_2(LOCATION, CONTEXT)},
	{"48_5_2", BT_BAP_LC3_UNICAST_PRESET_48_5_2(LOCATION, CONTEXT)},
	{"48_6_2", BT_BAP_LC3_UNICAST_PRESET_48_6_2(LOCATION, CONTEXT)},
};

static void unicast_stream_codec_configured(struct bt_bap_stream *stream,
					    const struct bt_bap_qos_cfg_pref *pref)
{
	struct bt_cap_stream *cap_stream = cap_stream_from_bap_stream(stream);

	ARG_UNUSED(pref);

	LOG_INF("Configured stream %p", stream);

	for (size_t i = 0U; i < ARRAY_SIZE(non_idle_streams); i++) {
		if (non_idle_streams[i] == NULL) {
			non_idle_streams[i] = cap_stream;
			non_idle_streams_cnt++;
			return;
		}
	}

	FAIL("Could not store cap_stream in non_idle_streams\n");

	/* TODO: The preference should be used/taken into account when
	 * setting the QoS
	 */
}

static void unicast_stream_qos_configured(struct bt_bap_stream *stream)
{
	LOG_INF("QoS set stream %p", stream);
}

static void unicast_stream_enabled(struct bt_bap_stream *stream)
{
	LOG_INF("Enabled stream %p", stream);
}

static void unicast_stream_metadata_updated(struct bt_bap_stream *stream)
{
	LOG_INF("Metadata updated stream %p", stream);
}

static void unicast_stream_disabled(struct bt_bap_stream *stream)
{
	LOG_INF("Disabled stream %p", stream);
}

static void unicast_stream_stopped(struct bt_bap_stream *stream, uint8_t reason)
{
	LOG_INF("Stopped stream %p with reason 0x%02X", stream, reason);

	if (bap_stream_tx_can_send(stream)) {
		int err;

		err = bap_stream_tx_unregister(stream);
		if (err != 0 && err != -ENODATA) {
			FAIL("Failed to unregister stream %p for TX: %d\n", stream, err);
			return;
		}
	}
}

static void unicast_stream_released(struct bt_bap_stream *stream)
{
	struct bt_cap_stream *cap_stream = cap_stream_from_bap_stream(stream);

	LOG_INF("Released stream %p", stream);

	for (size_t i = 0U; i < ARRAY_SIZE(non_idle_streams); i++) {
		if (non_idle_streams[i] == cap_stream) {
			non_idle_streams[i] = NULL;
			non_idle_streams_cnt--;
			return;
		}
	}

	FAIL("Could not find cap_stream in non_idle_streams\n");
}

static struct bt_bap_stream_ops unicast_stream_ops = {
	.codec_configured = unicast_stream_codec_configured,
	.qos_configured = unicast_stream_qos_configured,
	.enabled = unicast_stream_enabled,
	.started = bap_common_stream_started_cb,
	.metadata_updated = unicast_stream_metadata_updated,
	.disabled = unicast_stream_disabled,
	.stopped = unicast_stream_stopped,
	.released = unicast_stream_released,
	.sent = bap_stream_tx_sent_cb,
	.recv = bap_stream_rx_recv_cb,
	.disconnected = bap_unicast_stream_disconnected_cb,
};

static void cap_discovery_complete_cb(struct bt_conn *conn, int err,
				      const struct bt_csip_set_coordinator_set_member *member,
				      const struct bt_csip_set_coordinator_csis_inst *csis_inst)
{
	ARG_UNUSED(conn);
	ARG_UNUSED(member);

	if (err != 0) {
		FAIL("Failed to discover CAS: %d", err);

		return;
	}

	if (IS_ENABLED(CONFIG_BT_CAP_ACCEPTOR_SET_MEMBER)) {
		if (csis_inst == NULL) {
			FAIL("Failed to discover CAS CSIS");

			return;
		}

		LOG_INF("Found CAS with CSIS %p", csis_inst);
	} else {
		LOG_INF("Found CAS");
	}

	SET_FLAG(flag_discovered);
}

static void unicast_start_complete_cb(int err, struct bt_conn *conn)
{
	LOG_INF("Unicast start completed with err: %d (%p)", err, conn);

	if (err == -ECANCELED) {
		SET_FLAG(flag_start_cancelled);
	} else if (err != 0) {
		LOG_ERR("Failed to start (failing conn %p): %d", conn, err);
		SET_FLAG(flag_start_failed);
	} else {
		SET_FLAG(flag_started);
	}
}

static void unicast_start_codec_configured_cb(void)
{
	LOG_INF("All streams codec configured");

	SET_FLAG(flag_start_codec_configured_subproc);
}

static void unicast_start_qos_configured_cb(void)
{
	LOG_INF("All streams QoS configured");

	SET_FLAG(flag_start_qos_configured_subproc);
}

static void unicast_start_enabled_cb(void)
{
	LOG_INF("All streams enabled");

	SET_FLAG(flag_start_enabled_subproc);

	if (TEST_FLAG(flag_cancel_in_enabled)) {
		int err;

		err = bt_cap_initiator_unicast_audio_cancel();
		if (err != 0) {
			FAIL("Failed to cancel unicast audio: %d\n", err);
			return;
		}
	}
}

static void unicast_start_connected_cb(void)
{
	LOG_INF("All streams connected");

	SET_FLAG(flag_start_connected_subproc);
}

static void unicast_start_started_cb(void)
{
	LOG_INF("All streams started");

	SET_FLAG(flag_start_started_subproc);
}

static void unicast_update_complete_cb(int err, struct bt_conn *conn)
{
	if (err != 0) {
		FAIL("Failed to update (failing conn %p): %d", conn, err);

		return;
	}

	SET_FLAG(flag_updated);
}

static void unicast_stop_complete_cb(int err, struct bt_conn *conn)
{
	if (err != 0) {
		FAIL("Failed to stop (failing conn %p): %d", conn, err);

		return;
	}

	SET_FLAG(flag_stopped);
}

static void unicast_stop_disabled_cb(void)
{
	LOG_INF("All streams disabled");

	SET_FLAG(flag_stop_disabled_subproc);
}

static void unicast_stop_stopped_cb(void)
{
	LOG_INF("All streams stopped");

	SET_FLAG(flag_stop_stopped_subproc);
}

static void unicast_stop_released_cb(void)
{
	LOG_INF("All streams released");

	SET_FLAG(flag_stop_released_subproc);
}

static struct bt_cap_initiator_cb cap_cb = {
	.unicast_discovery_complete = cap_discovery_complete_cb,
	.unicast_start_complete = unicast_start_complete_cb,
	.unicast_start_codec_configured = unicast_start_codec_configured_cb,
	.unicast_start_qos_configured = unicast_start_qos_configured_cb,
	.unicast_start_enabled = unicast_start_enabled_cb,
	.unicast_start_connected = unicast_start_connected_cb,
	.unicast_start_started = unicast_start_started_cb,
	.unicast_update_complete = unicast_update_complete_cb,
	.unicast_stop_complete = unicast_stop_complete_cb,
	.unicast_stop_disabled = unicast_stop_disabled_cb,
	.unicast_stop_stopped = unicast_stop_stopped_cb,
	.unicast_stop_released = unicast_stop_released_cb,
};

static void add_remote_sink(const struct bt_conn *conn, struct bt_bap_ep *ep)
{
	const uint8_t conn_index = bt_conn_index(conn);

	for (size_t i = 0U; i < ARRAY_SIZE(unicast_sink_eps[conn_index]); i++) {
		if (unicast_sink_eps[conn_index][i] == NULL) {
			LOG_DBG("Conn[%u] %p: Sink #%zu: ep %p", conn_index, conn, i, ep);
			unicast_sink_eps[conn_index][i] = ep;
			return;
		}
	}

	FAIL("Could not add sink ep\n");
}

static void add_remote_source(const struct bt_conn *conn, struct bt_bap_ep *ep)
{
	const uint8_t conn_index = bt_conn_index(conn);

	for (size_t i = 0U; i < ARRAY_SIZE(unicast_source_eps[conn_index]); i++) {
		if (unicast_source_eps[conn_index][i] == NULL) {
			LOG_DBG("Conn[%u] %p: Source #%zu: ep %p", conn_index, conn, i, ep);
			unicast_source_eps[conn_index][i] = ep;
			return;
		}
	}

	FAIL("Could not add source ep\n");
}

static void print_remote_codec(const struct bt_audio_codec_cap *codec_cap, enum bt_audio_dir dir)
{
	LOG_DBG("codec_cap %p dir 0x%02x", codec_cap, dir);

	print_codec_cap(codec_cap);
}

static void pac_record_cb(struct bt_conn *conn, enum bt_audio_dir dir,
			  const struct bt_audio_codec_cap *codec_cap)
{
	ARG_UNUSED(conn);

	print_remote_codec(codec_cap, dir);
	SET_FLAG(flag_codec_found);
}

static void discover_cb(struct bt_conn *conn, int err, enum bt_audio_dir dir)
{
	ARG_UNUSED(conn);

	if (err != 0) {
		FAIL("Discovery failed: %d\n", err);
		return;
	}

	if (dir == BT_AUDIO_DIR_SINK) {
		LOG_INF("Sink discover complete");

		SET_FLAG(flag_sink_discovered);
	} else if (dir == BT_AUDIO_DIR_SOURCE) {
		LOG_INF("Source discover complete");

		SET_FLAG(flag_source_discovered);
	} else {
		FAIL("Invalid dir: %u\n", dir);
	}
}

static void endpoint_cb(struct bt_conn *conn, enum bt_audio_dir dir, struct bt_bap_ep *ep)
{
	if (dir == BT_AUDIO_DIR_SINK) {
		add_remote_sink(conn, ep);
		SET_FLAG(flag_endpoint_found);
	} else if (dir == BT_AUDIO_DIR_SOURCE) {
		add_remote_source(conn, ep);
		SET_FLAG(flag_endpoint_found);
	} else {
		FAIL("Invalid param dir: %u\n", dir);
	}
}

static struct bt_bap_unicast_client_cb unicast_client_cbs = {
	.discover = discover_cb,
	.pac_record = pac_record_cb,
	.endpoint = endpoint_cb,
};

static void att_mtu_updated(struct bt_conn *conn, uint16_t tx, uint16_t rx)
{
	ARG_UNUSED(conn);
	ARG_UNUSED(tx);
	ARG_UNUSED(rx);

	LOG_INF("MTU exchanged");
	SET_FLAG(flag_mtu_exchanged);
}

static struct bt_gatt_cb gatt_callbacks = {
	.att_mtu_updated = att_mtu_updated,
};

static bool check_audio_support_and_connect_cb(struct bt_data *data, void *user_data)
{
	bt_addr_le_t *addr = user_data;
	const struct bt_uuid *uuid;
	uint16_t uuid_val;
	int err;

	LOG_DBG("data->type %u", data->type);

	if (data->type != BT_DATA_SVC_DATA16) {
		return true; /* Continue parsing to next AD data type */
	}

	if (data->data_len < sizeof(uuid_val)) {
		return true; /* Continue parsing to next AD data type */
	}

	/* We are looking for the CAS service data */
	uuid_val = sys_get_le16(data->data);
	uuid = BT_UUID_DECLARE_16(uuid_val);
	if (bt_uuid_cmp(uuid, BT_UUID_CAS) != 0) {
		return true; /* Continue parsing to next AD data type */
	}

	LOG_INF("Device found: %s", bt_addr_le_str(addr));

	LOG_INF("Stopping scan");
	if (bt_le_scan_stop()) {
		FAIL("Could not stop scan");
		return false;
	}

	err = bt_conn_le_create(addr, BT_CONN_LE_CREATE_CONN, BT_BAP_CONN_PARAM_RELAXED,
				&connected_conns[connected_conn_cnt]);
	if (err != 0) {
		FAIL("Could not connect to peer: %d", err);
	}

	return false; /* Stop parsing */
}

static void scan_recv_cb(const struct bt_le_scan_recv_info *info, struct net_buf_simple *buf)
{
	struct bt_conn *conn;

	conn = bt_conn_lookup_addr_le(BT_ID_DEFAULT, info->addr);
	if (conn != NULL) {
		/* Already connected to this device */
		bt_conn_unref(conn);
		return;
	}

	/* Check for connectable, extended advertising */
	if (((info->adv_props & BT_GAP_ADV_PROP_EXT_ADV) != 0) &&
	    ((info->adv_props & BT_GAP_ADV_PROP_CONNECTABLE)) != 0) {
		/* Check for TMAS support in advertising data */
		bt_data_parse(buf, check_audio_support_and_connect_cb, (void *)info->addr);
	}
}

static void init(void)
{
	static struct bt_le_scan_cb scan_callbacks = {
		.recv = scan_recv_cb,
	};
	int err;

	err = bt_enable(NULL);
	if (err != 0) {
		FAIL("Bluetooth enable failed (err %d)\n", err);
		return;
	}

	LOG_INF("Bluetooth initialized");
	bap_stream_tx_init();

	bt_gatt_cb_register(&gatt_callbacks);
	err = bt_le_scan_cb_register(&scan_callbacks);
	if (err != 0) {
		FAIL("Failed to register scan callbacks (err %d)\n", err);
		return;
	}

	err = bt_bap_unicast_client_register_cb(&unicast_client_cbs);
	if (err != 0) {
		FAIL("Failed to register BAP unicast client callbacks (err %d)\n", err);
		return;
	}

	err = bt_cap_initiator_register_cb(&cap_cb);
	if (err != 0) {
		FAIL("Failed to register CAP callbacks (err %d)\n", err);
		return;
	}

	for (size_t i = 0U; i < ARRAY_SIZE(unicast_client_sink_streams); i++) {
		bt_cap_stream_ops_register(
			cap_stream_from_audio_test_stream(&unicast_client_sink_streams[i]),
			&unicast_stream_ops);
	}

	for (size_t i = 0U; i < ARRAY_SIZE(unicast_client_source_streams); i++) {
		bt_cap_stream_ops_register(
			cap_stream_from_audio_test_stream(&unicast_client_source_streams[i]),
			&unicast_stream_ops);
	}

	for (size_t i = 0U; i < ARRAY_SIZE(unicast_streams); i++) {
		bt_cap_stream_ops_register(
			cap_stream_from_audio_test_stream(&unicast_streams[i].stream),
			&unicast_stream_ops);
	}
}

static void scan_and_connect(void)
{
	int err;

	UNSET_FLAG(flag_connected);

	err = bt_le_scan_start(BT_LE_SCAN_PASSIVE, NULL);
	if (err != 0) {
		FAIL("Scanning failed to start (err %d)\n", err);
		return;
	}

	LOG_INF("Scanning successfully started");
	WAIT_FOR_FLAG(flag_connected);
	connected_conn_cnt++;
}

static void discover_sink(struct bt_conn *conn)
{
	const uint8_t conn_index = bt_conn_index(conn);
	int err;

	UNSET_FLAG(flag_sink_discovered);
	UNSET_FLAG(flag_codec_found);
	UNSET_FLAG(flag_endpoint_found);

	err = bt_bap_unicast_client_discover(conn, BT_AUDIO_DIR_SINK);
	if (err != 0) {
		LOG_ERR("Failed to discover sink: %d", err);
		return;
	}

	memset(unicast_sink_eps[conn_index], 0, sizeof(unicast_sink_eps[conn_index]));

	WAIT_FOR_FLAG(flag_sink_discovered);
	WAIT_FOR_FLAG(flag_endpoint_found);
	WAIT_FOR_FLAG(flag_codec_found);
}

static void discover_source(struct bt_conn *conn)
{
	const uint8_t conn_index = bt_conn_index(conn);
	int err;

	UNSET_FLAG(flag_source_discovered);
	UNSET_FLAG(flag_codec_found);
	UNSET_FLAG(flag_endpoint_found);

	err = bt_bap_unicast_client_discover(conn, BT_AUDIO_DIR_SOURCE);
	if (err != 0) {
		LOG_ERR("Failed to discover sink: %d", err);
		return;
	}

	memset(unicast_source_eps[conn_index], 0, sizeof(unicast_source_eps[conn_index]));

	WAIT_FOR_FLAG(flag_source_discovered);
	WAIT_FOR_FLAG(flag_endpoint_found);
	WAIT_FOR_FLAG(flag_codec_found);
}

static void discover_cas_inval(struct bt_conn *conn)
{
	int err;

	/* Test if it handles concurrent request for same connection */
	UNSET_FLAG(flag_discovered);

	err = bt_cap_initiator_unicast_discover(conn);
	if (err != 0) {
		LOG_ERR("Failed to discover CAS: %d", err);
		return;
	}

	err = bt_cap_initiator_unicast_discover(conn);
	if (err == 0) {
		FAIL("bt_cap_initiator_unicast_discover while previous discovery has not completed "
		     "did not fail\n");
		return;
	}

	WAIT_FOR_FLAG(flag_discovered);
}

static void discover_cas(struct bt_conn *conn)
{
	int err;

	UNSET_FLAG(flag_discovered);

	err = bt_cap_initiator_unicast_discover(conn);
	if (err != 0) {
		LOG_ERR("Failed to discover CAS: %d", err);
		return;
	}

	WAIT_FOR_FLAG(flag_discovered);
}

static void unicast_group_create(struct bt_cap_unicast_group **out_unicast_group)
{
	struct bt_cap_unicast_group_stream_param group_source_stream_params;
	struct bt_cap_unicast_group_stream_param group_sink_stream_params;
	struct bt_cap_unicast_group_stream_pair_param pair_params;
	struct bt_cap_unicast_group_param group_param = {0};
	int err;

	group_sink_stream_params.qos_cfg = &unicast_preset_16_2_1.qos;
	group_sink_stream_params.stream =
		cap_stream_from_audio_test_stream(&unicast_client_sink_streams[0]);
	group_source_stream_params.qos_cfg = &unicast_preset_16_2_1.qos;
	group_source_stream_params.stream =
		cap_stream_from_audio_test_stream(&unicast_client_source_streams[0]);
	pair_params.tx_param = &group_sink_stream_params;
	pair_params.rx_param = &group_source_stream_params;

	group_param.packing = BT_ISO_PACKING_SEQUENTIAL;
	group_param.sca = BT_GAP_SCA_UNKNOWN;
	group_param.params_count = 1;
	group_param.params = &pair_params;

	err = bt_cap_unicast_group_create(&group_param, out_unicast_group);
	if (err != 0) {
		FAIL("Failed to create group: %d\n", err);
		return;
	}
}

static bool unicast_group_foreach_stream_cb(struct bt_cap_stream *cap_stream, void *user_data)
{
	const struct bt_bap_qos_cfg *qos = cap_stream->bap_stream.qos;
	const uint32_t expected_pd = qos->pd;
	struct bt_cap_unicast_group *unicast_group = user_data;
	struct bt_bap_unicast_group_info bap_info;
	struct bt_cap_unicast_group_info cap_info;
	struct bt_bap_ep_info ep_info;
	int err;

	err = bt_bap_ep_get_info(cap_stream->bap_stream.ep, &ep_info);
	if (err != 0) {
		FAIL("Failed to get EP info: %d\n", err);
		return false;
	}

	err = bt_cap_unicast_group_get_info(unicast_group, &cap_info);
	if (err != 0) {
		FAIL("Failed to get CAP unicast group info: %d\n", err);
		return false;
	}

	err = bt_bap_unicast_group_get_info(cap_info.unicast_group, &bap_info);
	if (err != 0) {
		FAIL("Failed to get BAP unicast group info: %d\n", err);
		return false;
	}

	if (ep_info.dir == BT_AUDIO_DIR_SINK) {
		if (bap_info.sink_pd != expected_pd) {
			FAIL("Unexpected sink PD %u (expected %u)\n", bap_info.sink_pd,
			     expected_pd);
			return false;
		}

		if (bap_info.c_to_p_interval != qos->interval) {
			FAIL("Unexpected C to P interval %u (expected %u)\n",
			     bap_info.c_to_p_interval, qos->interval);
			return false;
		}

		if (bap_info.c_to_p_latency != qos->latency) {
			FAIL("Unexpected C to P latency %u (expected %u)\n",
			     bap_info.c_to_p_latency, qos->latency);
			return false;
		}
	} else {
		if (bap_info.source_pd != expected_pd) {
			FAIL("Unexpected source PD %u (expected %u)\n", bap_info.source_pd,
			     expected_pd);
			return false;
		}

		if (bap_info.p_to_c_interval != qos->interval) {
			FAIL("Unexpected P to C interval %u (expected %u)\n",
			     bap_info.p_to_c_interval, qos->interval);
			return false;
		}

		if (bap_info.p_to_c_latency != qos->latency) {
			FAIL("Unexpected P to C latency %u (expected %u)\n",
			     bap_info.p_to_c_latency, qos->latency);
			return false;
		}
	}

	if (bap_info.framing != qos->framing) {
		FAIL("Unexpected framing %u (expected %u)\n", bap_info.framing, qos->framing);
		return false;
	}

	if (bap_info.packing != BT_ISO_PACKING_SEQUENTIAL) {
		FAIL("Unexpected packing %u (expected %u)\n", bap_info.packing,
		     BT_ISO_PACKING_SEQUENTIAL);
		return false;
	}

	if (!bap_info.has_been_connected) {
		FAIL("Expected has_been_connected to be true after start\n");
		return false;
	}

	return true;
}

static bool stream_is_in_state(const struct bt_cap_stream *cap_stream, enum bt_bap_ep_state state)
{
	struct bt_bap_ep_info ep_info;
	int err;

	if (cap_stream->bap_stream.ep == NULL) {
		return BT_BAP_EP_STATE_IDLE;
	}

	err = bt_bap_ep_get_info(cap_stream->bap_stream.ep, &ep_info);
	if (err != 0) {
		LOG_DBG("Failed to get endpoint info %p: %d", cap_stream, err);

		return BT_BAP_EP_STATE_IDLE;
	}

	return ep_info.state == state;
}

static void unicast_audio_start(struct bt_cap_unicast_group *unicast_group, bool wait)
{
	struct bt_cap_unicast_audio_start_stream_param stream_param[2];
	struct bt_cap_unicast_audio_start_param param;
	int err;

	param.type = BT_CAP_SET_TYPE_AD_HOC;
	param.count = ARRAY_SIZE(stream_param);
	param.stream_params = stream_param;
	stream_param[0].member.member = default_conn;
	stream_param[0].stream = cap_stream_from_audio_test_stream(&unicast_client_sink_streams[0]);
	stream_param[0].ep = unicast_sink_eps[bt_conn_index(default_conn)][0];
	stream_param[0].codec_cfg = &unicast_preset_16_2_1.codec_cfg;

	stream_param[1].member.member = default_conn;
	stream_param[1].stream =
		cap_stream_from_audio_test_stream(&unicast_client_source_streams[0]);
	stream_param[1].ep = unicast_source_eps[bt_conn_index(default_conn)][0];
	stream_param[1].codec_cfg = &unicast_preset_16_2_1.codec_cfg;

	/* Unset flags based on the stream EP and ISO states, as some subprocedures may be skipped
	 * if all streams are already in that state
	 */
	for (size_t i = 0U; i < param.count; i++) {
		const struct bt_cap_stream *cap_stream = param.stream_params[i].stream;

		if (stream_is_in_state(cap_stream, BT_BAP_EP_STATE_IDLE)) {
			UNSET_FLAG(flag_start_codec_configured_subproc);
		}

		if (stream_is_in_state(cap_stream, BT_BAP_EP_STATE_CODEC_CONFIGURED)) {
			UNSET_FLAG(flag_start_qos_configured_subproc);
		}

		if (stream_is_in_state(cap_stream, BT_BAP_EP_STATE_QOS_CONFIGURED)) {
			UNSET_FLAG(flag_start_enabled_subproc);
		}

		if (stream_is_in_state(cap_stream, BT_BAP_EP_STATE_ENABLING)) {
			UNSET_FLAG(flag_start_started_subproc);
		}

		if (cap_stream->bap_stream.iso == NULL) {
			UNSET_FLAG(flag_start_connected_subproc);
		}
	}
	UNSET_FLAG(flag_started);

	err = bt_cap_initiator_unicast_audio_start(&param);
	if (err != 0) {
		FAIL("Failed to start unicast audio: %d\n", err);
		return;
	}

	if (wait) {
		/* The streams were all in the idle state, so all subprocedures shall have been
		 * performed
		 */
		WAIT_FOR_FLAG(flag_start_codec_configured_subproc);
		WAIT_FOR_FLAG(flag_start_qos_configured_subproc);
		WAIT_FOR_FLAG(flag_start_enabled_subproc);
		WAIT_FOR_FLAG(flag_start_connected_subproc);
		WAIT_FOR_FLAG(flag_start_started_subproc);
		WAIT_FOR_FLAG(flag_started);
		/* let other devices know we have started what we wanted */
		backchannel_sync_send_all();

		err = bt_cap_unicast_group_foreach_stream(
			unicast_group, unicast_group_foreach_stream_cb, unicast_group);
		if (err != 0) {
			FAIL("Failed iterate on unicast group: %d\n", err);
			return;
		}
	}
}

static void unicast_audio_update_inval(void)
{
	struct bt_audio_codec_cfg invalid_codec = BT_AUDIO_CODEC_LC3_CONFIG(
		BT_AUDIO_CODEC_CFG_FREQ_16KHZ, BT_AUDIO_CODEC_CFG_DURATION_10,
		BT_AUDIO_LOCATION_FRONT_LEFT, 40U, 1, BT_AUDIO_CONTEXT_TYPE_MEDIA);
	struct bt_cap_unicast_audio_update_stream_param stream_params[1] = {0};
	struct bt_cap_unicast_audio_update_param param = {0};
	int err;

	stream_params[0].stream =
		cap_stream_from_audio_test_stream(&unicast_client_sink_streams[0]);
	stream_params[0].meta = unicast_preset_16_2_1.codec_cfg.meta;
	stream_params[0].meta_len = unicast_preset_16_2_1.codec_cfg.meta_len;
	param.count = ARRAY_SIZE(stream_params);
	param.stream_params = stream_params;
	param.type = BT_CAP_SET_TYPE_AD_HOC;

	err = bt_cap_initiator_unicast_audio_update(NULL);
	if (err == 0) {
		FAIL("bt_cap_initiator_unicast_audio_update with NULL params did not fail\n");
		return;
	}

	param.count = 0U;
	err = bt_cap_initiator_unicast_audio_update(&param);
	if (err == 0) {
		FAIL("bt_cap_initiator_unicast_audio_update with 0 param count did not fail\n");
		return;
	}

	/* Clear metadata so that it does not contain the mandatory stream context */
	param.count = ARRAY_SIZE(stream_params);
	memset(&invalid_codec.meta, 0, sizeof(invalid_codec.meta));
	stream_params[0].meta = invalid_codec.meta;

	err = bt_cap_initiator_unicast_audio_update(&param);
	if (err == 0) {
		FAIL("bt_cap_initiator_unicast_audio_update with invalid Codec metadata did not "
		     "fail\n");
		return;
	}

	/* Attempt to set identical metadata */
	(void)memcpy(&invalid_codec.meta, stream_params[0].stream->bap_stream.codec_cfg->meta,
		     stream_params[0].stream->bap_stream.codec_cfg->meta_len);
	stream_params[0].meta = invalid_codec.meta;
	stream_params[0].meta_len = stream_params[0].stream->bap_stream.codec_cfg->meta_len;

	err = bt_cap_initiator_unicast_audio_update(&param);
	if (err != -EALREADY) {
		FAIL("bt_cap_initiator_unicast_audio_update with identical meta did not fail\n");
		return;
	}
}

static void unicast_audio_update(void)
{
	struct bt_cap_unicast_audio_update_stream_param stream_params[2] = {0};
	struct bt_cap_unicast_audio_update_param param = {0};
	uint8_t new_meta[] = {
		3,
		BT_AUDIO_METADATA_TYPE_STREAM_CONTEXT,
		BT_BYTES_LIST_LE16(BT_AUDIO_CONTEXT_TYPE_UNSPECIFIED),
		LONG_META_LEN,
		BT_AUDIO_METADATA_TYPE_VENDOR,
		LONG_META,
	};
	int err;

	stream_params[0].stream =
		cap_stream_from_audio_test_stream(&unicast_client_sink_streams[0]);
	stream_params[0].meta = new_meta;
	stream_params[0].meta_len = ARRAY_SIZE(new_meta);

	stream_params[1].stream =
		cap_stream_from_audio_test_stream(&unicast_client_source_streams[0]);
	stream_params[1].meta = new_meta;
	stream_params[1].meta_len = ARRAY_SIZE(new_meta);

	param.count = ARRAY_SIZE(stream_params);
	param.stream_params = stream_params;
	param.type = BT_CAP_SET_TYPE_AD_HOC;

	UNSET_FLAG(flag_updated);

	err = bt_cap_initiator_unicast_audio_update(&param);
	if (err != 0) {
		FAIL("Failed to update unicast audio: %d\n", err);
		return;
	}

	WAIT_FOR_FLAG(flag_updated);
}

static void cap_initiator_unicast_audio_stop(struct bt_cap_unicast_group *unicast_group)
{
	struct bt_cap_unicast_audio_stop_param param;
	int err;

	ARG_UNUSED(unicast_group);

	param.type = BT_CAP_SET_TYPE_AD_HOC;
	param.count = non_idle_streams_cnt;
	param.streams = non_idle_streams;
	param.release = false;

	/* Stop without release first to verify that we enter the QoS Configured state */
	UNSET_FLAG(flag_stop_disabled_subproc);
	UNSET_FLAG(flag_stop_stopped_subproc);
	UNSET_FLAG(flag_stop_released_subproc);
	UNSET_FLAG(flag_stopped);
	LOG_INF("Stopping without releasing");

	/* Mark streams as stopping to not treat lost SDUs as a failure condition */
	for (size_t i = 0U; i < non_idle_streams_cnt; i++) {
		struct audio_test_stream *test_stream =
			audio_test_stream_from_cap_stream(non_idle_streams[i]);

		SET_FLAG(test_stream->stopping);
	}

	err = bt_cap_initiator_unicast_audio_stop(&param);
	if (err != 0) {
		FAIL("Failed to stop unicast audio without release: %d\n", err);
		return;
	}

	/* The streams were all streaming, so both the disable and the receiver stop ready
	 * subprocedures shall have been performed, but the streams shall not have been released
	 */
	WAIT_FOR_FLAG(flag_stop_disabled_subproc);
	WAIT_FOR_FLAG(flag_stop_stopped_subproc);
	if (TEST_FLAG(flag_stop_released_subproc)) {
		FAIL("Streams released without being requested to\n");
		return;
	}
	WAIT_FOR_FLAG(flag_stopped);

	/* Verify that it cannot be stopped twice */
	err = bt_cap_initiator_unicast_audio_stop(&param);
	if (err == 0) {
		FAIL("bt_cap_initiator_unicast_audio_stop without release with already-stopped "
		     "streams did not fail\n");
		return;
	}

	/* Stop with release first to verify that we enter the idle state */
	UNSET_FLAG(flag_stop_disabled_subproc);
	UNSET_FLAG(flag_stop_stopped_subproc);
	UNSET_FLAG(flag_stop_released_subproc);
	UNSET_FLAG(flag_stopped);
	param.release = true;
	LOG_INF("Releasing");

	err = bt_cap_initiator_unicast_audio_stop(&param);
	if (err != 0) {
		FAIL("Failed to stop unicast audio: %d\n", err);
		return;
	}

	/* The streams were already in the QoS Configured state, so only the release subprocedure
	 * shall have been performed
	 */
	WAIT_FOR_FLAG(flag_stop_released_subproc);
	if (TEST_FLAG(flag_stop_disabled_subproc) || TEST_FLAG(flag_stop_stopped_subproc)) {
		FAIL("Streams disabled or stopped when they were already stopped\n");
		return;
	}
	WAIT_FOR_FLAG(flag_stopped);

	/* Verify that it cannot be stopped twice */
	err = bt_cap_initiator_unicast_audio_stop(&param);
	if (err == 0) {
		FAIL("bt_cap_initiator_unicast_audio_stop with already-stopped streams did not "
		     "fail\n");
		return;
	}
}

static void unicast_audio_cancel(void)
{
	int err;

	err = bt_cap_initiator_unicast_audio_cancel();
	if (err != 0) {
		FAIL("Failed to cancel unicast audio: %d\n", err);
		return;
	}
}

static void unicast_group_delete_inval(void)
{
	int err;

	err = bt_cap_unicast_group_delete(NULL);
	if (err == 0) {
		FAIL("bt_cap_unicast_group_delete with NULL group did not fail\n");
		return;
	}
}

static void unicast_group_delete(struct bt_cap_unicast_group *unicast_group)
{
	int err;

	err = bt_cap_unicast_group_delete(unicast_group);
	if (err != 0) {
		FAIL("Failed to create group: %d\n", err);
		return;
	}

	/* Verify that it cannot be deleted twice */
	err = bt_cap_unicast_group_delete(unicast_group);
	if (err == 0) {
		FAIL("bt_cap_unicast_group_delete with already-deleted unicast group did not "
		     "fail\n");
		return;
	}
}

static void wait_for_data(void)
{
	LOG_INF("Waiting for data");
	ARRAY_FOR_EACH_PTR(unicast_client_source_streams, test_stream) {
		if (audio_test_stream_is_streaming(test_stream)) {
			WAIT_FOR_FLAG(test_stream->flag_audio_received);
		}
	}
	LOG_INF("Data received");
}

static void disconnect_default_conn(void)
{
	int err;

	err = bt_conn_disconnect(default_conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);

	if (err != 0) {
		FAIL("Failed to disconnect: %d\n", err);
	}

	bt_conn_drop(&default_conn);
}

static void test_main_cap_initiator_unicast(void)
{
	struct bt_cap_unicast_group *unicast_group;
	const size_t iterations = 2U;

	init();

	scan_and_connect();

	WAIT_FOR_FLAG(flag_mtu_exchanged);

	update_security(default_conn);

	discover_cas(default_conn);
	discover_cas(default_conn); /* test that we can discover twice */

	discover_sink(default_conn);
	discover_source(default_conn);

	for (size_t i = 0U; i < iterations; i++) {
		LOG_INF("Running iteration i=%zu", i);

		unicast_group_create(&unicast_group);

		for (size_t j = 0U; j < iterations; j++) {
			LOG_INF("Running iteration j=%zu", j);

			ARRAY_FOR_EACH_PTR(unicast_client_sink_streams, test_stream) {
				UNSET_FLAG(test_stream->flag_audio_received);
			}

			unicast_audio_start(unicast_group, true);

			unicast_audio_update();

			wait_for_data();

			/* Due to how the backchannel sync is implemented for LE Audio we cannot
			 * easily tell the remote (CAP acceptor) how many times to wait for data,
			 * and thus we only await one sync message from it from the first iteration
			 */
			if (i == 0U && j == 0U) {
				/* Wait until acceptors have received expected data */
				backchannel_sync_wait_all();
			}

			cap_initiator_unicast_audio_stop(unicast_group);
		}

		unicast_group_delete(unicast_group);
		unicast_group = NULL;
	}

	PASS("CAP initiator unicast passed\n");
}

static void test_main_cap_initiator_unicast_inval(void)
{
	struct bt_cap_unicast_group *unicast_group;

	init();

	scan_and_connect();

	WAIT_FOR_FLAG(flag_mtu_exchanged);

	update_security(default_conn);

	discover_cas_inval(default_conn);
	discover_cas(default_conn);

	discover_sink(default_conn);
	discover_source(default_conn);

	unicast_group_create(&unicast_group);

	unicast_audio_start(unicast_group, true);

	unicast_audio_update_inval();
	unicast_audio_update();

	wait_for_data();

	/* Wait until acceptors have received expected data */
	backchannel_sync_wait_all();

	cap_initiator_unicast_audio_stop(unicast_group);

	unicast_group_delete_inval();
	unicast_group_delete(unicast_group);
	unicast_group = NULL;

	PASS("CAP initiator unicast inval passed\n");
}

static void test_cap_initiator_unicast_timeout(void)
{
	struct bt_cap_unicast_group *unicast_group;
	const k_timeout_t timeout = K_SECONDS(10);
	const size_t iterations = 2U;

	init();

	scan_and_connect();

	WAIT_FOR_FLAG(flag_mtu_exchanged);

	update_security(default_conn);

	discover_cas(default_conn);

	discover_sink(default_conn);
	discover_source(default_conn);

	unicast_group_create(&unicast_group);

	for (size_t j = 0U; j < iterations; j++) {
		LOG_INF("Running iteration #%zu", j);
		unicast_audio_start(unicast_group, false);

		k_sleep(timeout);
		if ((bool)atomic_get(&flag_started)) {
			FAIL("Unexpected start complete\n");
		} else {
			unicast_audio_cancel();
		}

		WAIT_FOR_FLAG(flag_start_cancelled);

		cap_initiator_unicast_audio_stop(unicast_group);
	}

	unicast_group_delete(unicast_group);
	unicast_group = NULL;

	PASS("CAP initiator unicast timeout passed\n");
}

static void test_cap_initiator_unicast_cancel_in_subproc(void)
{
	struct bt_cap_unicast_group *unicast_group;

	SET_FLAG(flag_cancel_in_enabled);

	init();

	scan_and_connect();

	WAIT_FOR_FLAG(flag_mtu_exchanged);

	update_security(default_conn);

	discover_cas(default_conn);

	discover_sink(default_conn);
	discover_source(default_conn);

	unicast_group_create(&unicast_group);

	unicast_audio_start(unicast_group, false);

	WAIT_FOR_FLAG(flag_start_codec_configured_subproc);
	WAIT_FOR_FLAG(flag_start_qos_configured_subproc);
	WAIT_FOR_FLAG(flag_start_enabled_subproc);

	WAIT_FOR_FLAG(flag_start_cancelled);

	if (TEST_FLAG(flag_start_connected_subproc)) {
		FAIL("Cancel in enabled did not prevent connected from being completed");
	}

	if (TEST_FLAG(flag_start_started_subproc)) {
		FAIL("Cancel in enabled did not prevent started from being completed");
	}

	/* Resume the procedure */
	UNSET_FLAG(flag_cancel_in_enabled);
	unicast_audio_start(unicast_group, true);

	/* Wait until acceptors have received expected data */
	backchannel_sync_wait_all();

	cap_initiator_unicast_audio_stop(unicast_group);

	unicast_group_delete(unicast_group);
	unicast_group = NULL;

	disconnect_default_conn();

	PASS("CAP initiator unicast cancel in subproc passed\n");
}

static void set_invalid_metadata_type(uint8_t type)
{
	const uint8_t val = 0xFFU;
	int err;

	err = bt_audio_codec_cfg_meta_set_val(&unicast_preset_16_2_1.codec_cfg, type, &val,
					      sizeof(val));
	if (err < 0) {
		FAIL("Failed to set invalid metadata type: %d\n", err);
		return;
	}
}

static void unset_invalid_metadata_type(uint8_t type)
{
	int err;

	err = bt_audio_codec_cfg_meta_unset_val(&unicast_preset_16_2_1.codec_cfg, type);
	if (err < 0) {
		FAIL("Failed to unset invalid metadata type: %d\n", err);
		return;
	}
}

static void test_cap_initiator_unicast_ase_error(void)
{
	struct bt_cap_unicast_group *unicast_group;
	const uint8_t inval_type = 0xFDU;

	init();

	scan_and_connect();

	WAIT_FOR_FLAG(flag_mtu_exchanged);

	update_security(default_conn);

	discover_cas(default_conn);
	discover_sink(default_conn);
	discover_source(default_conn);

	unicast_group_create(&unicast_group);

	set_invalid_metadata_type(inval_type);

	/* With invalid metadata type, start should fail */
	unicast_audio_start(unicast_group, false);
	WAIT_FOR_FLAG(flag_start_failed);

	/* Remove invalid type and retry */
	unset_invalid_metadata_type(inval_type);

	/* Without invalid metadata type, start should pass */
	unicast_audio_start(unicast_group, true);

	wait_for_data();

	/* Wait until acceptors have received expected data */
	backchannel_sync_wait_all();

	cap_initiator_unicast_audio_stop(unicast_group);

	unicast_group_delete(unicast_group);
	unicast_group = NULL;

	PASS("CAP initiator unicast ASE error passed\n");
}

static void test_cap_initiator_unicast_disconnect(void)
{
	struct bt_cap_unicast_group *unicast_group;

	init();

	scan_and_connect();

	WAIT_FOR_FLAG(flag_mtu_exchanged);

	update_security(default_conn);

	discover_cas(default_conn);
	discover_sink(default_conn);
	discover_source(default_conn);

	unicast_group_create(&unicast_group);

	unicast_audio_start(unicast_group, false);
	WAIT_FOR_UNSET_FLAG(flag_connected);
	WAIT_FOR_FLAG(flag_start_failed);

	unicast_group_delete(unicast_group);
	unicast_group = NULL;

	PASS("CAP initiator unicast disconnect passed\n");
}

static const struct named_lc3_preset *cap_get_named_preset(const char *preset_arg)
{
	for (size_t i = 0U; i < ARRAY_SIZE(lc3_unicast_presets); i++) {
		if (strcmp(preset_arg, lc3_unicast_presets[i].name) == 0) {
			return &lc3_unicast_presets[i];
		}
	}

	return NULL;
}

static int cap_initiator_ac_create_unicast_group(const struct cap_unicast_ac_param *param,
						 struct unicast_stream *snk_uni_streams[],
						 size_t snk_cnt,
						 struct unicast_stream *src_uni_streams[],
						 size_t src_cnt,
						 struct bt_cap_unicast_group **unicast_group)
{
	struct bt_cap_unicast_group_stream_param snk_group_stream_params[CAP_AC_MAX_SNK] = {0};
	struct bt_cap_unicast_group_stream_param src_group_stream_params[CAP_AC_MAX_SRC] = {0};
	struct bt_cap_unicast_group_stream_pair_param pair_params[CAP_AC_MAX_PAIR] = {0};
	struct bt_cap_unicast_group_param group_param = {0};
	struct bt_bap_qos_cfg *snk_qos[CAP_AC_MAX_SNK];
	struct bt_bap_qos_cfg *src_qos[CAP_AC_MAX_SRC];
	size_t snk_stream_cnt = 0U;
	size_t src_stream_cnt = 0U;
	size_t pair_cnt = 0U;

	for (size_t i = 0U; i < snk_cnt; i++) {
		snk_qos[i] = &snk_uni_streams[i]->qos;
	}

	for (size_t i = 0U; i < src_cnt; i++) {
		src_qos[i] = &src_uni_streams[i]->qos;
	}

	/* Create Group
	 *
	 * First setup the individual stream parameters and then match them in pairs by connection
	 * and direction
	 */
	for (size_t i = 0U; i < snk_cnt; i++) {

		snk_group_stream_params[i].qos_cfg = snk_qos[i];
		snk_group_stream_params[i].stream =
			cap_stream_from_audio_test_stream(&snk_uni_streams[i]->stream);
	}
	for (size_t i = 0U; i < src_cnt; i++) {
		src_group_stream_params[i].qos_cfg = src_qos[i];
		src_group_stream_params[i].stream =
			cap_stream_from_audio_test_stream(&src_uni_streams[i]->stream);
	}

	for (size_t i = 0U; i < param->conn_cnt; i++) {
		const struct cap_unicast_ac_conn_param *conn_param = &param->conn_param[i];

		for (size_t j = 0U; j < conn_param->cis_cnt; j++) {
			const struct cap_unicast_ac_cis_param *cis_param =
				&conn_param->cis_param[j];

			if (cis_param->has_snk) {
				pair_params[pair_cnt].tx_param =
					&snk_group_stream_params[snk_stream_cnt];
				snk_stream_cnt++;
			} else {
				pair_params[pair_cnt].tx_param = NULL;
			}

			if (cis_param->has_src) {
				pair_params[pair_cnt].rx_param =
					&src_group_stream_params[src_stream_cnt];
				src_stream_cnt++;
			} else {
				pair_params[pair_cnt].rx_param = NULL;
			}

			pair_cnt++;
		}
	}

	group_param.packing = BT_ISO_PACKING_SEQUENTIAL;
	group_param.params = pair_params;
	group_param.params_count = pair_cnt;

	return bt_cap_unicast_group_create(&group_param, unicast_group);
}

static int cap_initiator_ac_cap_unicast_start(const struct cap_unicast_ac_param *param,
					      struct unicast_stream *snk_uni_streams[],
					      size_t snk_cnt,
					      struct unicast_stream *src_uni_streams[],
					      size_t src_cnt,
					      struct bt_cap_unicast_group *unicast_group)
{
	struct bt_cap_unicast_audio_start_stream_param stream_params[CAP_AC_MAX_STREAM] = {0};
	struct bt_audio_codec_cfg *snk_codec_cfgs[CAP_AC_MAX_SNK] = {0};
	struct bt_audio_codec_cfg *src_codec_cfgs[CAP_AC_MAX_SRC] = {0};
	struct bt_cap_stream *snk_cap_streams[CAP_AC_MAX_SNK] = {0};
	struct bt_cap_stream *src_cap_streams[CAP_AC_MAX_SRC] = {0};
	struct bt_cap_unicast_audio_start_param start_param = {0};
	struct bt_bap_ep *snk_eps[CAP_AC_MAX_SNK] = {0};
	struct bt_bap_ep *src_eps[CAP_AC_MAX_SRC] = {0};
	size_t snk_stream_cnt = 0U;
	size_t src_stream_cnt = 0U;
	size_t stream_cnt = 0U;
	size_t snk_ep_cnt = 0U;
	size_t src_ep_cnt = 0U;

	ARG_UNUSED(unicast_group);

	for (size_t i = 0U; i < param->conn_cnt; i++) {
		const struct cap_unicast_ac_conn_param *conn_param = &param->conn_param[i];
		size_t conn_snk_ep_cnt = 0U;
		size_t conn_src_ep_cnt = 0U;

		/* Verify conn values */
		for (size_t j = 0U; j < conn_param->cis_cnt; j++) {
			const struct cap_unicast_ac_cis_param *cis_param =
				&conn_param->cis_param[j];

			if (cis_param->has_snk) {
				snk_eps[snk_ep_cnt] = unicast_sink_eps[i][conn_snk_ep_cnt];
				if (snk_eps[snk_ep_cnt] == NULL) {
					FAIL("No sink[%u][%zu] endpoint available\n", i,
					     conn_snk_ep_cnt);

					return -ENODEV;
				}
				conn_snk_ep_cnt++;
				snk_ep_cnt++;
			}

			if (cis_param->has_src) {
				src_eps[src_ep_cnt] = unicast_source_eps[i][conn_src_ep_cnt];
				if (src_eps[src_ep_cnt] == NULL) {
					FAIL("No source[%u][%zu] endpoint available\n", i,
					     conn_src_ep_cnt);

					return -ENODEV;
				}
				conn_src_ep_cnt++;
				src_ep_cnt++;
			}
		}
	}

	if (snk_ep_cnt != snk_cnt) {
		FAIL("Sink endpoint and stream count mismatch: %zu != %zu\n", snk_ep_cnt, snk_cnt);

		return -EINVAL;
	}

	if (src_ep_cnt != src_cnt) {
		FAIL("Source  endpoint and stream count mismatch: %zu != %zu\n", src_ep_cnt,
		     src_cnt);

		return -EINVAL;
	}

	/* Setup arrays of parameters based on the preset for easier access. This also copies the
	 * preset so that we can modify them (e.g. update the metadata)
	 */
	for (size_t i = 0U; i < snk_cnt; i++) {
		snk_cap_streams[i] = cap_stream_from_audio_test_stream(&snk_uni_streams[i]->stream);
		snk_codec_cfgs[i] = &snk_uni_streams[i]->codec_cfg;
	}

	for (size_t i = 0U; i < src_cnt; i++) {
		src_cap_streams[i] = cap_stream_from_audio_test_stream(&src_uni_streams[i]->stream);
		src_codec_cfgs[i] = &src_uni_streams[i]->codec_cfg;
	}

	/* CAP Start */
	for (size_t i = 0U; i < param->conn_cnt; i++) {
		const struct cap_unicast_ac_conn_param *conn_param = &param->conn_param[i];

		for (size_t j = 0U; j < conn_param->cis_cnt; j++) {
			const struct cap_unicast_ac_cis_param *cis_param =
				&conn_param->cis_param[j];

			if (cis_param->has_snk) {
				struct bt_cap_unicast_audio_start_stream_param *stream_param =
					&stream_params[stream_cnt];
				struct bt_audio_codec_cfg *codec_cfg =
					snk_codec_cfgs[snk_stream_cnt];
				int err;

				stream_param->member.member = connected_conns[i];
				stream_param->codec_cfg = codec_cfg;
				stream_param->ep = snk_eps[snk_stream_cnt];
				stream_param->stream = snk_cap_streams[snk_stream_cnt];

				snk_stream_cnt++;
				stream_cnt++;

				err = bt_audio_codec_cfg_set_chan_allocation(codec_cfg,
									     cis_param->snk_loc);
				if (err < 0) {
					FAIL("Failed to set snk channel allocation: %d\n", err);
					return err;
				}
			}

			if (cis_param->has_src) {
				struct bt_cap_unicast_audio_start_stream_param *stream_param =
					&stream_params[stream_cnt];
				struct bt_audio_codec_cfg *codec_cfg =
					src_codec_cfgs[src_stream_cnt];
				int err;

				stream_param->member.member = connected_conns[i];
				stream_param->codec_cfg = codec_cfg;
				stream_param->ep = src_eps[src_stream_cnt];
				stream_param->stream = src_cap_streams[src_stream_cnt];

				src_stream_cnt++;
				stream_cnt++;

				err = bt_audio_codec_cfg_set_chan_allocation(codec_cfg,
									     cis_param->src_loc);
				if (err < 0) {
					FAIL("Failed to set src channel allocation: %d\n", err);
					return err;
				}
			}
		}
	}

	start_param.stream_params = stream_params;
	start_param.count = stream_cnt;
	start_param.type = BT_CAP_SET_TYPE_AD_HOC;

	return bt_cap_initiator_unicast_audio_start(&start_param);
}

static int cap_initiator_ac_unicast(const struct cap_unicast_ac_param *param,
				    struct bt_cap_unicast_group **unicast_group)
{
	/* Allocate params large enough for any params, but only use what is required */
	struct unicast_stream *snk_uni_streams[CAP_AC_MAX_SNK];
	struct unicast_stream *src_uni_streams[CAP_AC_MAX_SRC];
	size_t total_snk_cnt = 0U;
	size_t total_src_cnt = 0U;
	size_t total_cnt = 0U;
	int err;

	/* Set all endpoints from multiple connections in a single array, and verify that the known
	 * endpoints matches the audio configuration
	 */
	for (size_t i = 0U; i < param->conn_cnt; i++) {
		const struct cap_unicast_ac_conn_param *conn_param = &param->conn_param[i];

		/* Verify conn values */
		for (size_t j = 0U; j < conn_param->cis_cnt; j++) {
			const struct cap_unicast_ac_cis_param *cis_param =
				&conn_param->cis_param[j];

			if (cis_param->has_snk) {
				snk_uni_streams[total_snk_cnt] = &unicast_streams[total_cnt];

				if (param->snk_named_preset == NULL) {
					FAIL("No sink preset available\n");
					return -EINVAL;
				}

				copy_unicast_stream_preset(snk_uni_streams[total_snk_cnt],
							   param->snk_named_preset);

				if (cis_param->snk_loc != BT_AUDIO_LOCATION_MONO_AUDIO) {
					/* Some audio configuration requires multiple channels,
					 * so multiply the SDU based on the channel count
					 */
					snk_uni_streams[total_snk_cnt]->qos.sdu *= sys_count_bits(
						&cis_param->snk_loc, sizeof(cis_param->snk_loc));
				}

				total_snk_cnt++;
				total_cnt++;
			}

			if (cis_param->has_src) {
				src_uni_streams[total_src_cnt] = &unicast_streams[total_cnt];

				if (param->src_named_preset == NULL) {
					FAIL("No source preset available\n");
					return -EINVAL;
				}

				copy_unicast_stream_preset(src_uni_streams[total_src_cnt],
							   param->src_named_preset);

				if (cis_param->src_loc != BT_AUDIO_LOCATION_MONO_AUDIO) {
					/* Some audio configuration requires multiple channels,
					 * so multiply the SDU based on the channel count
					 */
					src_uni_streams[total_src_cnt]->qos.sdu *= sys_count_bits(
						&cis_param->src_loc, sizeof(cis_param->src_loc));
				}

				total_src_cnt++;
				total_cnt++;
			}
		}
	}

	err = cap_initiator_ac_create_unicast_group(param, snk_uni_streams, total_snk_cnt,
						    src_uni_streams, total_src_cnt, unicast_group);
	if (err != 0) {
		FAIL("Failed to create group: %d\n", err);

		return err;
	}

	UNSET_FLAG(flag_started);

	LOG_INF("Starting %zu streams for %s", total_snk_cnt + total_src_cnt, param->name);
	err = cap_initiator_ac_cap_unicast_start(param, snk_uni_streams, total_snk_cnt,
						 src_uni_streams, total_src_cnt, *unicast_group);
	if (err != 0) {
		FAIL("Failed to start unicast audio: %d\n\n", err);

		return err;
	}

	WAIT_FOR_FLAG(flag_started);
	backchannel_sync_send_all(); /* let other devices know we have started what we wanted */

	return 0;
}

static void test_cap_initiator_ac(const struct cap_unicast_ac_param *param)
{
	struct bt_cap_unicast_group *unicast_group;
	bool expect_tx = false;
	bool expect_rx = false;
	size_t total_snk_cnt;
	size_t total_src_cnt;
	size_t total_cis_cnt;
	size_t total_cnt;

	LOG_INF("Running test for %s with Sink Preset %s and Source Preset %s", param->name,
	       param->snk_named_preset != NULL ? param->snk_named_preset->name : "None",
	       param->src_named_preset != NULL ? param->src_named_preset->name : "None");

	if (param->conn_cnt > CAP_AC_MAX_CONN) {
		FAIL("Invalid conn_cnt: %zu\n", param->conn_cnt);
		return;
	}

	if (param->snk_named_preset == NULL && param->src_named_preset == NULL) {
		FAIL("No presets available\n");
		return;
	}

	total_cnt = 0U;
	total_snk_cnt = 0U;
	total_src_cnt = 0U;
	total_cis_cnt = 0U;
	for (size_t i = 0U; i < param->conn_cnt; i++) {
		const struct cap_unicast_ac_conn_param *conn_param = &param->conn_param[i];

		if (conn_param->cis_cnt > CAP_AC_MAX_PAIR) {
			FAIL("Invalid param->conn_param[%zu].cis_cnt: %zu", i, conn_param->cis_cnt);

			return;
		}

		if (conn_param->cis_cnt > CAP_AC_MAX_PAIR) {
			FAIL("Invalid param->conn_param[%zu].cis_cnt: %zu", i, conn_param->cis_cnt);

			return;
		}

		/* Verify conn values */
		for (size_t j = 0U; j < conn_param->cis_cnt; j++) {
			const struct cap_unicast_ac_cis_param *cis_param =
				&conn_param->cis_param[j];

			if (cis_param->has_snk) {
				total_snk_cnt++;
				if (total_snk_cnt > CAP_AC_MAX_SNK) {
					FAIL("Invalid total_snk_cnt: %zu\n", total_snk_cnt);
					return;
				}

				if (!IS_ENABLED(CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK)) {
					FAIL("Invalid "
					     "param->conn_param[%zu].cis_param[%zu].has_snk",
					     i, j);

					return;
				}
			}

			if (cis_param->has_src) {
				total_src_cnt++;
				if (total_src_cnt > CAP_AC_MAX_SRC) {
					FAIL("Invalid total_src_cnt: %zu\n", total_src_cnt);
					return;
				}

				if (!IS_ENABLED(CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC)) {
					FAIL("Invalid "
					     "param->conn_param[%zu].cis_param[%zu].has_snk",
					     i, j);

					return;
				}
			}

			total_cis_cnt++;
			if (total_cis_cnt > CAP_AC_MAX_PAIR) {
				FAIL("Invalid total_cis_cnt: %zu\n", total_cis_cnt);

				return;
			}

			total_cnt +=
				(cis_param->has_snk ? 1U : 0U) + (cis_param->has_src ? 1U : 0U);
			if (total_cnt > ARRAY_SIZE(unicast_streams)) {
				FAIL("Cannot start %zu streams (max supported is %zu)", total_cnt,
				     ARRAY_SIZE(unicast_streams));

				return;
			}
		}
	}

	init();

	for (size_t i = 0U; i < param->conn_cnt; i++) {
		UNSET_FLAG(flag_mtu_exchanged);

		scan_and_connect();

		WAIT_FOR_FLAG(flag_mtu_exchanged);

		LOG_INF("Connected %zu/%zu", i + 1, param->conn_cnt);
	}

	if (connected_conn_cnt < param->conn_cnt) {
		FAIL("Only %zu/%u connected devices, please connect additional devices for this "
		     "audio configuration\n",
		     connected_conn_cnt, param->conn_cnt);
		return;
	}

	for (size_t i = 0U; i < param->conn_cnt; i++) {
		const struct cap_unicast_ac_conn_param *conn_param = &param->conn_param[i];
		bool discovered_snk = false;
		bool discovered_src = false;

		update_security(connected_conns[i]);

		discover_cas(connected_conns[i]);

		for (size_t j = 0U; j < conn_param->cis_cnt; j++) {
			const struct cap_unicast_ac_cis_param *cis_param =
				&conn_param->cis_param[j];

			if (cis_param->has_snk && !discovered_snk) {
				discover_sink(connected_conns[i]);
				discovered_snk = true;
				expect_tx = true;
			}

			if (cis_param->has_src && !discovered_src) {
				discover_source(connected_conns[i]);
				discovered_src = true;
				expect_rx = true;
			}
		}
	}

	cap_initiator_ac_unicast(param, &unicast_group);

	if (expect_tx) {
		/* Wait until acceptors have received expected data */
		backchannel_sync_wait_all();
	}

	if (expect_rx) {
		LOG_INF("Waiting for data");
		wait_for_data();
	}

	cap_initiator_unicast_audio_stop(unicast_group);

	unicast_group_delete(unicast_group);
	unicast_group = NULL;

	for (size_t i = 0U; i < param->conn_cnt; i++) {
		const int err =
			bt_conn_disconnect(connected_conns[i], BT_HCI_ERR_REMOTE_USER_TERM_CONN);

		if (err != 0) {
			FAIL("Failed to disconnect conn[%zu]: %d\n", i, err);
		}

		bt_conn_drop(&connected_conns[i]);
	}

	PASS("CAP initiator passed for %s with Sink Preset %s and Source Preset %s\n", param->name,
	     param->snk_named_preset != NULL ? param->snk_named_preset->name : "None",
	     param->src_named_preset != NULL ? param->src_named_preset->name : "None");
}

static void test_cap_initiator_ac_1(void)
{
	const struct cap_unicast_ac_param param = {
		.name = "ac_1",
		.conn_cnt = 1U,

		.conn_param[0].cis_cnt = 1U,

		.conn_param[0].cis_param[0].has_snk = true,
		.conn_param[0].cis_param[0].snk_loc = BT_AUDIO_LOCATION_MONO_AUDIO,
		.conn_param[0].cis_param[0].has_src = false,

		.snk_named_preset = snk_named_preset,
		.src_named_preset = NULL,
	};

	test_cap_initiator_ac(&param);
}

static void test_cap_initiator_ac_2(void)
{
	const struct cap_unicast_ac_param param = {
		.name = "ac_2",
		.conn_cnt = 1U,

		.conn_param[0].cis_cnt = 1U,

		.conn_param[0].cis_param[0].has_snk = false,
		.conn_param[0].cis_param[0].has_src = true,
		.conn_param[0].cis_param[0].src_loc = BT_AUDIO_LOCATION_MONO_AUDIO,

		.snk_named_preset = NULL,
		.src_named_preset = src_named_preset,
	};

	test_cap_initiator_ac(&param);
}

static void test_cap_initiator_ac_3(void)
{
	const struct cap_unicast_ac_param param = {
		.name = "ac_3",
		.conn_cnt = 1U,

		.conn_param[0].cis_cnt = 1U,

		.conn_param[0].cis_param[0].has_snk = true,
		.conn_param[0].cis_param[0].snk_loc = BT_AUDIO_LOCATION_MONO_AUDIO,
		.conn_param[0].cis_param[0].has_src = true,
		.conn_param[0].cis_param[0].src_loc = BT_AUDIO_LOCATION_MONO_AUDIO,

		.snk_named_preset = snk_named_preset,
		.src_named_preset = src_named_preset,
	};

	test_cap_initiator_ac(&param);
}

static void test_cap_initiator_ac_4(void)
{
	const struct cap_unicast_ac_param param = {
		.name = "ac_4",
		.conn_cnt = 1U,

		.conn_param[0].cis_cnt = 1U,

		.conn_param[0].cis_param[0].has_snk = true,
		.conn_param[0].cis_param[0].snk_loc =
			BT_AUDIO_LOCATION_FRONT_LEFT | BT_AUDIO_LOCATION_FRONT_RIGHT,
		.conn_param[0].cis_param[0].has_src = false,

		.snk_named_preset = snk_named_preset,
		.src_named_preset = NULL,
	};

	test_cap_initiator_ac(&param);
}

static void test_cap_initiator_ac_5(void)
{
	const struct cap_unicast_ac_param param = {
		.name = "ac_5",
		.conn_cnt = 1U,

		.conn_param[0].cis_cnt = 1U,

		.conn_param[0].cis_param[0].has_snk = true,
		.conn_param[0].cis_param[0].snk_loc =
			BT_AUDIO_LOCATION_FRONT_LEFT | BT_AUDIO_LOCATION_FRONT_RIGHT,
		.conn_param[0].cis_param[0].has_src = true,
		.conn_param[0].cis_param[0].src_loc = BT_AUDIO_LOCATION_MONO_AUDIO,

		.snk_named_preset = snk_named_preset,
		.src_named_preset = src_named_preset,
	};

	test_cap_initiator_ac(&param);
}

static void test_cap_initiator_ac_6_i(void)
{
	const struct cap_unicast_ac_param param = {
		.name = "ac_6_i",
		.conn_cnt = 1U,

		.conn_param[0].cis_cnt = 2U,

		.conn_param[0].cis_param[0].has_snk = true,
		.conn_param[0].cis_param[0].snk_loc = BT_AUDIO_LOCATION_FRONT_LEFT,
		.conn_param[0].cis_param[0].has_src = false,

		.conn_param[0].cis_param[1].has_snk = true,
		.conn_param[0].cis_param[1].snk_loc = BT_AUDIO_LOCATION_FRONT_RIGHT,
		.conn_param[0].cis_param[1].has_src = false,

		.snk_named_preset = snk_named_preset,
		.src_named_preset = NULL,
	};

	test_cap_initiator_ac(&param);
}

static void test_cap_initiator_ac_6_ii(void)
{
	const struct cap_unicast_ac_param param = {
		.name = "ac_6_ii",
		.conn_cnt = 2U,

		.conn_param[0].cis_cnt = 1U,

		.conn_param[0].cis_param[0].has_snk = true,
		.conn_param[0].cis_param[0].snk_loc = BT_AUDIO_LOCATION_FRONT_LEFT,
		.conn_param[0].cis_param[0].has_src = false,

		.conn_param[1].cis_cnt = 1U,

		.conn_param[1].cis_param[0].has_snk = true,
		.conn_param[1].cis_param[0].snk_loc = BT_AUDIO_LOCATION_FRONT_RIGHT,
		.conn_param[1].cis_param[0].has_src = false,

		.snk_named_preset = snk_named_preset,
		.src_named_preset = NULL,
	};

	test_cap_initiator_ac(&param);
}

static void test_cap_initiator_ac_7_i(void)
{
	const struct cap_unicast_ac_param param = {
		.name = "ac_7_i",
		.conn_cnt = 1U,

		.conn_param[0].cis_cnt = 2U,

		.conn_param[0].cis_param[0].has_snk = true,
		.conn_param[0].cis_param[0].snk_loc = BT_AUDIO_LOCATION_MONO_AUDIO,
		.conn_param[0].cis_param[0].has_src = false,

		.conn_param[0].cis_param[1].has_snk = false,
		.conn_param[0].cis_param[1].has_src = true,
		.conn_param[0].cis_param[1].src_loc = BT_AUDIO_LOCATION_MONO_AUDIO,

		.snk_named_preset = snk_named_preset,
		.src_named_preset = src_named_preset,
	};

	test_cap_initiator_ac(&param);
}

static void test_cap_initiator_ac_7_ii(void)
{
	const struct cap_unicast_ac_param param = {
		.name = "ac_7_ii",
		.conn_cnt = 2U,

		.conn_param[0].cis_cnt = 1U,

		.conn_param[0].cis_param[0].has_snk = true,
		.conn_param[0].cis_param[0].snk_loc = BT_AUDIO_LOCATION_MONO_AUDIO,
		.conn_param[0].cis_param[0].has_src = false,

		.conn_param[1].cis_cnt = 1U,

		.conn_param[1].cis_param[0].has_snk = false,
		.conn_param[1].cis_param[0].has_src = true,
		.conn_param[1].cis_param[0].src_loc = BT_AUDIO_LOCATION_MONO_AUDIO,

		.snk_named_preset = snk_named_preset,
		.src_named_preset = src_named_preset,
	};

	test_cap_initiator_ac(&param);
}

static void test_cap_initiator_ac_8_i(void)
{
	const struct cap_unicast_ac_param param = {
		.name = "ac_8_i",
		.conn_cnt = 1U,

		.conn_param[0].cis_cnt = 2U,

		.conn_param[0].cis_param[0].has_snk = true,
		.conn_param[0].cis_param[0].snk_loc = BT_AUDIO_LOCATION_FRONT_LEFT,
		.conn_param[0].cis_param[0].has_src = false,

		.conn_param[0].cis_param[1].has_snk = true,
		.conn_param[0].cis_param[1].snk_loc = BT_AUDIO_LOCATION_FRONT_RIGHT,
		.conn_param[0].cis_param[1].has_src = true,
		.conn_param[0].cis_param[1].src_loc = BT_AUDIO_LOCATION_MONO_AUDIO,

		.snk_named_preset = snk_named_preset,
		.src_named_preset = src_named_preset,
	};

	test_cap_initiator_ac(&param);
}

static void test_cap_initiator_ac_8_ii(void)
{
	const struct cap_unicast_ac_param param = {
		.name = "ac_8_ii",
		.conn_cnt = 2U,

		.conn_param[0].cis_cnt = 1U,

		.conn_param[0].cis_param[0].has_snk = true,
		.conn_param[0].cis_param[0].snk_loc = BT_AUDIO_LOCATION_FRONT_LEFT,
		.conn_param[0].cis_param[0].has_src = false,

		.conn_param[1].cis_cnt = 1U,

		.conn_param[1].cis_param[0].has_snk = true,
		.conn_param[1].cis_param[0].snk_loc = BT_AUDIO_LOCATION_FRONT_RIGHT,
		.conn_param[1].cis_param[0].has_src = true,
		.conn_param[1].cis_param[0].src_loc = BT_AUDIO_LOCATION_MONO_AUDIO,

		.snk_named_preset = snk_named_preset,
		.src_named_preset = src_named_preset,
	};

	test_cap_initiator_ac(&param);
}

static void test_cap_initiator_ac_9_i(void)
{
	const struct cap_unicast_ac_param param = {
		.name = "ac_9_i",
		.conn_cnt = 1U,

		.conn_param[0].cis_cnt = 2U,

		.conn_param[0].cis_param[0].has_snk = false,
		.conn_param[0].cis_param[0].has_src = true,
		.conn_param[0].cis_param[0].src_loc = BT_AUDIO_LOCATION_FRONT_LEFT,

		.conn_param[0].cis_param[1].has_snk = false,
		.conn_param[0].cis_param[1].has_src = true,
		.conn_param[0].cis_param[1].src_loc = BT_AUDIO_LOCATION_FRONT_RIGHT,

		.snk_named_preset = NULL,
		.src_named_preset = src_named_preset,
	};

	test_cap_initiator_ac(&param);
}

static void test_cap_initiator_ac_9_ii(void)
{
	const struct cap_unicast_ac_param param = {
		.name = "ac_9_ii",
		.conn_cnt = 2U,

		.conn_param[0].cis_cnt = 1U,

		.conn_param[0].cis_param[0].has_snk = false,
		.conn_param[0].cis_param[0].has_src = true,
		.conn_param[0].cis_param[0].src_loc = BT_AUDIO_LOCATION_FRONT_LEFT,

		.conn_param[1].cis_cnt = 1U,

		.conn_param[1].cis_param[0].has_snk = false,
		.conn_param[1].cis_param[0].has_src = true,
		.conn_param[1].cis_param[0].src_loc = BT_AUDIO_LOCATION_FRONT_RIGHT,

		.snk_named_preset = NULL,
		.src_named_preset = src_named_preset,
	};

	test_cap_initiator_ac(&param);
}
static void test_cap_initiator_ac_10(void)
{
	const struct cap_unicast_ac_param param = {
		.name = "ac_10",
		.conn_cnt = 1U,

		.conn_param[0].cis_cnt = 1U,

		.conn_param[0].cis_param[0].has_snk = false,
		.conn_param[0].cis_param[0].has_src = true,
		.conn_param[0].cis_param[0].src_loc =
			BT_AUDIO_LOCATION_FRONT_LEFT | BT_AUDIO_LOCATION_FRONT_RIGHT,

		.snk_named_preset = snk_named_preset,
		.src_named_preset = src_named_preset,
	};

	test_cap_initiator_ac(&param);
}

static void test_cap_initiator_ac_11_i(void)
{
	const struct cap_unicast_ac_param param = {
		.name = "ac_11_i",
		.conn_cnt = 1U,

		.conn_param[0].cis_cnt = 2U,

		.conn_param[0].cis_param[0].has_snk = true,
		.conn_param[0].cis_param[0].snk_loc = BT_AUDIO_LOCATION_FRONT_LEFT,
		.conn_param[0].cis_param[0].has_src = true,
		.conn_param[0].cis_param[0].src_loc = BT_AUDIO_LOCATION_FRONT_LEFT,

		.conn_param[0].cis_param[1].has_snk = true,
		.conn_param[0].cis_param[1].snk_loc = BT_AUDIO_LOCATION_FRONT_RIGHT,
		.conn_param[0].cis_param[1].has_src = true,
		.conn_param[0].cis_param[1].src_loc = BT_AUDIO_LOCATION_FRONT_RIGHT,

		.snk_named_preset = snk_named_preset,
		.src_named_preset = src_named_preset,
	};

	test_cap_initiator_ac(&param);
}

static void test_cap_initiator_ac_11_ii(void)
{
	const struct cap_unicast_ac_param param = {
		.name = "ac_11_ii",
		.conn_cnt = 2U,

		.conn_param[0].cis_cnt = 1U,

		.conn_param[0].cis_param[0].has_snk = true,
		.conn_param[0].cis_param[0].snk_loc = BT_AUDIO_LOCATION_FRONT_LEFT,
		.conn_param[0].cis_param[0].has_src = true,
		.conn_param[0].cis_param[0].src_loc = BT_AUDIO_LOCATION_FRONT_LEFT,

		.conn_param[1].cis_cnt = 1U,

		.conn_param[1].cis_param[0].has_snk = true,
		.conn_param[1].cis_param[0].snk_loc = BT_AUDIO_LOCATION_FRONT_RIGHT,
		.conn_param[1].cis_param[0].has_src = true,
		.conn_param[1].cis_param[0].src_loc = BT_AUDIO_LOCATION_FRONT_RIGHT,

		.snk_named_preset = snk_named_preset,
		.src_named_preset = src_named_preset,
	};

	test_cap_initiator_ac(&param);
}

static void test_args(int argc, char *argv[])
{
	for (size_t argn = 0U; argn < argc; argn++) {
		const char *arg = argv[argn];

		if (strcmp(arg, "sink_preset") == 0) {
			argn++;
			const char *preset_arg = argv[argn];

			snk_named_preset = cap_get_named_preset(preset_arg);
			if (snk_named_preset == NULL) {
				FAIL("Failed to get sink preset from %s\n", preset_arg);
			}
		} else if (strcmp(arg, "source_preset") == 0) {
			argn++;
			const char *preset_arg = argv[argn];

			src_named_preset = cap_get_named_preset(preset_arg);
			if (src_named_preset == NULL) {
				FAIL("Failed to get source preset from %s\n", preset_arg);
			}
		} else {
			FAIL("Invalid arg: %s\n", arg);
		}
	}
}

static const struct bst_test_instance test_cap_initiator_unicast[] = {
	{
		.test_id = "cap_initiator_unicast",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = test_main_cap_initiator_unicast,
	},
	{
		.test_id = "cap_initiator_unicast_timeout",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = test_cap_initiator_unicast_timeout,
	},
	{
		.test_id = "cap_initiator_unicast_ase_error",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = test_cap_initiator_unicast_ase_error,
	},
	{
		.test_id = "cap_initiator_unicast_disconnect",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = test_cap_initiator_unicast_disconnect,
	},
	{
		.test_id = "cap_initiator_unicast_inval",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = test_main_cap_initiator_unicast_inval,
	},
	{
		.test_id = "cap_initiator_unicast_cancel_in_subproc",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = test_cap_initiator_unicast_cancel_in_subproc,
	},
	{
		.test_id = "cap_initiator_ac_1",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = test_cap_initiator_ac_1,
		.test_args_f = test_args,
	},
	{
		.test_id = "cap_initiator_ac_2",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = test_cap_initiator_ac_2,
		.test_args_f = test_args,
	},
	{
		.test_id = "cap_initiator_ac_3",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = test_cap_initiator_ac_3,
		.test_args_f = test_args,
	},
	{
		.test_id = "cap_initiator_ac_4",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = test_cap_initiator_ac_4,
		.test_args_f = test_args,
	},
	{
		.test_id = "cap_initiator_ac_5",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = test_cap_initiator_ac_5,
		.test_args_f = test_args,
	},
	{
		.test_id = "cap_initiator_ac_6_i",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = test_cap_initiator_ac_6_i,
		.test_args_f = test_args,
	},
	{
		.test_id = "cap_initiator_ac_6_ii",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = test_cap_initiator_ac_6_ii,
		.test_args_f = test_args,
	},
	{
		.test_id = "cap_initiator_ac_7_i",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = test_cap_initiator_ac_7_i,
		.test_args_f = test_args,
	},
	{
		.test_id = "cap_initiator_ac_7_ii",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = test_cap_initiator_ac_7_ii,
		.test_args_f = test_args,
	},
	{
		.test_id = "cap_initiator_ac_8_i",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = test_cap_initiator_ac_8_i,
		.test_args_f = test_args,
	},
	{
		.test_id = "cap_initiator_ac_8_ii",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = test_cap_initiator_ac_8_ii,
		.test_args_f = test_args,
	},
	{
		.test_id = "cap_initiator_ac_9_i",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = test_cap_initiator_ac_9_i,
		.test_args_f = test_args,
	},
	{
		.test_id = "cap_initiator_ac_9_ii",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = test_cap_initiator_ac_9_ii,
		.test_args_f = test_args,
	},
	{
		.test_id = "cap_initiator_ac_10",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = test_cap_initiator_ac_10,
		.test_args_f = test_args,
	},
	{
		.test_id = "cap_initiator_ac_11_i",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = test_cap_initiator_ac_11_i,
		.test_args_f = test_args,
	},
	{
		.test_id = "cap_initiator_ac_11_ii",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = test_cap_initiator_ac_11_ii,
		.test_args_f = test_args,
	},
	BSTEST_END_MARKER,
};

struct bst_test_list *test_cap_initiator_unicast_install(struct bst_test_list *tests)
{
	return bst_add_tests(tests, test_cap_initiator_unicast);
}

#else /* !CONFIG_BT_CAP_INITIATOR_UNICAST */

struct bst_test_list *test_cap_initiator_unicast_install(struct bst_test_list *tests)
{
	return tests;
}

#endif /* CONFIG_BT_CAP_INITIATOR_UNICAST */
