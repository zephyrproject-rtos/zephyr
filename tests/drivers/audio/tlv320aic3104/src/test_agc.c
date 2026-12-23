/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <zephyr/audio/codec.h>
#include <zephyr/device.h>
#include <zephyr/drivers/audio/tlv320aic3104.h>
#include <zephyr/drivers/emul.h>
#include <zephyr/kernel.h>
#include <zephyr/ztest.h>

#include "tlv320aic3104_emul.h"
#include "tlv320aic3104_priv.h"

#define CODEC    DEVICE_DT_GET(DT_NODELABEL(tlv320aic3104_agc))
#define EMUL     EMUL_DT_GET(DT_NODELABEL(tlv320aic3104_agc))
#define DT_CODEC DEVICE_DT_GET(DT_NODELABEL(tlv320aic3106_agc_dt))
#define DT_EMUL  EMUL_DT_GET(DT_NODELABEL(tlv320aic3106_agc_dt))

#define R15_LEFT_PGA       15U
#define R16_RIGHT_PGA      16U
#define R19_LINE1L_TO_LADC 19U
#define R26_LEFT_CTRL_A    26U
#define R27_LEFT_MAX_GAIN  27U
#define R28_LEFT_CTRL_C    28U
#define R29_RIGHT_CTRL_A   29U
#define R30_RIGHT_MAX_GAIN 30U
#define R31_RIGHT_CTRL_C   31U
#define R32_LEFT_GAIN      32U
#define R33_RIGHT_GAIN     33U
#define R34_LEFT_DEBOUNCE  34U
#define R35_RIGHT_DEBOUNCE 35U

#define CTRL_A_ENABLE 0x80U
#define UNTOUCHED     0xA5U

#define OTHER_THREAD_STACK_SIZE 2048U
#define OTHER_THREAD_WAIT_MS    50

static const uint8_t k_left_regs[] = {R26_LEFT_CTRL_A, R27_LEFT_MAX_GAIN, R28_LEFT_CTRL_C,
				      R34_LEFT_DEBOUNCE};
static const uint8_t k_right_regs[] = {R29_RIGHT_CTRL_A, R30_RIGHT_MAX_GAIN, R31_RIGHT_CTRL_C,
				       R35_RIGHT_DEBOUNCE};

/* Register values in the order of k_left_regs, SLAS510G Tables 10-32 to 10-34 and 10-40 */
static const struct tlv320aic3104_agc k_agc = {
	.enable = true,
	.target_level = -120,
	.max_gain = 400,
	.attack_ms = 16,
	.decay_ms = 200,
	.noise_threshold = -50,
	.noise_hysteresis = 2,
	.noise_debounce_us = 4000,
	.signal_debounce_us = 1000,
};
static const uint8_t k_agc_vals[] = {0xB9, 0xA0, 0x56, 0x22};

static const struct tlv320aic3104_agc k_agc_off = {.enable = false};

static struct audio_codec_cfg s_cfg = {
	.mclk_freq = 12288000,
	.dai_type = AUDIO_DAI_TYPE_I2S,
	.dai_cfg.i2s.frame_clk_freq = 48000,
	.dai_cfg.i2s.word_size = 16,
	.dai_route = AUDIO_ROUTE_CAPTURE,
};

static void check_reg(const struct emul *target, uint8_t reg, uint8_t expected)
{
	const uint8_t val = tlv320aic3104_emul_last_val(target, 0, reg);

	zassert_equal(val, expected, "R%u = 0x%02x, expected 0x%02x", reg, val, expected);
}

static void check_side(const struct emul *target, const uint8_t *regs, const uint8_t *vals)
{
	for (size_t i = 0; i < ARRAY_SIZE(k_left_regs); i++) {
		check_reg(target, regs[i], vals[i]);
	}
}

static void set_volume(int vol)
{
	audio_property_value_t val = {.vol = vol};

	zassert_ok(audio_codec_set_property(CODEC, AUDIO_PROPERTY_INPUT_VOLUME, AUDIO_CHANNEL_ALL,
					    val));
}

static void before_each(void *fixture)
{
	ARG_UNUSED(fixture);

	tlv320aic3104_emul_reset(EMUL);
	zassert_ok(tlv320aic3104_agc_set(CODEC, AUDIO_CHANNEL_ALL, &k_agc_off));
	set_volume(0);
	tlv320aic3104_emul_reset(EMUL);
	zassert_ok(audio_codec_configure(CODEC, &s_cfg));
}

ZTEST_SUITE(tlv320_agc, NULL, NULL, before_each, NULL, NULL);

ZTEST(tlv320_agc, test_off_without_the_devicetree_property)
{
	zassert_ok(audio_codec_start(CODEC, AUDIO_DAI_DIR_RX));

	for (size_t i = 0; i < ARRAY_SIZE(k_left_regs); i++) {
		zassert_equal(tlv320aic3104_emul_write_seq(EMUL, k_left_regs[i]), 0U);
		zassert_equal(tlv320aic3104_emul_write_seq(EMUL, k_right_regs[i]), 0U);
	}
}

ZTEST(tlv320_agc, test_devicetree_values)
{
	/* -24 dBFS, 11 ms, 500 ms; 30 dB; 3 dB, -90 dBFS; 128 ms, 32 ms */
	static const uint8_t vals[] = {0xF7, 0x78, 0xBE, 0x4F};

	tlv320aic3104_emul_reset(DT_EMUL);
	zassert_ok(audio_codec_configure(DT_CODEC, &s_cfg));

	check_side(DT_EMUL, k_left_regs, vals);
	check_side(DT_EMUL, k_right_regs, vals);
}

ZTEST(tlv320_agc, test_set_writes_the_enable_last)
{
	zassert_ok(tlv320aic3104_agc_set(CODEC, AUDIO_CHANNEL_ALL, &k_agc));

	check_side(EMUL, k_left_regs, k_agc_vals);
	check_side(EMUL, k_right_regs, k_agc_vals);
	for (size_t i = 1; i < ARRAY_SIZE(k_left_regs); i++) {
		zassert_true(tlv320aic3104_emul_write_seq(EMUL, k_left_regs[i]) <
			     tlv320aic3104_emul_write_seq(EMUL, R26_LEFT_CTRL_A));
		zassert_true(tlv320aic3104_emul_write_seq(EMUL, k_right_regs[i]) <
			     tlv320aic3104_emul_write_seq(EMUL, R29_RIGHT_CTRL_A));
	}
}

ZTEST(tlv320_agc, test_running_agc_is_switched_off_before_a_change)
{
	struct tlv320aic3104_agc agc = k_agc;

	zassert_ok(tlv320aic3104_agc_set(CODEC, AUDIO_CHANNEL_ALL, &k_agc));
	agc.max_gain = 100;
	/* Fails the write that switches it off, so nothing else may change */
	tlv320aic3104_emul_fail_next_write_at(EMUL, 0, R26_LEFT_CTRL_A);
	zassert_equal(tlv320aic3104_agc_set(CODEC, AUDIO_CHANNEL_FRONT_LEFT, &agc), -EIO);

	check_reg(EMUL, R27_LEFT_MAX_GAIN, k_agc_vals[1]);
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, R26_LEFT_CTRL_A) & CTRL_A_ENABLE, 0U);
}

ZTEST(tlv320_agc, test_channels_are_independent)
{
	int gain;

	zassert_ok(audio_codec_start(CODEC, AUDIO_DAI_DIR_RX));
	zassert_ok(tlv320aic3104_agc_set(CODEC, AUDIO_CHANNEL_FRONT_RIGHT, &k_agc));

	check_side(EMUL, k_right_regs, k_agc_vals);
	for (size_t i = 0; i < ARRAY_SIZE(k_left_regs); i++) {
		zassert_equal(tlv320aic3104_emul_write_seq(EMUL, k_left_regs[i]), 0U);
	}
	zassert_ok(tlv320aic3104_agc_gain_get(CODEC, AUDIO_CHANNEL_FRONT_RIGHT, &gain));
	zassert_equal(tlv320aic3104_agc_gain_get(CODEC, AUDIO_CHANNEL_FRONT_LEFT, &gain), -ENODATA);
}

ZTEST(tlv320_agc, test_target_attack_and_decay_codes)
{
	static const int16_t targets[] = {-55, -80, -100, -120, -140, -170, -200, -240};
	static const uint8_t attacks[] = {8, 11, 16, 20};
	static const uint16_t decays[] = {100, 200, 400, 500};
	struct tlv320aic3104_agc agc = k_agc;

	for (size_t i = 0; i < ARRAY_SIZE(targets); i++) {
		agc.target_level = targets[i];
		agc.attack_ms = attacks[i % 4];
		agc.decay_ms = decays[3 - (i % 4)];
		zassert_ok(tlv320aic3104_agc_set(CODEC, AUDIO_CHANNEL_FRONT_LEFT, &agc));
		check_reg(EMUL, R26_LEFT_CTRL_A,
			  (uint8_t)(0x80U | (i << 4) | ((i % 4) << 2) | (3 - (i % 4))));
	}
}

ZTEST(tlv320_agc, test_max_gain_and_noise_gate_codes)
{
	struct tlv320aic3104_agc agc = k_agc;

	agc.max_gain = 0;
	agc.noise_threshold = 0;
	agc.noise_hysteresis = 0;
	zassert_ok(tlv320aic3104_agc_set(CODEC, AUDIO_CHANNEL_FRONT_LEFT, &agc));
	check_reg(EMUL, R27_LEFT_MAX_GAIN, 0x00);
	/* Hysteresis off is code 3 */
	check_reg(EMUL, R28_LEFT_CTRL_C, 0xC0);

	agc.max_gain = 595;
	agc.noise_threshold = -30;
	agc.noise_hysteresis = 1;
	zassert_ok(tlv320aic3104_agc_set(CODEC, AUDIO_CHANNEL_FRONT_LEFT, &agc));
	check_reg(EMUL, R27_LEFT_MAX_GAIN, 0xEE);
	check_reg(EMUL, R28_LEFT_CTRL_C, 0x02);

	agc.noise_threshold = -90;
	agc.noise_hysteresis = 3;
	zassert_ok(tlv320aic3104_agc_set(CODEC, AUDIO_CHANNEL_FRONT_LEFT, &agc));
	check_reg(EMUL, R28_LEFT_CTRL_C, 0xBE);
}

ZTEST(tlv320_agc, test_debounce_codes)
{
	static const struct {
		uint32_t noise_us;
		uint32_t signal_us;
		uint8_t val;
	} cases[] = {
		{0, 0, 0x00},         {500, 500, 0x09},      {1000, 2000, 0x13},
		{32000, 32000, 0x3F}, {64000, 16000, 0x46},  {128000, 0, 0x48},
		{192000, 4000, 0x54}, {1472000, 8000, 0xF5}, {1536000, 0, 0xF8},
	};
	struct tlv320aic3104_agc agc = k_agc;

	for (size_t i = 0; i < ARRAY_SIZE(cases); i++) {
		agc.noise_debounce_us = cases[i].noise_us;
		agc.signal_debounce_us = cases[i].signal_us;
		zassert_ok(tlv320aic3104_agc_set(CODEC, AUDIO_CHANNEL_FRONT_LEFT, &agc));
		check_reg(EMUL, R34_LEFT_DEBOUNCE, cases[i].val);
	}
}

static void check_rejected(const struct tlv320aic3104_agc *agc, const char *what)
{
	zassert_equal(tlv320aic3104_agc_set(CODEC, AUDIO_CHANNEL_ALL, agc), -EINVAL, "%s", what);
	for (size_t i = 0; i < ARRAY_SIZE(k_left_regs); i++) {
		zassert_equal(tlv320aic3104_emul_write_seq(EMUL, k_left_regs[i]), 0U, "%s", what);
		zassert_equal(tlv320aic3104_emul_write_seq(EMUL, k_right_regs[i]), 0U, "%s", what);
	}
}

#define CHECK_REJECTED(field, value)                                                               \
	do {                                                                                       \
		struct tlv320aic3104_agc agc = k_agc;                                              \
                                                                                                   \
		agc.field = (value);                                                               \
		check_rejected(&agc, #field " = " #value);                                         \
	} while (false)

ZTEST(tlv320_agc, test_invalid_values_write_nothing)
{
	CHECK_REJECTED(target_level, 0);
	CHECK_REJECTED(target_level, 170);
	CHECK_REJECTED(target_level, -60);
	CHECK_REJECTED(max_gain, 600);
	CHECK_REJECTED(max_gain, 101);
	CHECK_REJECTED(attack_ms, 0);
	CHECK_REJECTED(attack_ms, 9);
	CHECK_REJECTED(decay_ms, 300);
	CHECK_REJECTED(noise_threshold, 30);
	CHECK_REJECTED(noise_threshold, -28);
	CHECK_REJECTED(noise_threshold, -31);
	CHECK_REJECTED(noise_threshold, -92);
	CHECK_REJECTED(noise_hysteresis, 4);
	CHECK_REJECTED(noise_debounce_us, 100);
	CHECK_REJECTED(noise_debounce_us, 96000);
	CHECK_REJECTED(noise_debounce_us, 1600000);
	CHECK_REJECTED(signal_debounce_us, 64000);

	check_rejected(NULL, "no configuration");
	zassert_equal(tlv320aic3104_agc_set(CODEC, AUDIO_CHANNEL_FRONT_CENTER, &k_agc), -ENOTSUP);
}

ZTEST(tlv320_agc, test_fault_leaves_the_channel_without_agc)
{
	int gain;

	zassert_ok(audio_codec_start(CODEC, AUDIO_DAI_DIR_RX));
	for (size_t i = 0; i < ARRAY_SIZE(k_left_regs); i++) {
		zassert_ok(tlv320aic3104_agc_set(CODEC, AUDIO_CHANNEL_ALL, &k_agc));

		tlv320aic3104_emul_fail_next_write_at(EMUL, 0, k_left_regs[i]);
		zassert_equal(tlv320aic3104_agc_set(CODEC, AUDIO_CHANNEL_FRONT_LEFT, &k_agc), -EIO,
			      "R%u", k_left_regs[i]);

		zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, R26_LEFT_CTRL_A) & CTRL_A_ENABLE,
			      0U, "enabled after a fault at R%u", k_left_regs[i]);
		zassert_equal(tlv320aic3104_agc_gain_get(CODEC, AUDIO_CHANNEL_FRONT_LEFT, &gain),
			      -ENODATA);
		check_side(EMUL, k_right_regs, k_agc_vals);
	}

	zassert_ok(audio_codec_configure(CODEC, &s_cfg));
	check_reg(EMUL, R26_LEFT_CTRL_A, 0x00);
	check_side(EMUL, k_right_regs, k_agc_vals);
}

ZTEST(tlv320_agc, test_failed_switch_off_leaves_the_agc_on)
{
	uint8_t pga;
	int gain;

	zassert_ok(audio_codec_start(CODEC, AUDIO_DAI_DIR_RX));
	zassert_ok(tlv320aic3104_agc_set(CODEC, AUDIO_CHANNEL_FRONT_LEFT, &k_agc));
	pga = tlv320aic3104_emul_last_val(EMUL, 0, R15_LEFT_PGA);

	tlv320aic3104_emul_fail_write_at(EMUL, 0, R26_LEFT_CTRL_A);
	zassert_equal(tlv320aic3104_agc_set(CODEC, AUDIO_CHANNEL_FRONT_LEFT, &k_agc_off), -EIO);
	zassert_equal(tlv320aic3104_agc_set(CODEC, AUDIO_CHANNEL_FRONT_LEFT, &k_agc), -EIO);
	check_side(EMUL, k_left_regs, k_agc_vals);
	zassert_ok(tlv320aic3104_agc_gain_get(CODEC, AUDIO_CHANNEL_FRONT_LEFT, &gain));
	set_volume(100);
	check_reg(EMUL, R15_LEFT_PGA, pga);

	/* Only one fault can be armed, so this one ends the fault above */
	tlv320aic3104_emul_fail_next_write_at(EMUL, 1, R26_LEFT_CTRL_A);
	zassert_ok(tlv320aic3104_agc_set(CODEC, AUDIO_CHANNEL_FRONT_LEFT, &k_agc_off));
	check_reg(EMUL, R26_LEFT_CTRL_A, 0x00);
	check_reg(EMUL, R15_LEFT_PGA, 20);
}

ZTEST(tlv320_agc, test_kept_over_reconfigure_and_route_change)
{
	zassert_ok(tlv320aic3104_agc_set(CODEC, AUDIO_CHANNEL_ALL, &k_agc));
	zassert_ok(audio_codec_route_input(CODEC, AUDIO_CHANNEL_ALL, TLV320AIC3104_INPUT_LINE1));
	check_side(EMUL, k_left_regs, k_agc_vals);

	tlv320aic3104_emul_reset(EMUL);
	zassert_ok(audio_codec_configure(CODEC, &s_cfg));
	check_side(EMUL, k_left_regs, k_agc_vals);
	check_side(EMUL, k_right_regs, k_agc_vals);
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, R19_LINE1L_TO_LADC) & 0x04U, 0U,
		      "the ADC must be off while the AGC is set up");
	zassert_ok(audio_codec_route_input(CODEC, AUDIO_CHANNEL_ALL, TLV320AIC3104_INPUT_LINE2));
}

ZTEST(tlv320_agc, test_configure_returns_a_failed_agc_write)
{
	zassert_ok(tlv320aic3104_agc_set(CODEC, AUDIO_CHANNEL_ALL, &k_agc));
	tlv320aic3104_emul_fail_next_write_at(EMUL, 0, R30_RIGHT_MAX_GAIN);
	zassert_equal(audio_codec_configure(CODEC, &s_cfg), -EIO);

	zassert_ok(audio_codec_configure(CODEC, &s_cfg));
	check_side(EMUL, k_right_regs, k_agc_vals);
}

ZTEST(tlv320_agc, test_disable_restores_the_pga_gain)
{
	set_volume(200);
	zassert_ok(tlv320aic3104_agc_set(CODEC, AUDIO_CHANNEL_ALL, &k_agc));
	tlv320aic3104_emul_set_val(EMUL, 0, R15_LEFT_PGA, UNTOUCHED);
	tlv320aic3104_emul_set_val(EMUL, 0, R16_RIGHT_PGA, UNTOUCHED);

	zassert_ok(tlv320aic3104_agc_set(CODEC, AUDIO_CHANNEL_ALL, &k_agc_off));
	check_reg(EMUL, R26_LEFT_CTRL_A, 0x00);
	check_reg(EMUL, R29_RIGHT_CTRL_A, 0x00);
	check_reg(EMUL, R15_LEFT_PGA, 40);
	check_reg(EMUL, R16_RIGHT_PGA, 40);
}

ZTEST(tlv320_agc, test_volume_waits_for_the_end_of_the_agc)
{
	zassert_ok(audio_codec_route_input(CODEC, AUDIO_CHANNEL_ALL, TLV320AIC3104_INPUT_LINE1));
	zassert_ok(tlv320aic3104_agc_set(CODEC, AUDIO_CHANNEL_ALL, &k_agc));
	tlv320aic3104_emul_set_val(EMUL, 0, R15_LEFT_PGA, UNTOUCHED);

	/* -3 dB at the input and 0.5 dB in the PGA */
	set_volume(-25);
	check_reg(EMUL, R19_LINE1L_TO_LADC, 0x10);
	check_reg(EMUL, R15_LEFT_PGA, UNTOUCHED);

	zassert_ok(tlv320aic3104_agc_set(CODEC, AUDIO_CHANNEL_ALL, &k_agc_off));
	check_reg(EMUL, R15_LEFT_PGA, 1);
	zassert_ok(audio_codec_route_input(CODEC, AUDIO_CHANNEL_ALL, TLV320AIC3104_INPUT_LINE2));
}

ZTEST(tlv320_agc, test_gain_get)
{
	static const struct {
		uint8_t val;
		int gain;
	} cases[] = {{0xE8, -120}, {0xFF, -5}, {0x00, 0}, {0x77, 595}};
	int gain;

	zassert_ok(tlv320aic3104_agc_set(CODEC, AUDIO_CHANNEL_ALL, &k_agc));
	zassert_equal(tlv320aic3104_agc_gain_get(CODEC, AUDIO_CHANNEL_FRONT_LEFT, &gain), -ENODATA,
		      "no gain before capture runs");
	zassert_ok(audio_codec_start(CODEC, AUDIO_DAI_DIR_RX));

	for (size_t i = 0; i < ARRAY_SIZE(cases); i++) {
		tlv320aic3104_emul_set_val(EMUL, 0, R32_LEFT_GAIN, cases[i].val);
		tlv320aic3104_emul_set_val(EMUL, 0, R33_RIGHT_GAIN, 0x02);
		zassert_ok(tlv320aic3104_agc_gain_get(CODEC, AUDIO_CHANNEL_FRONT_LEFT, &gain));
		zassert_equal(gain, cases[i].gain, "0x%02x gives %d", cases[i].val, gain);
		zassert_ok(tlv320aic3104_agc_gain_get(CODEC, AUDIO_CHANNEL_FRONT_RIGHT, &gain));
		zassert_equal(gain, 10);
	}

	zassert_equal(tlv320aic3104_agc_gain_get(CODEC, AUDIO_CHANNEL_ALL, &gain), -EINVAL);
	zassert_equal(tlv320aic3104_agc_gain_get(CODEC, AUDIO_CHANNEL_FRONT_CENTER, &gain),
		      -ENOTSUP);
	zassert_equal(tlv320aic3104_agc_gain_get(CODEC, AUDIO_CHANNEL_FRONT_LEFT, NULL), -EINVAL);

	tlv320aic3104_emul_fail_read_at(EMUL, 0, R32_LEFT_GAIN);
	zassert_equal(tlv320aic3104_agc_gain_get(CODEC, AUDIO_CHANNEL_FRONT_LEFT, &gain), -EIO);
}

static K_THREAD_STACK_DEFINE(other_stack, OTHER_THREAD_STACK_SIZE);
static struct k_thread other_thread;
static int set_ret;
static int get_ret;

static void other_entry(void *p1, void *p2, void *p3)
{
	int gain;

	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	set_ret = tlv320aic3104_agc_set(CODEC, AUDIO_CHANNEL_ALL, &k_agc);
	get_ret = tlv320aic3104_agc_gain_get(CODEC, AUDIO_CHANNEL_FRONT_LEFT, &gain);
}

ZTEST(tlv320_agc, test_calls_wait_for_the_driver_lock)
{
	struct tlv320aic3104_data *data = CODEC->data;

	zassert_ok(audio_codec_start(CODEC, AUDIO_DAI_DIR_RX));
	set_ret = -1;
	get_ret = -1;

	zassert_ok(k_mutex_lock(&data->lock, K_FOREVER));
	(void)k_thread_create(&other_thread, other_stack, K_THREAD_STACK_SIZEOF(other_stack),
			      other_entry, NULL, NULL, NULL, K_PRIO_PREEMPT(1), 0, K_NO_WAIT);
	k_msleep(OTHER_THREAD_WAIT_MS);
	zassert_equal(tlv320aic3104_emul_write_seq(EMUL, R26_LEFT_CTRL_A), 0U,
		      "AGC written under another caller's lock");
	zassert_ok(k_mutex_unlock(&data->lock));

	zassert_ok(k_thread_join(&other_thread, K_SECONDS(1)));
	zassert_ok(set_ret);
	zassert_ok(get_ret);
	check_side(EMUL, k_left_regs, k_agc_vals);
}
