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
#include <zephyr/kernel.h>

#include "tlv320aic3104_emul.h"

#define CODEC DEVICE_DT_GET(DT_NODELABEL(tlv320aic3104_init_properties))
#define EMUL  EMUL_DT_GET(DT_NODELABEL(tlv320aic3104_init_properties))

#define LEFT_ADC_PGA_GAIN  0x0FU
#define RIGHT_ADC_PGA_GAIN 0x10U

#define MICBIAS_CTRL 0x19U

#define CODEC_FILTER 0x0CU

#define HEADSET_DETECT_B 0x0EU

#define HP_OUTPUT_STAGE 0x28U

/* Two 1 ms sleeps, each up to 20 ms at the 100 Hz tick of native_sim, plus a margin */
#define CONFIGURE_MAX_MS 50

static struct audio_codec_cfg s_cfg = {
	.mclk_freq = 12288000,
	.dai_type = AUDIO_DAI_TYPE_I2S,
	.dai_cfg.i2s.frame_clk_freq = 48000,
	.dai_cfg.i2s.word_size = 16,
	.dai_route = AUDIO_ROUTE_PLAYBACK_CAPTURE,
};

ZTEST(tlv320_init_properties, test_micbias_and_hpf_applied_on_rx_start)
{
	tlv320aic3104_emul_reset(EMUL);
	zassert_ok(audio_codec_configure(CODEC, &s_cfg));

	zassert_ok(audio_codec_start(CODEC, AUDIO_DAI_DIR_RX));

	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, MICBIAS_CTRL), 0x80, "MICBIAS 2.5V");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, CODEC_FILTER), 0xF0,
		      "HPF code 3 both channels");
}

ZTEST(tlv320_init_properties, test_micbias_follows_the_board_on_line1)
{
	tlv320aic3104_emul_reset(EMUL);
	zassert_ok(audio_codec_configure(CODEC, &s_cfg));
	zassert_ok(audio_codec_route_input(CODEC, AUDIO_CHANNEL_ALL, TLV320AIC3104_INPUT_LINE1));
	zassert_ok(audio_codec_start(CODEC, AUDIO_DAI_DIR_RX));

	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, MICBIAS_CTRL), 0x80,
		      "a microphone on LINE1 needs the bias too");
	zassert_ok(audio_codec_route_input(CODEC, AUDIO_CHANNEL_ALL, TLV320AIC3104_INPUT_LINE2));
}

ZTEST(tlv320_init_properties, test_boot_gain_until_the_application_sets_another)
{
	audio_property_value_t vol = {.vol = 100};

	tlv320aic3104_emul_reset(EMUL);
	zassert_ok(audio_codec_configure(CODEC, &s_cfg));
	zassert_ok(audio_codec_start(CODEC, AUDIO_DAI_DIR_RX));
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, LEFT_ADC_PGA_GAIN), 41, "20.5 dB");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, RIGHT_ADC_PGA_GAIN), 41, "20.5 dB");

	zassert_ok(audio_codec_set_property(CODEC, AUDIO_PROPERTY_INPUT_VOLUME, AUDIO_CHANNEL_ALL,
					    vol));
	zassert_ok(audio_codec_configure(CODEC, &s_cfg));
	zassert_ok(audio_codec_start(CODEC, AUDIO_DAI_DIR_RX));
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, LEFT_ADC_PGA_GAIN), 20, "10 dB");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, RIGHT_ADC_PGA_GAIN), 20, "10 dB");
}

ZTEST(tlv320_init_properties, test_ac_coupled_output_without_hprcom_vcm)
{
	tlv320aic3104_emul_reset(EMUL);

	zassert_ok(audio_codec_configure(CODEC, &s_cfg));

	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, HEADSET_DETECT_B), 0x80,
		      "R14 ac-coupled, no stereo differential configuration");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, HP_OUTPUT_STAGE), 0x40,
		      "R40 output common mode 1.5 V from ai3x-ocmv");
}

ZTEST(tlv320_init_properties, test_rx_stop_powers_down_micbias)
{
	tlv320aic3104_emul_reset(EMUL);
	zassert_ok(audio_codec_configure(CODEC, &s_cfg));

	zassert_ok(audio_codec_start(CODEC, AUDIO_DAI_DIR_RX));
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, MICBIAS_CTRL), 0x80, "MICBIAS 2.5V");

	zassert_ok(audio_codec_stop(CODEC, AUDIO_DAI_DIR_RX));
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, MICBIAS_CTRL), 0x00,
		      "RX stop must power MICBIAS down");
}

ZTEST(tlv320_init_properties, test_configure_reset_wait_is_bounded)
{
	int64_t start_ms;
	int64_t elapsed_ms;

	tlv320aic3104_emul_reset(EMUL);

	start_ms = k_uptime_get();
	zassert_ok(audio_codec_configure(CODEC, &s_cfg));
	elapsed_ms = k_uptime_get() - start_ms;

	zassert_true(elapsed_ms <= CONFIGURE_MAX_MS, "configure blocked for %lld ms, limit %d ms",
		     elapsed_ms, CONFIGURE_MAX_MS);
}

ZTEST_SUITE(tlv320_init_properties, NULL, NULL, NULL, NULL, NULL);
