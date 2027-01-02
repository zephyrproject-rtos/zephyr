/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>

#include <zephyr/bluetooth/audio/lc3.h>
#include <zephyr/ztest.h>

#include <audio_capture.h>
#include <audio_playback.h>
#include <bap_audio.h>

static const struct bt_shell_audio_ops *ops;
static uint32_t playback_init_count;
static uint32_t capture_init_count;
static uint32_t playback_start_count;
static uint32_t capture_start_count;
static uint32_t playback_stop_count;
static uint32_t capture_stop_count;
static uint32_t recv_count;
static int start_error;
static int capture_config_error;
static uint8_t cached_volume;
static bool cached_mute;

int bt_shell_audio_register(const struct bt_shell_audio_ops *backend)
{
	ops = backend;
	return 0;
}

int sample_bt_audio_playback_init(void)
{
	playback_init_count++;
	return 0;
}

int sample_bt_audio_capture_init(void)
{
	capture_init_count++;
	return 0;
}

int sample_bt_audio_capture_configure(const struct bt_audio_codec_cfg *cfg)
{
	ARG_UNUSED(cfg);
	return capture_config_error;
}

int sample_bt_audio_playback_start(const struct sample_bt_audio_pcm_cfg *cfg)
{
	zassert_equal(cfg->frame_duration_us, 10000U);
	playback_start_count++;
	return start_error;
}

void sample_bt_audio_capture_start(struct bt_bap_stream *stream)
{
	zassert_not_null(stream);
	capture_start_count++;
}

void sample_bt_audio_playback_stop(void)
{
	playback_stop_count++;
}

void sample_bt_audio_capture_sent(struct bt_bap_stream *stream)
{
	zassert_not_null(stream);
}

void sample_bt_audio_capture_stop(struct bt_bap_stream *stream)
{
	zassert_not_null(stream);
	capture_stop_count++;
}

void sample_bt_audio_playback_recv(const struct bt_iso_recv_info *info, struct net_buf *buf)
{
	ARG_UNUSED(info);
	ARG_UNUSED(buf);
	recv_count++;
}

void sample_bt_audio_playback_set_volume(uint8_t volume)
{
	cached_volume = volume;
}

void sample_bt_audio_playback_set_mute(bool mute)
{
	cached_mute = mute;
}

static struct bt_audio_codec_cfg codec_config(void)
{
	const struct bt_audio_codec_cfg cfg = BT_AUDIO_CODEC_LC3_CONFIG(
		BT_AUDIO_CODEC_CFG_FREQ_32KHZ, BT_AUDIO_CODEC_CFG_DURATION_10,
		BT_AUDIO_LOCATION_FRONT_LEFT, 80U, 1U, BT_AUDIO_CONTEXT_TYPE_CONVERSATIONAL);

	return cfg;
}

static struct bt_bap_qos_cfg qos_config(void)
{
	const struct bt_bap_qos_cfg qos = BT_BAP_QOS_CFG_UNFRAMED(10000U, 80U, 2U, 10U, 40000U);

	return qos;
}

ZTEST(shell_backend, test_initialization)
{
	zassert_not_null(ops);
	zassert_ok(ops->init());
	zassert_ok(ops->init());
	zassert_equal(playback_init_count, 1U);
	zassert_equal(capture_init_count, 1U);
}

ZTEST(shell_backend, test_ownership_and_release)
{
	struct bt_bap_stream first = {0};
	struct bt_bap_stream second = {0};
	struct bt_audio_codec_cfg cfg = codec_config();

	zassert_ok(ops->config(&first, BT_AUDIO_DIR_SINK, &cfg));
	zassert_equal(ops->config(&second, BT_AUDIO_DIR_SINK, &cfg), -ENOMEM);
	ops->release(&second);
	zassert_equal(ops->config(&second, BT_AUDIO_DIR_SINK, &cfg), -ENOMEM);
	ops->stop(&first);
	zassert_equal(ops->config(&second, BT_AUDIO_DIR_SINK, &cfg), -ENOMEM);
	ops->release(&first);
	zassert_ok(ops->config(&second, BT_AUDIO_DIR_SINK, &cfg));
	ops->release(&second);
}

ZTEST(shell_backend, test_duplex_and_restart)
{
	struct bt_bap_qos_cfg qos = qos_config();
	struct bt_bap_stream sink = {.qos = &qos};
	struct bt_bap_stream source = {.qos = &qos};
	struct bt_audio_codec_cfg cfg = codec_config();
	uint32_t sink_starts = playback_start_count;
	uint32_t source_starts = capture_start_count;
	uint32_t source_stops = capture_stop_count;

	zassert_ok(ops->config(&sink, BT_AUDIO_DIR_SINK, &cfg));
	zassert_ok(ops->config(&source, BT_AUDIO_DIR_SOURCE, &cfg));
	zassert_ok(ops->start(&sink));
	zassert_ok(ops->start(&source));
	zassert_ok(ops->start(&source));
	zassert_equal(capture_start_count, source_starts + 1U);
	ops->sent(&source);
	zassert_equal(ops->config(&sink, BT_AUDIO_DIR_SINK, &cfg), -EBUSY);
	ops->stop(&sink);
	zassert_equal(capture_stop_count, source_stops);
	zassert_ok(ops->start(&sink));
	zassert_equal(playback_start_count, sink_starts + 2U);
	ops->release(&source);
	ops->release(&sink);
	zassert_equal(capture_stop_count, source_stops + 1U);
}

ZTEST(shell_backend, test_qos_rejection)
{
	struct bt_bap_qos_cfg qos = qos_config();
	struct bt_bap_stream stream = {.qos = &qos};
	struct bt_audio_codec_cfg cfg = codec_config();
	struct bt_bap_ascs_rsp rsp;

	zassert_ok(ops->config(&stream, BT_AUDIO_DIR_SINK, &cfg));
	zassert_ok(ops->qos(&stream, &qos, &rsp));
	qos.interval = 7500U;
	zassert_equal(ops->qos(&stream, &qos, &rsp), -ENOTSUP);
	zassert_equal(ops->start(&stream), -ENOTSUP);
	qos.interval = 10000U;
	qos.sdu = 79U;
	zassert_equal(ops->qos(&stream, &qos, &rsp), -ENOTSUP);
	qos.sdu = 80U;
	qos.framing = BT_BAP_QOS_CFG_FRAMING_FRAMED;
	zassert_equal(ops->qos(&stream, &qos, &rsp), -ENOTSUP);
	ops->release(&stream);
}

ZTEST(shell_backend, test_invalid_configuration_does_not_reserve)
{
	struct bt_bap_stream first = {0};
	struct bt_bap_stream second = {0};
	struct bt_audio_codec_cfg cfg = codec_config();

	cfg.id = BT_HCI_CODING_FORMAT_CVSD;
	zassert_equal(ops->config(&first, BT_AUDIO_DIR_SINK, &cfg), -ENOTSUP);
	cfg = codec_config();
	zassert_ok(ops->config(&second, BT_AUDIO_DIR_SINK, &cfg));
	ops->release(&second);
	capture_config_error = -ENOTSUP;
	zassert_equal(ops->config(&first, BT_AUDIO_DIR_SOURCE, &cfg), -ENOTSUP);
	capture_config_error = 0;
	zassert_ok(ops->config(&second, BT_AUDIO_DIR_SOURCE, &cfg));
	ops->release(&second);
}

ZTEST(shell_backend, test_start_failure_and_receive_routing)
{
	struct bt_bap_qos_cfg qos = qos_config();
	struct bt_bap_stream sink = {.qos = &qos};
	struct bt_bap_stream other = {0};
	struct bt_audio_codec_cfg cfg = codec_config();
	uint32_t received = recv_count;
	uint32_t stopped = playback_stop_count;

	zassert_ok(ops->config(&sink, BT_AUDIO_DIR_SINK, &cfg));
	start_error = -EIO;
	zassert_equal(ops->start(&sink), -EIO);
	ops->recv(&sink, NULL, NULL);
	zassert_equal(recv_count, received);
	start_error = 0;
	zassert_ok(ops->start(&sink));
	ops->recv(&other, NULL, NULL);
	zassert_equal(recv_count, received);
	ops->recv(&sink, NULL, NULL);
	zassert_equal(recv_count, received + 1U);
	ops->release(&sink);
	ops->release(&sink);
	zassert_equal(playback_stop_count, stopped + 1U);
}

ZTEST(shell_backend, test_volume_forwarding)
{
	ops->volume_changed(0U, true);
	zassert_equal(cached_volume, 0U);
	zassert_true(cached_mute);
	ops->volume_changed(100U, false);
	zassert_equal(cached_volume, 100U);
	zassert_false(cached_mute);
}

static void before(void *fixture)
{
	ARG_UNUSED(fixture);
	zassert_not_null(ops);
	zassert_ok(ops->init());
}

ZTEST_SUITE(shell_backend, NULL, NULL, before, NULL, NULL);
