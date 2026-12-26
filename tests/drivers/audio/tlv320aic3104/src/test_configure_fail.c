/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/ztest.h>
#include <zephyr/device.h>
#include <zephyr/drivers/emul.h>
#include <zephyr/audio/codec.h>
#include <errno.h>

#include "fake_gpio.h"
#include "tlv320aic3104_emul.h"

#define CODEC DEVICE_DT_GET(DT_NODELABEL(tlv320aic3104_configure_fail))
#define EMUL  EMUL_DT_GET(DT_NODELABEL(tlv320aic3104_configure_fail))

#define REG_SOFT_RESET     0x01U
#define REG_CODEC_DATAPATH 0x07U
#define REG_HEADSET_DET_B  0x0EU
#define REG_LADC_CTRL      0x13U
#define REG_DAC_POWER      0x25U
#define REG_HP_DRIVER_CTRL 0x26U
#define REG_HP_STAGE       0x28U
#define REG_HPLOUT_LEVEL   0x33U
#define REG_HPROUT_LEVEL   0x41U
#define REG_STICKY_FLAGS   0x60U
#define HPLOUT_SHORT       0x80U
#define VAL_HPLOUT_LEVEL   0x09U
#define HPLOUT_LEVEL_RESET 0x04U
#define UNTOUCHED          0xA5U

static struct audio_codec_cfg s_cfg = {
	.mclk_freq = 12288000,
	.dai_type = AUDIO_DAI_TYPE_I2S,
	.dai_cfg.i2s.frame_clk_freq = 48000,
	.dai_cfg.i2s.word_size = 16,
	.dai_route = AUDIO_ROUTE_PLAYBACK_CAPTURE,
};

static void *suite_setup(void)
{
	zassert_true(device_is_ready(CODEC), "codec device not ready");
	return NULL;
}

static void before_each(void *fixture)
{
	ARG_UNUSED(fixture);
	tlv320aic3104_emul_reset(EMUL);
	fake_gpio_reset();
}

ZTEST_SUITE(tlv320_configure_fail, NULL, suite_setup, before_each, NULL, NULL);

ZTEST(tlv320_configure_fail, test_configure_ok_baseline)
{
	zassert_ok(audio_codec_configure(CODEC, &s_cfg), "configure must succeed without faults");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, REG_HPLOUT_LEVEL), VAL_HPLOUT_LEVEL,
		      "init sequence did not reach HPLOUT_LEVEL");
}

ZTEST(tlv320_configure_fail, test_soft_reset_write_failure_propagates)
{
	tlv320aic3104_emul_fail_write_at(EMUL, 0, REG_SOFT_RESET);

	zassert_equal(audio_codec_configure(CODEC, &s_cfg), -EIO,
		      "soft-reset write failure must propagate");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, REG_CODEC_DATAPATH), 0x00,
		      "writes after the failed reset must not run");
}

ZTEST(tlv320_configure_fail, test_channel_mode_write_failure_propagates)
{
	tlv320aic3104_emul_fail_write_at(EMUL, 0, REG_CODEC_DATAPATH);

	zassert_equal(audio_codec_configure(CODEC, &s_cfg), -EIO,
		      "channel-mode write failure must propagate");

	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, REG_HPLOUT_LEVEL), HPLOUT_LEVEL_RESET,
		      "writes after the failed register must not run");
}

ZTEST(tlv320_configure_fail, test_output_config_written_before_driver_power_up)
{
	tlv320aic3104_emul_fail_write_at(EMUL, 0, REG_HEADSET_DET_B);

	zassert_equal(audio_codec_configure(CODEC, &s_cfg), -EIO,
		      "output-configuration write failure must propagate");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, REG_HPLOUT_LEVEL), HPLOUT_LEVEL_RESET,
		      "HPLOUT must not be powered before R14 is programmed");
}

ZTEST(tlv320_configure_fail, test_init_sequence_write_failure_propagates)
{
	tlv320aic3104_emul_fail_write_at(EMUL, 0, REG_DAC_POWER);

	zassert_equal(audio_codec_configure(CODEC, &s_cfg), -EIO,
		      "init-sequence write failure must propagate");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, REG_HPLOUT_LEVEL), HPLOUT_LEVEL_RESET,
		      "writes after the failed register must not run");
}

ZTEST(tlv320_configure_fail, test_configure_recovers_after_fault_cleared)
{
	tlv320aic3104_emul_fail_write_at(EMUL, 0, REG_DAC_POWER);
	zassert_equal(audio_codec_configure(CODEC, &s_cfg), -EIO, "armed fault must fail");

	tlv320aic3104_emul_reset(EMUL);
	zassert_ok(audio_codec_configure(CODEC, &s_cfg), "configure must succeed after recovery");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, REG_HPLOUT_LEVEL), VAL_HPLOUT_LEVEL,
		      "recovered sequence did not reach HPLOUT_LEVEL");
}

ZTEST(tlv320_configure_fail, test_failed_configure_refuses_a_capture_start)
{
	zassert_ok(audio_codec_configure(CODEC, &s_cfg));
	tlv320aic3104_emul_fail_write_at(EMUL, 0, REG_DAC_POWER);
	zassert_equal(audio_codec_configure(CODEC, &s_cfg), -EIO);

	tlv320aic3104_emul_reset(EMUL);
	tlv320aic3104_emul_set_val(EMUL, 0, REG_LADC_CTRL, UNTOUCHED);
	zassert_equal(audio_codec_start(CODEC, AUDIO_DAI_DIR_RX), -ENOTSUP,
		      "capture must not start after a failed configure");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, REG_LADC_CTRL), UNTOUCHED,
		      "a refused start must not power the ADC");
}

ZTEST(tlv320_configure_fail, test_default_common_mode_fits_every_supply)
{
	tlv320aic3104_emul_set_val(EMUL, 0, REG_HP_STAGE, 0xFF);
	zassert_ok(audio_codec_configure(CODEC, &s_cfg));
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, REG_HP_STAGE), 0x00,
		      "R40 output common mode must default to 1.35 V");
}

ZTEST(tlv320_configure_fail, test_failed_protection_setup_keeps_hp_drivers_off)
{
	tlv320aic3104_emul_fail_write_at(EMUL, 0, REG_HP_DRIVER_CTRL);

	zassert_equal(audio_codec_configure(CODEC, &s_cfg), -EIO);
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, REG_HPLOUT_LEVEL), HPLOUT_LEVEL_RESET,
		      "HPLOUT must not be powered without short-circuit protection");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, REG_HPROUT_LEVEL), HPLOUT_LEVEL_RESET,
		      "HPROUT must not be powered without short-circuit protection");
}

ZTEST(tlv320_configure_fail, test_failed_reset_forgets_the_powered_outputs)
{
	zassert_ok(audio_codec_configure(CODEC, &s_cfg));
	tlv320aic3104_emul_fail_write_at(EMUL, 0, REG_SOFT_RESET);
	zassert_equal(audio_codec_configure(CODEC, &s_cfg), -EIO);

	/* The reset pin returned the codec to its reset values */
	tlv320aic3104_emul_reset(EMUL);
	tlv320aic3104_emul_fail_read_at(EMUL, 0, REG_STICKY_FLAGS);

	zassert_ok(audio_codec_clear_errors(CODEC),
		   "clear_errors() must not read the short flags of outputs without power");
}

static void check_reset_pin_failure_stops_configure(void)
{
	tlv320aic3104_emul_set_val(EMUL, 0, REG_CODEC_DATAPATH, UNTOUCHED);

	zassert_equal(audio_codec_configure(CODEC, &s_cfg), -EIO,
		      "a reset pin failure must propagate");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, REG_CODEC_DATAPATH), UNTOUCHED,
		      "no register may be written, nor reset, after the failure");
}

ZTEST(tlv320_configure_fail, test_reset_pin_configure_failure_propagates)
{
	fake_gpio_set_configure_ret(-EIO);
	check_reset_pin_failure_stops_configure();
}

ZTEST(tlv320_configure_fail, test_reset_pin_write_failure_propagates)
{
	fake_gpio_set_write_ret(-EIO);
	check_reset_pin_failure_stops_configure();
}
