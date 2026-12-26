/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <zephyr/audio/codec.h>
#include <zephyr/device.h>
#include <zephyr/drivers/audio/tlv320aic3104.h>
#include <zephyr/drivers/emul.h>
#include <zephyr/ztest.h>

#include "tlv320aic3104_emul.h"

#define CODEC DEVICE_DT_GET(DT_NODELABEL(tlv320aic3104_pga_gain))
#define EMUL  EMUL_DT_GET(DT_NODELABEL(tlv320aic3104_pga_gain))

#define AIC3106      DEVICE_DT_GET(DT_NODELABEL(tlv320aic3106_default))
#define AIC3106_EMUL EMUL_DT_GET(DT_NODELABEL(tlv320aic3106_default))

/*
 * Input level codes (SLAS510G Tables 10-23 to 10-25, 10-28): 0 to 8 are 0 to -12 dB in steps of
 * 1.5 dB, 15 disconnects. R17/R18 hold the left pin in D7-D4 and the right pin in D3-D0, the
 * others the level in D6-D3.
 */
#define LEFT_ADC_PGA_GAIN  0x0FU
#define RIGHT_ADC_PGA_GAIN 0x10U
#define MIC2_LINE2_TO_LADC 0x11U
#define MIC2_LINE2_TO_RADC 0x12U
#define LINE1L_TO_LADC     0x13U
#define AIC3106_LINE2L     0x14U
#define LINE1R_TO_RADC     0x16U
#define AIC3106_LINE2R     0x17U
#define UNTOUCHED          0xA5U

static int set_volume(const struct device *dev, audio_channel_t channel, int vol)
{
	audio_property_value_t val = {.vol = vol};

	return audio_codec_set_property(dev, AUDIO_PROPERTY_INPUT_VOLUME, channel, val);
}

static int set_input_volume(audio_channel_t channel, int vol)
{
	return set_volume(CODEC, channel, vol);
}

static void check_reg(const struct emul *target, uint8_t reg, uint8_t expected)
{
	const uint8_t val = tlv320aic3104_emul_last_val(target, 0, reg);

	zassert_equal(val, expected, "R%u = 0x%02x, expected 0x%02x", reg, val, expected);
}

static void configure(const struct device *dev)
{
	struct audio_codec_cfg cfg = {
		.mclk_freq = 12288000,
		.dai_type = AUDIO_DAI_TYPE_I2S,
		.dai_cfg.i2s.frame_clk_freq = 48000,
		.dai_cfg.i2s.word_size = 16,
		.dai_route = AUDIO_ROUTE_PLAYBACK_CAPTURE,
	};

	zassert_ok(audio_codec_configure(dev, &cfg));
}

static void before_each(void *fixture)
{
	ARG_UNUSED(fixture);

	tlv320aic3104_emul_reset(EMUL);
	zassert_ok(audio_codec_route_output(CODEC, AUDIO_CHANNEL_ALL, TLV320AIC3104_OUTPUT_HP));
	zassert_ok(audio_codec_route_input(CODEC, AUDIO_CHANNEL_ALL, TLV320AIC3104_INPUT_LINE2));
	zassert_ok(set_input_volume(AUDIO_CHANNEL_ALL, 0));
	tlv320aic3104_emul_reset(EMUL);
}

ZTEST(tlv320_pga_gain, test_clamps_at_low_end)
{
	tlv320aic3104_emul_reset(EMUL);
	zassert_ok(set_input_volume(AUDIO_CHANNEL_ALL, -500));
	check_reg(EMUL, LEFT_ADC_PGA_GAIN, 0x00);
	check_reg(EMUL, RIGHT_ADC_PGA_GAIN, 0x00);
	check_reg(EMUL, MIC2_LINE2_TO_LADC, 0x8F);
	check_reg(EMUL, MIC2_LINE2_TO_RADC, 0xF8);
}

ZTEST(tlv320_pga_gain, test_clamps_at_high_end)
{
	tlv320aic3104_emul_reset(EMUL);

	zassert_ok(set_input_volume(AUDIO_CHANNEL_ALL, 900));
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, LEFT_ADC_PGA_GAIN), 0x77,
		      "clamped to 59.5 dB");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, RIGHT_ADC_PGA_GAIN), 0x77,
		      "clamped to 59.5 dB");
}

ZTEST(tlv320_pga_gain, test_mid_value_per_channel)
{
	tlv320aic3104_emul_reset(EMUL);
	tlv320aic3104_emul_set_val(EMUL, 0, RIGHT_ADC_PGA_GAIN, UNTOUCHED);

	zassert_ok(set_input_volume(AUDIO_CHANNEL_FRONT_LEFT, 300));
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, LEFT_ADC_PGA_GAIN), 0x3C, "left 30 dB");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, RIGHT_ADC_PGA_GAIN), UNTOUCHED,
		      "right untouched");

	tlv320aic3104_emul_reset(EMUL);
	tlv320aic3104_emul_set_val(EMUL, 0, LEFT_ADC_PGA_GAIN, UNTOUCHED);
	zassert_ok(set_input_volume(AUDIO_CHANNEL_FRONT_RIGHT, 300));
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, RIGHT_ADC_PGA_GAIN), 0x3C,
		      "right 30 dB");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, LEFT_ADC_PGA_GAIN), UNTOUCHED,
		      "left untouched");
}

ZTEST(tlv320_pga_gain, test_unsupported_channel_writes_nothing)
{
	tlv320aic3104_emul_reset(EMUL);
	tlv320aic3104_emul_set_val(EMUL, 0, LEFT_ADC_PGA_GAIN, UNTOUCHED);
	tlv320aic3104_emul_set_val(EMUL, 0, RIGHT_ADC_PGA_GAIN, UNTOUCHED);
	zassert_equal(set_input_volume(AUDIO_CHANNEL_LFE, 300), -ENOTSUP);
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, LEFT_ADC_PGA_GAIN), UNTOUCHED,
		      "no write on rejection");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, RIGHT_ADC_PGA_GAIN), UNTOUCHED,
		      "no write on rejection");
}

ZTEST(tlv320_pga_gain, test_attenuation_keeps_half_db_steps)
{
	static const struct {
		int vol;
		uint8_t level;
		uint8_t pga;
	} cases[] = {
		{0, 0, 0},   {-1, 1, 2},  {-5, 1, 2},  {-10, 1, 1},  {-15, 1, 0},
		{-20, 2, 2}, {-60, 4, 0}, {-65, 5, 2}, {-119, 8, 0}, {-120, 8, 0},
	};

	for (size_t i = 0; i < ARRAY_SIZE(cases); i++) {
		zassert_ok(set_input_volume(AUDIO_CHANNEL_ALL, cases[i].vol));
		check_reg(EMUL, LEFT_ADC_PGA_GAIN, cases[i].pga);
		check_reg(EMUL, RIGHT_ADC_PGA_GAIN, cases[i].pga);
		check_reg(EMUL, MIC2_LINE2_TO_LADC, (uint8_t)((cases[i].level << 4) | 0x0F));
		check_reg(EMUL, MIC2_LINE2_TO_RADC, (uint8_t)(0xF0 | cases[i].level));
	}
}

ZTEST(tlv320_pga_gain, test_attenuation_on_line1)
{
	zassert_ok(audio_codec_route_input(CODEC, AUDIO_CHANNEL_ALL, TLV320AIC3104_INPUT_LINE1));
	zassert_ok(set_input_volume(AUDIO_CHANNEL_ALL, -120));

	check_reg(EMUL, LINE1L_TO_LADC, 0x40);
	check_reg(EMUL, LINE1R_TO_RADC, 0x40);
	check_reg(EMUL, MIC2_LINE2_TO_LADC, 0xFF);
	check_reg(EMUL, MIC2_LINE2_TO_RADC, 0xFF);
}

ZTEST(tlv320_pga_gain, test_attenuation_on_the_aic3106_line2)
{
	tlv320aic3104_emul_reset(AIC3106_EMUL);
	zassert_ok(audio_codec_route_input(AIC3106, AUDIO_CHANNEL_ALL, TLV320AIC3106_INPUT_LINE2));
	zassert_ok(set_volume(AIC3106, AUDIO_CHANNEL_ALL, -15));

	check_reg(AIC3106_EMUL, AIC3106_LINE2L, 0x08);
	check_reg(AIC3106_EMUL, AIC3106_LINE2R, 0x08);

	zassert_ok(set_volume(AIC3106, AUDIO_CHANNEL_ALL, 0));
}

ZTEST(tlv320_pga_gain, test_attenuation_per_channel)
{
	tlv320aic3104_emul_set_val(EMUL, 0, MIC2_LINE2_TO_RADC, UNTOUCHED);
	zassert_ok(set_input_volume(AUDIO_CHANNEL_FRONT_LEFT, -30));

	check_reg(EMUL, MIC2_LINE2_TO_LADC, 0x2F);
	check_reg(EMUL, MIC2_LINE2_TO_RADC, UNTOUCHED);
}

ZTEST(tlv320_pga_gain, test_mono_mix_ends_at_6_db_below_its_own_level)
{
	zassert_ok(audio_codec_route_output(CODEC, AUDIO_CHANNEL_FRONT_CENTER,
					    TLV320AIC3104_OUTPUT_HP));
	check_reg(EMUL, MIC2_LINE2_TO_LADC, 0x44);

	zassert_ok(set_input_volume(AUDIO_CHANNEL_ALL, -30));
	check_reg(EMUL, MIC2_LINE2_TO_LADC, 0x66);
	check_reg(EMUL, MIC2_LINE2_TO_RADC, 0x66);

	zassert_ok(set_input_volume(AUDIO_CHANNEL_ALL, -120));
	check_reg(EMUL, MIC2_LINE2_TO_LADC, 0x88);
	check_reg(EMUL, MIC2_LINE2_TO_RADC, 0x88);

	zassert_ok(audio_codec_route_output(CODEC, AUDIO_CHANNEL_ALL, TLV320AIC3104_OUTPUT_HP));
	check_reg(EMUL, MIC2_LINE2_TO_LADC, 0x8F);
	check_reg(EMUL, MIC2_LINE2_TO_RADC, 0xF8);
}

ZTEST(tlv320_pga_gain, test_attenuation_kept_over_reroute_and_reconfigure)
{
	zassert_ok(set_input_volume(AUDIO_CHANNEL_ALL, -45));
	zassert_ok(audio_codec_route_input(CODEC, AUDIO_CHANNEL_ALL, TLV320AIC3104_INPUT_LINE1));
	check_reg(EMUL, LINE1L_TO_LADC, 0x18);
	check_reg(EMUL, LINE1R_TO_RADC, 0x18);

	configure(CODEC);
	check_reg(EMUL, LINE1L_TO_LADC, 0x18);
	check_reg(EMUL, LINE1R_TO_RADC, 0x18);

	zassert_ok(audio_codec_route_input(CODEC, AUDIO_CHANNEL_ALL, TLV320AIC3104_INPUT_LINE2));
	check_reg(EMUL, MIC2_LINE2_TO_LADC, 0x3F);
	check_reg(EMUL, MIC2_LINE2_TO_RADC, 0xF3);
}

ZTEST(tlv320_pga_gain, test_change_passes_through_the_quieter_state)
{
	zassert_ok(set_input_volume(AUDIO_CHANNEL_ALL, -5));
	zassert_true(tlv320aic3104_emul_write_seq(EMUL, MIC2_LINE2_TO_LADC) <
			     tlv320aic3104_emul_write_seq(EMUL, LEFT_ADC_PGA_GAIN),
		     "going down, the input level comes first");

	zassert_ok(set_input_volume(AUDIO_CHANNEL_ALL, 0));
	zassert_true(tlv320aic3104_emul_write_seq(EMUL, LEFT_ADC_PGA_GAIN) <
			     tlv320aic3104_emul_write_seq(EMUL, MIC2_LINE2_TO_LADC),
		     "going up, the PGA comes first");
}

ZTEST(tlv320_pga_gain, test_failed_level_write_is_returned)
{
	tlv320aic3104_emul_fail_next_write_at(EMUL, 0, MIC2_LINE2_TO_LADC);
	zassert_equal(set_input_volume(AUDIO_CHANNEL_ALL, -30), -EIO);
}

ZTEST_SUITE(tlv320_pga_gain, NULL, NULL, before_each, NULL, NULL);
