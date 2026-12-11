/* test_ase_state_transition.c - ASE state transition tests */

/*
 * Copyright (c) 2023 Codecoup
 * Copyright (c) 2024 Demant A/S
 * Copyright (c) 2026 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <zephyr/bluetooth/assigned_numbers.h>
#include <zephyr/bluetooth/audio/ascs.h>
#include <zephyr/bluetooth/audio/lc3.h>
#include <zephyr/bluetooth/byteorder.h>
#include <zephyr/bluetooth/gap.h>
#include <zephyr/bluetooth/hci_types.h>
#include <zephyr/bluetooth/iso.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/util.h>
#include <zephyr/toolchain.h>
#include <zephyr/types.h>
#include <zephyr/bluetooth/audio/audio.h>
#include <zephyr/bluetooth/audio/bap.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/sys/util_macro.h>
#include <zephyr/ztest_assert.h>
#include <zephyr/ztest_test.h>

#include "audio/ascs_internal.h"

#include "ascs.h"
#include "audio/bap_endpoint.h"
#include "ascs_expects.h"
#include "bap_stream.h"
#include "bap_stream_expects.h"
#include "conn.h"
#include "gatt.h"
#include "gatt_expects.h"
#include "iso.h"

#include "test_common.h"

#define test_sink_ase_state_transition_fixture test_ase_state_transition_fixture
#define test_source_ase_state_transition_fixture test_ase_state_transition_fixture

static const struct bt_bap_qos_cfg_pref qos_pref =
	BT_BAP_QOS_CFG_PREF(true, BT_GAP_LE_PHY_2M, 0x02U, 10U, 40000U, 40000U, 40000U, 40000U);

struct test_ase_state_transition_fixture {
	struct bt_conn conn;
	struct bt_bap_stream stream;
	struct {
		uint8_t id;
		const struct bt_gatt_attr *attr;
	} ase;
};

static void *test_sink_ase_state_transition_setup(void)
{
	struct test_ase_state_transition_fixture *fixture;

	fixture = malloc(sizeof(*fixture));
	zassert_not_null(fixture);

	return fixture;
}

static void test_ase_snk_state_transition_before(void *f)
{
	struct test_ase_state_transition_fixture *fixture =
		(struct test_ase_state_transition_fixture *) f;
	struct bt_ascs_register_param param = {
		.snk_cnt = CONFIG_BT_ASCS_MAX_ASE_SNK_COUNT,
		.src_cnt = CONFIG_BT_ASCS_MAX_ASE_SRC_COUNT,
		.cb = &mock_ascs_cb,
	};
	int err;

	err = bt_ascs_register(&param);
	zassert_equal(err, 0, "unexpected err response %d", err);

	memset(fixture, 0, sizeof(struct test_ase_state_transition_fixture));
	test_conn_init(&fixture->conn);
	test_ase_snk_get(1, &fixture->ase.attr);
	if (fixture->ase.attr != NULL) {
		fixture->ase.id = test_ase_id_get(fixture->ase.attr);
	}

	bt_bap_stream_cb_register(&fixture->stream, &mock_bap_stream_ops);
}

static void test_ase_src_state_transition_before(void *f)
{
	struct test_ase_state_transition_fixture *fixture =
		(struct test_ase_state_transition_fixture *) f;
	struct bt_ascs_register_param param = {
		.snk_cnt = CONFIG_BT_ASCS_MAX_ASE_SNK_COUNT,
		.src_cnt = CONFIG_BT_ASCS_MAX_ASE_SRC_COUNT,
		.cb = &mock_ascs_cb,
	};
	int err;

	err = bt_ascs_register(&param);
	zassert_equal(err, 0, "unexpected err response %d", err);

	memset(fixture, 0, sizeof(struct test_ase_state_transition_fixture));
	test_conn_init(&fixture->conn);
	test_ase_src_get(CONFIG_BT_ASCS_MAX_ASE_SRC_COUNT, &fixture->ase.attr);
	if (fixture->ase.attr != NULL) {
		fixture->ase.id = test_ase_id_get(fixture->ase.attr);
	}

	bt_bap_stream_cb_register(&fixture->stream, &mock_bap_stream_ops);
}

static void test_ase_state_transition_after(void *f)
{
	struct test_ase_state_transition_fixture *fixture =
		(struct test_ase_state_transition_fixture *)f;
	int err;

	if (fixture->conn.info.state == BT_CONN_STATE_CONNECTED) {
		mock_bt_conn_disconnected(&fixture->conn, BT_HCI_ERR_LOCALHOST_TERM_CONN);
	}

	err = bt_ascs_unregister();
	zassert_equal(err, 0, "Unexpected err response %d", err);
}

static void test_ase_state_transition_teardown(void *f)
{
	free(f);
}

ZTEST_SUITE(test_sink_ase_state_transition, NULL, test_sink_ase_state_transition_setup,
	    test_ase_snk_state_transition_before, test_ase_state_transition_after,
	    test_ase_state_transition_teardown);

ZTEST_F(test_sink_ase_state_transition, test_client_idle_to_codec_configured)
{
	struct bt_bap_stream *stream = &fixture->stream;
	struct bt_conn *conn = &fixture->conn;
	uint8_t ase_id = fixture->ase.id;

	Z_TEST_SKIP_IFNDEF(CONFIG_BT_ASCS_ASE_SNK);

	test_ase_control_client_config_codec(conn, ase_id, stream);

	/* Verification */
	enum bt_audio_dir dir = BT_AUDIO_DIR_SINK;

	expect_bt_ascs_cb_config_called(1, &conn, NULL, &dir, NULL);
	expect_bt_bap_stream_ops_codec_configured_called(1, &stream, NULL);
}

ZTEST_F(test_sink_ase_state_transition, test_client_codec_configured_to_qos_configured)
{
	struct bt_bap_stream *stream = &fixture->stream;
	struct bt_conn *conn = &fixture->conn;
	uint8_t ase_id = fixture->ase.id;

	Z_TEST_SKIP_IFNDEF(CONFIG_BT_ASCS_ASE_SNK);

	test_preamble_state_codec_configured(conn, ase_id, stream);

	test_ase_control_client_config_qos(conn, ase_id);

	/* Verification */
	expect_bt_ascs_cb_qos_called(1, &stream, NULL);
	expect_bt_bap_stream_ops_qos_configured_called(1, &stream);
	expect_bt_bap_stream_ops_disabled_called(0, NULL);
}

ZTEST_F(test_sink_ase_state_transition, test_client_qos_configured_to_enabling)
{
	struct bt_bap_stream *stream = &fixture->stream;
	struct bt_conn *conn = &fixture->conn;
	uint8_t ase_id = fixture->ase.id;

	Z_TEST_SKIP_IFNDEF(CONFIG_BT_ASCS_ASE_SNK);

	test_preamble_state_qos_configured(conn, ase_id, stream);

	test_ase_control_client_enable(conn, ase_id);

	/* Verification */
	expect_bt_ascs_cb_enable_called(1, &stream, NULL, NULL);
	expect_bt_bap_stream_ops_enabled_called(1, &stream);
}

ZTEST_F(test_sink_ase_state_transition, test_client_enabling_to_qos_configured)
{
	struct bt_bap_stream *stream = &fixture->stream;
	struct bt_conn *conn = &fixture->conn;
	uint8_t ase_id = fixture->ase.id;

	Z_TEST_SKIP_IFNDEF(CONFIG_BT_ASCS_ASE_SNK);

	test_preamble_state_enabling(conn, ase_id, stream);

	test_ase_control_client_disable(conn, ase_id);

	/* Verification */
	expect_bt_ascs_cb_disable_called(1, &stream);
	expect_bt_bap_stream_ops_qos_configured_called(1, &stream);
	expect_bt_bap_stream_ops_disabled_called(1, &stream);
}

ZTEST_F(test_sink_ase_state_transition, test_client_qos_configured_to_releasing)
{
	struct bt_bap_stream *stream = &fixture->stream;
	struct bt_conn *conn = &fixture->conn;
	uint8_t ase_id = fixture->ase.id;

	Z_TEST_SKIP_IFNDEF(CONFIG_BT_ASCS_ASE_SNK);

	test_preamble_state_qos_configured(conn, ase_id, stream);

	test_ase_control_client_release(conn, ase_id);

	/* Verification */
	expect_bt_ascs_cb_release_called(1, &stream);
	expect_bt_bap_stream_ops_released_called(1, (const struct bt_bap_stream **)&stream);
}

ZTEST_F(test_sink_ase_state_transition, test_client_codec_configured_to_codec_configured)
{
	struct bt_bap_stream *stream = &fixture->stream;
	struct bt_conn *conn = &fixture->conn;
	uint8_t ase_id = fixture->ase.id;

	Z_TEST_SKIP_IFNDEF(CONFIG_BT_ASCS_ASE_SNK);

	test_preamble_state_codec_configured(conn, ase_id, stream);

	test_ase_control_client_config_codec(conn, ase_id, stream);

	/* Verification */
	const enum bt_audio_dir dir = BT_AUDIO_DIR_SINK;

	expect_bt_ascs_cb_config_called(0, NULL, NULL, NULL, NULL);
	expect_bt_ascs_cb_reconfig_called(1, &stream, &dir, NULL);
	expect_bt_bap_stream_ops_codec_configured_called(1, &stream, NULL);
}

ZTEST_F(test_sink_ase_state_transition, test_client_qos_configured_to_qos_configured)
{
	struct bt_bap_stream *stream = &fixture->stream;
	struct bt_conn *conn = &fixture->conn;
	uint8_t ase_id = fixture->ase.id;

	Z_TEST_SKIP_IFNDEF(CONFIG_BT_ASCS_ASE_SNK);

	test_preamble_state_qos_configured(conn, ase_id, stream);

	test_ase_control_client_config_qos(conn, ase_id);

	/* Verification */
	expect_bt_ascs_cb_qos_called(1, &stream, NULL);
	expect_bt_bap_stream_ops_qos_configured_called(1, &stream);
	expect_bt_bap_stream_ops_disabled_called(0, NULL);
}

ZTEST_F(test_sink_ase_state_transition, test_client_qos_configured_to_codec_configured)
{
	struct bt_bap_stream *stream = &fixture->stream;
	struct bt_conn *conn = &fixture->conn;
	uint8_t ase_id = fixture->ase.id;

	Z_TEST_SKIP_IFNDEF(CONFIG_BT_ASCS_ASE_SNK);

	test_preamble_state_qos_configured(conn, ase_id, stream);

	test_ase_control_client_config_codec(conn, ase_id, stream);

	/* Verification */
	const enum bt_audio_dir dir = BT_AUDIO_DIR_SINK;

	expect_bt_ascs_cb_reconfig_called(1, &stream, &dir, NULL);
	expect_bt_bap_stream_ops_codec_configured_called(1, &stream, NULL);
}

ZTEST_F(test_sink_ase_state_transition, test_client_codec_configured_to_releasing)
{
	struct bt_bap_stream *stream = &fixture->stream;
	struct bt_conn *conn = &fixture->conn;
	uint8_t ase_id = fixture->ase.id;

	Z_TEST_SKIP_IFNDEF(CONFIG_BT_ASCS_ASE_SNK);

	test_preamble_state_codec_configured(conn, ase_id, stream);

	test_ase_control_client_release(conn, ase_id);

	/* Verification */
	expect_bt_ascs_cb_release_called(1, &stream);
	expect_bt_bap_stream_ops_released_called(1, (const struct bt_bap_stream **)&stream);
}

ZTEST_F(test_sink_ase_state_transition, test_client_enabling_to_releasing)
{
	struct bt_bap_stream *stream = &fixture->stream;
	struct bt_conn *conn = &fixture->conn;
	uint8_t ase_id = fixture->ase.id;

	Z_TEST_SKIP_IFNDEF(CONFIG_BT_ASCS_ASE_SNK);

	test_preamble_state_enabling(conn, ase_id, stream);

	test_ase_control_client_release(conn, ase_id);

	/* Verification */
	expect_bt_ascs_cb_release_called(1, &stream);
	expect_bt_bap_stream_ops_released_called(1, (const struct bt_bap_stream **)&stream);
	expect_bt_bap_stream_ops_disabled_called(0, NULL);
}

ZTEST_F(test_sink_ase_state_transition, test_client_enabling_to_enabling)
{
	struct bt_bap_stream *stream = &fixture->stream;
	struct bt_conn *conn = &fixture->conn;
	uint8_t ase_id = fixture->ase.id;

	Z_TEST_SKIP_IFNDEF(CONFIG_BT_ASCS_ASE_SNK);

	test_preamble_state_enabling(conn, ase_id, stream);

	test_ase_control_client_update_metadata(conn, ase_id);

	/* Verification */
	expect_bt_ascs_cb_metadata_called(1, &stream, NULL, NULL);
	expect_bt_bap_stream_ops_metadata_updated_called(1, &stream);
	expect_bt_bap_stream_ops_disabled_called(0, NULL);
}

ZTEST_F(test_sink_ase_state_transition, test_client_streaming_to_releasing)
{
	struct bt_bap_stream *stream = &fixture->stream;
	struct bt_conn *conn = &fixture->conn;
	uint8_t ase_id = fixture->ase.id;
	struct bt_iso_chan *chan;

	Z_TEST_SKIP_IFNDEF(CONFIG_BT_ASCS_ASE_SNK);

	test_preamble_state_streaming(conn, ase_id, stream, &chan, false);

	test_ase_control_client_release(conn, ase_id);

	/* Client disconnects the ISO */
	mock_bt_iso_disconnected(chan, BT_HCI_ERR_REMOTE_USER_TERM_CONN);

	test_drain_syswq(); /* Ensure that state transitions are completed */

	/* Verification */
	const uint8_t reason = BT_HCI_ERR_REMOTE_USER_TERM_CONN;

	expect_bt_ascs_cb_release_called(1, &stream);
	expect_bt_bap_stream_ops_stopped_called(1, &stream, &reason);
	expect_bt_bap_stream_ops_released_called(1, (const struct bt_bap_stream **)&stream);
	expect_bt_bap_stream_ops_disabled_called(0, NULL);
	expect_bt_bap_stream_ops_disconnected_called(1, (const struct bt_bap_stream **)&stream);
}

ZTEST_F(test_sink_ase_state_transition, test_client_streaming_to_streaming)
{
	struct bt_bap_stream *stream = &fixture->stream;
	struct bt_conn *conn = &fixture->conn;
	uint8_t ase_id = fixture->ase.id;
	struct bt_iso_chan *chan;

	Z_TEST_SKIP_IFNDEF(CONFIG_BT_ASCS_ASE_SNK);

	test_preamble_state_streaming(conn, ase_id, stream, &chan, false);

	test_ase_control_client_update_metadata(conn, ase_id);

	/* Verification */
	expect_bt_ascs_cb_metadata_called(1, &stream, NULL, NULL);
	expect_bt_bap_stream_ops_metadata_updated_called(1, &stream);
	expect_bt_bap_stream_ops_disabled_called(0, NULL);
}

ZTEST_F(test_sink_ase_state_transition, test_client_streaming_to_qos_configured)
{
	struct bt_bap_stream *stream = &fixture->stream;
	struct bt_conn *conn = &fixture->conn;
	uint8_t ase_id = fixture->ase.id;
	struct bt_iso_chan *chan;

	Z_TEST_SKIP_IFNDEF(CONFIG_BT_ASCS_ASE_SNK);

	test_preamble_state_streaming(conn, ase_id, stream, &chan, false);

	test_ase_control_client_disable(conn, ase_id);

	/* Verification */
	const uint8_t reason = BT_HCI_ERR_REMOTE_USER_TERM_CONN;

	expect_bt_ascs_cb_disable_called(1, &stream);
	expect_bt_bap_stream_ops_stopped_called(1, &stream, &reason);
	expect_bt_bap_stream_ops_qos_configured_called(1, &stream);
	expect_bt_bap_stream_ops_disabled_called(1, &stream);
}

ZTEST_F(test_sink_ase_state_transition, test_server_idle_to_codec_configured)
{
	struct bt_audio_codec_cfg codec_cfg = BT_AUDIO_CODEC_LC3_CONFIG(
		BT_AUDIO_CODEC_CFG_FREQ_16KHZ, BT_AUDIO_CODEC_CFG_DURATION_10,
		BT_AUDIO_LOCATION_FRONT_LEFT, 40U, 1, BT_AUDIO_CONTEXT_TYPE_UNSPECIFIED);
	struct bt_bap_stream *stream = &fixture->stream;
	struct bt_conn *conn = &fixture->conn;
	int err;

	Z_TEST_SKIP_IFNDEF(CONFIG_BT_ASCS_ASE_SNK);

	err = bt_ascs_config_ase(conn, stream, &codec_cfg, &qos_pref);
	zassert_false(err < 0, "bt_ascs_config_ase returned err %d", err);

	test_drain_syswq(); /* Ensure that state transitions are completed */

	/* Verification */
	expect_bt_ascs_cb_config_called(0, NULL, NULL, NULL, NULL);
	expect_bt_bap_stream_ops_codec_configured_called(1, &stream, NULL);
}

ZTEST_F(test_sink_ase_state_transition, test_server_codec_configured_to_codec_configured)
{
	struct bt_audio_codec_cfg codec_cfg = BT_AUDIO_CODEC_LC3_CONFIG(
		BT_AUDIO_CODEC_CFG_FREQ_16KHZ, BT_AUDIO_CODEC_CFG_DURATION_10,
		BT_AUDIO_LOCATION_FRONT_LEFT, 40U, 1, BT_AUDIO_CONTEXT_TYPE_UNSPECIFIED);
	struct bt_bap_stream *stream = &fixture->stream;
	struct bt_conn *conn = &fixture->conn;
	uint8_t ase_id = fixture->ase.id;
	int err;

	Z_TEST_SKIP_IFNDEF(CONFIG_BT_ASCS_ASE_SNK);

	test_preamble_state_codec_configured(conn, ase_id, stream);

	err = bt_ascs_reconfig_ase(stream->ep, &codec_cfg);
	zassert_false(err < 0, "bt_ascs_reconfig_ase returned err %d", err);

	test_drain_syswq(); /* Ensure that state transitions are completed */

	/* Verification */
	const enum bt_audio_dir dir = BT_AUDIO_DIR_SINK;

	expect_bt_ascs_cb_reconfig_called(1, &stream, &dir, NULL);
	expect_bt_bap_stream_ops_codec_configured_called(1, &stream, NULL);
}

ZTEST_F(test_sink_ase_state_transition, test_server_codec_configured_to_releasing)
{
	struct bt_bap_stream *stream = &fixture->stream;
	struct bt_conn *conn = &fixture->conn;
	uint8_t ase_id = fixture->ase.id;
	int err;

	Z_TEST_SKIP_IFNDEF(CONFIG_BT_ASCS_ASE_SNK);

	test_preamble_state_codec_configured(conn, ase_id, stream);

	err = bt_ascs_release_ase(stream->ep);
	zassert_false(err < 0, "bt_ascs_release_ase returned err %d", err);

	test_drain_syswq(); /* Ensure that state transitions are completed */

	/* Verification */
	expect_bt_ascs_cb_release_called(1, &stream);
	expect_bt_bap_stream_ops_released_called(1, (const struct bt_bap_stream **)&stream);
}

ZTEST_F(test_sink_ase_state_transition, test_server_qos_configured_to_codec_configured)
{
	struct bt_audio_codec_cfg codec_cfg = BT_AUDIO_CODEC_LC3_CONFIG(
		BT_AUDIO_CODEC_CFG_FREQ_16KHZ, BT_AUDIO_CODEC_CFG_DURATION_10,
		BT_AUDIO_LOCATION_FRONT_LEFT, 40U, 1, BT_AUDIO_CONTEXT_TYPE_UNSPECIFIED);
	struct bt_bap_stream *stream = &fixture->stream;
	struct bt_conn *conn = &fixture->conn;
	uint8_t ase_id = fixture->ase.id;
	int err;

	Z_TEST_SKIP_IFNDEF(CONFIG_BT_ASCS_ASE_SNK);

	test_preamble_state_qos_configured(conn, ase_id, stream);

	err = bt_ascs_reconfig_ase(stream->ep, &codec_cfg);
	zassert_false(err < 0, "bt_ascs_reconfig_ase returned err %d", err);

	test_drain_syswq(); /* Ensure that state transitions are completed */

	/* Verification */
	const enum bt_audio_dir dir = BT_AUDIO_DIR_SINK;

	expect_bt_ascs_cb_reconfig_called(1, &stream, &dir, NULL);
	expect_bt_bap_stream_ops_codec_configured_called(1, &stream, NULL);
}

ZTEST_F(test_sink_ase_state_transition, test_server_qos_configured_to_releasing)
{
	struct bt_bap_stream *stream = &fixture->stream;
	struct bt_conn *conn = &fixture->conn;
	uint8_t ase_id = fixture->ase.id;
	int err;

	Z_TEST_SKIP_IFNDEF(CONFIG_BT_ASCS_ASE_SNK);

	test_preamble_state_qos_configured(conn, ase_id, stream);

	err = bt_ascs_release_ase(stream->ep);
	zassert_false(err < 0, "bt_ascs_release_ase returned err %d", err);

	test_drain_syswq(); /* Ensure that state transitions are completed */

	/* Verification */
	expect_bt_ascs_cb_release_called(1, &stream);
	expect_bt_bap_stream_ops_released_called(1, (const struct bt_bap_stream **)&stream);
}

ZTEST_F(test_sink_ase_state_transition, test_server_enabling_to_releasing)
{
	struct bt_bap_stream *stream = &fixture->stream;
	struct bt_conn *conn = &fixture->conn;
	uint8_t ase_id = fixture->ase.id;
	int err;

	Z_TEST_SKIP_IFNDEF(CONFIG_BT_ASCS_ASE_SNK);

	test_preamble_state_enabling(conn, ase_id, stream);

	err = bt_ascs_release_ase(stream->ep);
	zassert_false(err < 0, "bt_ascs_release_ase returned err %d", err);

	test_drain_syswq(); /* Ensure that state transitions are completed */

	/* Verification */
	expect_bt_ascs_cb_release_called(1, &stream);
	expect_bt_bap_stream_ops_released_called(1, (const struct bt_bap_stream **)&stream);
	expect_bt_bap_stream_ops_disabled_called(0, NULL);
}

ZTEST_F(test_sink_ase_state_transition, test_server_enabling_to_enabling)
{
	const uint8_t meta[] = {
		BT_AUDIO_CODEC_DATA(BT_AUDIO_METADATA_TYPE_STREAM_CONTEXT,
				    BT_BYTES_LIST_LE16(BT_AUDIO_CONTEXT_TYPE_MEDIA)),
	};
	struct bt_bap_stream *stream = &fixture->stream;
	struct bt_conn *conn = &fixture->conn;
	uint8_t ase_id = fixture->ase.id;
	int err;

	Z_TEST_SKIP_IFNDEF(CONFIG_BT_ASCS_ASE_SNK);

	test_preamble_state_enabling(conn, ase_id, stream);

	err = bt_ascs_metadata_ase(stream->ep, meta, ARRAY_SIZE(meta));
	zassert_false(err < 0, "bt_ascs_metadata_ase returned err %d", err);

	test_drain_syswq(); /* Ensure that state transitions are completed */

	/* Verification */
	expect_bt_ascs_cb_metadata_called(1, &stream, NULL, NULL);
	expect_bt_bap_stream_ops_metadata_updated_called(1, &stream);
	expect_bt_bap_stream_ops_disabled_called(0, NULL);
}

ZTEST_F(test_sink_ase_state_transition, test_server_enabling_to_qos_configured)
{
	struct bt_bap_stream *stream = &fixture->stream;
	struct bt_conn *conn = &fixture->conn;
	uint8_t ase_id = fixture->ase.id;
	int err;

	Z_TEST_SKIP_IFNDEF(CONFIG_BT_ASCS_ASE_SNK);

	test_preamble_state_enabling(conn, ase_id, stream);

	err = bt_ascs_disable_ase(stream->ep);
	zassert_false(err < 0, "bt_ascs_disable_ase returned err %d", err);

	test_drain_syswq(); /* Ensure that state transitions are completed */

	/* Verification */
	expect_bt_ascs_cb_disable_called(1, &stream);
	expect_bt_bap_stream_ops_qos_configured_called(1, &stream);
	expect_bt_bap_stream_ops_disabled_called(1, &stream);
}

ZTEST_F(test_sink_ase_state_transition, test_server_enabling_to_streaming)
{
	struct bt_bap_stream *stream = &fixture->stream;
	struct bt_conn *conn = &fixture->conn;
	uint8_t ase_id = fixture->ase.id;
	struct bt_iso_chan *chan;
	int err;

	Z_TEST_SKIP_IFNDEF(CONFIG_BT_ASCS_ASE_SNK);

	test_preamble_state_enabling(conn, ase_id, stream);

	err = mock_bt_iso_accept(conn, 0x01, 0x01, &chan);
	zassert_equal(0, err, "Failed to connect iso: err %d", err);

	err = bt_ascs_start_ase(stream->ep);
	zassert_false(err < 0, "bt_ascs_start_ase returned err %d", err);

	test_drain_syswq(); /* Ensure that state transitions are completed */

	/* Verification */
	expect_bt_bap_stream_ops_connected_called(1, (const struct bt_bap_stream **)&stream);
	expect_bt_bap_stream_ops_started_called(1, &stream);
	expect_bt_bap_stream_ops_disabled_called(0, NULL);
	/* XXX: ascs_cb->start is not called for Sink ASE */
}

ZTEST_F(test_sink_ase_state_transition, test_server_streaming_to_streaming)
{
	const uint8_t meta[] = {
		BT_AUDIO_CODEC_DATA(BT_AUDIO_METADATA_TYPE_STREAM_CONTEXT,
				    BT_BYTES_LIST_LE16(BT_AUDIO_CONTEXT_TYPE_MEDIA)),
	};
	struct bt_bap_stream *stream = &fixture->stream;
	struct bt_conn *conn = &fixture->conn;
	uint8_t ase_id = fixture->ase.id;
	struct bt_iso_chan *chan;
	int err;

	Z_TEST_SKIP_IFNDEF(CONFIG_BT_ASCS_ASE_SNK);

	test_preamble_state_streaming(conn, ase_id, stream, &chan, false);

	err = bt_ascs_metadata_ase(stream->ep, meta, ARRAY_SIZE(meta));
	zassert_false(err < 0, "bt_ascs_metadata_ase returned err %d", err);

	test_drain_syswq(); /* Ensure that state transitions are completed */

	/* Verification */
	expect_bt_ascs_cb_metadata_called(1, &stream, NULL, NULL);
	expect_bt_bap_stream_ops_metadata_updated_called(1, &stream);
	expect_bt_bap_stream_ops_disabled_called(0, NULL);
}

ZTEST_F(test_sink_ase_state_transition, test_server_streaming_to_qos_configured)
{
	struct bt_bap_stream *stream = &fixture->stream;
	struct bt_conn *conn = &fixture->conn;
	uint8_t ase_id = fixture->ase.id;
	struct bt_iso_chan *chan;
	int err;

	Z_TEST_SKIP_IFNDEF(CONFIG_BT_ASCS_ASE_SNK);

	test_preamble_state_streaming(conn, ase_id, stream, &chan, false);

	err = bt_ascs_disable_ase(stream->ep);
	zassert_false(err < 0, "bt_ascs_disable_ase returned err %d", err);

	test_drain_syswq(); /* Ensure that state transitions are completed */

	/* Verification */
	const uint8_t reason = BT_HCI_ERR_LOCALHOST_TERM_CONN;

	expect_bt_ascs_cb_disable_called(1, &stream);
	expect_bt_bap_stream_ops_stopped_called(1, &stream, &reason);
	expect_bt_bap_stream_ops_qos_configured_called(1, &stream);
	expect_bt_bap_stream_ops_disabled_called(1, &stream);
}

ZTEST_F(test_sink_ase_state_transition, test_server_streaming_to_releasing)
{
	struct bt_bap_stream *stream = &fixture->stream;
	struct bt_conn *conn = &fixture->conn;
	uint8_t ase_id = fixture->ase.id;
	struct bt_iso_chan *chan;
	int err;

	Z_TEST_SKIP_IFNDEF(CONFIG_BT_ASCS_ASE_SNK);

	test_preamble_state_streaming(conn, ase_id, stream, &chan, false);

	err = bt_ascs_release_ase(stream->ep);
	zassert_false(err < 0, "bt_ascs_release_ase returned err %d", err);

	test_drain_syswq(); /* Ensure that state transitions are completed */

	/* Client disconnects the ISO */
	mock_bt_iso_disconnected(chan, BT_HCI_ERR_REMOTE_USER_TERM_CONN);

	test_drain_syswq(); /* Ensure that state transitions are completed */

	/* Verification */
	const uint8_t reason = BT_HCI_ERR_LOCALHOST_TERM_CONN;

	expect_bt_ascs_cb_release_called(1, &stream);
	expect_bt_bap_stream_ops_stopped_called(1, &stream, &reason);
	expect_bt_bap_stream_ops_released_called(1, (const struct bt_bap_stream **)&stream);
	expect_bt_bap_stream_ops_disabled_called(0, NULL);
	expect_bt_bap_stream_ops_disconnected_called(1, (const struct bt_bap_stream **)&stream);
}

/* Run the system workqueue while the ASE state notifications fail with -ENOMEM, so that the
 * pending state change is attempted and then kept for a retry
 */
static void test_notify_out_of_buffers(void)
{
	const uint32_t call_count = mock_bt_gatt_notify_cb_fake.call_count;

	zassert_equal(mock_bt_gatt_notify_cb_fake.return_val, -ENOMEM);

	test_drain_syswq();

	zassert_true(mock_bt_gatt_notify_cb_fake.call_count > call_count,
		     "No ASE state notification was attempted");
}

/* Request a release that stays pending, as the ASE state notification is out of buffers. The
 * notifications keep failing with -ENOMEM until test_notify_retry() is called.
 */
static void test_release_pending(struct bt_bap_stream *stream)
{
	int err;

	mock_bt_gatt_notify_cb_fake.return_val = -ENOMEM;

	err = bt_ascs_release_ase(stream->ep);
	zassert_equal(err, 0, "bt_ascs_release_ase returned err %d", err);

	test_notify_out_of_buffers();
}

/* Let notifications succeed again, and wait for the pending ASE state change to be notified */
static void test_notify_retry(struct bt_conn *conn)
{
	struct bt_conn_info info;
	int err;

	mock_bt_gatt_notify_cb_fake.return_val = 0;

	err = bt_conn_get_info(conn, &info);
	zassert_equal(err, 0);

	/* The retry is scheduled one connection interval after the failed notification, and
	 * draining the workqueue does not wait for delayed work
	 */
	k_sleep(K_USEC(2U * info.le.interval_us));

	test_drain_syswq(); /* Ensure that state transitions are completed */
}

static ZTEST_F(test_sink_ase_state_transition, test_server_metadata_while_release_pending)
{
	const uint8_t meta[] = {
		BT_AUDIO_CODEC_DATA(BT_AUDIO_METADATA_TYPE_STREAM_CONTEXT,
				    BT_BYTES_LIST_LE16(BT_AUDIO_CONTEXT_TYPE_MEDIA)),
	};
	struct bt_bap_stream *stream = &fixture->stream;
	struct bt_conn *conn = &fixture->conn;
	uint8_t ase_id = fixture->ase.id;
	struct bt_iso_chan *chan;
	int err;

	Z_TEST_SKIP_IFNDEF(CONFIG_BT_ASCS_ASE_SNK);

	test_preamble_state_streaming(conn, ase_id, stream, &chan, false);

	test_release_pending(stream);

	/* A local metadata update must not replace the pending Releasing state */
	err = bt_ascs_metadata_ase(stream->ep, meta, ARRAY_SIZE(meta));
	zassert_equal(err, -EBUSY, "bt_ascs_metadata_ase returned err %d", err);

	test_notify_retry(conn);

	/* Client disconnects the ISO */
	mock_bt_iso_disconnected(chan, BT_HCI_ERR_REMOTE_USER_TERM_CONN);

	test_drain_syswq(); /* Ensure that state transitions are completed */

	/* Verification */
	expect_bt_ascs_cb_metadata_called(0, NULL, NULL, NULL);
	expect_bt_bap_stream_ops_released_called(1, (const struct bt_bap_stream **)&stream);
}

static ZTEST_F(test_sink_ase_state_transition, test_server_iso_disconnect_while_release_pending)
{
	struct bt_bap_stream *stream = &fixture->stream;
	struct bt_conn *conn = &fixture->conn;
	uint8_t ase_id = fixture->ase.id;
	struct bt_iso_chan *chan;

	Z_TEST_SKIP_IFNDEF(CONFIG_BT_ASCS_ASE_SNK);

	test_preamble_state_streaming(conn, ase_id, stream, &chan, false);

	test_release_pending(stream);

	/* The CIS link loss must not replace the pending Releasing state */
	mock_bt_iso_disconnected(chan, BT_HCI_ERR_CONN_TIMEOUT);

	test_notify_retry(conn);

	/* Verification */
	expect_bt_bap_stream_ops_qos_configured_called(0, NULL);
	expect_bt_bap_stream_ops_released_called(1, (const struct bt_bap_stream **)&stream);
}

static ZTEST_F(test_sink_ase_state_transition, test_server_iso_connect_while_release_pending)
{
	struct bt_bap_stream *stream = &fixture->stream;
	struct bt_conn *conn = &fixture->conn;
	uint8_t ase_id = fixture->ase.id;
	struct bt_iso_chan *chan;
	int err;

	Z_TEST_SKIP_IFNDEF(CONFIG_BT_ASCS_ASE_SNK);

	test_preamble_state_enabling(conn, ase_id, stream);

	/* Ready to receive, waiting for the CIS */
	err = bt_ascs_start_ase(stream->ep);
	zassert_equal(0, err, "bt_ascs_start_ase err %d", err);

	test_release_pending(stream);

	/* The CIS getting connected must not replace the pending Releasing state */
	err = mock_bt_iso_accept(conn, 0x01, 0x01, &chan);
	zassert_equal(0, err, "Failed to connect iso: err %d", err);

	test_notify_retry(conn);

	/* Client disconnects the ISO */
	mock_bt_iso_disconnected(chan, BT_HCI_ERR_REMOTE_USER_TERM_CONN);

	test_drain_syswq(); /* Ensure that state transitions are completed */

	/* Verification */
	expect_bt_bap_stream_ops_connected_called(1, (const struct bt_bap_stream **)&stream);
	expect_bt_bap_stream_ops_started_called(0, NULL);
	expect_bt_bap_stream_ops_released_called(1, (const struct bt_bap_stream **)&stream);
}

static ZTEST_F(test_sink_ase_state_transition, test_server_iso_connect_while_disable_pending)
{
	struct bt_bap_stream *stream = &fixture->stream;
	struct bt_conn *conn = &fixture->conn;
	uint8_t ase_id = fixture->ase.id;
	struct bt_iso_chan *chan;
	int err;

	Z_TEST_SKIP_IFNDEF(CONFIG_BT_ASCS_ASE_SNK);

	test_preamble_state_enabling(conn, ase_id, stream);

	/* Ready to receive, waiting for the CIS */
	err = bt_ascs_start_ase(stream->ep);
	zassert_equal(0, err, "bt_ascs_start_ase err %d", err);

	/* Disable, kept pending as the ASE state notification is out of buffers */
	mock_bt_gatt_notify_cb_fake.return_val = -ENOMEM;

	err = bt_ascs_disable_ase(stream->ep);
	zassert_equal(0, err, "bt_ascs_disable_ase err %d", err);

	test_notify_out_of_buffers();

	/* The CIS getting connected must not replace the pending QoS Configured state */
	err = mock_bt_iso_accept(conn, 0x01, 0x01, &chan);
	zassert_equal(0, err, "Failed to connect iso: err %d", err);

	test_notify_retry(conn);

	/* Verification */
	expect_bt_bap_stream_ops_connected_called(1, (const struct bt_bap_stream **)&stream);
	expect_bt_bap_stream_ops_started_called(0, NULL);
	expect_bt_bap_stream_ops_qos_configured_called(1, &stream);
	expect_bt_bap_stream_ops_disabled_called(1, &stream);
}

static ZTEST_F(test_sink_ase_state_transition, test_server_iso_connect_while_metadata_pending)
{
	const uint8_t meta[] = {
		BT_AUDIO_CODEC_DATA(BT_AUDIO_METADATA_TYPE_STREAM_CONTEXT,
				    BT_BYTES_LIST_LE16(BT_AUDIO_CONTEXT_TYPE_MEDIA)),
	};
	struct bt_bap_stream *stream = &fixture->stream;
	struct bt_conn *conn = &fixture->conn;
	uint8_t ase_id = fixture->ase.id;
	struct bt_iso_chan *chan;
	int err;

	Z_TEST_SKIP_IFNDEF(CONFIG_BT_ASCS_ASE_SNK);

	test_preamble_state_enabling(conn, ase_id, stream);

	/* Ready to receive, waiting for the CIS */
	err = bt_ascs_start_ase(stream->ep);
	zassert_equal(0, err, "bt_ascs_start_ase err %d", err);

	/* Metadata update, kept pending as the ASE state notification is out of buffers */
	mock_bt_gatt_notify_cb_fake.return_val = -ENOMEM;

	err = bt_ascs_metadata_ase(stream->ep, meta, ARRAY_SIZE(meta));
	zassert_equal(0, err, "bt_ascs_metadata_ase err %d", err);

	test_notify_out_of_buffers();

	/* The CIS connection starts the stream once the pending Enabling state is notified */
	err = mock_bt_iso_accept(conn, 0x01, 0x01, &chan);
	zassert_equal(0, err, "Failed to connect iso: err %d", err);

	test_notify_retry(conn);

	/* Verification */
	expect_bt_bap_stream_ops_metadata_updated_called(1, &stream);
	expect_bt_bap_stream_ops_connected_called(1, (const struct bt_bap_stream **)&stream);
	expect_bt_bap_stream_ops_started_called(1, &stream);
}

static ZTEST_F(test_sink_ase_state_transition, test_server_iso_disconnect_while_start_pending)
{
	struct bt_bap_stream *stream = &fixture->stream;
	struct bt_conn *conn = &fixture->conn;
	uint8_t ase_id = fixture->ase.id;
	struct bt_iso_chan *chan;
	int err;

	Z_TEST_SKIP_IFNDEF(CONFIG_BT_ASCS_ASE_SNK);

	test_preamble_state_enabling(conn, ase_id, stream);

	err = mock_bt_iso_accept(conn, 0x01, 0x01, &chan);
	zassert_equal(0, err, "Failed to connect iso: err %d", err);

	test_drain_syswq(); /* Ensure that state transitions are completed */

	/* Start, kept pending as the ASE state notification is out of buffers */
	mock_bt_gatt_notify_cb_fake.return_val = -ENOMEM;

	err = bt_ascs_start_ase(stream->ep);
	zassert_equal(0, err, "bt_ascs_start_ase err %d", err);

	test_notify_out_of_buffers();

	/* The CIS link loss is handled once the pending Streaming state is notified */
	mock_bt_iso_disconnected(chan, BT_HCI_ERR_CONN_TIMEOUT);

	test_notify_retry(conn);

	/* Verification: the stream is not started, as the CIS was lost */
	expect_bt_bap_stream_ops_started_called(0, NULL);
	expect_bt_bap_stream_ops_stopped_called(0, NULL, NULL);
	expect_bt_bap_stream_ops_disabled_called(1, &stream);
	expect_bt_bap_stream_ops_qos_configured_called(1, &stream);
}

static ZTEST_F(test_sink_ase_state_transition, test_server_cis_lost_while_metadata_pending)
{
	const uint8_t meta[] = {
		BT_AUDIO_CODEC_DATA(BT_AUDIO_METADATA_TYPE_STREAM_CONTEXT,
				    BT_BYTES_LIST_LE16(BT_AUDIO_CONTEXT_TYPE_MEDIA)),
	};
	struct bt_bap_stream *stream = &fixture->stream;
	struct bt_conn *conn = &fixture->conn;
	uint8_t ase_id = fixture->ase.id;
	struct bt_iso_chan *chan;
	int err;

	Z_TEST_SKIP_IFNDEF(CONFIG_BT_ASCS_ASE_SNK);

	test_preamble_state_enabling(conn, ase_id, stream);

	/* Ready to receive, waiting for the CIS */
	err = bt_ascs_start_ase(stream->ep);
	zassert_equal(0, err, "bt_ascs_start_ase err %d", err);

	/* Metadata update, kept pending as the ASE state notification is out of buffers */
	mock_bt_gatt_notify_cb_fake.return_val = -ENOMEM;

	err = bt_ascs_metadata_ase(stream->ep, meta, ARRAY_SIZE(meta));
	zassert_equal(0, err, "bt_ascs_metadata_ase err %d", err);

	test_notify_out_of_buffers();

	/* The CIS gets connected and lost again before the metadata update is notified */
	err = mock_bt_iso_accept(conn, 0x01, 0x01, &chan);
	zassert_equal(0, err, "Failed to connect iso: err %d", err);

	mock_bt_iso_disconnected(chan, BT_HCI_ERR_CONN_TIMEOUT);

	test_notify_retry(conn);

	/* Verification: the stream is not started on the lost CIS */
	expect_bt_bap_stream_ops_metadata_updated_called(1, &stream);
	expect_bt_bap_stream_ops_connected_called(1, (const struct bt_bap_stream **)&stream);
	expect_bt_bap_stream_ops_disconnected_called(1, (const struct bt_bap_stream **)&stream);
	expect_bt_bap_stream_ops_started_called(0, NULL);
}

static ZTEST_F(test_sink_ase_state_transition, test_server_start_while_release_pending)
{
	struct bt_bap_stream *stream = &fixture->stream;
	struct bt_conn *conn = &fixture->conn;
	uint8_t ase_id = fixture->ase.id;
	struct bt_iso_chan *chan;
	int err;

	Z_TEST_SKIP_IFNDEF(CONFIG_BT_ASCS_ASE_SNK);

	test_preamble_state_enabling(conn, ase_id, stream);

	err = mock_bt_iso_accept(conn, 0x01, 0x01, &chan);
	zassert_equal(0, err, "Failed to connect iso: err %d", err);

	test_drain_syswq(); /* Ensure that state transitions are completed */

	test_release_pending(stream);

	/* A local start must not replace the pending Releasing state */
	err = bt_ascs_start_ase(stream->ep);
	zassert_equal(err, -EBUSY, "bt_ascs_start_ase returned err %d", err);

	test_notify_retry(conn);

	/* Client disconnects the ISO */
	mock_bt_iso_disconnected(chan, BT_HCI_ERR_REMOTE_USER_TERM_CONN);

	test_drain_syswq(); /* Ensure that state transitions are completed */

	/* Verification */
	expect_bt_ascs_cb_start_called(0, NULL);
	expect_bt_bap_stream_ops_started_called(0, NULL);
	expect_bt_bap_stream_ops_released_called(1, (const struct bt_bap_stream **)&stream);
}

static ZTEST_F(test_sink_ase_state_transition, test_server_reconfig_while_release_pending)
{
	struct bt_audio_codec_cfg codec_cfg = BT_AUDIO_CODEC_LC3_CONFIG(
		BT_AUDIO_CODEC_CFG_FREQ_16KHZ, BT_AUDIO_CODEC_CFG_DURATION_10,
		BT_AUDIO_LOCATION_FRONT_LEFT, 40U, 1, BT_AUDIO_CONTEXT_TYPE_UNSPECIFIED);
	struct bt_bap_stream *stream = &fixture->stream;
	struct bt_conn *conn = &fixture->conn;
	uint8_t ase_id = fixture->ase.id;
	int err;

	Z_TEST_SKIP_IFNDEF(CONFIG_BT_ASCS_ASE_SNK);

	test_preamble_state_codec_configured(conn, ase_id, stream);

	test_release_pending(stream);

	/* A local reconfiguration must not replace the pending Releasing state */
	err = bt_ascs_reconfig_ase(stream->ep, &codec_cfg);
	zassert_equal(err, -EBUSY, "bt_ascs_reconfig_ase returned err %d", err);

	test_notify_retry(conn);

	/* Verification */
	expect_bt_ascs_cb_reconfig_called(0, NULL, NULL, NULL);
	expect_bt_bap_stream_ops_released_called(1, (const struct bt_bap_stream **)&stream);
}

static void *test_source_ase_state_transition_setup(void)
{
	struct test_ase_state_transition_fixture *fixture;

	fixture = malloc(sizeof(*fixture));
	zassert_not_null(fixture);

	return fixture;
}

ZTEST_SUITE(test_source_ase_state_transition, NULL, test_source_ase_state_transition_setup,
	    test_ase_src_state_transition_before, test_ase_state_transition_after,
	    test_ase_state_transition_teardown);

ZTEST_F(test_source_ase_state_transition, test_client_idle_to_codec_configured)
{
	struct bt_bap_stream *stream = &fixture->stream;
	struct bt_conn *conn = &fixture->conn;
	uint8_t ase_id = fixture->ase.id;

	Z_TEST_SKIP_IFNDEF(CONFIG_BT_ASCS_ASE_SRC);

	test_ase_control_client_config_codec(conn, ase_id, stream);

	/* Verification */
	enum bt_audio_dir dir = BT_AUDIO_DIR_SOURCE;

	expect_bt_ascs_cb_config_called(1, &conn, NULL, &dir, NULL);
	expect_bt_bap_stream_ops_codec_configured_called(1, &stream, NULL);
}

ZTEST_F(test_source_ase_state_transition, test_client_codec_configured_to_qos_configured)
{
	struct bt_bap_stream *stream = &fixture->stream;
	struct bt_conn *conn = &fixture->conn;
	uint8_t ase_id = fixture->ase.id;

	Z_TEST_SKIP_IFNDEF(CONFIG_BT_ASCS_ASE_SRC);

	test_preamble_state_codec_configured(conn, ase_id, stream);

	test_ase_control_client_config_qos(conn, ase_id);

	/* Verification */
	expect_bt_ascs_cb_qos_called(1, &stream, NULL);
	expect_bt_bap_stream_ops_qos_configured_called(1, &stream);
	expect_bt_bap_stream_ops_disabled_called(0, NULL);
}

ZTEST_F(test_source_ase_state_transition, test_client_qos_configured_to_enabling)
{
	struct bt_bap_stream *stream = &fixture->stream;
	struct bt_conn *conn = &fixture->conn;
	uint8_t ase_id = fixture->ase.id;

	Z_TEST_SKIP_IFNDEF(CONFIG_BT_ASCS_ASE_SRC);

	test_preamble_state_qos_configured(conn, ase_id, stream);

	test_ase_control_client_enable(conn, ase_id);

	/* Verification */
	expect_bt_ascs_cb_enable_called(1, &stream, NULL, NULL);
	expect_bt_bap_stream_ops_enabled_called(1, &stream);
}

ZTEST_F(test_source_ase_state_transition, test_client_enabling_to_disabling)
{
	struct bt_bap_stream *stream = &fixture->stream;
	struct bt_conn *conn = &fixture->conn;
	uint8_t ase_id = fixture->ase.id;

	Z_TEST_SKIP_IFNDEF(CONFIG_BT_ASCS_ASE_SRC);

	test_preamble_state_enabling(conn, ase_id, stream);

	test_ase_control_client_disable(conn, ase_id);

	/* Verification */
	expect_bt_ascs_cb_disable_called(1, &stream);
	expect_bt_bap_stream_ops_disabled_called(1, &stream);
}

ZTEST_F(test_source_ase_state_transition, test_client_qos_configured_to_releasing)
{
	struct bt_bap_stream *stream = &fixture->stream;
	struct bt_conn *conn = &fixture->conn;
	uint8_t ase_id = fixture->ase.id;

	Z_TEST_SKIP_IFNDEF(CONFIG_BT_ASCS_ASE_SRC);

	test_preamble_state_qos_configured(conn, ase_id, stream);

	test_ase_control_client_release(conn, ase_id);

	/* Verification */
	expect_bt_ascs_cb_release_called(1, &stream);
	expect_bt_bap_stream_ops_released_called(1, (const struct bt_bap_stream **)&stream);
}

ZTEST_F(test_source_ase_state_transition, test_client_enabling_to_streaming)
{
	struct bt_bap_stream *stream = &fixture->stream;
	struct bt_conn *conn = &fixture->conn;
	uint8_t ase_id = fixture->ase.id;
	struct bt_iso_chan *chan;
	int err;

	Z_TEST_SKIP_IFNDEF(CONFIG_BT_ASCS_ASE_SRC);

	test_preamble_state_enabling(conn, ase_id, stream);

	err = mock_bt_iso_accept(conn, 0x01, 0x01, &chan);
	zassert_equal(0, err, "Failed to connect iso: err %d", err);

	test_ase_control_client_receiver_start_ready(conn, ase_id);

	/* Verification */
	expect_bt_ascs_cb_start_called(1, &stream);
	expect_bt_bap_stream_ops_connected_called(1, (const struct bt_bap_stream **)&stream);
	expect_bt_bap_stream_ops_started_called(1, &stream);
	expect_bt_bap_stream_ops_disabled_called(0, NULL);
}

ZTEST_F(test_source_ase_state_transition, test_client_codec_configured_to_codec_configured)
{
	struct bt_bap_stream *stream = &fixture->stream;
	struct bt_conn *conn = &fixture->conn;
	uint8_t ase_id = fixture->ase.id;

	Z_TEST_SKIP_IFNDEF(CONFIG_BT_ASCS_ASE_SRC);

	test_preamble_state_codec_configured(conn, ase_id, stream);

	test_ase_control_client_config_codec(conn, ase_id, stream);

	/* Verification */
	const enum bt_audio_dir dir = BT_AUDIO_DIR_SOURCE;

	expect_bt_ascs_cb_reconfig_called(1, &stream, &dir, NULL);
	expect_bt_bap_stream_ops_codec_configured_called(1, &stream, NULL);
}

ZTEST_F(test_source_ase_state_transition, test_client_qos_configured_to_qos_configured)
{
	struct bt_bap_stream *stream = &fixture->stream;
	struct bt_conn *conn = &fixture->conn;
	uint8_t ase_id = fixture->ase.id;

	Z_TEST_SKIP_IFNDEF(CONFIG_BT_ASCS_ASE_SRC);

	test_preamble_state_qos_configured(conn, ase_id, stream);

	test_ase_control_client_config_qos(conn, ase_id);

	/* Verification */
	expect_bt_ascs_cb_qos_called(1, &stream, NULL);
	expect_bt_bap_stream_ops_qos_configured_called(1, &stream);
	expect_bt_bap_stream_ops_disabled_called(0, NULL);
}

ZTEST_F(test_source_ase_state_transition, test_client_qos_configured_to_codec_configured)
{
	struct bt_bap_stream *stream = &fixture->stream;
	struct bt_conn *conn = &fixture->conn;
	uint8_t ase_id = fixture->ase.id;

	Z_TEST_SKIP_IFNDEF(CONFIG_BT_ASCS_ASE_SRC);

	test_preamble_state_qos_configured(conn, ase_id, stream);

	test_ase_control_client_config_codec(conn, ase_id, stream);

	/* Verification */
	const enum bt_audio_dir dir = BT_AUDIO_DIR_SOURCE;

	expect_bt_ascs_cb_reconfig_called(1, &stream, &dir, NULL);
	expect_bt_bap_stream_ops_codec_configured_called(1, &stream, NULL);
}

ZTEST_F(test_source_ase_state_transition, test_client_codec_configured_to_releasing)
{
	struct bt_bap_stream *stream = &fixture->stream;
	struct bt_conn *conn = &fixture->conn;
	uint8_t ase_id = fixture->ase.id;

	Z_TEST_SKIP_IFNDEF(CONFIG_BT_ASCS_ASE_SRC);

	test_preamble_state_codec_configured(conn, ase_id, stream);

	test_ase_control_client_release(conn, ase_id);

	/* Verification */
	expect_bt_ascs_cb_release_called(1, &stream);
	expect_bt_bap_stream_ops_released_called(1, (const struct bt_bap_stream **)&stream);
}

ZTEST_F(test_source_ase_state_transition, test_client_enabling_to_releasing)
{
	struct bt_bap_stream *stream = &fixture->stream;
	struct bt_conn *conn = &fixture->conn;
	uint8_t ase_id = fixture->ase.id;

	Z_TEST_SKIP_IFNDEF(CONFIG_BT_ASCS_ASE_SRC);

	test_preamble_state_enabling(conn, ase_id, stream);

	test_ase_control_client_release(conn, ase_id);

	/* Verification */
	expect_bt_ascs_cb_release_called(1, &stream);
	expect_bt_bap_stream_ops_released_called(1, (const struct bt_bap_stream **)&stream);
	expect_bt_bap_stream_ops_disabled_called(0, NULL);
}

ZTEST_F(test_source_ase_state_transition, test_client_enabling_to_enabling)
{
	struct bt_bap_stream *stream = &fixture->stream;
	struct bt_conn *conn = &fixture->conn;
	uint8_t ase_id = fixture->ase.id;

	Z_TEST_SKIP_IFNDEF(CONFIG_BT_ASCS_ASE_SRC);

	test_preamble_state_enabling(conn, ase_id, stream);

	test_ase_control_client_update_metadata(conn, ase_id);

	/* Verification */
	expect_bt_ascs_cb_metadata_called(1, &stream, NULL, NULL);
	expect_bt_bap_stream_ops_metadata_updated_called(1, &stream);
	expect_bt_bap_stream_ops_disabled_called(0, NULL);
}

ZTEST_F(test_source_ase_state_transition, test_client_streaming_to_releasing)
{
	struct bt_bap_stream *stream = &fixture->stream;
	struct bt_conn *conn = &fixture->conn;
	uint8_t ase_id = fixture->ase.id;
	struct bt_iso_chan *chan;

	Z_TEST_SKIP_IFNDEF(CONFIG_BT_ASCS_ASE_SRC);

	test_preamble_state_streaming(conn, ase_id, stream, &chan, true);

	test_ase_control_client_release(conn, ase_id);

	/* Client disconnects the ISO */
	mock_bt_iso_disconnected(chan, BT_HCI_ERR_REMOTE_USER_TERM_CONN);

	test_drain_syswq(); /* Ensure that state transitions are completed */

	/* Verification */
	const uint8_t reason = BT_HCI_ERR_REMOTE_USER_TERM_CONN;

	expect_bt_ascs_cb_release_called(1, &stream);
	expect_bt_bap_stream_ops_stopped_called(1, &stream, &reason);
	expect_bt_bap_stream_ops_released_called(1, (const struct bt_bap_stream **)&stream);
	expect_bt_bap_stream_ops_disabled_called(0, NULL);
	expect_bt_bap_stream_ops_disconnected_called(1, (const struct bt_bap_stream **)&stream);
}

ZTEST_F(test_source_ase_state_transition, test_client_streaming_to_streaming)
{
	struct bt_bap_stream *stream = &fixture->stream;
	struct bt_conn *conn = &fixture->conn;
	uint8_t ase_id = fixture->ase.id;
	struct bt_iso_chan *chan;

	Z_TEST_SKIP_IFNDEF(CONFIG_BT_ASCS_ASE_SRC);

	test_preamble_state_streaming(conn, ase_id, stream, &chan, true);

	test_ase_control_client_update_metadata(conn, ase_id);

	/* Verification */
	expect_bt_ascs_cb_metadata_called(1, &stream, NULL, NULL);
	expect_bt_bap_stream_ops_metadata_updated_called(1, &stream);
	expect_bt_bap_stream_ops_disabled_called(0, NULL);
}

ZTEST_F(test_source_ase_state_transition, test_client_streaming_to_disabling)
{
	struct bt_bap_stream *stream = &fixture->stream;
	struct bt_conn *conn = &fixture->conn;
	uint8_t ase_id = fixture->ase.id;
	struct bt_iso_chan *chan;

	Z_TEST_SKIP_IFNDEF(CONFIG_BT_ASCS_ASE_SRC);

	test_preamble_state_streaming(conn, ase_id, stream, &chan, true);

	test_ase_control_client_disable(conn, ase_id);

	/* Verification */
	const uint8_t reason = BT_HCI_ERR_REMOTE_USER_TERM_CONN;

	expect_bt_ascs_cb_disable_called(1, &stream);
	expect_bt_bap_stream_ops_stopped_called(1, &stream, &reason);
	expect_bt_bap_stream_ops_disabled_called(1, &stream);
}

ZTEST_F(test_source_ase_state_transition, test_client_enabling_to_disabling_to_qos_configured)
{
	struct bt_bap_stream *stream = &fixture->stream;
	struct bt_conn *conn = &fixture->conn;
	uint8_t ase_id = fixture->ase.id;

	Z_TEST_SKIP_IFNDEF(CONFIG_BT_ASCS_ASE_SRC);

	test_preamble_state_enabling(conn, ase_id, stream);
	test_ase_control_client_disable(conn, ase_id);
	expect_bt_bap_stream_ops_disabled_called(1, &stream);

	test_mocks_reset();

	test_ase_control_client_receiver_stop_ready(conn, ase_id);

	/* Verification */
	expect_bt_ascs_cb_stop_called(1, &stream);
	expect_bt_bap_stream_ops_qos_configured_called(1, &stream);
	expect_bt_bap_stream_ops_disabled_called(0, NULL);
}

ZTEST_F(test_source_ase_state_transition, test_client_streaming_to_disabling_to_qos_configured)
{
	struct bt_bap_stream *stream = &fixture->stream;
	struct bt_conn *conn = &fixture->conn;
	uint8_t ase_id = fixture->ase.id;
	struct bt_iso_chan *chan;

	Z_TEST_SKIP_IFNDEF(CONFIG_BT_ASCS_ASE_SRC);

	test_preamble_state_streaming(conn, ase_id, stream, &chan, true);
	test_ase_control_client_disable(conn, ase_id);

	/* Verify that stopped callback was called by disable */
	const uint8_t reason = BT_HCI_ERR_REMOTE_USER_TERM_CONN;

	expect_bt_bap_stream_ops_disabled_called(1, &stream);
	expect_bt_bap_stream_ops_stopped_called(1, &stream, &reason);


	test_mocks_reset();

	test_ase_control_client_receiver_stop_ready(conn, ase_id);

	/* Verification */
	expect_bt_ascs_cb_stop_called(1, &stream);
	expect_bt_bap_stream_ops_qos_configured_called(1, &stream);
	expect_bt_bap_stream_ops_disabled_called(0, NULL);
}

ZTEST_F(test_source_ase_state_transition, test_server_idle_to_codec_configured)
{
	struct bt_audio_codec_cfg codec_cfg = BT_AUDIO_CODEC_LC3_CONFIG(
		BT_AUDIO_CODEC_CFG_FREQ_16KHZ, BT_AUDIO_CODEC_CFG_DURATION_10,
		BT_AUDIO_LOCATION_FRONT_LEFT, 40U, 1, BT_AUDIO_CONTEXT_TYPE_UNSPECIFIED);
	struct bt_bap_stream *stream = &fixture->stream;
	struct bt_conn *conn = &fixture->conn;
	int err;

	Z_TEST_SKIP_IFNDEF(CONFIG_BT_ASCS_ASE_SRC);

	err = bt_ascs_config_ase(conn, stream, &codec_cfg, &qos_pref);
	zassert_false(err < 0, "bt_ascs_config_ase returned err %d", err);

	test_drain_syswq(); /* Ensure that state transitions are completed */

	/* Verification */
	expect_bt_ascs_cb_config_called(0, NULL, NULL, NULL, NULL);
	expect_bt_bap_stream_ops_codec_configured_called(1, &stream, NULL);
}

ZTEST_F(test_source_ase_state_transition, test_server_codec_configured_to_codec_configured)
{
	struct bt_audio_codec_cfg codec_cfg = BT_AUDIO_CODEC_LC3_CONFIG(
		BT_AUDIO_CODEC_CFG_FREQ_16KHZ, BT_AUDIO_CODEC_CFG_DURATION_10,
		BT_AUDIO_LOCATION_FRONT_LEFT, 40U, 1, BT_AUDIO_CONTEXT_TYPE_UNSPECIFIED);
	struct bt_bap_stream *stream = &fixture->stream;
	struct bt_conn *conn = &fixture->conn;
	uint8_t ase_id = fixture->ase.id;
	int err;

	Z_TEST_SKIP_IFNDEF(CONFIG_BT_ASCS_ASE_SRC);

	test_preamble_state_codec_configured(conn, ase_id, stream);

	err = bt_ascs_reconfig_ase(stream->ep, &codec_cfg);
	zassert_false(err < 0, "bt_ascs_reconfig_ase returned err %d", err);

	test_drain_syswq(); /* Ensure that state transitions are completed */

	/* Verification */
	const enum bt_audio_dir dir = BT_AUDIO_DIR_SOURCE;

	expect_bt_ascs_cb_reconfig_called(1, &stream, &dir, NULL);
	expect_bt_bap_stream_ops_codec_configured_called(1, &stream, NULL);
}

ZTEST_F(test_source_ase_state_transition, test_server_codec_configured_to_releasing)
{
	struct bt_bap_stream *stream = &fixture->stream;
	struct bt_conn *conn = &fixture->conn;
	uint8_t ase_id = fixture->ase.id;
	int err;

	Z_TEST_SKIP_IFNDEF(CONFIG_BT_ASCS_ASE_SRC);

	test_preamble_state_codec_configured(conn, ase_id, stream);

	err = bt_ascs_release_ase(stream->ep);
	zassert_false(err < 0, "bt_ascs_release_ase returned err %d", err);

	test_drain_syswq(); /* Ensure that state transitions are completed */

	/* Verification */
	expect_bt_ascs_cb_release_called(1, &stream);
	expect_bt_bap_stream_ops_released_called(1, (const struct bt_bap_stream **)&stream);
}

ZTEST_F(test_source_ase_state_transition, test_server_qos_configured_to_codec_configured)
{
	struct bt_audio_codec_cfg codec_cfg = BT_AUDIO_CODEC_LC3_CONFIG(
		BT_AUDIO_CODEC_CFG_FREQ_16KHZ, BT_AUDIO_CODEC_CFG_DURATION_10,
		BT_AUDIO_LOCATION_FRONT_LEFT, 40U, 1, BT_AUDIO_CONTEXT_TYPE_UNSPECIFIED);
	struct bt_bap_stream *stream = &fixture->stream;
	struct bt_conn *conn = &fixture->conn;
	uint8_t ase_id = fixture->ase.id;
	int err;

	Z_TEST_SKIP_IFNDEF(CONFIG_BT_ASCS_ASE_SRC);

	test_preamble_state_qos_configured(conn, ase_id, stream);

	err = bt_ascs_reconfig_ase(stream->ep, &codec_cfg);
	zassert_false(err < 0, "bt_ascs_reconfig_ase returned err %d", err);

	test_drain_syswq(); /* Ensure that state transitions are completed */

	/* Verification */
	const enum bt_audio_dir dir = BT_AUDIO_DIR_SOURCE;

	expect_bt_ascs_cb_reconfig_called(1, &stream, &dir, NULL);
	expect_bt_bap_stream_ops_codec_configured_called(1, &stream, NULL);
}

ZTEST_F(test_source_ase_state_transition, test_server_qos_configured_to_releasing)
{
	struct bt_bap_stream *stream = &fixture->stream;
	struct bt_conn *conn = &fixture->conn;
	uint8_t ase_id = fixture->ase.id;
	int err;

	Z_TEST_SKIP_IFNDEF(CONFIG_BT_ASCS_ASE_SRC);

	test_preamble_state_qos_configured(conn, ase_id, stream);

	err = bt_ascs_release_ase(stream->ep);
	zassert_false(err < 0, "bt_ascs_release_ase returned err %d", err);

	test_drain_syswq(); /* Ensure that state transitions are completed */

	/* Verification */
	expect_bt_ascs_cb_release_called(1, &stream);
	expect_bt_bap_stream_ops_released_called(1, (const struct bt_bap_stream **)&stream);
}

ZTEST_F(test_source_ase_state_transition, test_server_enabling_to_releasing)
{
	struct bt_bap_stream *stream = &fixture->stream;
	struct bt_conn *conn = &fixture->conn;
	uint8_t ase_id = fixture->ase.id;
	int err;

	Z_TEST_SKIP_IFNDEF(CONFIG_BT_ASCS_ASE_SRC);

	test_preamble_state_enabling(conn, ase_id, stream);

	err = bt_ascs_release_ase(stream->ep);
	zassert_false(err < 0, "bt_ascs_release_ase returned err %d", err);

	test_drain_syswq(); /* Ensure that state transitions are completed */

	/* Verification */
	expect_bt_ascs_cb_release_called(1, &stream);
	expect_bt_bap_stream_ops_released_called(1, (const struct bt_bap_stream **)&stream);
	expect_bt_bap_stream_ops_disabled_called(0, NULL);
}

ZTEST_F(test_source_ase_state_transition, test_server_enabling_to_enabling)
{
	const uint8_t meta[] = {
		BT_AUDIO_CODEC_DATA(BT_AUDIO_METADATA_TYPE_STREAM_CONTEXT,
				    BT_BYTES_LIST_LE16(BT_AUDIO_CONTEXT_TYPE_MEDIA)),
	};
	struct bt_bap_stream *stream = &fixture->stream;
	struct bt_conn *conn = &fixture->conn;
	uint8_t ase_id = fixture->ase.id;
	int err;

	Z_TEST_SKIP_IFNDEF(CONFIG_BT_ASCS_ASE_SRC);

	test_preamble_state_enabling(conn, ase_id, stream);

	err = bt_ascs_metadata_ase(stream->ep, meta, ARRAY_SIZE(meta));
	zassert_false(err < 0, "bt_ascs_metadata_ase returned err %d", err);

	test_drain_syswq(); /* Ensure that state transitions are completed */

	/* Verification */
	expect_bt_ascs_cb_metadata_called(1, &stream, NULL, NULL);
	expect_bt_bap_stream_ops_metadata_updated_called(1, &stream);
	expect_bt_bap_stream_ops_disabled_called(0, NULL);
}

ZTEST_F(test_source_ase_state_transition, test_server_enabling_to_disabling)
{
	struct bt_bap_stream *stream = &fixture->stream;
	struct bt_conn *conn = &fixture->conn;
	uint8_t ase_id = fixture->ase.id;
	int err;

	Z_TEST_SKIP_IFNDEF(CONFIG_BT_ASCS_ASE_SRC);

	test_preamble_state_enabling(conn, ase_id, stream);

	err = bt_ascs_disable_ase(stream->ep);
	zassert_false(err < 0, "bt_ascs_disable_ase returned err %d", err);

	test_drain_syswq(); /* Ensure that state transitions are completed */

	/* Verification */
	expect_bt_ascs_cb_disable_called(1, &stream);
	expect_bt_bap_stream_ops_disabled_called(1, &stream);
}

ZTEST_F(test_source_ase_state_transition, test_server_streaming_to_streaming)
{
	const uint8_t meta[] = {
		BT_AUDIO_CODEC_DATA(BT_AUDIO_METADATA_TYPE_STREAM_CONTEXT,
				    BT_BYTES_LIST_LE16(BT_AUDIO_CONTEXT_TYPE_MEDIA)),
	};
	struct bt_bap_stream *stream = &fixture->stream;
	struct bt_conn *conn = &fixture->conn;
	uint8_t ase_id = fixture->ase.id;
	struct bt_iso_chan *chan;
	int err;

	Z_TEST_SKIP_IFNDEF(CONFIG_BT_ASCS_ASE_SRC);

	test_preamble_state_streaming(conn, ase_id, stream, &chan, true);

	err = bt_ascs_metadata_ase(stream->ep, meta, ARRAY_SIZE(meta));
	zassert_false(err < 0, "bt_ascs_metadata_ase returned err %d", err);

	test_drain_syswq(); /* Ensure that state transitions are completed */

	/* Verification */
	expect_bt_ascs_cb_metadata_called(1, &stream, NULL, NULL);
	expect_bt_bap_stream_ops_metadata_updated_called(1, &stream);
	expect_bt_bap_stream_ops_disabled_called(0, NULL);
}

ZTEST_F(test_source_ase_state_transition, test_server_streaming_to_disabling)
{
	struct bt_bap_stream *stream = &fixture->stream;
	struct bt_conn *conn = &fixture->conn;
	uint8_t ase_id = fixture->ase.id;
	struct bt_iso_chan *chan;
	int err;

	Z_TEST_SKIP_IFNDEF(CONFIG_BT_ASCS_ASE_SRC);

	test_preamble_state_streaming(conn, ase_id, stream, &chan, true);

	err = bt_ascs_disable_ase(stream->ep);
	zassert_false(err < 0, "bt_ascs_disable_ase returned err %d", err);

	test_drain_syswq(); /* Ensure that state transitions are completed */

	/* Verification */
	const uint8_t reason = BT_HCI_ERR_LOCALHOST_TERM_CONN;

	expect_bt_ascs_cb_disable_called(1, &stream);
	expect_bt_bap_stream_ops_stopped_called(1, &stream, &reason);
	expect_bt_bap_stream_ops_disabled_called(1, &stream);
}

ZTEST_F(test_source_ase_state_transition, test_server_streaming_to_releasing)
{
	struct bt_bap_stream *stream = &fixture->stream;
	struct bt_conn *conn = &fixture->conn;
	uint8_t ase_id = fixture->ase.id;
	struct bt_iso_chan *chan;
	int err;

	Z_TEST_SKIP_IFNDEF(CONFIG_BT_ASCS_ASE_SRC);

	test_preamble_state_streaming(conn, ase_id, stream, &chan, true);

	err = bt_ascs_release_ase(stream->ep);
	zassert_false(err < 0, "bt_ascs_release_ase returned err %d", err);

	test_drain_syswq(); /* Ensure that state transitions are completed */

	/* Client disconnects the ISO */
	mock_bt_iso_disconnected(chan, BT_HCI_ERR_REMOTE_USER_TERM_CONN);

	test_drain_syswq(); /* Ensure that state transitions are completed */

	/* Verification */
	const uint8_t reason = BT_HCI_ERR_LOCALHOST_TERM_CONN;

	expect_bt_ascs_cb_release_called(1, &stream);
	expect_bt_bap_stream_ops_stopped_called(1, &stream, &reason);
	expect_bt_bap_stream_ops_released_called(1, (const struct bt_bap_stream **)&stream);
	expect_bt_bap_stream_ops_disabled_called(0, NULL);
	expect_bt_bap_stream_ops_disconnected_called(1, (const struct bt_bap_stream **)&stream);
}

static ZTEST_F(test_source_ase_state_transition, test_server_iso_disconnect_while_release_pending)
{
	struct bt_bap_stream *stream = &fixture->stream;
	struct bt_conn *conn = &fixture->conn;
	uint8_t ase_id = fixture->ase.id;
	struct bt_iso_chan *chan;

	Z_TEST_SKIP_IFNDEF(CONFIG_BT_ASCS_ASE_SRC);

	test_preamble_state_streaming(conn, ase_id, stream, &chan, true);

	test_release_pending(stream);

	/* The CIS link loss must not replace the pending Releasing state */
	mock_bt_iso_disconnected(chan, BT_HCI_ERR_CONN_TIMEOUT);

	test_notify_retry(conn);

	/* Verification */
	expect_bt_bap_stream_ops_qos_configured_called(0, NULL);
	expect_bt_bap_stream_ops_released_called(1, (const struct bt_bap_stream **)&stream);
}

static ZTEST_F(test_source_ase_state_transition, test_server_metadata_while_release_pending)
{
	const uint8_t meta[] = {
		BT_AUDIO_CODEC_DATA(BT_AUDIO_METADATA_TYPE_STREAM_CONTEXT,
				    BT_BYTES_LIST_LE16(BT_AUDIO_CONTEXT_TYPE_MEDIA)),
	};
	struct bt_bap_stream *stream = &fixture->stream;
	struct bt_conn *conn = &fixture->conn;
	uint8_t ase_id = fixture->ase.id;
	struct bt_iso_chan *chan;
	int err;

	Z_TEST_SKIP_IFNDEF(CONFIG_BT_ASCS_ASE_SRC);

	test_preamble_state_streaming(conn, ase_id, stream, &chan, true);

	test_release_pending(stream);

	/* A local metadata update must not replace the pending Releasing state */
	err = bt_ascs_metadata_ase(stream->ep, meta, ARRAY_SIZE(meta));
	zassert_equal(err, -EBUSY, "bt_ascs_metadata_ase returned err %d", err);

	test_notify_retry(conn);

	/* Client disconnects the ISO */
	mock_bt_iso_disconnected(chan, BT_HCI_ERR_REMOTE_USER_TERM_CONN);

	test_drain_syswq(); /* Ensure that state transitions are completed */

	/* Verification */
	expect_bt_ascs_cb_metadata_called(0, NULL, NULL, NULL);
	expect_bt_bap_stream_ops_released_called(1, (const struct bt_bap_stream **)&stream);
}

static ZTEST_F(test_source_ase_state_transition, test_server_reconfig_while_release_pending)
{
	struct bt_audio_codec_cfg codec_cfg = BT_AUDIO_CODEC_LC3_CONFIG(
		BT_AUDIO_CODEC_CFG_FREQ_16KHZ, BT_AUDIO_CODEC_CFG_DURATION_10,
		BT_AUDIO_LOCATION_FRONT_LEFT, 40U, 1, BT_AUDIO_CONTEXT_TYPE_UNSPECIFIED);
	struct bt_bap_stream *stream = &fixture->stream;
	struct bt_conn *conn = &fixture->conn;
	uint8_t ase_id = fixture->ase.id;
	int err;

	Z_TEST_SKIP_IFNDEF(CONFIG_BT_ASCS_ASE_SRC);

	test_preamble_state_codec_configured(conn, ase_id, stream);

	test_release_pending(stream);

	/* A local reconfiguration must not replace the pending Releasing state */
	err = bt_ascs_reconfig_ase(stream->ep, &codec_cfg);
	zassert_equal(err, -EBUSY, "bt_ascs_reconfig_ase returned err %d", err);

	test_notify_retry(conn);

	/* Verification */
	expect_bt_ascs_cb_reconfig_called(0, NULL, NULL, NULL);
	expect_bt_bap_stream_ops_released_called(1, (const struct bt_bap_stream **)&stream);
}

static ZTEST_F(test_source_ase_state_transition, test_server_iso_disconnect_while_disable_pending)
{
	struct bt_bap_stream *stream = &fixture->stream;
	struct bt_conn *conn = &fixture->conn;
	uint8_t ase_id = fixture->ase.id;
	struct bt_iso_chan *chan;
	int err;

	Z_TEST_SKIP_IFNDEF(CONFIG_BT_ASCS_ASE_SRC);

	test_preamble_state_enabling(conn, ase_id, stream);

	err = mock_bt_iso_accept(conn, 0x01, 0x01, &chan);
	zassert_equal(0, err, "Failed to connect iso: err %d", err);

	test_drain_syswq(); /* Ensure that state transitions are completed */

	/* Disable, kept pending as the ASE state notification is out of buffers */
	mock_bt_gatt_notify_cb_fake.return_val = -ENOMEM;

	err = bt_ascs_disable_ase(stream->ep);
	zassert_equal(0, err, "bt_ascs_disable_ase err %d", err);

	test_notify_out_of_buffers();

	/* The CIS link loss is handled once the pending Disabling state is notified */
	mock_bt_iso_disconnected(chan, BT_HCI_ERR_CONN_TIMEOUT);

	test_notify_retry(conn);

	/* Verification */
	expect_bt_bap_stream_ops_disabled_called(1, &stream);
	expect_bt_bap_stream_ops_qos_configured_called(1, &stream);
}

/* Start callback that updates the metadata, so that a state change is pending when the Receiver
 * Start Ready operation requests the Streaming state
 */
static int start_cb_update_metadata(struct bt_bap_stream *stream, struct bt_bap_ascs_rsp *rsp)
{
	const uint8_t meta[] = {
		BT_AUDIO_CODEC_DATA(BT_AUDIO_METADATA_TYPE_STREAM_CONTEXT,
				    BT_BYTES_LIST_LE16(BT_AUDIO_CONTEXT_TYPE_MEDIA)),
	};
	int err;

	err = bt_ascs_metadata_ase(stream->ep, meta, ARRAY_SIZE(meta));
	zassert_equal(err, 0, "bt_ascs_metadata_ase returned err %d", err);

	*rsp = BT_BAP_ASCS_RSP(BT_BAP_ASCS_RSP_CODE_SUCCESS, BT_BAP_ASCS_REASON_NONE);

	return 0;
}

static ZTEST_F(test_source_ase_state_transition, test_client_start_while_metadata_pending)
{
	struct bt_bap_stream *stream = &fixture->stream;
	struct bt_conn *conn = &fixture->conn;
	uint8_t ase_id = fixture->ase.id;
	const uint8_t data_expected[] = {
		0x04U,  /* Opcode = Receiver Start Ready */
		0x01U,  /* Number_of_ASEs */
		ase_id, /* ASE_ID[0] */
		0x0EU,  /* Response_Code[0] = Unspecified Error */
		0x00U,  /* Reason[0] */
	};
	struct bt_iso_chan *chan;
	int err;

	Z_TEST_SKIP_IFNDEF(CONFIG_BT_ASCS_ASE_SRC);

	test_preamble_state_enabling(conn, ase_id, stream);

	err = mock_bt_iso_accept(conn, 0x01, 0x01, &chan);
	zassert_equal(0, err, "Failed to connect iso: err %d", err);

	test_drain_syswq(); /* Ensure that state transitions are completed */

	mock_ascs_cb_start_fake.custom_fake = start_cb_update_metadata;

	test_ase_control_client_receiver_start_ready(conn, ase_id);

	/* Verification: the operation fails, as the metadata update is pending */
	expect_bt_gatt_notify_cb_called_with(conn, BT_UUID_ASCS_ASE_CP, NULL, data_expected,
					     sizeof(data_expected));
	expect_bt_bap_stream_ops_metadata_updated_called(1, &stream);
	expect_bt_bap_stream_ops_started_called(0, NULL);
}

/* Metadata callback that starts the stream, so that a state change is pending when the Update
 * Metadata operation requests its state change
 */
static int metadata_cb_start(struct bt_bap_stream *stream, const uint8_t meta[], size_t meta_len,
			     struct bt_bap_ascs_rsp *rsp)
{
	int err;

	err = bt_ascs_start_ase(stream->ep);
	zassert_equal(err, 0, "bt_ascs_start_ase returned err %d", err);

	*rsp = BT_BAP_ASCS_RSP(BT_BAP_ASCS_RSP_CODE_SUCCESS, BT_BAP_ASCS_REASON_NONE);

	return 0;
}

static ZTEST_F(test_sink_ase_state_transition, test_client_metadata_while_start_pending)
{
	struct bt_bap_stream *stream = &fixture->stream;
	struct bt_conn *conn = &fixture->conn;
	uint8_t ase_id = fixture->ase.id;
	const uint8_t data_expected[] = {
		0x07U,  /* Opcode = Update Metadata */
		0x01U,  /* Number_of_ASEs */
		ase_id, /* ASE_ID[0] */
		0x0EU,  /* Response_Code[0] = Unspecified Error */
		0x00U,  /* Reason[0] */
	};
	struct bt_iso_chan *chan;
	int err;

	Z_TEST_SKIP_IFNDEF(CONFIG_BT_ASCS_ASE_SNK);

	/* Enabled without metadata */
	test_preamble_state_enabling(conn, ase_id, stream);

	err = mock_bt_iso_accept(conn, 0x01, 0x01, &chan);
	zassert_equal(0, err, "Failed to connect iso: err %d", err);

	test_drain_syswq(); /* Ensure that state transitions are completed */

	mock_ascs_cb_metadata_fake.custom_fake = metadata_cb_start;

	test_ase_control_client_update_metadata(conn, ase_id);

	/* Verification: the operation fails and leaves the metadata, as the start is pending */
	expect_bt_gatt_notify_cb_called_with(conn, BT_UUID_ASCS_ASE_CP, NULL, data_expected,
					     sizeof(data_expected));
	expect_bt_bap_stream_ops_started_called(1, &stream);
	expect_bt_bap_stream_ops_metadata_updated_called(0, NULL);
	zassert_equal(stream->codec_cfg->meta_len, 0U, "Unexpected metadata length %zu",
		      stream->codec_cfg->meta_len);
}

static ZTEST_F(test_sink_ase_state_transition, test_server_metadata_while_start_pending)
{
	const uint8_t meta[] = {
		BT_AUDIO_CODEC_DATA(BT_AUDIO_METADATA_TYPE_STREAM_CONTEXT,
				    BT_BYTES_LIST_LE16(BT_AUDIO_CONTEXT_TYPE_MEDIA)),
	};
	struct bt_bap_stream *stream = &fixture->stream;
	struct bt_conn *conn = &fixture->conn;
	uint8_t ase_id = fixture->ase.id;
	uint8_t meta_before[sizeof(meta)];
	struct bt_iso_chan *chan;
	int err;

	Z_TEST_SKIP_IFNDEF(CONFIG_BT_ASCS_ASE_SNK);

	test_preamble_state_enabling(conn, ase_id, stream);

	err = mock_bt_iso_accept(conn, 0x01, 0x01, &chan);
	zassert_equal(0, err, "Failed to connect iso: err %d", err);

	test_drain_syswq(); /* Ensure that state transitions are completed */

	(void)memcpy(meta_before, stream->codec_cfg->meta, sizeof(meta_before));
	mock_ascs_cb_metadata_fake.custom_fake = metadata_cb_start;

	/* A local metadata update whose callback starts the stream is rejected */
	err = bt_ascs_metadata_ase(stream->ep, meta, ARRAY_SIZE(meta));
	zassert_equal(err, -EBUSY, "bt_ascs_metadata_ase returned err %d", err);

	test_drain_syswq(); /* Ensure that state transitions are completed */

	/* Verification: the start completes, and the metadata is left */
	expect_bt_bap_stream_ops_started_called(1, &stream);
	expect_bt_bap_stream_ops_metadata_updated_called(0, NULL);
	zassert_mem_equal(stream->codec_cfg->meta, meta_before, sizeof(meta_before),
			  "Unexpected metadata");
}

/* Disable callback that releases the stream, so that a state change is pending when the Disable
 * operation requests its state change
 */
static int disable_cb_release(struct bt_bap_stream *stream, struct bt_bap_ascs_rsp *rsp)
{
	int err;

	err = bt_ascs_release_ase(stream->ep);
	zassert_equal(err, 0, "bt_ascs_release_ase returned err %d", err);

	*rsp = BT_BAP_ASCS_RSP(BT_BAP_ASCS_RSP_CODE_SUCCESS, BT_BAP_ASCS_REASON_NONE);

	return 0;
}

static ZTEST_F(test_sink_ase_state_transition, test_client_disable_while_release_pending)
{
	struct bt_bap_stream *stream = &fixture->stream;
	struct bt_conn *conn = &fixture->conn;
	uint8_t ase_id = fixture->ase.id;
	const uint8_t data_expected[] = {
		0x05U,  /* Opcode = Disable */
		0x01U,  /* Number_of_ASEs */
		ase_id, /* ASE_ID[0] */
		0x0EU,  /* Response_Code[0] = Unspecified Error */
		0x00U,  /* Reason[0] */
	};
	struct bt_iso_chan *chan;

	Z_TEST_SKIP_IFNDEF(CONFIG_BT_ASCS_ASE_SNK);

	test_preamble_state_streaming(conn, ase_id, stream, &chan, false);

	mock_ascs_cb_disable_fake.custom_fake = disable_cb_release;

	test_ase_control_client_disable(conn, ase_id);

	/* Client disconnects the ISO */
	mock_bt_iso_disconnected(chan, BT_HCI_ERR_REMOTE_USER_TERM_CONN);

	test_drain_syswq(); /* Ensure that state transitions are completed */

	/* Verification: the disable fails, and the release keeps its reason */
	const uint8_t reason = BT_HCI_ERR_LOCALHOST_TERM_CONN;

	expect_bt_gatt_notify_cb_called_with(conn, BT_UUID_ASCS_ASE_CP, NULL, data_expected,
					     sizeof(data_expected));
	expect_bt_bap_stream_ops_stopped_called(1, &stream, &reason);
	expect_bt_bap_stream_ops_released_called(1, (const struct bt_bap_stream **)&stream);
	expect_bt_bap_stream_ops_qos_configured_called(0, NULL);
}

/* Reconfig callback that reconfigures the stream locally, so that a state change is pending, and
 * then rejects the Config Codec operation
 */
static int reconfig_cb_reconfig_reject(struct bt_bap_stream *stream, enum bt_audio_dir dir,
				       const struct bt_audio_codec_cfg *codec_cfg,
				       struct bt_bap_qos_cfg_pref *const pref,
				       struct bt_bap_ascs_rsp *rsp)
{
	struct bt_audio_codec_cfg codec_cfg_local = BT_AUDIO_CODEC_LC3_CONFIG(
		BT_AUDIO_CODEC_CFG_FREQ_16KHZ, BT_AUDIO_CODEC_CFG_DURATION_10,
		BT_AUDIO_LOCATION_FRONT_LEFT, 40U, 1, BT_AUDIO_CONTEXT_TYPE_UNSPECIFIED);
	static bool nested;
	int err;

	if (nested) {
		/* The local reconfiguration */
		*pref = qos_pref;
		pref->latency = 15U;
		*rsp = BT_BAP_ASCS_RSP(BT_BAP_ASCS_RSP_CODE_SUCCESS, BT_BAP_ASCS_REASON_NONE);

		return 0;
	}

	nested = true;
	err = bt_ascs_reconfig_ase(stream->ep, &codec_cfg_local);
	nested = false;
	zassert_equal(err, 0, "bt_ascs_reconfig_ase returned err %d", err);

	*pref = qos_pref;
	pref->latency = 20U;
	*rsp = BT_BAP_ASCS_RSP(BT_BAP_ASCS_RSP_CODE_CONF_REJECTED, BT_BAP_ASCS_REASON_CODEC_DATA);

	return -EINVAL;
}

static ZTEST_F(test_sink_ase_state_transition, test_client_config_while_reconfig_pending)
{
	struct bt_bap_stream *stream = &fixture->stream;
	struct bt_conn *conn = &fixture->conn;
	uint8_t ase_id = fixture->ase.id;
	const uint8_t data_expected[] = {
		0x01U,  /* Opcode = Config Codec */
		0x01U,  /* Number_of_ASEs */
		ase_id, /* ASE_ID[0] */
		0x08U,  /* Response_Code[0] = Configuration Rejected */
		0x02U,  /* Reason[0] = Codec_Specific_Configuration */
	};

	Z_TEST_SKIP_IFNDEF(CONFIG_BT_ASCS_ASE_SNK);

	/* Configured without codec specific configuration */
	test_preamble_state_codec_configured(conn, ase_id, stream);

	mock_ascs_cb_reconfig_fake.custom_fake = reconfig_cb_reconfig_reject;

	test_ase_control_client_config_codec(conn, ase_id, stream);

	/* Verification: the rejected operation leaves the local codec configuration */
	expect_bt_gatt_notify_cb_called_with(conn, BT_UUID_ASCS_ASE_CP, NULL, data_expected,
					     sizeof(data_expected));
	expect_bt_bap_stream_ops_codec_configured_called(1, &stream, NULL);
	zassert_not_equal(stream->codec_cfg->data_len, 0U, "Unexpected codec configuration");

	zassert_equal(stream->ep->qos_pref.latency, 15U, "Unexpected latency %u",
		      stream->ep->qos_pref.latency);
}

static ZTEST_F(test_sink_ase_state_transition, test_server_cis_reconnect_while_release_pending)
{
	struct bt_bap_stream *stream = &fixture->stream;
	struct bt_conn *conn = &fixture->conn;
	uint8_t ase_id = fixture->ase.id;
	struct bt_iso_chan *chan;
	int err;

	Z_TEST_SKIP_IFNDEF(CONFIG_BT_ASCS_ASE_SNK);

	test_preamble_state_qos_configured(conn, ase_id, stream);

	err = mock_bt_iso_accept(conn, 0x01, 0x01, &chan);
	zassert_equal(0, err, "Failed to connect iso: err %d", err);

	test_release_pending(stream);

	/* The CIS is lost and connected again before the retry */
	mock_bt_iso_disconnected(chan, BT_HCI_ERR_REMOTE_USER_TERM_CONN);

	err = mock_bt_iso_accept(conn, 0x01, 0x01, &chan);
	zassert_equal(0, err, "Failed to connect iso: err %d", err);

	test_notify_retry(conn);

	/* Wait for the server to disconnect the new CIS */
	k_sleep(K_MSEC(CONFIG_BT_ASCS_ISO_DISCONNECT_DELAY + 1));
	test_drain_syswq();

	/* Verification: the release disconnects the new CIS before completing */
	zassert_equal(chan->state, BT_ISO_STATE_DISCONNECTED, "Unexpected CIS state %u",
		      chan->state);
	expect_bt_bap_stream_ops_released_called(1, (const struct bt_bap_stream **)&stream);
}
