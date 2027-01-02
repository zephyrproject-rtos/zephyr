/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/ztest.h>
#include <zephyr/device.h>
#include <zephyr/drivers/emul.h>
#include <zephyr/audio/codec.h>

#include "tlv320aic3104_emul.h"

#define CODEC DEVICE_DT_GET(DT_NODELABEL(tlv320aic3104_volume_restore))
#define EMUL  EMUL_DT_GET(DT_NODELABEL(tlv320aic3104_volume_restore))

#define R_LEFT_DAC_VOL         0x2BU
#define R_RIGHT_DAC_VOL        0x2CU
#define R_DAC_L1_TO_HPLOUT_VOL 0x2FU
#define R_DAC_R1_TO_HPROUT_VOL 0x40U

#define R_DAC_L1_TO_LEFT_LOP_VOL  0x52U
#define R_DAC_R1_TO_RIGHT_LOP_VOL 0x5CU

/* D7-D4: output level in dB (SLAS510G Tables 10-58, 10-72, 10-88, 10-95) */
#define R_HPLOUT_LEVEL    0x33U
#define R_HPROUT_LEVEL    0x41U
#define R_LEFT_LOP_LEVEL  0x56U
#define R_RIGHT_LOP_LEVEL 0x5DU
#define LEVEL_0DB         0x09U
#define LEVEL_6DB         0x69U
#define LEVEL_9DB         0x99U
#define DAC_0DB           0x00U
#define DAC_MUTED         0x80U
#define ROUTING_0DB       0x80U
#define ROUTING_MUTED     0xF6U
#define UNTOUCHED         0xA5U

#define TEST_VOLUME_DB       (-25)
#define EXPECT_DAC_50PCT     0x19U
#define EXPECT_ROUTING_50PCT 0x99U

static struct audio_codec_cfg s_cfg = {
	.mclk_freq = 12288000,
	.dai_type = AUDIO_DAI_TYPE_I2S,
	.dai_cfg.i2s.frame_clk_freq = 48000,
	.dai_cfg.i2s.word_size = 16,
	.dai_route = AUDIO_ROUTE_PLAYBACK,
};

ZTEST(tlv320_volume_restore, test_start_output_restores_set_volume)
{
	audio_property_value_t val = {.vol = TEST_VOLUME_DB};

	zassert_true(device_is_ready(CODEC));
	tlv320aic3104_emul_reset(EMUL);
	zassert_ok(audio_codec_configure(CODEC, &s_cfg));
	audio_codec_start_output(CODEC);

	zassert_ok(audio_codec_set_property(CODEC, AUDIO_PROPERTY_OUTPUT_VOLUME, AUDIO_CHANNEL_ALL,
					    val));
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, R_LEFT_DAC_VOL), EXPECT_DAC_50PCT,
		      "set 50%% dac");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, R_DAC_L1_TO_HPLOUT_VOL),
		      EXPECT_ROUTING_50PCT, "set 50%% routing");

	audio_codec_stop_output(CODEC);
	zassert_not_equal(tlv320aic3104_emul_last_val(EMUL, 0, R_LEFT_DAC_VOL), EXPECT_DAC_50PCT,
			  "stop muted dac");
	zassert_not_equal(tlv320aic3104_emul_last_val(EMUL, 0, R_DAC_L1_TO_HPLOUT_VOL),
			  EXPECT_ROUTING_50PCT, "stop muted routing");

	audio_codec_start_output(CODEC);

	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, R_LEFT_DAC_VOL), EXPECT_DAC_50PCT,
		      "start_output kept left dac");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, R_RIGHT_DAC_VOL), EXPECT_DAC_50PCT,
		      "start_output kept right dac");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, R_DAC_L1_TO_HPLOUT_VOL),
		      EXPECT_ROUTING_50PCT, "start_output kept L routing");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, R_DAC_R1_TO_HPROUT_VOL),
		      EXPECT_ROUTING_50PCT, "start_output kept R routing");
}

ZTEST(tlv320_volume_restore, test_reconfigure_keeps_output_volume)
{
	audio_property_value_t vol = {.vol = -60};
	struct audio_codec_cfg cfg = s_cfg;

	tlv320aic3104_emul_reset(EMUL);
	zassert_ok(audio_codec_configure(CODEC, &cfg));
	audio_codec_start_output(CODEC);
	zassert_ok(audio_codec_set_property(CODEC, AUDIO_PROPERTY_OUTPUT_VOLUME, AUDIO_CHANNEL_ALL,
					    vol));
	audio_codec_stop_output(CODEC);

	cfg.mclk_freq = 12000000;
	cfg.dai_cfg.i2s.frame_clk_freq = 44100;
	zassert_ok(audio_codec_configure(CODEC, &cfg));
	audio_codec_start_output(CODEC);

	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, R_LEFT_DAC_VOL), 0x3C,
		      "left DAC kept at -60");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, R_RIGHT_DAC_VOL), 0x3C,
		      "right DAC kept at -60");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, R_DAC_L1_TO_HPLOUT_VOL), 0xBC,
		      "routing kept at -60");
}

ZTEST(tlv320_volume_restore, test_configure_leaves_output_muted)
{
	zassert_true(device_is_ready(CODEC));
	tlv320aic3104_emul_reset(EMUL);

	struct audio_codec_cfg cfg = {
		.mclk_freq = 12288000,
		.dai_type = AUDIO_DAI_TYPE_I2S,
		.dai_cfg.i2s.frame_clk_freq = 48000,
		.dai_cfg.i2s.word_size = 16,
		.dai_route = AUDIO_ROUTE_PLAYBACK,
	};
	zassert_ok(audio_codec_configure(CODEC, &cfg));

	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, R_LEFT_DAC_VOL), 0x80,
		      "boot: left DAC muted");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, R_RIGHT_DAC_VOL), 0x80,
		      "boot: right DAC muted");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, R_DAC_L1_TO_HPLOUT_VOL), 0xF6,
		      "boot: L routing held in the mute band");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, R_DAC_R1_TO_HPROUT_VOL), 0xF6,
		      "boot: R routing held in the mute band");

	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, R_DAC_L1_TO_LEFT_LOP_VOL), 0x76,
		      "boot: L line-out unrouted, in the mute band");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, R_DAC_R1_TO_RIGHT_LOP_VOL), 0x76,
		      "boot: R line-out unrouted, in the mute band");
}

ZTEST(tlv320_volume_restore, test_mute_unmute_restores_set_volume)
{
	audio_property_value_t vol = {.vol = TEST_VOLUME_DB};
	audio_property_value_t on = {.mute = true};
	audio_property_value_t off = {.mute = false};
	struct audio_codec_cfg cfg = {
		.mclk_freq = 12288000,
		.dai_type = AUDIO_DAI_TYPE_I2S,
		.dai_cfg.i2s.frame_clk_freq = 48000,
		.dai_cfg.i2s.word_size = 16,
		.dai_route = AUDIO_ROUTE_PLAYBACK,
	};

	zassert_true(device_is_ready(CODEC));
	tlv320aic3104_emul_reset(EMUL);
	zassert_ok(audio_codec_configure(CODEC, &cfg));
	audio_codec_start_output(CODEC);

	zassert_ok(audio_codec_set_property(CODEC, AUDIO_PROPERTY_OUTPUT_VOLUME, AUDIO_CHANNEL_ALL,
					    vol));
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, R_LEFT_DAC_VOL), EXPECT_DAC_50PCT);
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, R_DAC_L1_TO_HPLOUT_VOL),
		      EXPECT_ROUTING_50PCT);

	zassert_ok(
		audio_codec_set_property(CODEC, AUDIO_PROPERTY_OUTPUT_MUTE, AUDIO_CHANNEL_ALL, on));
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, R_LEFT_DAC_VOL), 0x80,
		      "mute: left DAC muted");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, R_RIGHT_DAC_VOL), 0x80,
		      "mute: right DAC muted");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, R_DAC_L1_TO_HPLOUT_VOL), 0xF6,
		      "mute: L routing in the mute band");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, R_DAC_R1_TO_HPROUT_VOL), 0xF6,
		      "mute: R routing in the mute band");

	zassert_ok(audio_codec_set_property(CODEC, AUDIO_PROPERTY_OUTPUT_MUTE, AUDIO_CHANNEL_ALL,
					    off));
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, R_LEFT_DAC_VOL), EXPECT_DAC_50PCT,
		      "unmute: left DAC back at the set level, not full scale");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, R_RIGHT_DAC_VOL), EXPECT_DAC_50PCT,
		      "unmute: right DAC back at the set level, not full scale");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, R_DAC_L1_TO_HPLOUT_VOL),
		      EXPECT_ROUTING_50PCT,
		      "unmute: L routing back at the set level, not full scale");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, R_DAC_R1_TO_HPROUT_VOL),
		      EXPECT_ROUTING_50PCT,
		      "unmute: R routing back at the set level, not full scale");
}

ZTEST(tlv320_volume_restore, test_set_volume_while_muted_stays_silent)
{
	audio_property_value_t vol = {.vol = TEST_VOLUME_DB};
	audio_property_value_t on = {.mute = true};
	audio_property_value_t off = {.mute = false};
	struct audio_codec_cfg cfg = {
		.mclk_freq = 12288000,
		.dai_type = AUDIO_DAI_TYPE_I2S,
		.dai_cfg.i2s.frame_clk_freq = 48000,
		.dai_cfg.i2s.word_size = 16,
		.dai_route = AUDIO_ROUTE_PLAYBACK,
	};

	zassert_true(device_is_ready(CODEC));
	tlv320aic3104_emul_reset(EMUL);
	zassert_ok(audio_codec_configure(CODEC, &cfg));
	audio_codec_start_output(CODEC);

	zassert_ok(
		audio_codec_set_property(CODEC, AUDIO_PROPERTY_OUTPUT_MUTE, AUDIO_CHANNEL_ALL, on));
	zassert_ok(audio_codec_set_property(CODEC, AUDIO_PROPERTY_OUTPUT_VOLUME, AUDIO_CHANNEL_ALL,
					    vol));

	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, R_LEFT_DAC_VOL), 0x80, "still muted");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, R_DAC_L1_TO_HPLOUT_VOL), 0xF6,
		      "still muted");

	zassert_ok(audio_codec_set_property(CODEC, AUDIO_PROPERTY_OUTPUT_MUTE, AUDIO_CHANNEL_ALL,
					    off));
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, R_LEFT_DAC_VOL), EXPECT_DAC_50PCT,
		      "unmute lands on the level set while muted");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, R_DAC_L1_TO_HPLOUT_VOL),
		      EXPECT_ROUTING_50PCT, "unmute lands on the level set while muted");
}

ZTEST(tlv320_volume_restore, test_reconfigure_keeps_output_mute)
{
	audio_property_value_t mute = {.mute = true};
	struct audio_codec_cfg cfg = s_cfg;

	tlv320aic3104_emul_reset(EMUL);
	zassert_ok(audio_codec_configure(CODEC, &cfg));
	audio_codec_start_output(CODEC);
	zassert_ok(audio_codec_set_property(CODEC, AUDIO_PROPERTY_OUTPUT_MUTE, AUDIO_CHANNEL_ALL,
					    mute));
	audio_codec_stop_output(CODEC);

	cfg.mclk_freq = 12000000;
	cfg.dai_cfg.i2s.frame_clk_freq = 44100;
	zassert_ok(audio_codec_configure(CODEC, &cfg));
	audio_codec_start_output(CODEC);

	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, R_LEFT_DAC_VOL), 0x80,
		      "left DAC still muted");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, R_DAC_L1_TO_HPLOUT_VOL), 0xF6,
		      "left HP routing still muted");
}

static void set_volume(int vol)
{
	audio_property_value_t val = {.vol = vol};

	zassert_ok(audio_codec_set_property(CODEC, AUDIO_PROPERTY_OUTPUT_VOLUME, AUDIO_CHANNEL_ALL,
					    val));
}

static void set_mute(bool mute)
{
	audio_property_value_t val = {.mute = mute};

	zassert_ok(audio_codec_set_property(CODEC, AUDIO_PROPERTY_OUTPUT_MUTE, AUDIO_CHANNEL_ALL,
					    val));
}

static void check_output_levels(uint8_t expected)
{
	static const uint8_t regs[] = {R_HPLOUT_LEVEL, R_HPROUT_LEVEL, R_LEFT_LOP_LEVEL,
				       R_RIGHT_LOP_LEVEL};

	for (size_t i = 0; i < ARRAY_SIZE(regs); i++) {
		const uint8_t val = tlv320aic3104_emul_last_val(EMUL, 0, regs[i]);

		zassert_equal(val, expected, "R%u = 0x%02x, expected 0x%02x", regs[i], val,
			      expected);
	}
}

static void start_playback(void)
{
	struct audio_codec_cfg cfg = s_cfg;

	tlv320aic3104_emul_reset(EMUL);
	zassert_ok(audio_codec_configure(CODEC, &cfg));
	zassert_ok(audio_codec_start(CODEC, AUDIO_DAI_DIR_TX));
}

ZTEST(tlv320_volume_restore, test_gain_reaches_every_output_level)
{
	start_playback();
	set_volume(9);

	check_output_levels(LEVEL_9DB);
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, R_LEFT_DAC_VOL), DAC_0DB);
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, R_RIGHT_DAC_VOL), DAC_0DB);
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, R_DAC_L1_TO_HPLOUT_VOL), ROUTING_0DB);
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, R_DAC_R1_TO_HPROUT_VOL), ROUTING_0DB);
}

ZTEST(tlv320_volume_restore, test_attenuation_takes_the_gain_back)
{
	start_playback();
	set_volume(9);
	set_volume(TEST_VOLUME_DB);

	check_output_levels(LEVEL_0DB);
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, R_LEFT_DAC_VOL), EXPECT_DAC_50PCT);
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, R_DAC_L1_TO_HPLOUT_VOL),
		      EXPECT_ROUTING_50PCT);
}

ZTEST(tlv320_volume_restore, test_gain_set_while_muted_applies_at_unmute)
{
	start_playback();
	set_mute(true);
	set_volume(6);

	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, R_LEFT_DAC_VOL), DAC_MUTED);
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, R_DAC_L1_TO_HPLOUT_VOL), ROUTING_MUTED);

	set_mute(false);
	check_output_levels(LEVEL_6DB);
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, R_LEFT_DAC_VOL), DAC_0DB);
}

ZTEST(tlv320_volume_restore, test_gain_set_in_capture_only_applies_at_the_next_playback)
{
	struct audio_codec_cfg cfg = s_cfg;

	cfg.dai_route = AUDIO_ROUTE_CAPTURE;
	tlv320aic3104_emul_reset(EMUL);
	zassert_ok(audio_codec_configure(CODEC, &cfg));
	tlv320aic3104_emul_set_val(EMUL, 0, R_HPLOUT_LEVEL, UNTOUCHED);
	set_volume(6);
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, R_HPLOUT_LEVEL), UNTOUCHED,
		      "gain must not reach an output that is not powered");

	start_playback();
	check_output_levels(LEVEL_6DB);
}

ZTEST(tlv320_volume_restore, test_reconfigure_keeps_the_gain)
{
	start_playback();
	set_volume(9);
	zassert_ok(audio_codec_stop(CODEC, AUDIO_DAI_DIR_TX));

	start_playback();
	check_output_levels(LEVEL_9DB);
}

static void before_each(void *fixture)
{
	audio_property_value_t off = {.mute = false};

	ARG_UNUSED(fixture);

	zassert_ok(audio_codec_set_property(CODEC, AUDIO_PROPERTY_OUTPUT_MUTE, AUDIO_CHANNEL_ALL,
					    off));
}

ZTEST_SUITE(tlv320_volume_restore, NULL, NULL, before_each, NULL, NULL);
