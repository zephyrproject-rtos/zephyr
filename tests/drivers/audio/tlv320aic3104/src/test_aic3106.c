/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The TLV320AIC3106 against the register model of the TLV320AIC3104.
 *
 * R17/R18: MIC3L/R to left/right ADC (SLAS509G Tables 10-25, 10-26), MIC2/LINE2 on the
 *          TLV320AIC3104: D7-D4 left pin, D3-D0 right pin, 0000 = 0 dB, 1111 = off.
 * R19/R22: LINE1L/R (Tables 10-27, 10-30): D6-D3 level, 1111 = off, D2 ADC power.
 * R20/R23: LINE2L/R (Tables 10-28, 10-31): D7 differential, D6-D3 level, 1111 = off, D2 weak
 *          bias. Reserved on the TLV320AIC3104 (SLAS510G Tables 10-26, 10-29).
 */

#include "tlv320aic3104_emul.h"

#include <errno.h>
#include <zephyr/audio/codec.h>
#include <zephyr/device.h>
#include <zephyr/drivers/audio/tlv320aic3104.h>
#include <zephyr/drivers/emul.h>
#include <zephyr/ztest.h>

#define AIC3104_NODE       DT_NODELABEL(tlv320aic3104_variant)
#define AIC3106_NODE       DT_NODELABEL(tlv320aic3106_default)
#define AIC3106_DT_NODE    DT_NODELABEL(tlv320aic3106_line2_mic3)
#define AIC3106_LINE1_NODE DT_NODELABEL(tlv320aic3106_line1)

#define AIC3104      DEVICE_DT_GET(AIC3104_NODE)
#define AIC3104_EMUL EMUL_DT_GET(AIC3104_NODE)
#define AIC3106      DEVICE_DT_GET(AIC3106_NODE)
#define AIC3106_EMUL EMUL_DT_GET(AIC3106_NODE)

#define REG_MIC3_TO_LADC   0x11U
#define REG_MIC3_TO_RADC   0x12U
#define REG_LINE1L_TO_LADC 0x13U
#define REG_LINE2L_TO_LADC 0x14U
#define REG_LINE1R_TO_RADC 0x16U
#define REG_LINE2R_TO_RADC 0x17U
#define PAGE0_REGS         128U

#define MIC3_OFF  0xFFU
#define MIC3L_0DB 0x0FU
#define MIC3R_0DB 0xF0U
#define MIC3_MONO 0x44U
#define LEVEL_0DB 0x00U
#define LEVEL_OFF 0x78U
#define ADC_POWER 0x04U
#define UNTOUCHED 0xA5U

struct adc_regs {
	uint8_t mic3;
	uint8_t line1;
	uint8_t line2;
};

static const uint8_t input_regs[] = {REG_MIC3_TO_LADC,   REG_MIC3_TO_RADC,   REG_LINE1L_TO_LADC,
				     REG_LINE2L_TO_LADC, REG_LINE1R_TO_RADC, REG_LINE2R_TO_RADC};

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

static void check_reg(const struct emul *target, uint8_t reg, uint8_t expected)
{
	const uint8_t val = tlv320aic3104_emul_last_val(target, 0, reg);

	zassert_equal(val, expected, "R%u = 0x%02x, expected 0x%02x", reg, val, expected);
}

static void check_left(const struct emul *target, struct adc_regs expected)
{
	check_reg(target, REG_MIC3_TO_LADC, expected.mic3);
	check_reg(target, REG_LINE1L_TO_LADC, expected.line1);
	check_reg(target, REG_LINE2L_TO_LADC, expected.line2);
}

static void check_right(const struct emul *target, struct adc_regs expected)
{
	check_reg(target, REG_MIC3_TO_RADC, expected.mic3);
	check_reg(target, REG_LINE1R_TO_RADC, expected.line1);
	check_reg(target, REG_LINE2R_TO_RADC, expected.line2);
}

static void mark_input_regs(const struct emul *target)
{
	for (size_t i = 0; i < ARRAY_SIZE(input_regs); i++) {
		tlv320aic3104_emul_set_val(target, 0, input_regs[i], UNTOUCHED);
	}
}

static void check_input_regs_untouched(const struct emul *target)
{
	for (size_t i = 0; i < ARRAY_SIZE(input_regs); i++) {
		check_reg(target, input_regs[i], UNTOUCHED);
	}
}

static void before_each(void *fixture)
{
	ARG_UNUSED(fixture);

	tlv320aic3104_emul_reset(AIC3104_EMUL);
	tlv320aic3104_emul_reset(AIC3106_EMUL);
	zassert_ok(audio_codec_route_output(AIC3104, AUDIO_CHANNEL_ALL, TLV320AIC3104_OUTPUT_HP));
	zassert_ok(audio_codec_route_output(AIC3106, AUDIO_CHANNEL_ALL, TLV320AIC3104_OUTPUT_HP));
	zassert_ok(audio_codec_route_input(AIC3104, AUDIO_CHANNEL_ALL, TLV320AIC3104_INPUT_LINE2));
	zassert_ok(audio_codec_route_input(AIC3106, AUDIO_CHANNEL_ALL, TLV320AIC3106_INPUT_MIC3));
	tlv320aic3104_emul_reset(AIC3104_EMUL);
	tlv320aic3104_emul_reset(AIC3106_EMUL);
}

ZTEST_SUITE(tlv320_aic3106, NULL, NULL, before_each, NULL, NULL);

ZTEST(tlv320_aic3106, test_aic3104_rejects_the_aic3106_line2)
{
	mark_input_regs(AIC3104_EMUL);

	zassert_equal(
		audio_codec_route_input(AIC3104, AUDIO_CHANNEL_ALL, TLV320AIC3106_INPUT_LINE2),
		-ENOTSUP);
	check_input_regs_untouched(AIC3104_EMUL);
}

ZTEST(tlv320_aic3106, test_unknown_input_writes_nothing)
{
	mark_input_regs(AIC3106_EMUL);

	zassert_equal(audio_codec_route_input(AIC3106, AUDIO_CHANNEL_ALL, 99), -ENOTSUP);
	check_input_regs_untouched(AIC3106_EMUL);
}

ZTEST(tlv320_aic3106, test_aic3104_never_writes_reserved_registers)
{
	audio_property_value_t val = {.vol = -6};

	configure(AIC3104);
	zassert_ok(audio_codec_start(AIC3104, AUDIO_DAI_DIR_TXRX));
	zassert_ok(audio_codec_route_input(AIC3104, AUDIO_CHANNEL_ALL, TLV320AIC3104_INPUT_LINE1));
	zassert_ok(audio_codec_route_input(AIC3104, AUDIO_CHANNEL_FRONT_LEFT,
					   TLV320AIC3104_INPUT_LINE2));
	zassert_ok(audio_codec_route_output(AIC3104, AUDIO_CHANNEL_FRONT_CENTER,
					    TLV320AIC3104_OUTPUT_HP));
	zassert_ok(audio_codec_route_output(AIC3104, AUDIO_CHANNEL_ALL, TLV320AIC3104_OUTPUT_LOP));
	zassert_ok(audio_codec_set_property(AIC3104, AUDIO_PROPERTY_OUTPUT_VOLUME,
					    AUDIO_CHANNEL_ALL, val));
	val.vol = 60;
	zassert_ok(audio_codec_set_property(AIC3104, AUDIO_PROPERTY_INPUT_VOLUME, AUDIO_CHANNEL_ALL,
					    val));
	zassert_ok(audio_codec_stop(AIC3104, AUDIO_DAI_DIR_TXRX));

	zassert_equal(tlv320aic3104_emul_reserved_writes(AIC3104_EMUL), 0,
		      "a reserved register was written");
}

ZTEST(tlv320_aic3106, test_configure_matches_the_aic3104_except_line2)
{
	configure(AIC3104);
	configure(AIC3106);

	for (uint8_t reg = 0; reg < PAGE0_REGS; reg++) {
		if ((reg == REG_LINE2L_TO_LADC) || (reg == REG_LINE2R_TO_RADC)) {
			continue;
		}
		check_reg(AIC3106_EMUL, reg, tlv320aic3104_emul_last_val(AIC3104_EMUL, 0, reg));
	}
	check_left(AIC3106_EMUL, (struct adc_regs){MIC3L_0DB, LEVEL_OFF, LEVEL_OFF});
	check_right(AIC3106_EMUL, (struct adc_regs){MIC3R_0DB, LEVEL_OFF, LEVEL_OFF});
}

ZTEST(tlv320_aic3106, test_route_line2_all)
{
	zassert_ok(audio_codec_route_input(AIC3106, AUDIO_CHANNEL_ALL, TLV320AIC3106_INPUT_LINE2));

	check_left(AIC3106_EMUL, (struct adc_regs){MIC3_OFF, LEVEL_OFF, LEVEL_0DB});
	check_right(AIC3106_EMUL, (struct adc_regs){MIC3_OFF, LEVEL_OFF, LEVEL_0DB});
}

ZTEST(tlv320_aic3106, test_route_line2_left_leaves_the_right_alone)
{
	mark_input_regs(AIC3106_EMUL);

	zassert_ok(audio_codec_route_input(AIC3106, AUDIO_CHANNEL_FRONT_LEFT,
					   TLV320AIC3106_INPUT_LINE2));
	check_reg(AIC3106_EMUL, REG_MIC3_TO_LADC, MIC3_OFF);
	check_right(AIC3106_EMUL, (struct adc_regs){UNTOUCHED, UNTOUCHED, UNTOUCHED});
}

ZTEST(tlv320_aic3106, test_line2_level_keeps_the_differential_and_bias_bits)
{
	tlv320aic3104_emul_set_val(AIC3106_EMUL, 0, REG_LINE2L_TO_LADC, 0x84);
	tlv320aic3104_emul_set_val(AIC3106_EMUL, 0, REG_LINE2R_TO_RADC, 0xF8);

	zassert_ok(audio_codec_route_input(AIC3106, AUDIO_CHANNEL_ALL, TLV320AIC3106_INPUT_LINE2));
	check_reg(AIC3106_EMUL, REG_LINE2L_TO_LADC, 0x84);
	check_reg(AIC3106_EMUL, REG_LINE2R_TO_RADC, 0x80);

	zassert_ok(audio_codec_route_input(AIC3106, AUDIO_CHANNEL_ALL, TLV320AIC3106_INPUT_MIC3));
	check_reg(AIC3106_EMUL, REG_LINE2L_TO_LADC, 0xFC);
	check_reg(AIC3106_EMUL, REG_LINE2R_TO_RADC, 0xF8);
}

ZTEST(tlv320_aic3106, test_route_line1_disconnects_line2)
{
	zassert_ok(audio_codec_route_input(AIC3106, AUDIO_CHANNEL_ALL, TLV320AIC3106_INPUT_LINE2));
	zassert_ok(audio_codec_route_input(AIC3106, AUDIO_CHANNEL_ALL, TLV320AIC3106_INPUT_LINE1));

	check_left(AIC3106_EMUL, (struct adc_regs){MIC3_OFF, LEVEL_0DB, LEVEL_OFF});
	check_right(AIC3106_EMUL, (struct adc_regs){MIC3_OFF, LEVEL_0DB, LEVEL_OFF});
}

ZTEST(tlv320_aic3106, test_failed_line2_switch_reconnects_mic3)
{
	tlv320aic3104_emul_fail_next_write_at(AIC3106_EMUL, 0, REG_LINE2L_TO_LADC);

	zassert_equal(
		audio_codec_route_input(AIC3106, AUDIO_CHANNEL_ALL, TLV320AIC3106_INPUT_LINE2),
		-EIO);
	check_left(AIC3106_EMUL, (struct adc_regs){MIC3L_0DB, LEVEL_OFF, LEVEL_OFF});
}

ZTEST(tlv320_aic3106, test_capture_start_keeps_line2)
{
	configure(AIC3106);
	zassert_ok(audio_codec_route_input(AIC3106, AUDIO_CHANNEL_ALL, TLV320AIC3106_INPUT_LINE2));
	zassert_ok(audio_codec_start(AIC3106, AUDIO_DAI_DIR_RX));

	check_left(AIC3106_EMUL, (struct adc_regs){MIC3_OFF, LEVEL_OFF | ADC_POWER, LEVEL_0DB});
	check_right(AIC3106_EMUL, (struct adc_regs){MIC3_OFF, LEVEL_OFF | ADC_POWER, LEVEL_0DB});
}

ZTEST(tlv320_aic3106, test_mono_mixes_mic3_and_not_line2)
{
	configure(AIC3106);
	zassert_ok(audio_codec_route_input(AIC3106, AUDIO_CHANNEL_FRONT_LEFT,
					   TLV320AIC3106_INPUT_LINE2));
	zassert_ok(audio_codec_route_output(AIC3106, AUDIO_CHANNEL_FRONT_CENTER,
					    TLV320AIC3104_OUTPUT_HP));

	check_left(AIC3106_EMUL, (struct adc_regs){MIC3_OFF, LEVEL_OFF, LEVEL_0DB});
	check_right(AIC3106_EMUL, (struct adc_regs){MIC3_MONO, LEVEL_OFF, LEVEL_OFF});
}

ZTEST(tlv320_aic3106, test_devicetree_inputs_differ_per_side)
{
	configure(DEVICE_DT_GET(AIC3106_DT_NODE));

	check_left(EMUL_DT_GET(AIC3106_DT_NODE), (struct adc_regs){MIC3_OFF, LEVEL_OFF, LEVEL_0DB});
	check_right(EMUL_DT_GET(AIC3106_DT_NODE),
		    (struct adc_regs){MIC3R_0DB, LEVEL_OFF, LEVEL_OFF});
}

ZTEST(tlv320_aic3106, test_devicetree_line1)
{
	configure(DEVICE_DT_GET(AIC3106_LINE1_NODE));

	check_left(EMUL_DT_GET(AIC3106_LINE1_NODE),
		   (struct adc_regs){MIC3_OFF, LEVEL_0DB, LEVEL_OFF});
	check_right(EMUL_DT_GET(AIC3106_LINE1_NODE),
		    (struct adc_regs){MIC3_OFF, LEVEL_0DB, LEVEL_OFF});
}

ZTEST(tlv320_aic3106, test_reconfigure_keeps_the_routed_input)
{
	configure(AIC3106);
	zassert_ok(audio_codec_route_input(AIC3106, AUDIO_CHANNEL_ALL, TLV320AIC3106_INPUT_LINE2));
	configure(AIC3106);

	check_left(AIC3106_EMUL, (struct adc_regs){MIC3_OFF, LEVEL_OFF, LEVEL_0DB});
	check_right(AIC3106_EMUL, (struct adc_regs){MIC3_OFF, LEVEL_OFF, LEVEL_0DB});
}
