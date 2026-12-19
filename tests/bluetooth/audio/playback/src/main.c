/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>

#include <zephyr/bluetooth/audio/audio.h>
#include <zephyr/bluetooth/audio/lc3.h>
#include <zephyr/ztest.h>

#include <audio_playback.h>

ZTEST(playback_codec, test_supported_mono_and_stereo)
{
	struct bt_audio_codec_cfg codec = BT_AUDIO_CODEC_LC3_CONFIG(
		BT_AUDIO_CODEC_CFG_FREQ_16KHZ, BT_AUDIO_CODEC_CFG_DURATION_10,
		BT_AUDIO_LOCATION_MONO_AUDIO, 40U, 1U, BT_AUDIO_CONTEXT_TYPE_MEDIA);
	struct sample_bt_audio_pcm_cfg cfg;

	zassert_ok(sample_bt_audio_playback_parse_codec_cfg(&codec, &cfg));
	zassert_equal(cfg.freq_hz, 16000);
	zassert_equal(cfg.frame_duration_us, 10000);
	zassert_equal(cfg.octets_per_frame, 40);
	zassert_equal(cfg.chan_cnt, 1);
	zassert_equal(cfg.frame_blocks_per_sdu, 1);

	zassert_true(bt_audio_codec_cfg_set_freq(&codec, BT_AUDIO_CODEC_CFG_FREQ_48KHZ) > 0);
	zassert_true(bt_audio_codec_cfg_set_frame_dur(&codec, BT_AUDIO_CODEC_CFG_DURATION_7_5) > 0);
	zassert_true(bt_audio_codec_cfg_set_chan_allocation(
			     &codec, BT_AUDIO_LOCATION_FRONT_LEFT | BT_AUDIO_LOCATION_FRONT_RIGHT) >
		     0);
	zassert_true(bt_audio_codec_cfg_set_octets_per_frame(&codec, 155) > 0);
	zassert_ok(sample_bt_audio_playback_parse_codec_cfg(&codec, &cfg));
	zassert_equal(cfg.freq_hz, 48000);
	zassert_equal(cfg.frame_duration_us, 7500);
	zassert_equal(cfg.octets_per_frame, 155);
	zassert_equal(cfg.chan_cnt, 2);
}

ZTEST(playback_codec, test_reject_unsupported_parameters)
{
	struct bt_audio_codec_cfg codec = BT_AUDIO_CODEC_LC3_CONFIG(
		BT_AUDIO_CODEC_CFG_FREQ_16KHZ, BT_AUDIO_CODEC_CFG_DURATION_10,
		BT_AUDIO_LOCATION_MONO_AUDIO, 40U, 1U, BT_AUDIO_CONTEXT_TYPE_MEDIA);
	struct sample_bt_audio_pcm_cfg cfg;

	zassert_true(bt_audio_codec_cfg_set_frame_blocks_per_sdu(&codec, 2) > 0);
	zassert_equal(sample_bt_audio_playback_parse_codec_cfg(&codec, &cfg), -ENOTSUP);
	zassert_true(bt_audio_codec_cfg_set_frame_blocks_per_sdu(&codec, 1) > 0);

	zassert_true(bt_audio_codec_cfg_set_octets_per_frame(&codec, 29) > 0);
	zassert_equal(sample_bt_audio_playback_parse_codec_cfg(&codec, &cfg), -ENOTSUP);
	zassert_true(bt_audio_codec_cfg_set_octets_per_frame(&codec, 156) > 0);
	zassert_equal(sample_bt_audio_playback_parse_codec_cfg(&codec, &cfg), -ENOTSUP);
	zassert_true(bt_audio_codec_cfg_set_octets_per_frame(&codec, 40) > 0);

	zassert_true(bt_audio_codec_cfg_set_freq(&codec, BT_AUDIO_CODEC_CFG_FREQ_44KHZ) > 0);
	zassert_equal(sample_bt_audio_playback_parse_codec_cfg(&codec, &cfg), -ENOTSUP);
	zassert_true(bt_audio_codec_cfg_set_freq(&codec, BT_AUDIO_CODEC_CFG_FREQ_16KHZ) > 0);

	zassert_true(bt_audio_codec_cfg_set_chan_allocation(
			     &codec, BT_AUDIO_LOCATION_FRONT_LEFT | BT_AUDIO_LOCATION_FRONT_RIGHT |
					     BT_AUDIO_LOCATION_FRONT_CENTER) > 0);
	zassert_equal(sample_bt_audio_playback_parse_codec_cfg(&codec, &cfg), -ENOTSUP);
}

ZTEST(playback_codec, test_reject_malformed_configuration)
{
	struct bt_audio_codec_cfg codec = BT_AUDIO_CODEC_LC3_CONFIG(
		BT_AUDIO_CODEC_CFG_FREQ_16KHZ, BT_AUDIO_CODEC_CFG_DURATION_10,
		BT_AUDIO_LOCATION_MONO_AUDIO, 40U, 1U, BT_AUDIO_CONTEXT_TYPE_MEDIA);
	struct sample_bt_audio_pcm_cfg cfg;

	zassert_true(bt_audio_codec_cfg_unset_val(&codec, BT_AUDIO_CODEC_CFG_FREQ) >= 0);
	zassert_true(sample_bt_audio_playback_parse_codec_cfg(&codec, &cfg) < 0);
	zassert_equal(sample_bt_audio_playback_parse_codec_cfg(NULL, &cfg), -EINVAL);
	zassert_equal(sample_bt_audio_playback_parse_codec_cfg(&codec, NULL), -EINVAL);
}

ZTEST_SUITE(playback_codec, NULL, NULL, NULL, NULL, NULL);
