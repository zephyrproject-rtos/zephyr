/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <zephyr/ztest.h>
#include <zephyr/device.h>
#include <zephyr/drivers/audio/tlv320aic3104.h>
#include <zephyr/drivers/emul.h>
#include <zephyr/audio/codec.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/drivers/i2c_emul.h>

#include "tlv320aic3104_emul.h"

#define CODEC DEVICE_DT_GET(DT_NODELABEL(tlv320aic3104_route_input))
#define EMUL  EMUL_DT_GET(DT_NODELABEL(tlv320aic3104_route_input))

#define MIC2_LINE2_TO_LADC  0x11U
#define MIC2_LINE2_TO_RADC  0x12U
#define LINE1L_TO_LADC_CTRL 0x13U
#define LINE1R_TO_RADC_CTRL 0x16U
/* MIC1L to right ADC, level in D6-D3 as LINE1 (SLAS510G Table 10-30) */
#define MIC1L_TO_RADC_CTRL  0x18U
#define UNTOUCHED           0xA5U
#define NEVER_WRITTEN_PAGE  1U
#define NEVER_WRITTEN_REG   0x7FU

static void before_each(void *fixture)
{
	ARG_UNUSED(fixture);

	tlv320aic3104_emul_reset(EMUL);
	zassert_ok(audio_codec_route_input(CODEC, AUDIO_CHANNEL_ALL, TLV320AIC3104_INPUT_LINE2));
}

ZTEST(tlv320_route_input, test_line2_front_left)
{
	tlv320aic3104_emul_reset(EMUL);
	tlv320aic3104_emul_set_val(EMUL, 0, MIC2_LINE2_TO_RADC, UNTOUCHED);
	tlv320aic3104_emul_set_val(EMUL, 0, LINE1R_TO_RADC_CTRL, UNTOUCHED);
	zassert_ok(audio_codec_route_input(CODEC, AUDIO_CHANNEL_FRONT_LEFT,
					   TLV320AIC3104_INPUT_LINE2));
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, MIC2_LINE2_TO_LADC), 0x0F,
		      "LINE2L->LADC 0dB");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, LINE1L_TO_LADC_CTRL), 0x78,
		      "LINE1L disconnected");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, MIC2_LINE2_TO_RADC), UNTOUCHED,
		      "right untouched");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, LINE1R_TO_RADC_CTRL), UNTOUCHED,
		      "right untouched");
}

ZTEST(tlv320_route_input, test_line1_front_right)
{
	tlv320aic3104_emul_reset(EMUL);
	tlv320aic3104_emul_set_val(EMUL, 0, MIC2_LINE2_TO_LADC, UNTOUCHED);
	tlv320aic3104_emul_set_val(EMUL, 0, LINE1L_TO_LADC_CTRL, UNTOUCHED);
	zassert_ok(audio_codec_route_input(CODEC, AUDIO_CHANNEL_FRONT_RIGHT,
					   TLV320AIC3104_INPUT_LINE1));
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, MIC2_LINE2_TO_RADC), 0xFF,
		      "LINE2 fully disconnected");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, LINE1R_TO_RADC_CTRL), 0x00,
		      "LINE1R connected 0dB");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, MIC2_LINE2_TO_LADC), UNTOUCHED,
		      "left untouched");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, LINE1L_TO_LADC_CTRL), UNTOUCHED,
		      "left untouched");
}

ZTEST(tlv320_route_input, test_line2_all)
{
	tlv320aic3104_emul_reset(EMUL);
	zassert_ok(audio_codec_route_input(CODEC, AUDIO_CHANNEL_ALL, TLV320AIC3104_INPUT_LINE2));
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, MIC2_LINE2_TO_LADC), 0x0F,
		      "LINE2L->LADC 0dB");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, MIC2_LINE2_TO_RADC), 0xF0,
		      "LINE2R->RADC 0dB");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, LINE1L_TO_LADC_CTRL), 0x78,
		      "LINE1L disconnected");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, LINE1R_TO_RADC_CTRL), 0x78,
		      "LINE1R disconnected");
}

ZTEST(tlv320_route_input, test_line1_all)
{
	tlv320aic3104_emul_reset(EMUL);
	zassert_ok(audio_codec_route_input(CODEC, AUDIO_CHANNEL_ALL, TLV320AIC3104_INPUT_LINE1));
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, MIC2_LINE2_TO_LADC), 0xFF,
		      "LINE2 disconnected");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, MIC2_LINE2_TO_RADC), 0xFF,
		      "LINE2 disconnected");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, LINE1L_TO_LADC_CTRL), 0x00,
		      "LINE1L connected 0dB");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, LINE1R_TO_RADC_CTRL), 0x00,
		      "LINE1R connected 0dB");
}

ZTEST(tlv320_route_input, test_unsupported_channel_writes_nothing)
{
	tlv320aic3104_emul_reset(EMUL);
	tlv320aic3104_emul_set_val(EMUL, 0, MIC2_LINE2_TO_LADC, UNTOUCHED);
	tlv320aic3104_emul_set_val(EMUL, 0, MIC2_LINE2_TO_RADC, UNTOUCHED);
	tlv320aic3104_emul_set_val(EMUL, 0, LINE1L_TO_LADC_CTRL, UNTOUCHED);
	tlv320aic3104_emul_set_val(EMUL, 0, LINE1R_TO_RADC_CTRL, UNTOUCHED);
	zassert_equal(audio_codec_route_input(CODEC, AUDIO_CHANNEL_LFE, TLV320AIC3104_INPUT_LINE2),
		      -ENOTSUP);
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, MIC2_LINE2_TO_LADC), UNTOUCHED,
		      "no write on rejection");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, MIC2_LINE2_TO_RADC), UNTOUCHED,
		      "no write on rejection");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, LINE1L_TO_LADC_CTRL), UNTOUCHED,
		      "no write on rejection");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, LINE1R_TO_RADC_CTRL), UNTOUCHED,
		      "no write on rejection");
}

ZTEST(tlv320_route_input, test_unsupported_input_writes_nothing)
{
	tlv320aic3104_emul_reset(EMUL);
	tlv320aic3104_emul_set_val(EMUL, 0, MIC2_LINE2_TO_LADC, UNTOUCHED);
	tlv320aic3104_emul_set_val(EMUL, 0, LINE1L_TO_LADC_CTRL, UNTOUCHED);
	zassert_equal(audio_codec_route_input(CODEC, AUDIO_CHANNEL_FRONT_LEFT, 99), -ENOTSUP);
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, MIC2_LINE2_TO_LADC), UNTOUCHED,
		      "no write on rejection");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, LINE1L_TO_LADC_CTRL), UNTOUCHED,
		      "no write on rejection");
}

ZTEST(tlv320_route_input, test_start_after_route_keeps_line1_connected)
{
	struct audio_codec_cfg cfg = {
		.mclk_freq = 12288000,
		.dai_type = AUDIO_DAI_TYPE_I2S,
		.dai_cfg.i2s.frame_clk_freq = 48000,
		.dai_cfg.i2s.word_size = 16,
		.dai_route = AUDIO_ROUTE_PLAYBACK_CAPTURE,
	};

	tlv320aic3104_emul_reset(EMUL);
	zassert_ok(audio_codec_configure(CODEC, &cfg));
	zassert_ok(audio_codec_route_input(CODEC, AUDIO_CHANNEL_ALL, TLV320AIC3104_INPUT_LINE1));
	zassert_ok(audio_codec_start(CODEC, AUDIO_DAI_DIR_RX));

	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, LINE1L_TO_LADC_CTRL), 0x04,
		      "LINE1L still connected after start");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, LINE1R_TO_RADC_CTRL), 0x04,
		      "LINE1R still connected after start");
}

ZTEST(tlv320_route_input, test_start_without_route_leaves_line1_disconnected)
{
	struct audio_codec_cfg cfg = {
		.mclk_freq = 12288000,
		.dai_type = AUDIO_DAI_TYPE_I2S,
		.dai_cfg.i2s.frame_clk_freq = 48000,
		.dai_cfg.i2s.word_size = 16,
		.dai_route = AUDIO_ROUTE_PLAYBACK_CAPTURE,
	};

	tlv320aic3104_emul_reset(EMUL);
	zassert_ok(audio_codec_configure(CODEC, &cfg));
	zassert_ok(audio_codec_start(CODEC, AUDIO_DAI_DIR_RX));

	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, LINE1L_TO_LADC_CTRL), 0x7C,
		      "LINE1L disconnected, channel powered");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, LINE1R_TO_RADC_CTRL), 0x7C,
		      "LINE1R disconnected, channel powered");
}

ZTEST(tlv320_route_input, test_start_after_line1_route_keeps_line2_disconnected)
{
	struct audio_codec_cfg cfg = {
		.mclk_freq = 12288000,
		.dai_type = AUDIO_DAI_TYPE_I2S,
		.dai_cfg.i2s.frame_clk_freq = 48000,
		.dai_cfg.i2s.word_size = 16,
		.dai_route = AUDIO_ROUTE_PLAYBACK_CAPTURE,
	};

	tlv320aic3104_emul_reset(EMUL);
	zassert_ok(audio_codec_configure(CODEC, &cfg));
	zassert_ok(audio_codec_route_input(CODEC, AUDIO_CHANNEL_FRONT_LEFT,
					   TLV320AIC3104_INPUT_LINE1));
	zassert_ok(audio_codec_start(CODEC, AUDIO_DAI_DIR_RX));

	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, MIC2_LINE2_TO_LADC), 0xFF,
		      "LINE2 stays off the left ADC");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, MIC2_LINE2_TO_RADC), 0xF0,
		      "right ADC keeps LINE2R");
}

ZTEST(tlv320_route_input, test_mono_switch_after_line1_route_keeps_line2_disconnected)
{
	struct audio_codec_cfg cfg = {
		.mclk_freq = 12288000,
		.dai_type = AUDIO_DAI_TYPE_I2S,
		.dai_cfg.i2s.frame_clk_freq = 48000,
		.dai_cfg.i2s.word_size = 16,
		.dai_route = AUDIO_ROUTE_PLAYBACK_CAPTURE,
	};
	uint8_t ladc;
	uint8_t radc;

	tlv320aic3104_emul_reset(EMUL);
	zassert_ok(audio_codec_configure(CODEC, &cfg));
	zassert_ok(audio_codec_route_input(CODEC, AUDIO_CHANNEL_ALL, TLV320AIC3104_INPUT_LINE1));
	zassert_ok(audio_codec_route_output(CODEC, AUDIO_CHANNEL_FRONT_CENTER,
					    TLV320AIC3104_OUTPUT_HP));
	ladc = tlv320aic3104_emul_last_val(EMUL, 0, MIC2_LINE2_TO_LADC);
	radc = tlv320aic3104_emul_last_val(EMUL, 0, MIC2_LINE2_TO_RADC);
	zassert_ok(audio_codec_route_output(CODEC, AUDIO_CHANNEL_ALL, TLV320AIC3104_OUTPUT_HP));

	zassert_equal(ladc, 0xFFU, "mono: LINE2 stays off the left ADC");
	zassert_equal(radc, 0xFFU, "mono: LINE2 stays off the right ADC");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, MIC2_LINE2_TO_LADC), 0xFFU,
		      "stereo: LINE2 stays off the left ADC");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, MIC2_LINE2_TO_RADC), 0xFFU,
		      "stereo: LINE2 stays off the right ADC");
}

ZTEST(tlv320_route_input, test_reconfigure_keeps_the_input_route)
{
	struct audio_codec_cfg cfg = {
		.mclk_freq = 12288000,
		.dai_type = AUDIO_DAI_TYPE_I2S,
		.dai_cfg.i2s.frame_clk_freq = 48000,
		.dai_cfg.i2s.word_size = 16,
		.dai_route = AUDIO_ROUTE_PLAYBACK_CAPTURE,
	};

	tlv320aic3104_emul_reset(EMUL);
	zassert_ok(audio_codec_configure(CODEC, &cfg));
	zassert_ok(audio_codec_route_input(CODEC, AUDIO_CHANNEL_ALL, TLV320AIC3104_INPUT_LINE1));
	zassert_ok(audio_codec_configure(CODEC, &cfg));

	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, MIC2_LINE2_TO_LADC), 0xFF,
		      "LINE2 stays off the left ADC");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, MIC2_LINE2_TO_RADC), 0xFF,
		      "LINE2 stays off the right ADC");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, LINE1L_TO_LADC_CTRL), 0x00,
		      "LINE1L still connected");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, LINE1R_TO_RADC_CTRL), 0x00,
		      "LINE1R still connected");
}

ZTEST(tlv320_route_input, test_line1_to_line2_disconnects_line1)
{
	tlv320aic3104_emul_reset(EMUL);
	zassert_ok(audio_codec_route_input(CODEC, AUDIO_CHANNEL_ALL, TLV320AIC3104_INPUT_LINE1));
	zassert_ok(audio_codec_route_input(CODEC, AUDIO_CHANNEL_ALL, TLV320AIC3104_INPUT_LINE2));

	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, LINE1L_TO_LADC_CTRL), 0x78,
		      "LINE1L disconnected");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, LINE1R_TO_RADC_CTRL), 0x78,
		      "LINE1R disconnected");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, MIC2_LINE2_TO_LADC), 0x0F,
		      "LINE2L->LADC 0dB");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, MIC2_LINE2_TO_RADC), 0xF0,
		      "LINE2R->RADC 0dB");
}

ZTEST(tlv320_route_input, test_failed_switch_never_sums_both_inputs)
{
	tlv320aic3104_emul_reset(EMUL);
	zassert_ok(audio_codec_route_input(CODEC, AUDIO_CHANNEL_ALL, TLV320AIC3104_INPUT_LINE1));
	tlv320aic3104_emul_fail_write_at(EMUL, 0, LINE1L_TO_LADC_CTRL);
	zassert_equal(
		audio_codec_route_input(CODEC, AUDIO_CHANNEL_FRONT_LEFT, TLV320AIC3104_INPUT_LINE2),
		-EIO);

	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, MIC2_LINE2_TO_LADC), 0xFF,
		      "LINE2 must stay off while LINE1 is still connected");
}

static struct audio_codec_cfg s_cfg = {
	.mclk_freq = 12288000,
	.dai_type = AUDIO_DAI_TYPE_I2S,
	.dai_cfg.i2s.frame_clk_freq = 48000,
	.dai_cfg.i2s.word_size = 16,
	.dai_route = AUDIO_ROUTE_PLAYBACK_CAPTURE,
};

static void run_capture_on_line1(void)
{
	tlv320aic3104_emul_reset(EMUL);
	zassert_ok(audio_codec_configure(CODEC, &s_cfg));
	zassert_ok(audio_codec_route_input(CODEC, AUDIO_CHANNEL_ALL, TLV320AIC3104_INPUT_LINE1));
	zassert_ok(audio_codec_start(CODEC, AUDIO_DAI_DIR_RX));
}

ZTEST(tlv320_route_input, test_failed_switch_reconnects_the_old_input)
{
	run_capture_on_line1();
	tlv320aic3104_emul_fail_next_write_at(EMUL, 0, MIC2_LINE2_TO_RADC);
	zassert_equal(audio_codec_route_input(CODEC, AUDIO_CHANNEL_ALL, TLV320AIC3104_INPUT_LINE2),
		      -EIO);

	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, LINE1R_TO_RADC_CTRL), 0x04,
		      "LINE1R must be connected again after the failed switch");
}

ZTEST(tlv320_route_input, test_start_reconnects_an_input_lost_by_a_failed_switch)
{
	/* The fault outlasts the call, so the switch cannot put LINE1 back */
	run_capture_on_line1();
	tlv320aic3104_emul_fail_write_at(EMUL, 0, MIC2_LINE2_TO_LADC);
	zassert_equal(audio_codec_route_input(CODEC, AUDIO_CHANNEL_ALL, TLV320AIC3104_INPUT_LINE2),
		      -EIO);
	tlv320aic3104_emul_fail_write_at(EMUL, NEVER_WRITTEN_PAGE, NEVER_WRITTEN_REG);
	zassert_ok(audio_codec_stop(CODEC, AUDIO_DAI_DIR_RX));
	zassert_ok(audio_codec_start(CODEC, AUDIO_DAI_DIR_RX));

	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, LINE1L_TO_LADC_CTRL), 0x04,
		      "a started capture must have its input connected");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, MIC2_LINE2_TO_LADC), 0xFF,
		      "LINE2 stays off");
}

static void check_reg(uint8_t reg, uint8_t expected)
{
	const uint8_t val = tlv320aic3104_emul_last_val(EMUL, 0, reg);

	zassert_equal(val, expected, "R%u = 0x%02x, expected 0x%02x", reg, val, expected);
}

ZTEST(tlv320_route_input, test_mic1l_all)
{
	zassert_ok(audio_codec_route_input(CODEC, AUDIO_CHANNEL_ALL, TLV320AIC3104_INPUT_MIC1L));

	check_reg(LINE1L_TO_LADC_CTRL, 0x00);
	check_reg(MIC2_LINE2_TO_LADC, 0xFF);
	check_reg(MIC1L_TO_RADC_CTRL, 0x00);
	check_reg(LINE1R_TO_RADC_CTRL, 0x78);
	check_reg(MIC2_LINE2_TO_RADC, 0xFF);
}

ZTEST(tlv320_route_input, test_mic1l_right_leaves_the_left_alone)
{
	tlv320aic3104_emul_set_val(EMUL, 0, MIC2_LINE2_TO_LADC, UNTOUCHED);
	tlv320aic3104_emul_set_val(EMUL, 0, LINE1L_TO_LADC_CTRL, UNTOUCHED);
	zassert_ok(audio_codec_route_input(CODEC, AUDIO_CHANNEL_FRONT_RIGHT,
					   TLV320AIC3104_INPUT_MIC1L));

	check_reg(MIC2_LINE2_TO_LADC, UNTOUCHED);
	check_reg(LINE1L_TO_LADC_CTRL, UNTOUCHED);
	check_reg(MIC1L_TO_RADC_CTRL, 0x00);
	check_reg(MIC2_LINE2_TO_RADC, 0xFF);
}

ZTEST(tlv320_route_input, test_leaving_mic1l_disconnects_it_first)
{
	static const uint8_t inputs[] = {TLV320AIC3104_INPUT_LINE1, TLV320AIC3104_INPUT_LINE2};
	static const uint8_t regs[] = {LINE1R_TO_RADC_CTRL, MIC2_LINE2_TO_RADC};

	for (size_t i = 0; i < ARRAY_SIZE(inputs); i++) {
		zassert_ok(audio_codec_route_input(CODEC, AUDIO_CHANNEL_ALL,
						   TLV320AIC3104_INPUT_MIC1L));
		zassert_ok(audio_codec_route_input(CODEC, AUDIO_CHANNEL_ALL, inputs[i]));

		check_reg(MIC1L_TO_RADC_CTRL, 0x78);
		zassert_true(tlv320aic3104_emul_write_seq(EMUL, MIC1L_TO_RADC_CTRL) <
				     tlv320aic3104_emul_write_seq(EMUL, regs[i]),
			     "MIC1L must go before input %u connects", inputs[i]);
	}
}

ZTEST(tlv320_route_input, test_failed_mic1l_switch_reconnects_the_old_input)
{
	tlv320aic3104_emul_fail_next_write_at(EMUL, 0, MIC1L_TO_RADC_CTRL);
	zassert_equal(audio_codec_route_input(CODEC, AUDIO_CHANNEL_FRONT_RIGHT,
					      TLV320AIC3104_INPUT_MIC1L),
		      -EIO);

	check_reg(MIC2_LINE2_TO_RADC, 0xF0);
	check_reg(MIC1L_TO_RADC_CTRL, 0x78);
}

ZTEST(tlv320_route_input, test_reconfigure_and_start_keep_mic1l)
{
	run_capture_on_line1();
	zassert_ok(audio_codec_route_input(CODEC, AUDIO_CHANNEL_ALL, TLV320AIC3104_INPUT_MIC1L));
	zassert_ok(audio_codec_configure(CODEC, &s_cfg));
	zassert_ok(audio_codec_start(CODEC, AUDIO_DAI_DIR_RX));

	check_reg(LINE1L_TO_LADC_CTRL, 0x04);
	check_reg(MIC1L_TO_RADC_CTRL, 0x00);
	check_reg(LINE1R_TO_RADC_CTRL, 0x7C);
}

ZTEST(tlv320_route_input, test_attenuation_applies_to_mic1l)
{
	audio_property_value_t val = {.vol = -30};

	zassert_ok(audio_codec_route_input(CODEC, AUDIO_CHANNEL_ALL, TLV320AIC3104_INPUT_MIC1L));
	zassert_ok(audio_codec_set_property(CODEC, AUDIO_PROPERTY_INPUT_VOLUME, AUDIO_CHANNEL_ALL,
					    val));
	check_reg(LINE1L_TO_LADC_CTRL, 0x10);
	check_reg(MIC1L_TO_RADC_CTRL, 0x10);

	val.vol = 0;
	zassert_ok(audio_codec_set_property(CODEC, AUDIO_PROPERTY_INPUT_VOLUME, AUDIO_CHANNEL_ALL,
					    val));
}

ZTEST_SUITE(tlv320_route_input, NULL, NULL, before_each, NULL, NULL);
