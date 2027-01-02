/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <zephyr/audio/codec.h>
#include <zephyr/device.h>
#include <zephyr/drivers/emul.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/ztest.h>

#include "tlv320aic3104_emul.h"

#define NODE  DT_NODELABEL(tlv320aic3104_no_reset_gpio)
#define CODEC DEVICE_DT_GET(NODE)
#define EMUL  EMUL_DT_GET(NODE)

#define REG_PAGE_SELECT         0x00U
#define REG_SOFT_RESET          0x01U
#define REG_ASI_CTRL_A          0x08U
#define REG_LINE1L_TO_LADC_CTRL 0x13U
#define REG_LINE1R_TO_RADC_CTRL 0x16U
#define REG_LEFT_DAC_VOL        0x2BU
#define REG_HPLOUT_LEVEL        0x33U
#define REG_STICKY_FLAGS        0x60U

#define ASI_CTRL_A_CLOCKS_OUT 0xF0U
#define ADC_POWER             0x04U
#define DAC_MUTED             0x80U
#define DAC_VOL_MINUS_25      0x19U
#define HPLOUT_POWERED        0x09U

static int configure(audio_route_t route)
{
	struct audio_codec_cfg cfg = {
		.mclk_freq = 12288000,
		.dai_type = AUDIO_DAI_TYPE_I2S,
		.dai_cfg.i2s.frame_clk_freq = 48000,
		.dai_cfg.i2s.word_size = 16,
		.dai_route = route,
	};

	return audio_codec_configure(CODEC, &cfg);
}

static int set_volume(int vol)
{
	audio_property_value_t val = {.vol = vol};

	return audio_codec_set_property(CODEC, AUDIO_PROPERTY_OUTPUT_VOLUME, AUDIO_CHANNEL_ALL,
					val);
}

static void *suite_setup(void)
{
	zassert_true(device_is_ready(CODEC), "init must not need the reset GPIO");
	return NULL;
}

static void before_each(void *fixture)
{
	audio_property_value_t unmute = {.mute = false};

	ARG_UNUSED(fixture);

	tlv320aic3104_emul_reset(EMUL);
	zassert_ok(audio_codec_set_property(CODEC, AUDIO_PROPERTY_OUTPUT_MUTE, AUDIO_CHANNEL_ALL,
					    unmute));
}

ZTEST_SUITE(tlv320_no_reset_gpio, NULL, suite_setup, before_each, NULL, NULL);

static void check_adc_power(uint8_t expected)
{
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, REG_LINE1L_TO_LADC_CTRL) & ADC_POWER,
		      expected, "left ADC power");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, REG_LINE1R_TO_RADC_CTRL) & ADC_POWER,
		      expected, "right ADC power");
}

ZTEST(tlv320_no_reset_gpio, test_configure_without_reset_gpio)
{
	zassert_ok(configure(AUDIO_ROUTE_PLAYBACK));
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, REG_ASI_CTRL_A), ASI_CTRL_A_CLOCKS_OUT,
		      "R8 must hold the configured clock roles");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, REG_HPLOUT_LEVEL), HPLOUT_POWERED,
		      "HPLOUT must be powered");
}

ZTEST(tlv320_no_reset_gpio, test_reconfigure_forgets_the_powered_outputs)
{
	zassert_ok(configure(AUDIO_ROUTE_PLAYBACK));
	zassert_ok(configure(AUDIO_ROUTE_CAPTURE));

	zassert_equal(audio_codec_start(CODEC, AUDIO_DAI_DIR_TX), -ENOTSUP,
		      "the reset powered the outputs down");
}

ZTEST(tlv320_no_reset_gpio, test_reconfigure_forgets_the_running_output)
{
	zassert_ok(set_volume(0));
	zassert_ok(configure(AUDIO_ROUTE_PLAYBACK));
	zassert_ok(audio_codec_start(CODEC, AUDIO_DAI_DIR_TX));
	zassert_ok(configure(AUDIO_ROUTE_PLAYBACK));

	zassert_ok(set_volume(-25));
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, REG_LEFT_DAC_VOL), DAC_MUTED,
		      "volume must not unmute an output that the reset stopped");
}

ZTEST(tlv320_no_reset_gpio, test_reconfigure_forgets_the_running_input)
{
	zassert_ok(configure(AUDIO_ROUTE_PLAYBACK_CAPTURE));
	zassert_ok(audio_codec_start(CODEC, AUDIO_DAI_DIR_RX));
	zassert_ok(configure(AUDIO_ROUTE_CAPTURE));

	zassert_equal(audio_codec_start(CODEC, AUDIO_DAI_DIR_TXRX), -ENOTSUP);
	check_adc_power(0U);
}

ZTEST(tlv320_no_reset_gpio, test_configure_selects_page_0_before_the_reset)
{
	zassert_ok(i2c_reg_write_byte(DEVICE_DT_GET(DT_BUS(NODE)), DT_REG_ADDR(NODE),
				      REG_PAGE_SELECT, 1U));

	zassert_ok(configure(AUDIO_ROUTE_PLAYBACK));
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, REG_ASI_CTRL_A), ASI_CTRL_A_CLOCKS_OUT,
		      "R8 must be written on page 0");
}

ZTEST(tlv320_no_reset_gpio, test_failed_soft_reset_keeps_the_running_paths)
{
	zassert_ok(set_volume(0));
	zassert_ok(configure(AUDIO_ROUTE_PLAYBACK_CAPTURE));
	zassert_ok(audio_codec_start(CODEC, AUDIO_DAI_DIR_TXRX));
	tlv320aic3104_emul_fail_write_at(EMUL, 0, REG_SOFT_RESET);
	zassert_equal(configure(AUDIO_ROUTE_PLAYBACK_CAPTURE), -EIO);

	zassert_ok(set_volume(-25));
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, REG_LEFT_DAC_VOL), DAC_VOL_MINUS_25,
		      "volume must reach an output that was not reset");

	zassert_ok(audio_codec_start(CODEC, AUDIO_DAI_DIR_TX),
		   "the outputs are still powered after a reset that failed");

	tlv320aic3104_emul_fail_read_at(EMUL, 0, REG_STICKY_FLAGS);
	zassert_equal(audio_codec_start(CODEC, AUDIO_DAI_DIR_TXRX), -EIO);
	check_adc_power(ADC_POWER);
}
