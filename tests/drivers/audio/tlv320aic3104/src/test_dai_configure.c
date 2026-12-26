/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <zephyr/audio/codec.h>
#include <zephyr/device.h>
#include <zephyr/drivers/emul.h>
#include <zephyr/drivers/i2s.h>
#include <zephyr/ztest.h>

#include "tlv320aic3104_emul.h"

#define CODEC DEVICE_DT_GET(DT_NODELABEL(tlv320aic3104_dai_configure))
#define EMUL  EMUL_DT_GET(DT_NODELABEL(tlv320aic3104_dai_configure))

#define R_ASI_CTRL_A   0x08U
#define R_ASI_CTRL_B   0x09U
#define R_DAC_POWER    0x25U
#define R_HPLOUT_LEVEL 0x33U
#define R_HPROUT_LEVEL 0x41U

#define DAC_POWER_RESET    0x00U
#define OUTPUT_LEVEL_RESET 0x04U

#define UNTOUCHED 0xA5U

#define ASI_CTRL_A_HIZ_DOUT    0x20U
#define ASI_CTRL_A_BCLK_OUTPUT 0x80U
#define ASI_CTRL_A_WCLK_OUTPUT 0x40U
#define ASI_CTRL_A_CLK_KEEP_ON 0x10U

static struct audio_codec_cfg base_cfg(void)
{
	struct audio_codec_cfg cfg = {
		.mclk_freq = 12288000,
		.dai_type = AUDIO_DAI_TYPE_I2S,
		.dai_cfg.i2s.frame_clk_freq = 48000,
		.dai_cfg.i2s.word_size = 16,
		.dai_route = AUDIO_ROUTE_PLAYBACK_CAPTURE,
	};

	return cfg;
}

static void before_each(void *fixture)
{
	ARG_UNUSED(fixture);
	tlv320aic3104_emul_reset(EMUL);
}

ZTEST_SUITE(tlv320_dai_configure, NULL, NULL, before_each, NULL, NULL);

static void check_rejected(struct audio_codec_cfg *cfg)
{
	static const uint8_t regs[] = {R_ASI_CTRL_A, R_ASI_CTRL_B, R_DAC_POWER};

	for (size_t i = 0; i < ARRAY_SIZE(regs); i++) {
		tlv320aic3104_emul_set_val(EMUL, 0, regs[i], UNTOUCHED);
	}

	zassert_equal(audio_codec_configure(CODEC, cfg), -ENOTSUP);

	for (size_t i = 0; i < ARRAY_SIZE(regs); i++) {
		zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, regs[i]), UNTOUCHED,
			      "R%u written by a refused configure()", regs[i]);
	}
}

ZTEST(tlv320_dai_configure, test_mode_i2s)
{
	struct audio_codec_cfg cfg = base_cfg();

	cfg.dai_type = AUDIO_DAI_TYPE_I2S;
	zassert_ok(audio_codec_configure(CODEC, &cfg));
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, R_ASI_CTRL_B), 0x00,
		      "I2S, 16-bit -> 00_00");
}

ZTEST(tlv320_dai_configure, test_mode_left_justified)
{
	struct audio_codec_cfg cfg = base_cfg();

	cfg.dai_type = AUDIO_DAI_TYPE_LEFT_JUSTIFIED;
	cfg.dai_cfg.i2s.format = I2S_FMT_DATA_FORMAT_LEFT_JUSTIFIED;
	cfg.dai_cfg.i2s.channels = 2;
	zassert_ok(audio_codec_configure(CODEC, &cfg));
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, R_ASI_CTRL_B), 0xC0,
		      "left justified -> 11_00");
}

ZTEST(tlv320_dai_configure, test_mode_right_justified)
{
	struct audio_codec_cfg cfg = base_cfg();

	cfg.dai_type = AUDIO_DAI_TYPE_RIGHT_JUSTIFIED;
	cfg.dai_cfg.i2s.format = I2S_FMT_DATA_FORMAT_RIGHT_JUSTIFIED;
	cfg.dai_cfg.i2s.channels = 2;
	zassert_ok(audio_codec_configure(CODEC, &cfg));
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, R_ASI_CTRL_B), 0x80,
		      "right justified -> 10_00");
}

ZTEST(tlv320_dai_configure, test_justified_format_needs_two_channels)
{
	static const uint8_t channels[] = {0, 1, 3, 4};
	struct audio_codec_cfg cfg = base_cfg();

	for (size_t i = 0; i < ARRAY_SIZE(channels); i++) {
		cfg.dai_cfg.i2s.channels = channels[i];

		cfg.dai_type = AUDIO_DAI_TYPE_LEFT_JUSTIFIED;
		cfg.dai_cfg.i2s.format = I2S_FMT_DATA_FORMAT_LEFT_JUSTIFIED;
		check_rejected(&cfg);

		cfg.dai_type = AUDIO_DAI_TYPE_RIGHT_JUSTIFIED;
		cfg.dai_cfg.i2s.format = I2S_FMT_DATA_FORMAT_RIGHT_JUSTIFIED;
		check_rejected(&cfg);
	}
}

ZTEST(tlv320_dai_configure, test_i2s_format_ignores_the_channel_count)
{
	struct audio_codec_cfg cfg = base_cfg();

	cfg.dai_cfg.i2s.channels = 1;
	zassert_ok(audio_codec_configure(CODEC, &cfg));
}

ZTEST(tlv320_dai_configure, test_pcm_rejected)
{
	struct audio_codec_cfg cfg = base_cfg();

	cfg.dai_type = AUDIO_DAI_TYPE_PCM;
	check_rejected(&cfg);
}

ZTEST(tlv320_dai_configure, test_unsupported_mode_rejected)
{
	struct audio_codec_cfg cfg = base_cfg();

	cfg.dai_type = AUDIO_DAI_TYPE_PCMA;
	check_rejected(&cfg);
}

ZTEST(tlv320_dai_configure, test_word_length_16)
{
	struct audio_codec_cfg cfg = base_cfg();

	cfg.dai_cfg.i2s.word_size = 16;
	zassert_ok(audio_codec_configure(CODEC, &cfg));
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, R_ASI_CTRL_B), 0x00,
		      "16-bit -> 00_00_00");
}

ZTEST(tlv320_dai_configure, test_word_length_20)
{
	struct audio_codec_cfg cfg = base_cfg();

	cfg.dai_cfg.i2s.word_size = 20;
	zassert_ok(audio_codec_configure(CODEC, &cfg));
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, R_ASI_CTRL_B), 0x10,
		      "20-bit -> 00_01_00");
}

ZTEST(tlv320_dai_configure, test_word_length_24)
{
	struct audio_codec_cfg cfg = base_cfg();

	cfg.dai_cfg.i2s.word_size = 24;
	zassert_ok(audio_codec_configure(CODEC, &cfg));
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, R_ASI_CTRL_B), 0x20,
		      "24-bit -> 00_10_00");
}

ZTEST(tlv320_dai_configure, test_word_length_32)
{
	struct audio_codec_cfg cfg = base_cfg();

	cfg.dai_cfg.i2s.word_size = 32;
	zassert_ok(audio_codec_configure(CODEC, &cfg));
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, R_ASI_CTRL_B), 0x30,
		      "32-bit -> 00_11_00");
}

ZTEST(tlv320_dai_configure, test_unsupported_word_length_rejected)
{
	struct audio_codec_cfg cfg = base_cfg();

	cfg.dai_cfg.i2s.word_size = 18;
	check_rejected(&cfg);
}

ZTEST(tlv320_dai_configure, test_clock_direction_codec_target)
{
	struct audio_codec_cfg cfg = base_cfg();

	cfg.dai_cfg.i2s.options = I2S_OPT_BIT_CLK_TARGET | I2S_OPT_FRAME_CLK_TARGET;
	zassert_ok(audio_codec_configure(CODEC, &cfg));
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, R_ASI_CTRL_A), ASI_CTRL_A_HIZ_DOUT,
		      "target options: codec takes BCLK+WCLK, D7=0, D6=0");
}

ZTEST(tlv320_dai_configure, test_clock_direction_codec_controller)
{
	struct audio_codec_cfg cfg = base_cfg();

	cfg.dai_cfg.i2s.options = I2S_OPT_BIT_CLK_CONTROLLER | I2S_OPT_FRAME_CLK_CONTROLLER;
	zassert_ok(audio_codec_configure(CODEC, &cfg));
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, R_ASI_CTRL_A),
		      ASI_CTRL_A_HIZ_DOUT | ASI_CTRL_A_BCLK_OUTPUT | ASI_CTRL_A_WCLK_OUTPUT |
			      ASI_CTRL_A_CLK_KEEP_ON,
		      "controller options: codec drives BCLK+WCLK, D7=1, D6=1, D4=1");
}

ZTEST(tlv320_dai_configure, test_clock_direction_codec_drives_bclk_only)
{
	struct audio_codec_cfg cfg = base_cfg();

	cfg.dai_cfg.i2s.options = I2S_OPT_BIT_CLK_CONTROLLER | I2S_OPT_FRAME_CLK_TARGET;
	zassert_ok(audio_codec_configure(CODEC, &cfg));
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, R_ASI_CTRL_A),
		      ASI_CTRL_A_HIZ_DOUT | ASI_CTRL_A_BCLK_OUTPUT | ASI_CTRL_A_CLK_KEEP_ON,
		      "codec drives BCLK, takes WCLK: D7=1, D6=0, D4=1");
}

ZTEST(tlv320_dai_configure, test_clock_direction_codec_drives_wclk_only)
{
	struct audio_codec_cfg cfg = base_cfg();

	cfg.dai_cfg.i2s.options = I2S_OPT_BIT_CLK_TARGET | I2S_OPT_FRAME_CLK_CONTROLLER;
	zassert_ok(audio_codec_configure(CODEC, &cfg));
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, R_ASI_CTRL_A),
		      ASI_CTRL_A_HIZ_DOUT | ASI_CTRL_A_WCLK_OUTPUT | ASI_CTRL_A_CLK_KEEP_ON,
		      "codec takes BCLK, drives WCLK: D7=0, D6=1, D4=1");
}

ZTEST(tlv320_dai_configure, test_capture_only_leaves_the_playback_path_off)
{
	struct audio_codec_cfg cfg = base_cfg();

	cfg.dai_route = AUDIO_ROUTE_CAPTURE;
	zassert_ok(audio_codec_configure(CODEC, &cfg));

	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, R_DAC_POWER), DAC_POWER_RESET,
		      "DACs stay powered down");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, R_HPLOUT_LEVEL), OUTPUT_LEVEL_RESET,
		      "HPLOUT stays powered down");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, R_HPROUT_LEVEL), OUTPUT_LEVEL_RESET,
		      "HPROUT stays powered down");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, R_ASI_CTRL_A),
		      ASI_CTRL_A_HIZ_DOUT | ASI_CTRL_A_BCLK_OUTPUT | ASI_CTRL_A_WCLK_OUTPUT |
			      ASI_CTRL_A_CLK_KEEP_ON,
		      "ASI still configured, clocks kept on");
}

ZTEST(tlv320_dai_configure, test_capture_only_keeps_the_clocks_on_after_stop)
{
	struct audio_codec_cfg cfg = base_cfg();

	cfg.dai_route = AUDIO_ROUTE_CAPTURE;
	zassert_ok(audio_codec_configure(CODEC, &cfg));
	zassert_ok(audio_codec_start(CODEC, AUDIO_DAI_DIR_RX));
	zassert_ok(audio_codec_stop(CODEC, AUDIO_DAI_DIR_RX));

	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, R_ASI_CTRL_A),
		      ASI_CTRL_A_HIZ_DOUT | ASI_CTRL_A_BCLK_OUTPUT | ASI_CTRL_A_WCLK_OUTPUT |
			      ASI_CTRL_A_CLK_KEEP_ON,
		      "stop() leaves the clocks on");
}

ZTEST(tlv320_dai_configure, test_bypass_route_rejected)
{
	struct audio_codec_cfg cfg = base_cfg();

	cfg.dai_route = AUDIO_ROUTE_BYPASS;
	check_rejected(&cfg);
}

ZTEST(tlv320_dai_configure, test_unsupported_i2s_format_rejected)
{
	static const i2s_fmt_t formats[] = {
		I2S_FMT_DATA_FORMAT_I2S | I2S_FMT_DATA_ORDER_LSB,
		I2S_FMT_DATA_FORMAT_I2S | I2S_FMT_BIT_CLK_INV,
		I2S_FMT_DATA_FORMAT_I2S | I2S_FMT_FRAME_CLK_INV,
		I2S_FMT_DATA_FORMAT_LEFT_JUSTIFIED,
	};

	for (size_t i = 0; i < ARRAY_SIZE(formats); i++) {
		struct audio_codec_cfg cfg = base_cfg();

		cfg.dai_cfg.i2s.format = formats[i];
		check_rejected(&cfg);
	}
}
