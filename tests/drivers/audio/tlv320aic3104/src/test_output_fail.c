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

#define CODEC DEVICE_DT_GET(DT_NODELABEL(tlv320aic3104_output_fail))
#define EMUL  EMUL_DT_GET(DT_NODELABEL(tlv320aic3104_output_fail))

#define REG_CODEC_DATAPATH         0x07U
#define DATAPATH_STEREO            0x0AU
#define REG_LEFT_ADC_PGA_GAIN      0x0FU
#define REG_RIGHT_ADC_PGA_GAIN     0x10U
#define REG_LINE1L_TO_LADC_CTRL    0x13U
#define REG_LINE1R_TO_RADC_CTRL    0x16U
#define ADC_OFF                    0x78U
#define ADC_ON                     0x7CU
#define PGA_MUTED                  0x80U
#define REG_LEFT_DAC_VOL           0x2BU
#define REG_RIGHT_DAC_VOL          0x2CU
#define REG_DAC_L1_TO_HPLOUT_VOL   0x2FU
#define REG_DAC_R1_TO_HPROUT_VOL   0x40U
#define ROUTED_MUTED               0xF6U
#define REG_HPLOUT_LEVEL           0x33U
#define REG_HPROUT_LEVEL           0x41U
#define LEVEL_0DB                  0x09U
#define LEVEL_9DB                  0x99U
#define REG_STICKY_INTERRUPT_FLAGS 0x60U
#define DAC_VOL_RESET              0x80U
#define DAC_MUTED                  0x80U
#define DAC_VOL_MINUS_25           0x19U
#define UNTOUCHED                  0xA5U

static struct audio_codec_cfg s_cfg = {
	.mclk_freq = 12288000,
	.dai_type = AUDIO_DAI_TYPE_I2S,
	.dai_cfg.i2s.frame_clk_freq = 48000,
	.dai_cfg.i2s.word_size = 16,
	.dai_route = AUDIO_ROUTE_PLAYBACK_CAPTURE,
};

static void before_each(void *fixture)
{
	audio_property_value_t unmute = {.mute = false};
	audio_property_value_t full = {.vol = 0};

	ARG_UNUSED(fixture);

	tlv320aic3104_emul_reset(EMUL);
	zassert_ok(audio_codec_set_property(CODEC, AUDIO_PROPERTY_OUTPUT_MUTE, AUDIO_CHANNEL_ALL,
					    unmute));
	zassert_ok(audio_codec_set_property(CODEC, AUDIO_PROPERTY_OUTPUT_VOLUME, AUDIO_CHANNEL_ALL,
					    full));
	zassert_ok(audio_codec_configure(CODEC, &s_cfg));
}

ZTEST_SUITE(tlv320_output_fail, NULL, NULL, before_each, NULL, NULL);

ZTEST(tlv320_output_fail, test_start_write_failure_propagates)
{
	tlv320aic3104_emul_fail_write_at(EMUL, 0, REG_LEFT_DAC_VOL);

	zassert_equal(audio_codec_start(CODEC, AUDIO_DAI_DIR_TX), -EIO,
		      "playback start must report the failed write");
}

ZTEST(tlv320_output_fail, test_failed_start_leaves_output_stopped)
{
	audio_property_value_t vol = {.vol = -25};

	tlv320aic3104_emul_fail_write_at(EMUL, 0, REG_LEFT_DAC_VOL);
	zassert_equal(audio_codec_start(CODEC, AUDIO_DAI_DIR_TX), -EIO);

	tlv320aic3104_emul_reset(EMUL);
	zassert_ok(audio_codec_set_property(CODEC, AUDIO_PROPERTY_OUTPUT_VOLUME, AUDIO_CHANNEL_ALL,
					    vol));
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, REG_LEFT_DAC_VOL), DAC_VOL_RESET,
		      "volume must not reach an output that failed to start");
}

ZTEST(tlv320_output_fail, test_stop_write_failure_propagates)
{
	zassert_ok(audio_codec_start(CODEC, AUDIO_DAI_DIR_TX));
	tlv320aic3104_emul_fail_write_at(EMUL, 0, REG_LEFT_DAC_VOL);

	zassert_equal(audio_codec_stop(CODEC, AUDIO_DAI_DIR_TX), -EIO,
		      "playback stop must report the failed write");
}

ZTEST(tlv320_output_fail, test_mute_write_failure_propagates)
{
	audio_property_value_t mute = {.mute = true};

	zassert_ok(audio_codec_start(CODEC, AUDIO_DAI_DIR_TX));
	tlv320aic3104_emul_fail_write_at(EMUL, 0, REG_LEFT_DAC_VOL);

	zassert_equal(audio_codec_set_property(CODEC, AUDIO_PROPERTY_OUTPUT_MUTE, AUDIO_CHANNEL_ALL,
					       mute),
		      -EIO, "mute must report the failed write");
}

ZTEST(tlv320_output_fail, test_volume_write_failure_propagates)
{
	audio_property_value_t vol = {.vol = -25};

	zassert_ok(audio_codec_start(CODEC, AUDIO_DAI_DIR_TX));
	tlv320aic3104_emul_fail_write_at(EMUL, 0, REG_LEFT_DAC_VOL);

	zassert_equal(audio_codec_set_property(CODEC, AUDIO_PROPERTY_OUTPUT_VOLUME,
					       AUDIO_CHANNEL_ALL, vol),
		      -EIO, "volume must report the failed write");
}

ZTEST(tlv320_output_fail, test_failed_gain_write_does_not_stop_the_others)
{
	audio_property_value_t vol = {.vol = 9};

	zassert_ok(audio_codec_start(CODEC, AUDIO_DAI_DIR_TX));
	tlv320aic3104_emul_fail_next_write_at(EMUL, 0, REG_HPLOUT_LEVEL);

	zassert_equal(audio_codec_set_property(CODEC, AUDIO_PROPERTY_OUTPUT_VOLUME,
					       AUDIO_CHANNEL_ALL, vol),
		      -EIO, "volume must report the failed gain write");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, REG_HPROUT_LEVEL), LEVEL_9DB,
		      "one failed gain write must not stop the others");
}

ZTEST(tlv320_output_fail, test_start_takes_back_a_gain_left_by_a_failed_write)
{
	audio_property_value_t vol = {.vol = 9};

	zassert_ok(audio_codec_start(CODEC, AUDIO_DAI_DIR_TX));
	zassert_ok(audio_codec_set_property(CODEC, AUDIO_PROPERTY_OUTPUT_VOLUME, AUDIO_CHANNEL_ALL,
					    vol));
	tlv320aic3104_emul_fail_next_write_at(EMUL, 0, REG_HPLOUT_LEVEL);
	vol.vol = 0;
	zassert_equal(audio_codec_set_property(CODEC, AUDIO_PROPERTY_OUTPUT_VOLUME,
					       AUDIO_CHANNEL_ALL, vol),
		      -EIO);
	zassert_ok(audio_codec_stop(CODEC, AUDIO_DAI_DIR_TX));
	zassert_ok(audio_codec_start(CODEC, AUDIO_DAI_DIR_TX));

	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, REG_HPLOUT_LEVEL), LEVEL_0DB,
		      "playback must not restart with the old gain");
}

ZTEST(tlv320_output_fail, test_mute_after_failed_stop_reaches_the_dac)
{
	audio_property_value_t mute = {.mute = true};

	zassert_ok(audio_codec_start(CODEC, AUDIO_DAI_DIR_TX));
	tlv320aic3104_emul_fail_write_at(EMUL, 0, REG_LEFT_DAC_VOL);
	zassert_equal(audio_codec_stop(CODEC, AUDIO_DAI_DIR_TX), -EIO);

	tlv320aic3104_emul_reset(EMUL);
	tlv320aic3104_emul_set_val(EMUL, 0, REG_LEFT_DAC_VOL, UNTOUCHED);
	zassert_ok(audio_codec_set_property(CODEC, AUDIO_PROPERTY_OUTPUT_MUTE, AUDIO_CHANNEL_ALL,
					    mute));
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, REG_LEFT_DAC_VOL), DAC_MUTED,
		      "mute must reach an output whose stop failed");
}

ZTEST(tlv320_output_fail, test_volume_after_failed_stop_reaches_the_dac)
{
	audio_property_value_t vol = {.vol = -25};

	zassert_ok(audio_codec_start(CODEC, AUDIO_DAI_DIR_TX));
	tlv320aic3104_emul_fail_write_at(EMUL, 0, REG_LEFT_DAC_VOL);
	zassert_equal(audio_codec_stop(CODEC, AUDIO_DAI_DIR_TX), -EIO);

	tlv320aic3104_emul_reset(EMUL);
	zassert_ok(audio_codec_set_property(CODEC, AUDIO_PROPERTY_OUTPUT_VOLUME, AUDIO_CHANNEL_ALL,
					    vol));
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, REG_LEFT_DAC_VOL), DAC_VOL_MINUS_25,
		      "volume must reach an output whose stop failed");
}

ZTEST(tlv320_output_fail, test_start_status_read_failure_leaves_output_muted)
{
	tlv320aic3104_emul_fail_read_at(EMUL, 0, REG_STICKY_INTERRUPT_FLAGS);

	zassert_equal(audio_codec_start(CODEC, AUDIO_DAI_DIR_TX), -EIO);
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, REG_LEFT_DAC_VOL), DAC_MUTED,
		      "a start that returns an error must leave the DAC muted");
}

ZTEST(tlv320_output_fail, test_start_status_read_failure_leaves_output_stopped)
{
	audio_property_value_t vol = {.vol = -25};

	tlv320aic3104_emul_fail_read_at(EMUL, 0, REG_STICKY_INTERRUPT_FLAGS);
	zassert_equal(audio_codec_start(CODEC, AUDIO_DAI_DIR_TX), -EIO);

	tlv320aic3104_emul_reset(EMUL);
	tlv320aic3104_emul_set_val(EMUL, 0, REG_LEFT_DAC_VOL, UNTOUCHED);
	zassert_ok(audio_codec_set_property(CODEC, AUDIO_PROPERTY_OUTPUT_VOLUME, AUDIO_CHANNEL_ALL,
					    vol));
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, REG_LEFT_DAC_VOL), UNTOUCHED,
		      "volume must not reach an output whose start returned an error");
}

ZTEST(tlv320_output_fail, test_volume_status_read_failure_leaves_volume_unchanged)
{
	audio_property_value_t vol = {.vol = -25};
	uint8_t before;

	zassert_ok(audio_codec_set_property(CODEC, AUDIO_PROPERTY_OUTPUT_VOLUME, AUDIO_CHANNEL_ALL,
					    (audio_property_value_t){.vol = 0}));
	zassert_ok(audio_codec_start(CODEC, AUDIO_DAI_DIR_TX));
	before = tlv320aic3104_emul_last_val(EMUL, 0, REG_LEFT_DAC_VOL);
	zassert_not_equal(before, DAC_VOL_MINUS_25, "the requested volume must differ from 0x%02x",
			  before);

	tlv320aic3104_emul_fail_read_at(EMUL, 0, REG_STICKY_INTERRUPT_FLAGS);
	zassert_equal(audio_codec_set_property(CODEC, AUDIO_PROPERTY_OUTPUT_VOLUME,
					       AUDIO_CHANNEL_ALL, vol),
		      -EIO);
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, REG_LEFT_DAC_VOL), before,
		      "a volume change that returns an error must not be applied");
}

ZTEST(tlv320_output_fail, test_rx_stop_failure_still_stops_tx)
{
	zassert_ok(audio_codec_start(CODEC, AUDIO_DAI_DIR_TXRX));
	tlv320aic3104_emul_fail_write_at(EMUL, 0, REG_LEFT_ADC_PGA_GAIN);

	zassert_equal(audio_codec_stop(CODEC, AUDIO_DAI_DIR_TXRX), -EIO);
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, REG_LEFT_DAC_VOL), DAC_MUTED,
		      "TX must be muted when the RX half of a TXRX stop fails");
}

ZTEST(tlv320_output_fail, test_volume_after_failed_txrx_stop_is_not_applied)
{
	audio_property_value_t vol = {.vol = -25};

	zassert_ok(audio_codec_start(CODEC, AUDIO_DAI_DIR_TXRX));
	tlv320aic3104_emul_fail_write_at(EMUL, 0, REG_LEFT_ADC_PGA_GAIN);
	zassert_equal(audio_codec_stop(CODEC, AUDIO_DAI_DIR_TXRX), -EIO);

	tlv320aic3104_emul_reset(EMUL);
	tlv320aic3104_emul_set_val(EMUL, 0, REG_LEFT_DAC_VOL, UNTOUCHED);
	zassert_ok(audio_codec_set_property(CODEC, AUDIO_PROPERTY_OUTPUT_VOLUME, AUDIO_CHANNEL_ALL,
					    vol));
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, REG_LEFT_DAC_VOL), UNTOUCHED,
		      "volume must not reach an output whose stop was requested");
}

ZTEST(tlv320_output_fail, test_partly_written_start_leaves_output_muted)
{
	tlv320aic3104_emul_fail_write_at(EMUL, 0, REG_DAC_R1_TO_HPROUT_VOL);

	zassert_equal(audio_codec_start(CODEC, AUDIO_DAI_DIR_TX), -EIO);
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, REG_LEFT_DAC_VOL), DAC_MUTED,
		      "left DAC muted again after the failed start");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, REG_DAC_L1_TO_HPLOUT_VOL), ROUTED_MUTED,
		      "left HP muted again after the failed start");
}

static void check_capture_off(void)
{
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, REG_LINE1L_TO_LADC_CTRL), ADC_OFF,
		      "left ADC must be powered down");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, REG_LINE1R_TO_RADC_CTRL), ADC_OFF,
		      "right ADC must be powered down");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, REG_LEFT_ADC_PGA_GAIN), PGA_MUTED,
		      "left PGA must be muted");
}

ZTEST(tlv320_output_fail, test_failed_txrx_start_stops_capture)
{
	tlv320aic3104_emul_fail_read_at(EMUL, 0, REG_STICKY_INTERRUPT_FLAGS);

	zassert_equal(audio_codec_start(CODEC, AUDIO_DAI_DIR_TXRX), -EIO);
	check_capture_off();
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, REG_RIGHT_ADC_PGA_GAIN), PGA_MUTED,
		      "right PGA must be muted");
}

ZTEST(tlv320_output_fail, test_failed_txrx_start_keeps_a_running_capture)
{
	zassert_ok(audio_codec_start(CODEC, AUDIO_DAI_DIR_RX));
	tlv320aic3104_emul_fail_read_at(EMUL, 0, REG_STICKY_INTERRUPT_FLAGS);

	zassert_equal(audio_codec_start(CODEC, AUDIO_DAI_DIR_TXRX), -EIO);
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, REG_LINE1L_TO_LADC_CTRL), ADC_ON,
		      "a capture that ran before the call must keep running");
}

ZTEST(tlv320_output_fail, test_failed_rx_start_stops_capture)
{
	tlv320aic3104_emul_fail_write_at(EMUL, 0, REG_RIGHT_ADC_PGA_GAIN);

	zassert_equal(audio_codec_start(CODEC, AUDIO_DAI_DIR_RX), -EIO);
	check_capture_off();
}

ZTEST(tlv320_output_fail, test_failed_repeated_rx_start_keeps_a_running_capture)
{
	zassert_ok(audio_codec_start(CODEC, AUDIO_DAI_DIR_RX));
	tlv320aic3104_emul_fail_write_at(EMUL, 0, REG_RIGHT_ADC_PGA_GAIN);

	zassert_equal(audio_codec_start(CODEC, AUDIO_DAI_DIR_TXRX), -EIO);
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, REG_LINE1L_TO_LADC_CTRL), ADC_ON,
		      "left ADC of a running capture must stay powered");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, REG_LINE1R_TO_RADC_CTRL), ADC_ON,
		      "right ADC of a running capture must stay powered");
	zassert_not_equal(tlv320aic3104_emul_last_val(EMUL, 0, REG_LEFT_ADC_PGA_GAIN), PGA_MUTED,
			  "left PGA of a running capture must stay unmuted");
}

ZTEST(tlv320_output_fail, test_failed_repeated_tx_start_keeps_a_running_playback)
{
	uint8_t before;

	zassert_ok(audio_codec_start(CODEC, AUDIO_DAI_DIR_TX));
	before = tlv320aic3104_emul_last_val(EMUL, 0, REG_LEFT_DAC_VOL);
	zassert_not_equal(before, DAC_MUTED, "playback must run unmuted before the second start");
	tlv320aic3104_emul_fail_write_at(EMUL, 0, REG_DAC_R1_TO_HPROUT_VOL);

	zassert_equal(audio_codec_start(CODEC, AUDIO_DAI_DIR_TX), -EIO);
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, REG_LEFT_DAC_VOL), before,
		      "left DAC of a running playback must stay unmuted");
}

ZTEST(tlv320_output_fail, test_rx_stop_goes_on_after_a_failed_write)
{
	zassert_ok(audio_codec_start(CODEC, AUDIO_DAI_DIR_RX));
	tlv320aic3104_emul_fail_write_at(EMUL, 0, REG_RIGHT_ADC_PGA_GAIN);

	zassert_equal(audio_codec_stop(CODEC, AUDIO_DAI_DIR_RX), -EIO);
	check_capture_off();
}

ZTEST(tlv320_output_fail, test_playback_start_needs_a_playback_route)
{
	struct audio_codec_cfg cfg = s_cfg;

	cfg.dai_route = AUDIO_ROUTE_CAPTURE;
	zassert_ok(audio_codec_configure(CODEC, &cfg));
	tlv320aic3104_emul_set_val(EMUL, 0, REG_LEFT_DAC_VOL, UNTOUCHED);

	zassert_equal(audio_codec_start(CODEC, AUDIO_DAI_DIR_TX), -ENOTSUP,
		      "playback start must fail with the DACs powered down");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, REG_LEFT_DAC_VOL), UNTOUCHED,
		      "a refused start must not write the DAC volume");
}

static void check_capture_start_refused(audio_dai_dir_t dir)
{
	struct audio_codec_cfg cfg = s_cfg;

	cfg.dai_route = AUDIO_ROUTE_PLAYBACK;
	zassert_ok(audio_codec_configure(CODEC, &cfg));
	tlv320aic3104_emul_set_val(EMUL, 0, REG_LINE1L_TO_LADC_CTRL, UNTOUCHED);
	tlv320aic3104_emul_set_val(EMUL, 0, REG_LEFT_ADC_PGA_GAIN, UNTOUCHED);
	tlv320aic3104_emul_set_val(EMUL, 0, REG_LEFT_DAC_VOL, UNTOUCHED);

	zassert_equal(audio_codec_start(CODEC, dir), -ENOTSUP,
		      "capture start must fail on a playback route");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, REG_LINE1L_TO_LADC_CTRL), UNTOUCHED,
		      "a refused start must not power the ADC");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, REG_LEFT_ADC_PGA_GAIN), UNTOUCHED,
		      "a refused start must not write the PGA gain");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, REG_LEFT_DAC_VOL), UNTOUCHED,
		      "a refused start must not write the DAC volume");
}

ZTEST(tlv320_output_fail, test_rx_start_needs_a_capture_route)
{
	check_capture_start_refused(AUDIO_DAI_DIR_RX);
}

ZTEST(tlv320_output_fail, test_txrx_start_needs_a_capture_route)
{
	check_capture_start_refused(AUDIO_DAI_DIR_TXRX);
}

ZTEST(tlv320_output_fail, test_failed_route_keeps_the_channel_mode)
{
	tlv320aic3104_emul_fail_write_at(EMUL, 0, REG_DAC_L1_TO_HPLOUT_VOL);

	zassert_equal(audio_codec_route_output(CODEC, AUDIO_CHANNEL_FRONT_CENTER,
					       TLV320AIC3104_OUTPUT_HP),
		      -EIO);
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, REG_CODEC_DATAPATH), DATAPATH_STEREO,
		      "a failed route must not switch the output to mono");
}

static void check_rest_of_output_muted(void)
{
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, REG_RIGHT_DAC_VOL), DAC_MUTED,
		      "right DAC must be muted after the left DAC write failed");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, REG_DAC_L1_TO_HPLOUT_VOL), ROUTED_MUTED,
		      "left HP must be muted after the left DAC write failed");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, REG_DAC_R1_TO_HPROUT_VOL), ROUTED_MUTED,
		      "right HP must be muted after the left DAC write failed");
}

ZTEST(tlv320_output_fail, test_tx_stop_goes_on_after_a_failed_write)
{
	zassert_ok(audio_codec_start(CODEC, AUDIO_DAI_DIR_TX));
	tlv320aic3104_emul_fail_write_at(EMUL, 0, REG_LEFT_DAC_VOL);

	zassert_equal(audio_codec_stop(CODEC, AUDIO_DAI_DIR_TX), -EIO);
	check_rest_of_output_muted();
}

ZTEST(tlv320_output_fail, test_mute_goes_on_after_a_failed_write)
{
	audio_property_value_t mute = {.mute = true};

	zassert_ok(audio_codec_start(CODEC, AUDIO_DAI_DIR_TX));
	tlv320aic3104_emul_fail_write_at(EMUL, 0, REG_LEFT_DAC_VOL);

	zassert_equal(audio_codec_set_property(CODEC, AUDIO_PROPERTY_OUTPUT_MUTE, AUDIO_CHANNEL_ALL,
					       mute),
		      -EIO);
	check_rest_of_output_muted();
}

static void check_failed_unmute_keeps_the_output_muted(void)
{
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, REG_LEFT_DAC_VOL), DAC_MUTED,
		      "left DAC must be muted");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, REG_RIGHT_DAC_VOL), DAC_MUTED,
		      "right DAC must be muted");
}

ZTEST(tlv320_output_fail, test_failed_unmute_keeps_the_output_muted)
{
	audio_property_value_t mute = {.mute = true};
	audio_property_value_t unmute = {.mute = false};
	audio_property_value_t vol = {.vol = -25};

	zassert_ok(audio_codec_start(CODEC, AUDIO_DAI_DIR_TX));
	zassert_ok(audio_codec_set_property(CODEC, AUDIO_PROPERTY_OUTPUT_MUTE, AUDIO_CHANNEL_ALL,
					    mute));
	tlv320aic3104_emul_fail_next_write_at(EMUL, 0, REG_LEFT_DAC_VOL);
	zassert_equal(audio_codec_set_property(CODEC, AUDIO_PROPERTY_OUTPUT_MUTE, AUDIO_CHANNEL_ALL,
					       unmute),
		      -EIO);
	check_failed_unmute_keeps_the_output_muted();

	zassert_ok(audio_codec_set_property(CODEC, AUDIO_PROPERTY_OUTPUT_VOLUME, AUDIO_CHANNEL_ALL,
					    vol));
	check_failed_unmute_keeps_the_output_muted();

	zassert_ok(audio_codec_start(CODEC, AUDIO_DAI_DIR_TX));
	check_failed_unmute_keeps_the_output_muted();
}

ZTEST(tlv320_output_fail, test_volume_repeats_a_failed_mute)
{
	audio_property_value_t mute = {.mute = true};
	audio_property_value_t vol = {.vol = -25};

	zassert_ok(audio_codec_start(CODEC, AUDIO_DAI_DIR_TX));
	tlv320aic3104_emul_fail_next_write_at(EMUL, 0, REG_LEFT_DAC_VOL);
	zassert_equal(audio_codec_set_property(CODEC, AUDIO_PROPERTY_OUTPUT_MUTE, AUDIO_CHANNEL_ALL,
					       mute),
		      -EIO);

	zassert_ok(audio_codec_set_property(CODEC, AUDIO_PROPERTY_OUTPUT_VOLUME, AUDIO_CHANNEL_ALL,
					    vol));
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, REG_LEFT_DAC_VOL), DAC_MUTED,
		      "a volume call must not succeed on an output that failed to mute");
}

ZTEST(tlv320_output_fail, test_repeated_unmute_that_fails_leaves_the_output_unmuted)
{
	audio_property_value_t unmute = {.mute = false};
	audio_property_value_t vol = {.vol = -25};

	zassert_ok(audio_codec_start(CODEC, AUDIO_DAI_DIR_TX));
	tlv320aic3104_emul_fail_next_write_at(EMUL, 0, REG_LEFT_DAC_VOL);
	zassert_equal(audio_codec_set_property(CODEC, AUDIO_PROPERTY_OUTPUT_MUTE, AUDIO_CHANNEL_ALL,
					       unmute),
		      -EIO);

	zassert_ok(audio_codec_set_property(CODEC, AUDIO_PROPERTY_OUTPUT_VOLUME, AUDIO_CHANNEL_ALL,
					    vol));
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, REG_LEFT_DAC_VOL), DAC_VOL_MINUS_25,
		      "an output that was not muted must keep following the volume");
}
