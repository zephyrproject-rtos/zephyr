/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <zephyr/audio/codec.h>
#include <zephyr/device.h>
#include <zephyr/drivers/audio/tlv320aic3104.h>
#include <zephyr/drivers/emul.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/i2c_emul.h>
#include <zephyr/drivers/regulator.h>
#include <zephyr/drivers/regulator/fake.h>
#include <zephyr/fff.h>
#include <zephyr/kernel.h>
#include <zephyr/pm/device.h>
#include <zephyr/ztest.h>

#include "fake_gpio.h"
#include "tlv320aic3104_emul.h"
#include "tlv320aic3104_priv.h"

#define NODE  DT_NODELABEL(tlv320aic3104_supplies)
#define CODEC DEVICE_DT_GET(NODE)
#define EMUL  EMUL_DT_GET(NODE)

#define R19_LINE1L_TO_LADC 0x13U

DEFINE_FFF_GLOBALS;

/* In the order of SLAS510G section 12 */
static const struct device *const k_rails[] = {
	DEVICE_DT_GET(DT_NODELABEL(reg_iovdd)),
	DEVICE_DT_GET(DT_NODELABEL(reg_avdd)),
	DEVICE_DT_GET(DT_NODELABEL(reg_drvdd)),
	DEVICE_DT_GET(DT_NODELABEL(reg_dvdd)),
};
#define RAIL_COUNT ARRAY_SIZE(k_rails)

static struct audio_codec_cfg s_cfg = {
	.mclk_freq = 12288000,
	.dai_type = AUDIO_DAI_TYPE_I2S,
	.dai_cfg.i2s.frame_clk_freq = 48000,
	.dai_cfg.i2s.word_size = 16,
	.dai_route = AUDIO_ROUTE_PLAYBACK_CAPTURE,
};

static int transfers;
static int64_t first_transfer_at;
static struct i2c_emul_api dead_bus_api;

static int dead_bus_transfer(const struct emul *target, struct i2c_msg *msgs, int num_msgs,
			     int addr)
{
	ARG_UNUSED(target);
	ARG_UNUSED(msgs);
	ARG_UNUSED(num_msgs);
	ARG_UNUSED(addr);

	if (transfers == 0) {
		first_transfer_at = k_uptime_get();
	}
	transfers++;

	return -EIO;
}

static void use_dead_bus(void)
{
	transfers = 0;
	dead_bus_api.transfer = dead_bus_transfer;
	EMUL->bus.i2c->mock_api = &dead_bus_api;
}

static bool rails_on_at_boot;
static int stop_at_boot;
static int transfers_at_boot;

static void check_rails(bool on)
{
	for (size_t i = 0; i < RAIL_COUNT; i++) {
		zassert_equal(regulator_is_enabled(k_rails[i]), on, "rail %zu", i);
	}
}

static void *power_setup(void)
{
	rails_on_at_boot = true;
	for (size_t i = 0; i < RAIL_COUNT; i++) {
		rails_on_at_boot = rails_on_at_boot && regulator_is_enabled(k_rails[i]);
	}

	use_dead_bus();
	stop_at_boot = audio_codec_stop(CODEC, AUDIO_DAI_DIR_TXRX);
	transfers_at_boot = transfers;
	EMUL->bus.i2c->mock_api = NULL;

	return NULL;
}

#ifdef CONFIG_PM_DEVICE

#define HOLDER_STACK_SIZE 1024U
#define SUPPLY_SETTLE_MS  5

struct rail_event {
	const struct device *rail;
	bool on;
	bool in_reset;
};

static struct rail_event events[4U * RAIL_COUNT];
static size_t event_count;
static const struct device *failing_rail;

static bool in_reset(void)
{
	const struct gpio_dt_spec reset = GPIO_DT_SPEC_GET(NODE, reset_gpios);

	return gpio_pin_get_dt(&reset) == 1;
}

static int record(const struct device *rail, bool on)
{
	if (event_count < ARRAY_SIZE(events)) {
		events[event_count] = (struct rail_event){rail, on, in_reset()};
	}
	event_count++;
	if (rail == failing_rail) {
		/* One failure */
		failing_rail = NULL;
		return -EIO;
	}

	return 0;
}

static int record_enable(const struct device *rail)
{
	return record(rail, true);
}

static int record_disable(const struct device *rail)
{
	return record(rail, false);
}

static int suspend(void)
{
	return pm_device_action_run(CODEC, PM_DEVICE_ACTION_SUSPEND);
}

static int resume(void)
{
	return pm_device_action_run(CODEC, PM_DEVICE_ACTION_RESUME);
}

static void set_property(audio_property_t property, audio_property_value_t val)
{
	zassert_ok(audio_codec_set_property(CODEC, property, AUDIO_CHANNEL_ALL, val));
}

static void power_before(void *fixture)
{
	static const struct tlv320aic3104_agc agc_off = {.enable = false};
	int ret;

	ARG_UNUSED(fixture);

	EMUL->bus.i2c->mock_api = NULL;
	fake_gpio_reset();
	failing_rail = NULL;
	ret = resume();
	zassert_true((ret == 0) || (ret == -EALREADY), "resume returned %d", ret);

	tlv320aic3104_emul_reset(EMUL);
	zassert_ok(audio_codec_configure(CODEC, &s_cfg));
	zassert_ok(audio_codec_stop(CODEC, AUDIO_DAI_DIR_TXRX));
	zassert_ok(tlv320aic3104_agc_set(CODEC, AUDIO_CHANNEL_ALL, &agc_off));
	set_property(AUDIO_PROPERTY_INPUT_VOLUME, (audio_property_value_t){.vol = 0});
	set_property(AUDIO_PROPERTY_OUTPUT_VOLUME, (audio_property_value_t){.vol = 0});
	zassert_ok(audio_codec_route_input(CODEC, AUDIO_CHANNEL_ALL, TLV320AIC3104_INPUT_LINE2));

	event_count = 0;
	regulator_fake_enable_fake.custom_fake = record_enable;
	regulator_fake_disable_fake.custom_fake = record_disable;
}

static void power_after(void *fixture)
{
	ARG_UNUSED(fixture);

	EMUL->bus.i2c->mock_api = NULL;
	fake_gpio_reset();
}

ZTEST(tlv320_power, test_order_and_reset_level)
{
	zassert_false(in_reset());
	zassert_ok(suspend());
	zassert_equal(event_count, RAIL_COUNT);
	zassert_ok(resume());
	zassert_equal(event_count, 2U * RAIL_COUNT);

	for (size_t i = 0; i < RAIL_COUNT; i++) {
		const struct rail_event *off = &events[i];
		const struct rail_event *on = &events[RAIL_COUNT + i];

		zassert_equal(off->rail, k_rails[RAIL_COUNT - 1U - i], "switch-off %zu", i);
		zassert_false(off->on);
		zassert_true(off->in_reset, "RESET high at switch-off %zu", i);
		zassert_equal(on->rail, k_rails[i], "switch-on %zu", i);
		zassert_true(on->on);
		zassert_true(on->in_reset, "RESET high at switch-on %zu", i);
	}
	zassert_true(in_reset(), "only a configure releases RESET");
	zassert_ok(audio_codec_configure(CODEC, &s_cfg));
	zassert_false(in_reset());
}

ZTEST(tlv320_power, test_rail_count_stays_balanced)
{
	for (int i = 0; i < 3; i++) {
		zassert_ok(suspend());
		check_rails(false);
		zassert_ok(resume());
		check_rails(true);
	}
}

ZTEST(tlv320_power, test_failed_switch_on_releases_the_other_rails)
{
	for (size_t i = 0; i < RAIL_COUNT; i++) {
		zassert_ok(suspend());
		failing_rail = k_rails[i];
		zassert_equal(resume(), -EIO, "rail %zu", i);
		check_rails(false);
		zassert_equal(audio_codec_configure(CODEC, &s_cfg), -ENODEV);

		zassert_ok(resume());
		check_rails(true);
		zassert_ok(audio_codec_configure(CODEC, &s_cfg));
	}
}

ZTEST(tlv320_power, test_failed_switch_off_keeps_the_codec_usable)
{
	for (size_t i = 0; i < RAIL_COUNT; i++) {
		failing_rail = k_rails[i];
		zassert_equal(suspend(), -EIO, "rail %zu", i);
		check_rails(true);
		zassert_equal(audio_codec_start(CODEC, AUDIO_DAI_DIR_RX), -ENODEV,
			      "the codec went through a reset");
		zassert_ok(audio_codec_configure(CODEC, &s_cfg));

		failing_rail = k_rails[i];
		zassert_equal(suspend(), -EIO, "rail %zu", i);
		zassert_ok(suspend());
		check_rails(false);
		zassert_ok(resume());
		zassert_ok(audio_codec_configure(CODEC, &s_cfg));
	}
}

ZTEST(tlv320_power, test_failed_reset_pin_switches_nothing)
{
	fake_gpio_set_configure_ret(-EIO);
	zassert_equal(suspend(), -EIO);
	zassert_equal(event_count, 0U);
	fake_gpio_set_configure_ret(0);

	zassert_ok(audio_codec_start(CODEC, AUDIO_DAI_DIR_RX), "a failed suspend changes nothing");
	zassert_ok(audio_codec_stop(CODEC, AUDIO_DAI_DIR_RX));

	zassert_ok(suspend());
	event_count = 0;
	fake_gpio_set_configure_ret(-EIO);
	zassert_equal(resume(), -EIO);
	zassert_equal(event_count, 0U);
	fake_gpio_set_configure_ret(0);
}

static void on_error(const struct device *dev, uint32_t errors)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(errors);
}

static void check_no_device(void)
{
	const audio_property_value_t vol = {.vol = -20};
	const audio_property_value_t mute = {.mute = true};
	const struct tlv320aic3104_agc agc = {.enable = false};
	int gain;

	zassert_equal(audio_codec_start(CODEC, AUDIO_DAI_DIR_RX), -ENODEV);
	zassert_equal(audio_codec_start(CODEC, AUDIO_DAI_DIR_TX), -ENODEV);
	zassert_equal(audio_codec_stop(CODEC, AUDIO_DAI_DIR_TXRX), -ENODEV);
	audio_codec_start_output(CODEC);
	audio_codec_stop_output(CODEC);
	zassert_equal(audio_codec_set_property(CODEC, AUDIO_PROPERTY_OUTPUT_VOLUME,
					       AUDIO_CHANNEL_ALL, vol),
		      -ENODEV);
	zassert_equal(audio_codec_set_property(CODEC, AUDIO_PROPERTY_OUTPUT_MUTE, AUDIO_CHANNEL_ALL,
					       mute),
		      -ENODEV);
	zassert_equal(audio_codec_set_property(CODEC, AUDIO_PROPERTY_INPUT_VOLUME,
					       AUDIO_CHANNEL_ALL, vol),
		      -ENODEV);
	zassert_equal(audio_codec_route_input(CODEC, AUDIO_CHANNEL_ALL, TLV320AIC3104_INPUT_LINE1),
		      -ENODEV);
	zassert_equal(audio_codec_route_output(CODEC, AUDIO_CHANNEL_ALL, TLV320AIC3104_OUTPUT_LOP),
		      -ENODEV);
	zassert_equal(audio_codec_clear_errors(CODEC), -ENODEV);
	zassert_equal(tlv320aic3104_agc_set(CODEC, AUDIO_CHANNEL_ALL, &agc), -ENODEV);
	zassert_equal(tlv320aic3104_agc_gain_get(CODEC, AUDIO_CHANNEL_FRONT_LEFT, &gain), -ENODEV);
	zassert_ok(audio_codec_register_error_callback(CODEC, on_error));
	zassert_ok(audio_codec_register_error_callback(CODEC, NULL));
}

ZTEST(tlv320_power, test_no_bus_access_while_off)
{
	zassert_ok(suspend());
	use_dead_bus();

	check_no_device();
	zassert_equal(audio_codec_configure(CODEC, &s_cfg), -ENODEV);

	zassert_equal(transfers, 0, "%d transfers to an unpowered codec", transfers);
	zassert_true(in_reset());
}

ZTEST(tlv320_power, test_resumed_codec_needs_a_configure)
{
	zassert_ok(suspend());
	zassert_ok(resume());
	use_dead_bus();

	check_no_device();
	zassert_equal(transfers, 0, "%d transfers to a codec in reset", transfers);

	EMUL->bus.i2c->mock_api = NULL;
	zassert_ok(audio_codec_configure(CODEC, &s_cfg));
	zassert_ok(audio_codec_start(CODEC, AUDIO_DAI_DIR_TXRX));
	zassert_ok(audio_codec_stop(CODEC, AUDIO_DAI_DIR_TXRX));
}

ZTEST(tlv320_power, test_configure_waits_for_the_supplies)
{
	int64_t start;
	int after_power_on;
	int plain;

	zassert_ok(suspend());
	zassert_ok(resume());

	use_dead_bus();
	start = k_uptime_get();
	zassert_equal(audio_codec_configure(CODEC, &s_cfg), -EIO);
	after_power_on = (int)(first_transfer_at - start);

	use_dead_bus();
	start = k_uptime_get();
	zassert_equal(audio_codec_configure(CODEC, &s_cfg), -EIO);
	plain = (int)(first_transfer_at - start);

	zassert_true((after_power_on - plain) >= SUPPLY_SETTLE_MS, "%d ms, %d ms without a wait",
		     after_power_on, plain);
}

ZTEST(tlv320_power, test_suspend_is_refused_while_a_stream_runs)
{
	static const audio_dai_dir_t dirs[] = {AUDIO_DAI_DIR_RX, AUDIO_DAI_DIR_TX};

	for (size_t i = 0; i < ARRAY_SIZE(dirs); i++) {
		zassert_ok(audio_codec_start(CODEC, dirs[i]));
		zassert_equal(suspend(), -EBUSY);
		zassert_equal(event_count, 0U);
		zassert_false(in_reset());
		zassert_ok(audio_codec_stop(CODEC, dirs[i]));
	}
	zassert_ok(suspend());
}

static K_SEM_DEFINE(lock_held, 0, 1);
static K_SEM_DEFINE(lock_release, 0, 1);
static K_THREAD_STACK_DEFINE(holder_stack, HOLDER_STACK_SIZE);
static struct k_thread holder_thread;

static void holder_entry(void *p1, void *p2, void *p3)
{
	struct tlv320aic3104_data *data = CODEC->data;

	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	(void)k_mutex_lock(&data->lock, K_FOREVER);
	k_sem_give(&lock_held);
	(void)k_sem_take(&lock_release, K_FOREVER);
	(void)k_mutex_unlock(&data->lock);
}

ZTEST(tlv320_power, test_suspend_does_not_wait_for_another_call)
{
	int64_t start;

	(void)k_thread_create(&holder_thread, holder_stack, K_THREAD_STACK_SIZEOF(holder_stack),
			      holder_entry, NULL, NULL, NULL, K_PRIO_PREEMPT(1), 0, K_NO_WAIT);
	zassert_ok(k_sem_take(&lock_held, K_SECONDS(1)));

	start = k_uptime_get();
	zassert_equal(suspend(), -EBUSY);
	zassert_equal(k_uptime_get(), start, "suspend waited");
	zassert_equal(event_count, 0U);

	k_sem_give(&lock_release);
	zassert_ok(k_thread_join(&holder_thread, K_SECONDS(1)));
	zassert_ok(suspend());
}

ZTEST(tlv320_power, test_settings_survive_a_suspend)
{
	static const uint8_t regs[] = {
		0x0F, 0x10,             /* PGA */
		0x11, 0x12, 0x13, 0x16, /* inputs */
		0x1A, 0x1B, 0x1C, 0x22, /* left AGC */
		0x1D, 0x1E, 0x1F, 0x23, /* right AGC */
		0x2B, 0x2C, 0x33, 0x41, /* DAC volume, headphone level */
		0x52, 0x5C, 0x56, 0x5D, /* line output routing and level */
	};
	static const struct tlv320aic3104_agc agc = {
		.enable = true,
		.target_level = -120,
		.max_gain = 400,
		.attack_ms = 16,
		.decay_ms = 200,
	};
	uint8_t before[ARRAY_SIZE(regs)];

	set_property(AUDIO_PROPERTY_INPUT_VOLUME, (audio_property_value_t){.vol = 100});
	set_property(AUDIO_PROPERTY_OUTPUT_VOLUME, (audio_property_value_t){.vol = -20});
	zassert_ok(audio_codec_route_input(CODEC, AUDIO_CHANNEL_ALL, TLV320AIC3104_INPUT_LINE1));
	zassert_ok(audio_codec_route_output(CODEC, AUDIO_CHANNEL_ALL, TLV320AIC3104_OUTPUT_LOP));
	zassert_ok(tlv320aic3104_agc_set(CODEC, AUDIO_CHANNEL_FRONT_LEFT, &agc));
	zassert_ok(audio_codec_start(CODEC, AUDIO_DAI_DIR_TXRX));
	for (size_t i = 0; i < ARRAY_SIZE(regs); i++) {
		before[i] = tlv320aic3104_emul_last_val(EMUL, 0, regs[i]);
	}
	zassert_ok(audio_codec_stop(CODEC, AUDIO_DAI_DIR_TXRX));

	zassert_ok(suspend());
	tlv320aic3104_emul_reset(EMUL);
	zassert_ok(resume());
	zassert_ok(audio_codec_configure(CODEC, &s_cfg));
	zassert_ok(audio_codec_start(CODEC, AUDIO_DAI_DIR_TXRX));
	for (size_t i = 0; i < ARRAY_SIZE(regs); i++) {
		const uint8_t val = tlv320aic3104_emul_last_val(EMUL, 0, regs[i]);

		zassert_equal(val, before[i], "R%u = 0x%02x, was 0x%02x", regs[i], val, before[i]);
	}

	zassert_ok(audio_codec_stop(CODEC, AUDIO_DAI_DIR_TXRX));
	zassert_ok(audio_codec_route_output(CODEC, AUDIO_CHANNEL_ALL, TLV320AIC3104_OUTPUT_HP));
}

ZTEST(tlv320_power, test_codec_without_supplies_does_not_suspend)
{
	const struct device *codec = DEVICE_DT_GET(DT_NODELABEL(tlv320aic3104_agc));

	zassert_equal(pm_device_action_run(codec, PM_DEVICE_ACTION_SUSPEND), -ENOTSUP);
	zassert_ok(audio_codec_configure(codec, &s_cfg));
}

#else

#define power_before NULL
#define power_after  NULL

#endif /* CONFIG_PM_DEVICE */

ZTEST_SUITE(tlv320_power, NULL, power_setup, power_before, power_after, NULL);

ZTEST(tlv320_power, test_supplies_are_on_after_boot)
{
	zassert_true(rails_on_at_boot);
	check_rails(true);

	tlv320aic3104_emul_reset(EMUL);
	zassert_ok(audio_codec_configure(CODEC, &s_cfg));
	zassert_ok(audio_codec_start(CODEC, AUDIO_DAI_DIR_RX));
	zassert_equal(tlv320aic3104_emul_last_val(EMUL, 0, R19_LINE1L_TO_LADC) & 0x04U, 0x04U);
	zassert_ok(audio_codec_stop(CODEC, AUDIO_DAI_DIR_RX));
}

ZTEST(tlv320_power, test_codec_needs_a_configure_after_boot)
{
	zassert_equal(stop_at_boot, -ENODEV, "stop returned %d", stop_at_boot);
	zassert_equal(transfers_at_boot, 0, "%d transfers to a codec in reset", transfers_at_boot);
}
