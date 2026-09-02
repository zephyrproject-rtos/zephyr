/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <zephyr/audio/codec.h>
#include <zephyr/device.h>
#include <zephyr/drivers/emul.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/drivers/i2c_emul.h>
#include <zephyr/ztest.h>

#include "tlv320aic3104_priv.h"

#include "tlv320aic3104_emul.h"

#define CODEC DEVICE_DT_GET(DT_NODELABEL(tlv320aic3104_fault))
#define EMUL  EMUL_DT_GET(DT_NODELABEL(tlv320aic3104_fault))

#define R_HP_OUTPUT_DRIVER_CTRL  0x26U
#define R_HPRCOM_LEVEL           0x48U
#define R_HPRCOM_LEVEL_RESET     0x04U
#define R_STICKY_INTERRUPT_FLAGS 0x60U
#define R_HPLOUT_LEVEL           0x33U
#define R_HPROUT_LEVEL           0x41U
#define R_LEFT_DAC_VOL           0x2BU

#define HP_LEVEL_POWERED      0x09U
#define HP_LEVEL_POWERED_DOWN 0x08U
#define UNTOUCHED             0xA5U
#define DAC_MUTED             0x80U

#define HP_OUTPUT_DRIVER_CTRL_EXPECT 0x06U

#define STICKY_INTERRUPT_FLAGS_HPLOUT_SHORT 0x80U

static uint32_t s_cb_errors;
static int s_cb_calls;
static int s_stop_calls;
static audio_property_t s_cb_property;
static audio_property_value_t s_cb_value;

static void fault_cb(const struct device *dev, uint32_t errors)
{
	zassert_equal(dev, CODEC, "callback must receive the codec device");
	s_cb_errors = errors;
	s_cb_calls++;
}

static void stop_on_short(const struct device *dev, uint32_t errors)
{
	if ((errors & AUDIO_CODEC_ERROR_OVERCURRENT) != 0U) {
		s_stop_calls++;
		audio_codec_stop_output(dev);
	}
}

static void configure_codec_route(audio_route_t route)
{
	struct audio_codec_cfg cfg = {
		.mclk_freq = 12288000,
		.dai_type = AUDIO_DAI_TYPE_I2S,
		.dai_cfg.i2s.frame_clk_freq = 48000,
		.dai_cfg.i2s.word_size = 16,
		.dai_route = route,
	};
	zassert_ok(audio_codec_configure(CODEC, &cfg));
}

static void configure_codec(void)
{
	configure_codec_route(AUDIO_ROUTE_PLAYBACK_CAPTURE);
}

static void before_each(void *fixture)
{
	ARG_UNUSED(fixture);

	tlv320aic3104_emul_reset(EMUL);
	s_cb_errors = 0;
	s_cb_calls = 0;
	s_stop_calls = 0;

	zassert_ok(audio_codec_register_error_callback(CODEC, NULL));
	zassert_ok(audio_codec_clear_errors(CODEC));
	configure_codec();
}

static void after_each(void *fixture)
{
	ARG_UNUSED(fixture);

	EMUL->bus.i2c->mock_api = NULL;
}

ZTEST_SUITE(tlv320_fault, NULL, NULL, before_each, after_each, NULL);

static const struct i2c_emul_api *s_real_api;
static struct i2c_emul_api s_record_api;
static uint8_t s_hplout_writes[4];
static size_t s_hplout_write_count;
static uint8_t s_hprout_writes[4];
static size_t s_hprout_write_count;

static int record_hp_writes(const struct emul *target, struct i2c_msg *msgs, int num_msgs, int addr)
{
	if (num_msgs == 1 && (msgs[0].flags & I2C_MSG_READ) == 0U && msgs[0].len == 2U) {
		if (msgs[0].buf[0] == R_HPLOUT_LEVEL &&
		    s_hplout_write_count < ARRAY_SIZE(s_hplout_writes)) {
			s_hplout_writes[s_hplout_write_count] = msgs[0].buf[1];
			s_hplout_write_count++;
		} else if (msgs[0].buf[0] == R_HPROUT_LEVEL &&
			   s_hprout_write_count < ARRAY_SIZE(s_hprout_writes)) {
			s_hprout_writes[s_hprout_write_count] = msgs[0].buf[1];
			s_hprout_write_count++;
		}
	}

	return s_real_api->transfer(target, msgs, num_msgs, addr);
}

static void record_hp(void)
{
	s_hplout_write_count = 0;
	s_hprout_write_count = 0;
	s_real_api = EMUL->bus.i2c->api;
	s_record_api.transfer = record_hp_writes;
	EMUL->bus.i2c->mock_api = &s_record_api;
}

ZTEST(tlv320_fault, test_init_enables_short_circuit_protection)
{
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, R_HP_OUTPUT_DRIVER_CTRL),
		      HP_OUTPUT_DRIVER_CTRL_EXPECT, "R38 D2|D1 must be set by configure()");
}

ZTEST(tlv320_fault, test_hprcom_untouched_without_the_board_property)
{
	configure_codec();

	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, R_HPRCOM_LEVEL), R_HPRCOM_LEVEL_RESET,
		      "R72 must stay powered down without hprcom-vcm-output");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, R_HP_OUTPUT_DRIVER_CTRL) & 0x38, 0,
		      "R38 D5-D3 must stay at its reset mode");
}

ZTEST(tlv320_fault, test_register_callback_present_in_api)
{
	zassert_ok(audio_codec_register_error_callback(CODEC, fault_cb));
}

ZTEST(tlv320_fault, test_clear_errors_present_in_api)
{
	zassert_ok(audio_codec_clear_errors(CODEC));
}

ZTEST(tlv320_fault, test_short_circuit_via_start_output_reports_overcurrent)
{
	zassert_ok(audio_codec_register_error_callback(CODEC, fault_cb));

	tlv320aic3104_emul_set_val(EMUL, 0, R_STICKY_INTERRUPT_FLAGS,
				   STICKY_INTERRUPT_FLAGS_HPLOUT_SHORT);
	audio_codec_start_output(CODEC);

	zassert_equal(s_cb_calls, 1, "callback must fire exactly once for the raised fault");
	zassert_equal(s_cb_errors, AUDIO_CODEC_ERROR_OVERCURRENT,
		      "callback must report AUDIO_CODEC_ERROR_OVERCURRENT");
}

ZTEST(tlv320_fault, test_short_circuit_via_set_property_reports_overcurrent)
{
	audio_property_value_t val = {.vol = 0};

	zassert_ok(audio_codec_register_error_callback(CODEC, fault_cb));

	tlv320aic3104_emul_set_val(EMUL, 0, R_STICKY_INTERRUPT_FLAGS,
				   STICKY_INTERRUPT_FLAGS_HPLOUT_SHORT);
	zassert_ok(audio_codec_set_property(CODEC, AUDIO_PROPERTY_OUTPUT_VOLUME, AUDIO_CHANNEL_ALL,
					    val));

	zassert_equal(s_cb_calls, 1, "callback must fire exactly once for the raised fault");
	zassert_equal(s_cb_errors, AUDIO_CODEC_ERROR_OVERCURRENT,
		      "callback must report AUDIO_CODEC_ERROR_OVERCURRENT");
}

ZTEST(tlv320_fault, test_no_short_circuit_no_callback)
{
	uint32_t errors;

	zassert_ok(audio_codec_register_error_callback(CODEC, fault_cb));

	audio_codec_start_output(CODEC);

	zassert_equal(s_cb_calls, 0, "no fault raised, callback must not fire");
	zassert_ok(tlv320aic3104_fault_get_errors(CODEC, &errors));
	zassert_equal(errors, 0, "no fault raised, sticky state must stay clear");
}

ZTEST(tlv320_fault, test_sticky_flag_survives_status_read)
{
	uint32_t errors;

	tlv320aic3104_emul_set_val(EMUL, 0, R_STICKY_INTERRUPT_FLAGS,
				   STICKY_INTERRUPT_FLAGS_HPLOUT_SHORT);
	audio_codec_start_output(CODEC);

	zassert_ok(tlv320aic3104_fault_get_errors(CODEC, &errors));
	zassert_equal(errors, AUDIO_CODEC_ERROR_OVERCURRENT, "flag must be set after the fault");

	zassert_ok(tlv320aic3104_fault_get_errors(CODEC, &errors));
	zassert_equal(errors, AUDIO_CODEC_ERROR_OVERCURRENT,
		      "flag must still be set after a status read");

	tlv320aic3104_emul_set_val(EMUL, 0, R_STICKY_INTERRUPT_FLAGS, 0x00);
	audio_codec_start_output(CODEC);
	zassert_ok(tlv320aic3104_fault_get_errors(CODEC, &errors));
	zassert_equal(errors, AUDIO_CODEC_ERROR_OVERCURRENT,
		      "flag must still be set once the register clears on its own");
}

ZTEST(tlv320_fault, test_clear_errors_clears_the_sticky_flag)
{
	uint32_t errors;

	tlv320aic3104_emul_set_val(EMUL, 0, R_STICKY_INTERRUPT_FLAGS,
				   STICKY_INTERRUPT_FLAGS_HPLOUT_SHORT);
	audio_codec_start_output(CODEC);
	zassert_ok(tlv320aic3104_fault_get_errors(CODEC, &errors));
	zassert_equal(errors, AUDIO_CODEC_ERROR_OVERCURRENT, "flag must be set before clearing");

	zassert_ok(audio_codec_clear_errors(CODEC));

	zassert_ok(tlv320aic3104_fault_get_errors(CODEC, &errors));
	zassert_equal(errors, 0, "clear_errors() must be what clears the sticky flag");
}

ZTEST(tlv320_fault, test_get_errors_null_arg)
{
	zassert_equal(tlv320aic3104_fault_get_errors(CODEC, NULL), -EINVAL,
		      "NULL out_errors must return -EINVAL");
}

ZTEST(tlv320_fault, test_short_during_playback_reaches_callback_on_next_call)
{
	audio_property_value_t mute = {.mute = true};

	zassert_ok(audio_codec_register_error_callback(CODEC, fault_cb));
	audio_codec_start_output(CODEC);
	zassert_equal(s_cb_calls, 0);

	tlv320aic3104_emul_set_val(EMUL, 0, R_STICKY_INTERRUPT_FLAGS,
				   STICKY_INTERRUPT_FLAGS_HPLOUT_SHORT);
	zassert_ok(audio_codec_set_property(CODEC, AUDIO_PROPERTY_OUTPUT_MUTE, AUDIO_CHANNEL_ALL,
					    mute));

	zassert_equal(s_cb_calls, 1, "the next mute call must report the short");
	zassert_equal(s_cb_errors, AUDIO_CODEC_ERROR_OVERCURRENT);
}

ZTEST(tlv320_fault, test_clear_errors_power_cycles_the_hp_drivers)
{
	audio_codec_start_output(CODEC);
	tlv320aic3104_emul_set_val(EMUL, 0, R_STICKY_INTERRUPT_FLAGS,
				   STICKY_INTERRUPT_FLAGS_HPLOUT_SHORT);
	audio_codec_start_output(CODEC);

	record_hp();
	zassert_ok(audio_codec_clear_errors(CODEC));

	zassert_equal(s_hplout_write_count, 2, "HPLOUT written %zu times", s_hplout_write_count);
	zassert_equal(s_hplout_writes[0], HP_LEVEL_POWERED_DOWN, "HPLOUT powered down first");
	zassert_equal(s_hplout_writes[1], HP_LEVEL_POWERED, "HPLOUT powered up again");
	zassert_equal(s_hprout_write_count, 2, "HPROUT written %zu times", s_hprout_write_count);
	zassert_equal(s_hprout_writes[0], HP_LEVEL_POWERED_DOWN, "HPROUT powered down first");
	zassert_equal(s_hprout_writes[1], HP_LEVEL_POWERED, "HPROUT powered up again");
}

ZTEST(tlv320_fault, test_clear_errors_restarts_the_hp_drivers_after_an_unreported_short)
{
	zassert_ok(audio_codec_register_error_callback(CODEC, fault_cb));
	audio_codec_start_output(CODEC);

	tlv320aic3104_emul_set_val(EMUL, 0, R_STICKY_INTERRUPT_FLAGS,
				   STICKY_INTERRUPT_FLAGS_HPLOUT_SHORT);
	tlv320aic3104_emul_set_val(EMUL, 0, R_HPLOUT_LEVEL, HP_LEVEL_POWERED_DOWN);
	tlv320aic3104_emul_set_val(EMUL, 0, R_HPROUT_LEVEL, HP_LEVEL_POWERED_DOWN);
	zassert_ok(audio_codec_clear_errors(CODEC));

	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, R_HPLOUT_LEVEL), HP_LEVEL_POWERED,
		      "HPLOUT must be powered again by clear_errors()");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, R_HPROUT_LEVEL), HP_LEVEL_POWERED,
		      "HPROUT must be powered again by clear_errors()");

	audio_codec_start_output(CODEC);
	zassert_equal(s_cb_calls, 0, "a cleared short must not be reported (%d callbacks)",
		      s_cb_calls);
}

ZTEST(tlv320_fault, test_clear_errors_failed_restart_keeps_the_short_pending)
{
	uint32_t errors;

	audio_codec_start_output(CODEC);
	tlv320aic3104_emul_set_val(EMUL, 0, R_STICKY_INTERRUPT_FLAGS,
				   STICKY_INTERRUPT_FLAGS_HPLOUT_SHORT);
	tlv320aic3104_emul_fail_write_at(EMUL, 0, R_HPROUT_LEVEL);

	zassert_equal(audio_codec_clear_errors(CODEC), -EIO,
		      "clear_errors() must report the failed restart");
	zassert_ok(tlv320aic3104_fault_get_errors(CODEC, &errors));
	zassert_equal(errors, AUDIO_CODEC_ERROR_OVERCURRENT,
		      "the short read by the failed clear_errors() must stay reported");

	tlv320aic3104_emul_reset(EMUL);
	zassert_ok(audio_codec_clear_errors(CODEC));
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, R_HPLOUT_LEVEL), HP_LEVEL_POWERED,
		      "the retry must power the HP drivers again");
	zassert_ok(tlv320aic3104_fault_get_errors(CODEC, &errors));
	zassert_equal(errors, 0, "the retry must clear the reported short");
}

ZTEST(tlv320_fault, test_clear_errors_status_read_failure_propagates)
{
	tlv320aic3104_emul_fail_read_at(EMUL, 0, R_STICKY_INTERRUPT_FLAGS);

	zassert_equal(audio_codec_clear_errors(CODEC), -EIO,
		      "clear_errors() must report the failed R96 read");
}

ZTEST(tlv320_fault, test_clear_errors_capture_only_reads_nothing)
{
	configure_codec_route(AUDIO_ROUTE_CAPTURE);
	tlv320aic3104_emul_fail_read_at(EMUL, 0, R_STICKY_INTERRUPT_FLAGS);

	zassert_ok(audio_codec_clear_errors(CODEC),
		   "clear_errors() must not read R96 with the outputs powered down");
}

static void check_stopped_by_callback(void)
{
	const struct tlv320aic3104_data *data = CODEC->data;

	zassert_equal(s_stop_calls, 1, "callback must have stopped the output once");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, R_LEFT_DAC_VOL), DAC_MUTED,
		      "LEFT_DAC_VOL is 0x%02x after the callback stopped the output",
		      tlv320aic3104_emul_last_val(EMUL, 0, R_LEFT_DAC_VOL));
	zassert_false(data->output_running, "output still running after the callback stopped it");
}

static void unmute_at_0db(void)
{
	zassert_ok(audio_codec_set_property(CODEC, AUDIO_PROPERTY_OUTPUT_MUTE, AUDIO_CHANNEL_ALL,
					    (audio_property_value_t){.mute = false}));
	zassert_ok(audio_codec_set_property(CODEC, AUDIO_PROPERTY_OUTPUT_VOLUME, AUDIO_CHANNEL_ALL,
					    (audio_property_value_t){.vol = 0}));
}

ZTEST(tlv320_fault, test_stop_in_callback_survives_start_output)
{
	unmute_at_0db();
	zassert_ok(audio_codec_register_error_callback(CODEC, stop_on_short));
	tlv320aic3104_emul_set_val(EMUL, 0, R_STICKY_INTERRUPT_FLAGS,
				   STICKY_INTERRUPT_FLAGS_HPLOUT_SHORT);

	audio_codec_start_output(CODEC);

	check_stopped_by_callback();
}

ZTEST(tlv320_fault, test_stop_in_callback_survives_start_tx)
{
	unmute_at_0db();
	zassert_ok(audio_codec_register_error_callback(CODEC, stop_on_short));
	tlv320aic3104_emul_set_val(EMUL, 0, R_STICKY_INTERRUPT_FLAGS,
				   STICKY_INTERRUPT_FLAGS_HPLOUT_SHORT);

	zassert_ok(audio_codec_start(CODEC, AUDIO_DAI_DIR_TX));

	check_stopped_by_callback();
}

ZTEST(tlv320_fault, test_clear_errors_without_a_fault_leaves_the_hp_drivers)
{
	tlv320aic3104_emul_set_val(EMUL, 0, R_HPLOUT_LEVEL, UNTOUCHED);
	tlv320aic3104_emul_set_val(EMUL, 0, R_HPROUT_LEVEL, UNTOUCHED);
	zassert_ok(audio_codec_clear_errors(CODEC));

	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, R_HPLOUT_LEVEL), UNTOUCHED);
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, R_HPROUT_LEVEL), UNTOUCHED);
}

/* Ends a recursion, so that the test asserts instead of overflowing the stack */
#define CB_CALLS_MAX 8

static void set_property_on_short(const struct device *dev, uint32_t errors)
{
	ARG_UNUSED(errors);

	s_cb_calls++;
	if (s_cb_calls >= CB_CALLS_MAX) {
		return;
	}
	/* The short persists, so the codec latches it again */
	tlv320aic3104_emul_set_val(EMUL, 0, R_STICKY_INTERRUPT_FLAGS,
				   STICKY_INTERRUPT_FLAGS_HPLOUT_SHORT);
	zassert_ok(audio_codec_set_property(dev, s_cb_property, AUDIO_CHANNEL_ALL, s_cb_value));
}

static void check_callback_not_nested(void)
{
	zassert_ok(audio_codec_register_error_callback(CODEC, set_property_on_short));
	tlv320aic3104_emul_set_val(EMUL, 0, R_STICKY_INTERRUPT_FLAGS,
				   STICKY_INTERRUPT_FLAGS_HPLOUT_SHORT);
	audio_codec_start_output(CODEC);
	zassert_equal(s_cb_calls, 1, "callback ran %d times for one call", s_cb_calls);

	tlv320aic3104_emul_set_val(EMUL, 0, R_STICKY_INTERRUPT_FLAGS,
				   STICKY_INTERRUPT_FLAGS_HPLOUT_SHORT);
	audio_codec_start_output(CODEC);
	zassert_equal(s_cb_calls, 2, "the next call must report the short again");
}

ZTEST(tlv320_fault, test_volume_in_callback_is_not_reported_again)
{
	s_cb_property = AUDIO_PROPERTY_OUTPUT_VOLUME;
	s_cb_value.vol = -20;
	check_callback_not_nested();
}

ZTEST(tlv320_fault, test_mute_in_callback_is_not_reported_again)
{
	s_cb_property = AUDIO_PROPERTY_OUTPUT_MUTE;
	s_cb_value.mute = true;
	check_callback_not_nested();
	unmute_at_0db();
}
