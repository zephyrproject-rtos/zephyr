/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/ztest.h>
#include <zephyr/device.h>
#include <zephyr/drivers/audio/tlv320aic3104.h>
#include <zephyr/drivers/emul.h>
#include <zephyr/audio/codec.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/drivers/i2c_emul.h>

#include "tlv320aic3104_emul.h"

#define CODEC DEVICE_DT_GET(DT_NODELABEL(tlv320aic3104_channel_mode))
#define EMUL  EMUL_DT_GET(DT_NODELABEL(tlv320aic3104_channel_mode))

#define NEVER_WRITTEN_PAGE 1U
#define NEVER_WRITTEN_REG  0x7FU

static void before_each(void *fixture)
{
	struct audio_codec_cfg cfg = {
		.mclk_freq = 12288000,
		.dai_type = AUDIO_DAI_TYPE_I2S,
		.dai_cfg.i2s.frame_clk_freq = 48000,
		.dai_cfg.i2s.word_size = 16,
		.dai_route = AUDIO_ROUTE_PLAYBACK_CAPTURE,
	};

	ARG_UNUSED(fixture);

	tlv320aic3104_emul_reset(EMUL);
	zassert_ok(audio_codec_configure(CODEC, &cfg));
}

ZTEST(tlv320_channel_mode, test_stereo_sets_datapath_0x0a)
{
	zassert_true(device_is_ready(CODEC));
	tlv320aic3104_emul_reset(EMUL);
	zassert_ok(audio_codec_route_output(CODEC, AUDIO_CHANNEL_ALL, TLV320AIC3104_OUTPUT_HP));
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, 0x07), 0x0A, "stereo datapath");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, 0x11), 0x0F, "stereo R17");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, 0x12), 0xF0, "stereo R18");
}

ZTEST(tlv320_channel_mode, test_mono_sets_datapath_0x1e)
{
	tlv320aic3104_emul_reset(EMUL);
	zassert_ok(audio_codec_route_output(CODEC, AUDIO_CHANNEL_FRONT_CENTER,
					    TLV320AIC3104_OUTPUT_HP));
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, 0x07), 0x1E, "mono datapath");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, 0x11), 0x44, "mono R17");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, 0x12), 0x44, "mono R18");
}

ZTEST(tlv320_channel_mode, test_capture_start_powers_adc_and_routes_line2)
{
	tlv320aic3104_emul_reset(EMUL);

	tlv320aic3104_emul_set_val(EMUL, 0, 0x13, 0x78);
	tlv320aic3104_emul_set_val(EMUL, 0, 0x16, 0x78);
	zassert_ok(audio_codec_route_output(CODEC, AUDIO_CHANNEL_ALL, TLV320AIC3104_OUTPUT_HP));
	zassert_ok(audio_codec_start(CODEC, AUDIO_DAI_DIR_RX));
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, 0x13), 0x7C, "Left-ADC powered (R19)");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, 0x16), 0x7C, "Right-ADC powered (R22)");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, 0x0F), 0x00,
		      "Left PGA 0dB unmuted (R15)");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, 0x10), 0x00,
		      "Right PGA 0dB unmuted (R16)");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, 0x11), 0x0F, "LINE2L->LADC (R17)");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, 0x12), 0xF0, "LINE2R->RADC (R18)");

	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, 0x19), 0x00,
		      "MICBIAS off by default (R25)");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, 0x0C), 0x00,
		      "ADC HPF disabled by default (R12)");
}

ZTEST(tlv320_channel_mode, test_channel_mode_preserves_clock_family_bit)
{

	tlv320aic3104_emul_reset(EMUL);
	tlv320aic3104_emul_set_val(EMUL, 0, 0x07, 0x80);

	zassert_ok(audio_codec_route_output(CODEC, AUDIO_CHANNEL_FRONT_CENTER,
					    TLV320AIC3104_OUTPUT_HP));
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, 0x07), 0x9E,
		      "family bit survives mono write");

	zassert_ok(audio_codec_route_output(CODEC, AUDIO_CHANNEL_ALL, TLV320AIC3104_OUTPUT_HP));
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, 0x07), 0x8A,
		      "family bit survives stereo write");
}

ZTEST(tlv320_channel_mode, test_capture_stop_powers_down_adc)
{
	tlv320aic3104_emul_reset(EMUL);

	tlv320aic3104_emul_set_val(EMUL, 0, 0x13, 0x78);
	tlv320aic3104_emul_set_val(EMUL, 0, 0x16, 0x78);
	zassert_ok(audio_codec_start(CODEC, AUDIO_DAI_DIR_RX));
	zassert_ok(audio_codec_stop(CODEC, AUDIO_DAI_DIR_RX));
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, 0x13), 0x78, "Left-ADC off (R19)");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, 0x16), 0x78, "Right-ADC off (R22)");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, 0x0F), 0x80, "Left PGA muted (R15)");
}

ZTEST(tlv320_channel_mode, test_route_input_line2_keeps_the_mono_mix)
{
	tlv320aic3104_emul_reset(EMUL);
	zassert_ok(audio_codec_route_output(CODEC, AUDIO_CHANNEL_FRONT_CENTER,
					    TLV320AIC3104_OUTPUT_HP));
	zassert_ok(audio_codec_start(CODEC, AUDIO_DAI_DIR_RX));

	zassert_ok(audio_codec_route_input(CODEC, AUDIO_CHANNEL_ALL, TLV320AIC3104_INPUT_LINE2));
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, 0x11), 0x44, "mono R17 kept");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, 0x12), 0x44, "mono R18 kept");

	zassert_ok(audio_codec_route_input(CODEC, AUDIO_CHANNEL_FRONT_LEFT,
					   TLV320AIC3104_INPUT_LINE2));
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, 0x11), 0x44, "mono R17 kept");
}

ZTEST(tlv320_channel_mode, test_failed_mode_switch_keeps_dac_and_adc_in_one_mode)
{
	uint8_t r7_mode;
	bool adc_mono;

	tlv320aic3104_emul_reset(EMUL);
	zassert_ok(audio_codec_route_output(CODEC, AUDIO_CHANNEL_ALL, TLV320AIC3104_OUTPUT_HP));

	tlv320aic3104_emul_fail_write_at(EMUL, 0, 0x12);
	zassert_equal(audio_codec_route_output(CODEC, AUDIO_CHANNEL_FRONT_CENTER,
					       TLV320AIC3104_OUTPUT_HP),
		      -EIO);

	tlv320aic3104_emul_fail_write_at(EMUL, NEVER_WRITTEN_PAGE, NEVER_WRITTEN_REG);
	zassert_ok(audio_codec_start(CODEC, AUDIO_DAI_DIR_RX));

	r7_mode = tlv320aic3104_emul_last_val(EMUL, 0, 0x07) & 0x1E;
	adc_mono = (tlv320aic3104_emul_last_val(EMUL, 0, 0x11) == 0x44) &&
		   (tlv320aic3104_emul_last_val(EMUL, 0, 0x12) == 0x44);
	zassert_equal(r7_mode == 0x1E, adc_mono, "R7 mode 0x%02x and LINE2 routing disagree",
		      r7_mode);
}

ZTEST(tlv320_channel_mode, test_failed_mode_switch_keeps_running_capture_in_the_old_mode)
{
	tlv320aic3104_emul_reset(EMUL);
	zassert_ok(audio_codec_route_output(CODEC, AUDIO_CHANNEL_ALL, TLV320AIC3104_OUTPUT_HP));
	zassert_ok(audio_codec_start(CODEC, AUDIO_DAI_DIR_RX));

	tlv320aic3104_emul_fail_write_at(EMUL, 0, 0x12);
	zassert_equal(audio_codec_route_output(CODEC, AUDIO_CHANNEL_FRONT_CENTER,
					       TLV320AIC3104_OUTPUT_HP),
		      -EIO);

	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, 0x07), 0x0A, "R7 back in stereo");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, 0x11), 0x0F, "R17 back in stereo");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, 0x12), 0xF0, "R18 still in stereo");
}

ZTEST_SUITE(tlv320_channel_mode, NULL, NULL, before_each, NULL, NULL);
