/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/ztest.h>
#include <zephyr/device.h>
#include <zephyr/drivers/emul.h>
#include <zephyr/audio/codec.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/drivers/i2c_emul.h>

#include "tlv320aic3104_emul.h"

#define CODEC DEVICE_DT_GET(DT_NODELABEL(tlv320aic3104_independent_power))
#define EMUL  EMUL_DT_GET(DT_NODELABEL(tlv320aic3104_independent_power))

#define LEFT_ADC_PGA_GAIN   0x0FU
#define RIGHT_ADC_PGA_GAIN  0x10U
#define LINE1L_TO_LADC_CTRL 0x13U
#define LINE1R_TO_RADC_CTRL 0x16U

#define LEFT_DAC_VOL         0x2BU
#define RIGHT_DAC_VOL        0x2CU
#define DAC_L1_TO_HPLOUT_VOL 0x2FU
#define DAC_R1_TO_HPROUT_VOL 0x40U

#define SENTINEL 0x55U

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

static void prime_rx_regs(void)
{
	tlv320aic3104_emul_set_val(EMUL, 0, LEFT_ADC_PGA_GAIN, SENTINEL);
	tlv320aic3104_emul_set_val(EMUL, 0, RIGHT_ADC_PGA_GAIN, SENTINEL);
	tlv320aic3104_emul_set_val(EMUL, 0, LINE1L_TO_LADC_CTRL, SENTINEL);
	tlv320aic3104_emul_set_val(EMUL, 0, LINE1R_TO_RADC_CTRL, SENTINEL);
}

static void prime_tx_regs(void)
{
	tlv320aic3104_emul_set_val(EMUL, 0, LEFT_DAC_VOL, SENTINEL);
	tlv320aic3104_emul_set_val(EMUL, 0, RIGHT_DAC_VOL, SENTINEL);
	tlv320aic3104_emul_set_val(EMUL, 0, DAC_L1_TO_HPLOUT_VOL, SENTINEL);
	tlv320aic3104_emul_set_val(EMUL, 0, DAC_R1_TO_HPROUT_VOL, SENTINEL);
}

ZTEST(tlv320_independent_power, test_start_rx_only_leaves_tx_alone)
{
	prime_tx_regs();

	zassert_ok(audio_codec_start(CODEC, AUDIO_DAI_DIR_RX));

	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, LINE1L_TO_LADC_CTRL), 0x7C,
		      "left ADC powered");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, LINE1R_TO_RADC_CTRL), 0x7C,
		      "right ADC powered");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, LEFT_ADC_PGA_GAIN), 0x00,
		      "left PGA unmuted 0dB");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, RIGHT_ADC_PGA_GAIN), 0x00,
		      "right PGA unmuted 0dB");

	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, LEFT_DAC_VOL), SENTINEL, "TX untouched");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, RIGHT_DAC_VOL), SENTINEL,
		      "TX untouched");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, DAC_L1_TO_HPLOUT_VOL), SENTINEL,
		      "TX untouched");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, DAC_R1_TO_HPROUT_VOL), SENTINEL,
		      "TX untouched");
}

ZTEST(tlv320_independent_power, test_start_tx_only_leaves_rx_alone)
{
	prime_rx_regs();

	zassert_ok(audio_codec_start(CODEC, AUDIO_DAI_DIR_TX));

	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, LEFT_DAC_VOL), 0x00, "left DAC unmuted");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, RIGHT_DAC_VOL), 0x00,
		      "right DAC unmuted");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, DAC_L1_TO_HPLOUT_VOL), 0x80,
		      "left HP routed at 0 dB");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, DAC_R1_TO_HPROUT_VOL), 0x80,
		      "right HP routed at 0 dB");

	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, LEFT_ADC_PGA_GAIN), SENTINEL,
		      "RX untouched");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, RIGHT_ADC_PGA_GAIN), SENTINEL,
		      "RX untouched");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, LINE1L_TO_LADC_CTRL), SENTINEL,
		      "RX untouched");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, LINE1R_TO_RADC_CTRL), SENTINEL,
		      "RX untouched");
}

ZTEST(tlv320_independent_power, test_start_txrx_powers_both)
{

	zassert_ok(audio_codec_start(CODEC, AUDIO_DAI_DIR_TXRX));

	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, LINE1L_TO_LADC_CTRL), 0x7C,
		      "ADC powered");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, LEFT_DAC_VOL), 0x00, "DAC unmuted");
}

ZTEST(tlv320_independent_power, test_stop_rx_only_leaves_tx_alone)
{
	zassert_ok(audio_codec_start(CODEC, AUDIO_DAI_DIR_RX));
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, LINE1L_TO_LADC_CTRL), 0x7C);
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, LINE1R_TO_RADC_CTRL), 0x7C);
	prime_tx_regs();

	zassert_ok(audio_codec_stop(CODEC, AUDIO_DAI_DIR_RX));

	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, LEFT_ADC_PGA_GAIN), 0x80,
		      "left PGA muted");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, RIGHT_ADC_PGA_GAIN), 0x80,
		      "right PGA muted");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, LINE1L_TO_LADC_CTRL), 0x78,
		      "left ADC powered down");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, LINE1R_TO_RADC_CTRL), 0x78,
		      "right ADC powered down");

	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, LEFT_DAC_VOL), SENTINEL, "TX untouched");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, DAC_L1_TO_HPLOUT_VOL), SENTINEL,
		      "TX untouched");
}

ZTEST(tlv320_independent_power, test_stop_tx_only_leaves_rx_alone)
{
	zassert_ok(audio_codec_start(CODEC, AUDIO_DAI_DIR_TX));
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, LEFT_DAC_VOL), 0x00);
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, RIGHT_DAC_VOL), 0x00);
	prime_rx_regs();

	zassert_ok(audio_codec_stop(CODEC, AUDIO_DAI_DIR_TX));

	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, LEFT_DAC_VOL), 0x80, "left DAC muted");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, RIGHT_DAC_VOL), 0x80, "right DAC muted");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, DAC_L1_TO_HPLOUT_VOL), 0xF6,
		      "left HP muted band");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, DAC_R1_TO_HPROUT_VOL), 0xF6,
		      "right HP muted band");

	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, LEFT_ADC_PGA_GAIN), SENTINEL,
		      "RX untouched");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, LINE1L_TO_LADC_CTRL), SENTINEL,
		      "RX untouched");
}

ZTEST_SUITE(tlv320_independent_power, NULL, NULL, before_each, NULL, NULL);
