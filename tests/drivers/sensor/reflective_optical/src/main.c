/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/drivers/adc/adc_emul.h>
#include <zephyr/drivers/gpio/gpio_emul.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/pm/device.h>
#include <zephyr/pm/device_runtime.h>
#include <zephyr/ztest.h>

#define OPTICAL DT_NODELABEL(optical)
#define ANALOG  DT_NODELABEL(analog)

static const struct device *const sensor = DEVICE_DT_GET(OPTICAL);
static const struct device *const adc = DEVICE_DT_GET(DT_NODELABEL(adc0));
static const struct gpio_dt_spec out = GPIO_DT_SPEC_GET(OPTICAL, int_gpios);
static const struct sensor_trigger near_far = {
	.type = SENSOR_TRIG_NEAR_FAR,
	.chan = SENSOR_CHAN_PROX,
};
static K_SEM_DEFINE(triggered, 0, K_SEM_MAX_LIMIT);

static void on_change(const struct device *dev, const struct sensor_trigger *trig)
{
	zassert_false(k_is_in_isr());
	zassert_equal_ptr(dev, sensor);
	zassert_equal_ptr(trig, &near_far);
	k_sem_give(&triggered);
}

ZTEST(reflective, test_shared_adc)
{
	struct adc_dt_spec spec = ADC_DT_SPEC_GET(OPTICAL);
	struct sensor_value val;

	zassert_ok(adc_emul_const_value_set(adc, 0, 1650));
	/* Another ADC user changed the gain between conversions. */
	spec.channel_cfg.gain = ADC_GAIN_1_2;
	zassert_ok(adc_channel_setup_dt(&spec));
	zassert_ok(sensor_sample_fetch_chan(sensor, SENSOR_CHAN_CURRENT));
	zassert_ok(sensor_channel_get(sensor, SENSOR_CHAN_CURRENT, &val));
	zassert_equal(sensor_value_to_micro(&val), 165);
}

static int try_suspend(const struct device *dev, unsigned int chan, void *data, uint32_t *value)
{
	int *suspend_result = data;

	*suspend_result = pm_device_action_run(sensor, PM_DEVICE_ACTION_SUSPEND);
	*value = 1650;
	return 0;
}

ZTEST(reflective, test_suspend_during_fetch)
{
	int suspend_result = 0;

	zassert_ok(adc_emul_value_func_set(adc, 0, try_suspend, &suspend_result));
	zassert_ok(sensor_sample_fetch(sensor));
	zassert_ok(adc_emul_const_value_set(adc, 0, 1650));
	zassert_equal(suspend_result, -EBUSY);
	zassert_false(pm_device_is_busy(sensor));
	zassert_ok(pm_device_action_run(sensor, PM_DEVICE_ACTION_SUSPEND));
	zassert_ok(pm_device_action_run(sensor, PM_DEVICE_ACTION_RESUME));
}

ZTEST(reflective, test_current)
{
	struct sensor_value val;
	/* A 4096 mV reference at 12 bits gives 1 mV per count. */
	static const struct {
		uint16_t raw;
		int32_t ua;
	} cases[] = {
		{0, 330}, {1650, 165}, {3295, 1}, {3300, 0}, {3310, 0},
	};

	for (size_t i = 0; i < ARRAY_SIZE(cases); i++) {
		zassert_ok(adc_emul_const_raw_value_set(adc, 0, cases[i].raw));
		zassert_ok(sensor_sample_fetch_chan(sensor, SENSOR_CHAN_CURRENT));
		zassert_ok(sensor_channel_get(sensor, SENSOR_CHAN_CURRENT, &val));
		zassert_equal(sensor_value_to_micro(&val), cases[i].ua);
	}
}

ZTEST(reflective, test_analog_only)
{
	const struct device *analog = DEVICE_DT_GET(ANALOG);
	struct sensor_value val;

	zassert_true(device_is_ready(analog));
	/* A 24-bit ADC returns 32-bit samples. This code represents 1000 mV. */
	zassert_ok(adc_emul_const_raw_value_set(adc, 1, 1000U << 12));
	zassert_ok(sensor_sample_fetch(analog));
	zassert_ok(sensor_channel_get(analog, SENSOR_CHAN_CURRENT, &val));
	zassert_equal(sensor_value_to_micro(&val), 1000);
	zassert_equal(sensor_sample_fetch_chan(analog, SENSOR_CHAN_PROX), -ENOTSUP);
	zassert_equal(sensor_channel_get(analog, SENSOR_CHAN_PROX, &val), -ENOTSUP);
	zassert_equal(sensor_trigger_set(analog, &near_far, on_change), -ENOTSUP);
}

ZTEST(reflective, test_missing_reference)
{
	struct sensor_value val;
	int ret;

	zassert_ok(adc_emul_const_raw_value_set(adc, 0, 1650));
	zassert_ok(sensor_sample_fetch_chan(sensor, SENSOR_CHAN_CURRENT));
	zassert_ok(adc_emul_ref_voltage_set(adc, ADC_REF_INTERNAL, 0));
	ret = sensor_sample_fetch_chan(sensor, SENSOR_CHAN_CURRENT);
	zassert_ok(adc_emul_ref_voltage_set(adc, ADC_REF_INTERNAL, 4096));
	zassert_equal(ret, -ENODATA);
	zassert_ok(sensor_channel_get(sensor, SENSOR_CHAN_CURRENT, &val));
	zassert_equal(sensor_value_to_micro(&val), 165);
}

static int adc_error(const struct device *dev, unsigned int chan, void *data, uint32_t *value)
{
	return -EIO;
}

ZTEST(reflective, test_fetch_channels)
{
	struct sensor_value val;

	zassert_ok(gpio_emul_input_set_dt(&out, 1));
	zassert_ok(adc_emul_const_raw_value_set(adc, 0, 2300));
	zassert_ok(sensor_sample_fetch(sensor));
	zassert_ok(sensor_channel_get(sensor, SENSOR_CHAN_CURRENT, &val));
	zassert_equal(sensor_value_to_micro(&val), 100);
	zassert_ok(adc_emul_value_func_set(adc, 0, adc_error, NULL));
	zassert_ok(gpio_emul_input_set_dt(&out, 0));
	zassert_equal(sensor_sample_fetch(sensor), -EIO);
	zassert_false(pm_device_is_busy(sensor));
	zassert_ok(sensor_channel_get(sensor, SENSOR_CHAN_PROX, &val));
	zassert_equal(val.val1, 0);
	zassert_ok(sensor_sample_fetch_chan(sensor, SENSOR_CHAN_PROX));
	zassert_ok(sensor_channel_get(sensor, SENSOR_CHAN_PROX, &val));
	zassert_equal(val.val1, 1);
	zassert_ok(sensor_channel_get(sensor, SENSOR_CHAN_CURRENT, &val));
	zassert_equal(sensor_value_to_micro(&val), 100);
	zassert_equal(sensor_sample_fetch_chan(sensor, SENSOR_CHAN_DISTANCE), -ENOTSUP);
	zassert_equal(sensor_channel_get(sensor, SENSOR_CHAN_DISTANCE, &val), -ENOTSUP);
}

ZTEST(reflective, test_near_far)
{
	static const struct sensor_trigger invalid = {
		.type = SENSOR_TRIG_NEAR_FAR,
		.chan = SENSOR_CHAN_CURRENT,
	};

	zassert_equal(sensor_trigger_set(sensor, &invalid, on_change), -ENOTSUP);
	zassert_ok(gpio_emul_input_set_dt(&out, 1));
	zassert_ok(sensor_trigger_set(sensor, &near_far, on_change));
	zassert_ok(pm_device_action_run(sensor, PM_DEVICE_ACTION_SUSPEND));
	zassert_ok(gpio_emul_input_set_dt(&out, 0));
	zassert_equal(k_sem_take(&triggered, K_MSEC(10)), -EAGAIN);
	zassert_ok(gpio_emul_input_set_dt(&out, 1));
	zassert_ok(pm_device_action_run(sensor, PM_DEVICE_ACTION_RESUME));
	zassert_ok(gpio_emul_input_set_dt(&out, 0));
	zassert_ok(k_sem_take(&triggered, K_MSEC(100)));
	zassert_ok(gpio_emul_input_set_dt(&out, 1));
	zassert_ok(k_sem_take(&triggered, K_MSEC(100)));
	zassert_ok(sensor_trigger_set(sensor, &near_far, NULL));
	zassert_ok(gpio_emul_input_set_dt(&out, 0));
	zassert_equal(k_sem_take(&triggered, K_MSEC(10)), -EAGAIN);
}

static bool inject_edge;

/* Inject the first edge after IRQ enable, before the PM resume callback returns. */
void sys_trace_gpio_pin_interrupt_configure_exit_user(const struct device *port, gpio_pin_t pin,
						      int ret)
{
	if (inject_edge && port == out.port && pin == out.pin && ret == 0) {
		inject_edge = false;
		zassert_ok(gpio_emul_input_set_dt(&out, 0));
		k_yield();
	}
}

ZTEST(reflective, test_edge_during_resume)
{
	zassert_ok(gpio_emul_input_set_dt(&out, 1));
	zassert_ok(sensor_trigger_set(sensor, &near_far, on_change));
	zassert_ok(pm_device_action_run(sensor, PM_DEVICE_ACTION_SUSPEND));
	inject_edge = true;
	zassert_ok(pm_device_action_run(sensor, PM_DEVICE_ACTION_RESUME));
	zassert_false(inject_edge);
	zassert_ok(k_sem_take(&triggered, K_MSEC(100)));
	zassert_equal(k_sem_take(&triggered, K_MSEC(10)), -EAGAIN);
	zassert_ok(sensor_trigger_set(sensor, &near_far, NULL));
}

static K_SEM_DEFINE(converted, 0, 1);

static void conversion_done(struct k_work *work)
{
	k_sem_give(&converted);
}

static int deferred_adc(const struct device *dev, unsigned int chan, void *data, uint32_t *value)
{
	static K_WORK_DEFINE(completion, conversion_done);

	/* Model an ADC whose conversion is completed by the system workqueue. */
	*value = 1650;
	k_work_submit(&completion);
	return k_sem_take(&converted, K_MSEC(100));
}

static void fetch_on_change(const struct device *dev, const struct sensor_trigger *trig)
{
	zassert_ok(sensor_sample_fetch(dev));
	k_sem_give(&triggered);
}

ZTEST(reflective, test_fetch_from_trigger)
{
	zassert_ok(adc_emul_value_func_set(adc, 0, deferred_adc, NULL));
	zassert_ok(gpio_emul_input_set_dt(&out, 1));
	zassert_ok(sensor_trigger_set(sensor, &near_far, fetch_on_change));
	zassert_ok(gpio_emul_input_set_dt(&out, 0));
	zassert_ok(k_sem_take(&triggered, K_MSEC(300)));
	zassert_ok(sensor_trigger_set(sensor, &near_far, NULL));
	zassert_ok(adc_emul_const_value_set(adc, 0, 1650));
}

static void arm_trigger(void)
{
	zassert_ok(gpio_emul_input_set_dt(&out, 1));
	zassert_ok(sensor_trigger_set(sensor, &near_far, on_change));
}

ZTEST(reflective, test_runtime_fetch_from_suspend)
{
	struct sensor_value val;
	enum pm_device_state state;
	int ret;

	zassert_ok(adc_emul_const_value_set(adc, 0, 1650));
	zassert_ok(pm_device_runtime_enable(sensor));
	zassert_equal(pm_device_runtime_usage(sensor), 0);

	/* Fetch without an application-held runtime PM reference. */
	ret = sensor_sample_fetch(sensor);
	zassert_equal(pm_device_runtime_usage(sensor), 0);
	zassert_ok(pm_device_state_get(sensor, &state));
	zassert_equal(state, PM_DEVICE_STATE_SUSPENDED);
	zassert_ok(pm_device_runtime_disable(sensor));
	zassert_ok(ret);
	zassert_ok(sensor_channel_get(sensor, SENSOR_CHAN_CURRENT, &val));
	zassert_equal(sensor_value_to_micro(&val), 165);
}

ZTEST(reflective, test_runtime_disable_edge)
{
	zassert_ok(pm_device_runtime_enable(sensor));
	zassert_ok(pm_device_runtime_get(sensor));
	arm_trigger();
	zassert_ok(pm_device_runtime_put(sensor));

	/* Disabling runtime PM resumes the device with a zero usage count. */
	inject_edge = true;
	zassert_ok(pm_device_runtime_disable(sensor));
	zassert_false(inject_edge);
	zassert_ok(k_sem_take(&triggered, K_MSEC(100)));
	zassert_equal(k_sem_take(&triggered, K_MSEC(10)), -EAGAIN);
	zassert_ok(gpio_emul_input_set_dt(&out, 1));
	zassert_ok(k_sem_take(&triggered, K_MSEC(100)));
	zassert_ok(sensor_trigger_set(sensor, &near_far, NULL));
}

ZTEST(reflective, test_queued_edges)
{
	arm_trigger();
	/* Queue both edges before the trigger thread runs. */
	k_sched_lock();
	zassert_ok(gpio_emul_input_set_dt(&out, 0));
	zassert_ok(gpio_emul_input_set_dt(&out, 1));
	k_sched_unlock();
	zassert_ok(k_sem_take(&triggered, K_MSEC(100)));
	zassert_ok(k_sem_take(&triggered, K_MSEC(100)));
	zassert_equal(k_sem_take(&triggered, K_MSEC(10)), -EAGAIN);
	zassert_ok(sensor_trigger_set(sensor, &near_far, NULL));
}

ZTEST(reflective, test_pending_suspend)
{
	int ret;

	zassert_ok(pm_device_runtime_enable(sensor));
	zassert_ok(pm_device_runtime_get(sensor));
	arm_trigger();
	zassert_ok(pm_device_runtime_put_async(sensor, K_MSEC(100)));
	/* The comparator can still change before the delayed suspend runs. */
	zassert_ok(gpio_emul_input_set_dt(&out, 0));
	ret = k_sem_take(&triggered, K_MSEC(20));

	zassert_ok(pm_device_runtime_get(sensor));
	zassert_ok(gpio_emul_input_set_dt(&out, 1));
	zassert_ok(k_sem_take(&triggered, K_MSEC(100)));
	zassert_ok(sensor_trigger_set(sensor, &near_far, NULL));
	zassert_ok(pm_device_runtime_put(sensor));
	zassert_ok(pm_device_runtime_disable(sensor));
	zassert_equal(ret, -EAGAIN);
	zassert_equal(k_sem_take(&triggered, K_NO_WAIT), -EBUSY);
}

static K_SEM_DEFINE(replaced, 0, K_SEM_MAX_LIMIT);

static void replacement(const struct device *dev, const struct sensor_trigger *trig)
{
	k_sem_give(&replaced);
}

ZTEST(reflective, test_replace_pending_trigger)
{
	arm_trigger();
	k_sched_lock();
	zassert_ok(gpio_emul_input_set_dt(&out, 0));
	zassert_ok(sensor_trigger_set(sensor, &near_far, replacement));
	k_sched_unlock();
	zassert_equal(k_sem_take(&replaced, K_MSEC(20)), -EAGAIN);
	zassert_equal(k_sem_take(&triggered, K_NO_WAIT), -EBUSY);
	zassert_ok(gpio_emul_input_set_dt(&out, 1));
	zassert_ok(k_sem_take(&replaced, K_MSEC(100)));
	zassert_ok(sensor_trigger_set(sensor, &near_far, NULL));
}

static void rearm(const struct device *dev, const struct sensor_trigger *trig)
{
	zassert_ok(sensor_trigger_set(dev, trig, NULL));
	zassert_ok(sensor_trigger_set(dev, trig, on_change));
	/* The next edge arrives before the original handler returns. */
	zassert_ok(gpio_emul_input_set_dt(&out, 1));
}

ZTEST(reflective, test_rearm_in_callback)
{
	zassert_ok(gpio_emul_input_set_dt(&out, 1));
	zassert_ok(sensor_trigger_set(sensor, &near_far, rearm));
	zassert_ok(gpio_emul_input_set_dt(&out, 0));
	zassert_ok(k_sem_take(&triggered, K_MSEC(100)));
	zassert_ok(sensor_trigger_set(sensor, &near_far, NULL));
}

static K_SEM_DEFINE(work_started, 0, 1);

static void slow_handler(const struct device *dev, const struct sensor_trigger *trig)
{
	k_sem_give(&work_started);
	k_sleep(K_MSEC(30));
	k_sem_give(&triggered);
}

ZTEST(reflective, test_runtime_put_in_handler)
{
	zassert_ok(pm_device_runtime_enable(sensor));
	zassert_ok(pm_device_runtime_get(sensor));
	zassert_ok(gpio_emul_input_set_dt(&out, 1));
	zassert_ok(sensor_trigger_set(sensor, &near_far, slow_handler));
	zassert_ok(gpio_emul_input_set_dt(&out, 0));
	zassert_ok(k_sem_take(&work_started, K_MSEC(100)));
	/* Drop the application reference while the trigger handler is asleep. */
	zassert_ok(pm_device_runtime_put_async(sensor, K_NO_WAIT));
	zassert_equal(pm_device_runtime_usage(sensor), 1);
	zassert_ok(k_sem_take(&triggered, K_MSEC(100)));
	zassert_ok(pm_device_runtime_get(sensor));
	zassert_ok(sensor_trigger_set(sensor, &near_far, NULL));
	zassert_ok(pm_device_runtime_put(sensor));
	zassert_ok(pm_device_runtime_disable(sensor));
}

ZTEST(reflective, test_unregister_running_trigger)
{
	zassert_ok(gpio_emul_input_set_dt(&out, 1));
	zassert_ok(sensor_trigger_set(sensor, &near_far, slow_handler));
	zassert_ok(gpio_emul_input_set_dt(&out, 0));
	zassert_ok(k_sem_take(&work_started, K_MSEC(100)));
	zassert_equal(pm_device_action_run(sensor, PM_DEVICE_ACTION_SUSPEND), -EBUSY);
	zassert_ok(sensor_trigger_set(sensor, &near_far, NULL));
	/* The caller may release the trigger as soon as unregister returns. */
	zassert_ok(k_sem_take(&triggered, K_NO_WAIT));
}

ZTEST(reflective, test_emitter)
{
	static const struct gpio_dt_spec emitter = GPIO_DT_SPEC_GET(OPTICAL, emitter_gpios);

	zassert_equal(gpio_emul_output_get_dt(&emitter), 1);
	zassert_ok(pm_device_action_run(sensor, PM_DEVICE_ACTION_SUSPEND));
	zassert_equal(gpio_emul_output_get_dt(&emitter), 0);
	zassert_equal(sensor_sample_fetch(sensor), -EBUSY);
	zassert_ok(pm_device_action_run(sensor, PM_DEVICE_ACTION_RESUME));
	zassert_equal(gpio_emul_output_get_dt(&emitter), 1);
}

static void *reflective_setup(void)
{
	zassert_true(device_is_ready(sensor));
	return NULL;
}

ZTEST_SUITE(reflective, NULL, reflective_setup, NULL, NULL, NULL);
