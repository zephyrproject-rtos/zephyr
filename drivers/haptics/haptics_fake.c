/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Aditya Raj
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/device.h>
#include <zephyr/drivers/haptics.h>
#include <zephyr/drivers/haptics/haptics_fake.h>
#include <zephyr/fff.h>

#ifdef CONFIG_ZTEST
#include <zephyr/ztest.h>
#endif /* CONFIG_ZTEST */

#define DT_DRV_COMPAT zephyr_fake_haptics

DEFINE_FAKE_VALUE_FUNC(int, fake_haptics_start_output, const struct device *);
DEFINE_FAKE_VALUE_FUNC(int, fake_haptics_stop_output, const struct device *);
DEFINE_FAKE_VALUE_FUNC(int, fake_haptics_select_source, const struct device *,
		       const enum haptics_source, const union haptics_config *const);
DEFINE_FAKE_VALUE_FUNC(int, fake_haptics_calibrate, const struct device *, const uint32_t);
DEFINE_FAKE_VALUE_FUNC(int, fake_haptics_trigger, const struct device *, const uint32_t,
		       const enum haptics_trigger_type);

DEFINE_FAKE_VALUE_FUNC(int, fake_haptics_monitor_get, const struct device *,
		       const enum haptics_monitor, const enum haptics_monitor_type,
		       struct sensor_value *const);
DEFINE_FAKE_VALUE_FUNC(int, fake_haptics_monitor_set, const struct device *,
		       const enum haptics_monitor, const bool);
DEFINE_FAKE_VALUE_FUNC(int, fake_haptics_register_error_callback, const struct device *,
		       haptics_error_callback_t, void *const);
DEFINE_FAKE_VALUE_FUNC(int, fake_haptics_set_level, const struct device *,
		       const enum haptics_source, const union haptics_config *const,
		       const uint32_t);
DEFINE_FAKE_VALUE_FUNC(int, fake_haptics_set_trigger, const struct device *, const uint32_t,
		       const uint32_t, const enum haptics_source, const union haptics_config *const,
		       const uint32_t);
DEFINE_FAKE_VALUE_FUNC(int, fake_haptics_stream_samples, const struct device *,
		       const uint8_t *const, const size_t);

#ifdef CONFIG_ZTEST
static void fake_haptics_reset_rule_before(const struct ztest_unit_test *test, void *fixture)
{
	ARG_UNUSED(test);
	ARG_UNUSED(fixture);

	RESET_FAKE(fake_haptics_start_output);
	RESET_FAKE(fake_haptics_stop_output);
	RESET_FAKE(fake_haptics_select_source);

	RESET_FAKE(fake_haptics_calibrate);
	RESET_FAKE(fake_haptics_monitor_get);
	RESET_FAKE(fake_haptics_monitor_set);
	RESET_FAKE(fake_haptics_register_error_callback);
	RESET_FAKE(fake_haptics_set_level);
	RESET_FAKE(fake_haptics_set_trigger);
	RESET_FAKE(fake_haptics_stream_samples);
	RESET_FAKE(fake_haptics_trigger);
}

ZTEST_RULE(fake_haptics_reset_rule, fake_haptics_reset_rule_before, NULL);
#endif /* CONFIG_ZTEST */

static DEVICE_API(haptics, fake_haptics_driver_api) = {
	.start_output = fake_haptics_start_output,
	.stop_output = fake_haptics_stop_output,
	.select_source = fake_haptics_select_source,
	.calibrate = fake_haptics_calibrate,
	.monitor_get = fake_haptics_monitor_get,
	.monitor_set = fake_haptics_monitor_set,
	.register_error_callback = fake_haptics_register_error_callback,
	.set_level = fake_haptics_set_level,
	.set_trigger = fake_haptics_set_trigger,
	.stream_samples = fake_haptics_stream_samples,
	.trigger = fake_haptics_trigger,
};

#define FAKE_HAPTICS_INIT(inst)                                                                    \
	DEVICE_DT_INST_DEFINE(inst, NULL, NULL, NULL, NULL, POST_KERNEL,                           \
			      CONFIG_HAPTICS_INIT_PRIORITY, &fake_haptics_driver_api);

DT_INST_FOREACH_STATUS_OKAY(FAKE_HAPTICS_INIT)
