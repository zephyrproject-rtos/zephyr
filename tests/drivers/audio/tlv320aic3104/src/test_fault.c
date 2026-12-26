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
#include <zephyr/kernel.h>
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

#define UNTOUCHED 0xA5U
#define DAC_MUTED 0x80U

#define HP_OUTPUT_DRIVER_CTRL_EXPECT 0x04U

#define STICKY_INTERRUPT_FLAGS_HPLOUT_SHORT 0x80U
#define STICKY_INTERRUPT_FLAGS_HPROUT_SHORT 0x40U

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

ZTEST_SUITE(tlv320_fault, NULL, NULL, before_each, NULL, NULL);

ZTEST(tlv320_fault, test_init_enables_short_circuit_protection)
{
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, R_HP_OUTPUT_DRIVER_CTRL),
		      HP_OUTPUT_DRIVER_CTRL_EXPECT,
		      "R38 must limit the current and not power the driver down");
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

ZTEST(tlv320_fault, test_clear_errors_leaves_the_hp_drivers_alone)
{
	uint32_t errors;

	audio_codec_start_output(CODEC);
	tlv320aic3104_emul_set_val(EMUL, 0, R_STICKY_INTERRUPT_FLAGS,
				   STICKY_INTERRUPT_FLAGS_HPLOUT_SHORT);
	audio_codec_start_output(CODEC);

	tlv320aic3104_emul_set_val(EMUL, 0, R_HPLOUT_LEVEL, UNTOUCHED);
	tlv320aic3104_emul_set_val(EMUL, 0, R_HPROUT_LEVEL, UNTOUCHED);
	zassert_ok(audio_codec_clear_errors(CODEC));

	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, R_HPLOUT_LEVEL), UNTOUCHED,
		      "HPLOUT kept playing, clear_errors() must not write it");
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, R_HPROUT_LEVEL), UNTOUCHED,
		      "HPROUT kept playing, clear_errors() must not write it");
	zassert_ok(tlv320aic3104_fault_get_errors(CODEC, &errors));
	zassert_equal(errors, 0, "clear_errors() must forget the short");
}

static void set_output_volume(int vol)
{
	audio_property_value_t val = {.vol = vol};

	zassert_ok(audio_codec_set_property(CODEC, AUDIO_PROPERTY_OUTPUT_VOLUME, AUDIO_CHANNEL_ALL,
					    val));
}

static void check_unreported_short_is_forgotten(void)
{
	zassert_ok(audio_codec_register_error_callback(CODEC, fault_cb));
	audio_codec_start_output(CODEC);

	tlv320aic3104_emul_set_val(EMUL, 0, R_STICKY_INTERRUPT_FLAGS,
				   STICKY_INTERRUPT_FLAGS_HPLOUT_SHORT);
	zassert_ok(audio_codec_clear_errors(CODEC));

	audio_codec_start_output(CODEC);
	zassert_equal(s_cb_calls, 0, "a cleared short must not be reported (%d callbacks)",
		      s_cb_calls);
}

ZTEST(tlv320_fault, test_unreported_short_is_forgotten_by_clear_errors)
{
	check_unreported_short_is_forgotten();
}

ZTEST(tlv320_fault, test_latched_unreported_short_is_forgotten_by_clear_errors)
{
	tlv320aic3104_emul_set_r96_latched(EMUL);
	check_unreported_short_is_forgotten();
}

ZTEST(tlv320_fault, test_short_right_after_clear_errors_is_reported)
{
	zassert_ok(audio_codec_register_error_callback(CODEC, fault_cb));
	tlv320aic3104_emul_set_val(EMUL, 0, R_STICKY_INTERRUPT_FLAGS,
				   STICKY_INTERRUPT_FLAGS_HPLOUT_SHORT);
	zassert_ok(audio_codec_clear_errors(CODEC));

	tlv320aic3104_emul_set_val(EMUL, 0, R_STICKY_INTERRUPT_FLAGS,
				   STICKY_INTERRUPT_FLAGS_HPLOUT_SHORT);
	audio_codec_start_output(CODEC);
	zassert_equal(s_cb_calls, 1, "a short after clear_errors() is a new one");
}

ZTEST(tlv320_fault, test_latched_short_is_reported_once)
{
	zassert_ok(audio_codec_register_error_callback(CODEC, fault_cb));
	tlv320aic3104_emul_set_r96_latched(EMUL);
	tlv320aic3104_emul_set_val(EMUL, 0, R_STICKY_INTERRUPT_FLAGS,
				   STICKY_INTERRUPT_FLAGS_HPLOUT_SHORT);

	audio_codec_start_output(CODEC);
	set_output_volume(-10);
	audio_codec_start_output(CODEC);
	zassert_equal(s_cb_calls, 1, "one latched flag reported %d times", s_cb_calls);

	tlv320aic3104_emul_set_val(EMUL, 0, R_STICKY_INTERRUPT_FLAGS, 0x00);
	set_output_volume(-10);
	tlv320aic3104_emul_set_val(EMUL, 0, R_STICKY_INTERRUPT_FLAGS,
				   STICKY_INTERRUPT_FLAGS_HPLOUT_SHORT);
	set_output_volume(-10);
	zassert_equal(s_cb_calls, 2, "a flag that cleared and rose again is a new short");
}

ZTEST(tlv320_fault, test_second_output_short_is_reported_while_the_first_is_latched)
{
	zassert_ok(audio_codec_register_error_callback(CODEC, fault_cb));
	tlv320aic3104_emul_set_r96_latched(EMUL);
	tlv320aic3104_emul_set_val(EMUL, 0, R_STICKY_INTERRUPT_FLAGS,
				   STICKY_INTERRUPT_FLAGS_HPLOUT_SHORT);
	audio_codec_start_output(CODEC);
	zassert_equal(s_cb_calls, 1);

	tlv320aic3104_emul_set_val(EMUL, 0, R_STICKY_INTERRUPT_FLAGS,
				   STICKY_INTERRUPT_FLAGS_HPLOUT_SHORT |
					   STICKY_INTERRUPT_FLAGS_HPROUT_SHORT);
	audio_codec_start_output(CODEC);
	zassert_equal(s_cb_calls, 2, "the short on the other output must be reported");
}

ZTEST(tlv320_fault, test_latched_short_is_reported_again_after_a_reconfigure)
{
	zassert_ok(audio_codec_register_error_callback(CODEC, fault_cb));
	tlv320aic3104_emul_set_r96_latched(EMUL);
	tlv320aic3104_emul_set_val(EMUL, 0, R_STICKY_INTERRUPT_FLAGS,
				   STICKY_INTERRUPT_FLAGS_HPLOUT_SHORT);
	audio_codec_start_output(CODEC);
	configure_codec();

	tlv320aic3104_emul_set_val(EMUL, 0, R_STICKY_INTERRUPT_FLAGS,
				   STICKY_INTERRUPT_FLAGS_HPLOUT_SHORT);
	audio_codec_start_output(CODEC);
	zassert_equal(s_cb_calls, 2, "the reset cleared the flag, so this short is new");
}

ZTEST(tlv320_fault, test_failed_clear_keeps_the_short_pending)
{
	uint32_t errors;

	tlv320aic3104_emul_set_val(EMUL, 0, R_STICKY_INTERRUPT_FLAGS,
				   STICKY_INTERRUPT_FLAGS_HPLOUT_SHORT);
	audio_codec_start_output(CODEC);
	tlv320aic3104_emul_fail_read_at(EMUL, 0, R_STICKY_INTERRUPT_FLAGS);

	zassert_equal(audio_codec_clear_errors(CODEC), -EIO);
	zassert_ok(tlv320aic3104_fault_get_errors(CODEC, &errors));
	zassert_equal(errors, AUDIO_CODEC_ERROR_OVERCURRENT,
		      "a clear_errors() that failed must not forget the short");

	tlv320aic3104_emul_reset(EMUL);
	zassert_ok(audio_codec_clear_errors(CODEC));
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

#define OTHER_THREAD_STACK_SIZE 2048U
#define OTHER_THREAD_WAIT_MS    1000U

static K_SEM_DEFINE(other_done, 0, 1);
static K_THREAD_STACK_DEFINE(other_stack, OTHER_THREAD_STACK_SIZE);
static struct k_thread other_thread;
static int other_ret;
static int other_wait_ret;

static void volume_during_short(void *p1, void *p2, void *p3)
{
	audio_property_value_t val = {.vol = -10};

	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	tlv320aic3104_emul_set_val(EMUL, 0, R_STICKY_INTERRUPT_FLAGS,
				   STICKY_INTERRUPT_FLAGS_HPROUT_SHORT);
	other_ret = audio_codec_set_property(CODEC, AUDIO_PROPERTY_OUTPUT_VOLUME, AUDIO_CHANNEL_ALL,
					     val);
	k_sem_give(&other_done);
}

static void wait_for_other_thread(const struct device *dev, uint32_t errors)
{
	ARG_UNUSED(dev);

	s_cb_errors = errors;
	s_cb_calls++;
	if (s_cb_calls > 1) {
		return;
	}

	(void)k_thread_create(&other_thread, other_stack, K_THREAD_STACK_SIZEOF(other_stack),
			      volume_during_short, NULL, NULL, NULL, K_PRIO_PREEMPT(1), 0,
			      K_NO_WAIT);
	other_wait_ret = k_sem_take(&other_done, K_MSEC(OTHER_THREAD_WAIT_MS));
}

ZTEST(tlv320_fault, test_short_of_another_thread_during_the_callback_is_reported)
{
	k_sem_reset(&other_done);
	other_ret = -1;
	other_wait_ret = -1;
	zassert_ok(audio_codec_register_error_callback(CODEC, wait_for_other_thread));
	tlv320aic3104_emul_set_val(EMUL, 0, R_STICKY_INTERRUPT_FLAGS,
				   STICKY_INTERRUPT_FLAGS_HPLOUT_SHORT);

	audio_codec_start_output(CODEC);

	zassert_ok(k_thread_join(&other_thread, K_SECONDS(1)));
	zassert_ok(other_wait_ret, "the callback must not hold the driver lock");
	zassert_ok(other_ret);
	zassert_equal(s_cb_calls, 2, "callback ran %d times for two shorts", s_cb_calls);
	zassert_equal(s_cb_errors, AUDIO_CODEC_ERROR_OVERCURRENT);
}
