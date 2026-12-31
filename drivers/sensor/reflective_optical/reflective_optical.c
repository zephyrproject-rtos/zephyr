/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT reflective_optical_sensor

#include <zephyr/drivers/adc.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/pm/device.h>
#include <zephyr/pm/device_runtime.h>

LOG_MODULE_REGISTER(reflective_optical, CONFIG_SENSOR_LOG_LEVEL);

struct reflective_config {
	struct adc_dt_spec adc;
	struct gpio_dt_spec proximity;
	struct gpio_dt_spec emitter;
	uint32_t pullup_ohm;
	uint32_t pullup_uv;
	uint32_t delay_us;
};

struct reflective_data {
	uint32_t current_ua;
	int proximity;
	struct k_spinlock pm_lock;
	uint32_t users;
	bool active;
#ifdef CONFIG_SENSOR_REFLECTIVE_OPTICAL_TRIGGER
	const struct device *dev;
	struct gpio_callback gpio_cb;
#ifdef CONFIG_PM_DEVICE_RUNTIME
	struct k_work_delayable work;
#else
	struct k_work work;
#endif
	struct k_mutex lock;
	struct k_sem pending;
	const struct sensor_trigger *trigger;
	sensor_trigger_handler_t handler;
#endif
};

/* PM can run from the idle thread, so never wait for an operation to finish. */
static bool reflective_acquire(const struct device *dev)
{
	struct reflective_data *data = dev->data;
	bool active;

	if (!IS_ENABLED(CONFIG_PM_DEVICE)) {
		return true;
	}

	if (pm_device_runtime_get(dev) < 0) {
		return false;
	}

	K_SPINLOCK(&data->pm_lock) {
		active = data->active;
		if (active) {
			if (data->users == 0U) {
				pm_device_busy_set(dev);
			}
			data->users++;
		}
	}

	if (!active) {
		(void)pm_device_runtime_put(dev);
	}
	return active;
}

static void reflective_release(const struct device *dev)
{
	struct reflective_data *data = dev->data;

	if (!IS_ENABLED(CONFIG_PM_DEVICE)) {
		return;
	}

	K_SPINLOCK(&data->pm_lock) {
		data->users--;
		if (data->users == 0U) {
			pm_device_busy_clear(dev);
		}
	}
	(void)pm_device_runtime_put(dev);
}

static int reflective_get_vref(const struct adc_dt_spec *adc, uint16_t *vref_mv)
{
	int ret = adc_ref_get(adc->dev, adc->channel_cfg.reference, vref_mv);

	if (ret == -ENOTSUP || ret == -ENODATA) {
		*vref_mv = adc->vref_mv;
	} else if (ret != 0) {
		return ret;
	}

	return *vref_mv == 0U ? -ENODATA : 0;
}

static int reflective_read_current(const struct reflective_config *cfg, uint32_t *current_ua)
{
	/* Some ADCs store even a 12-bit sample in a 32-bit word. */
	uint32_t raw = 0;
	struct adc_sequence seq = {
		.buffer = &raw,
		.buffer_size = sizeof(raw),
	};
	uint16_t vref_mv;
	int32_t uv;
	int ret;

	ret = adc_sequence_init_dt(&cfg->adc, &seq);
	if (ret != 0) {
		return ret;
	}

	/* Some controllers share gain and reference settings across channels. */
	ret = adc_channel_setup_dt(&cfg->adc);
	if (ret != 0) {
		/* Some ADCs reject setup when the reference is unavailable. */
		if (ret == -ENOTSUP && reflective_get_vref(&cfg->adc, &vref_mv) == -ENODATA) {
			return -ENODATA;
		}
		return ret;
	}

	ret = adc_read_dt(&cfg->adc, &seq);
	if (ret != 0) {
		return ret;
	}

	ret = reflective_get_vref(&cfg->adc, &vref_mv);
	if (ret != 0) {
		return ret;
	}

	/* A 16-bit store occupies the high half of a big-endian word. */
	if (IS_ENABLED(CONFIG_BIG_ENDIAN) && seq.resolution <= 16U && raw > UINT16_MAX) {
		raw >>= 16;
	}
	uv = raw;
	ret = adc_raw_to_microvolts(vref_mv, cfg->adc.channel_cfg.gain, seq.resolution, &uv);
	if (ret != 0) {
		return ret;
	}

	/* At the dark limit, ADC and supply tolerances can put the reading above VCC. */
	uint32_t drop_uv = cfg->pullup_uv - MIN((uint32_t)uv, cfg->pullup_uv);

	*current_ua = DIV_ROUND_CLOSEST((uint64_t)drop_uv, cfg->pullup_ohm);
	return 0;
}

static int reflective_fetch(const struct device *dev, enum sensor_channel chan)
{
	const struct reflective_config *cfg = dev->config;
	struct reflective_data *data = dev->data;
	int proximity = 0;
	int ret = 0;

	if (chan != SENSOR_CHAN_ALL && chan != SENSOR_CHAN_CURRENT && chan != SENSOR_CHAN_PROX) {
		return -ENOTSUP;
	}

	if (chan == SENSOR_CHAN_PROX && cfg->proximity.port == NULL) {
		return -ENOTSUP;
	}

	if (!reflective_acquire(dev)) {
		return -EBUSY;
	}

	if (chan != SENSOR_CHAN_CURRENT && cfg->proximity.port != NULL) {
		proximity = gpio_pin_get_dt(&cfg->proximity);
		if (proximity < 0) {
			ret = proximity;
			goto out;
		}
	}

	if (chan != SENSOR_CHAN_PROX) {
#if defined(CONFIG_MULTITHREADING) && DT_NUM_INST_STATUS_OKAY(DT_DRV_COMPAT) > 1
		/* Keep setup and conversion together for instances sharing an ADC. */
		static K_MUTEX_DEFINE(adc_lock);

		k_mutex_lock(&adc_lock, K_FOREVER);
		ret = reflective_read_current(cfg, &data->current_ua);
		k_mutex_unlock(&adc_lock);
#else
		ret = reflective_read_current(cfg, &data->current_ua);
#endif
		if (ret != 0) {
			goto out;
		}
	}

	if (chan != SENSOR_CHAN_CURRENT) {
		data->proximity = proximity;
	}

out:
	reflective_release(dev);
	return ret;
}

static int reflective_get(const struct device *dev, enum sensor_channel chan,
			  struct sensor_value *val)
{
	const struct reflective_config *cfg = dev->config;
	const struct reflective_data *data = dev->data;

	if (chan == SENSOR_CHAN_CURRENT) {
		return sensor_value_from_micro(val, data->current_ua);
	}

	if (chan == SENSOR_CHAN_PROX && cfg->proximity.port != NULL) {
		val->val1 = data->proximity;
		val->val2 = 0;
		return 0;
	}

	return -ENOTSUP;
}

#ifdef CONFIG_SENSOR_REFLECTIVE_OPTICAL_TRIGGER
/* ADC completion work may need the system queue while a handler fetches a sample. */
static struct k_work_q trigger_queue;

static void reflective_submit(struct reflective_data *data)
{
#ifdef CONFIG_PM_DEVICE_RUNTIME
	k_work_schedule_for_queue(&trigger_queue, &data->work, K_NO_WAIT);
#else
	k_work_submit_to_queue(&trigger_queue, &data->work);
#endif
}

static bool reflective_suspending(const struct device *dev)
{
	enum pm_device_state state;

	return IS_ENABLED(CONFIG_PM_DEVICE_RUNTIME_ASYNC) &&
	       pm_device_state_get(dev, &state) == 0 && state == PM_DEVICE_STATE_SUSPENDING;
}

static int reflective_queue_init(void)
{
	static K_KERNEL_STACK_DEFINE(stack, CONFIG_SENSOR_REFLECTIVE_OPTICAL_THREAD_STACK_SIZE);
	const struct k_work_queue_config config = {.name = "reflective_optical"};

	k_work_queue_start(&trigger_queue, stack, K_KERNEL_STACK_SIZEOF(stack),
			   CONFIG_SYSTEM_WORKQUEUE_PRIORITY, &config);
	return 0;
}

SYS_INIT(reflective_queue_init, POST_KERNEL, CONFIG_KERNEL_INIT_PRIORITY_DEFAULT);

static void reflective_work(struct k_work *work)
{
#ifdef CONFIG_PM_DEVICE_RUNTIME
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct reflective_data *data = CONTAINER_OF(dwork, struct reflective_data, work);
#else
	struct reflective_data *data = CONTAINER_OF(work, struct reflective_data, work);
#endif

	/*
	 * Keep the caller-owned trigger valid until the handler returns.
	 * The recursive mutex also lets a handler unregister itself.
	 */
	k_mutex_lock(&data->lock, K_FOREVER);
	if (data->handler == NULL || k_sem_count_get(&data->pending) == 0U) {
		goto out;
	}

#ifdef CONFIG_PM_DEVICE_RUNTIME
	if (pm_device_runtime_usage(data->dev) == 0) {
		bool active;

		K_SPINLOCK(&data->pm_lock) {
			active = data->active;
		}

		/*
		 * pm_device_runtime_disable() clears the runtime flag only after
		 * resume returns. Keep the edge if the worker ran before then.
		 */
		if (active && !reflective_suspending(data->dev)) {
			k_work_schedule_for_queue(&trigger_queue, dwork, K_TICKS(1));
		}
		goto out;
	}
#endif

	if (!reflective_acquire(data->dev)) {
		goto out;
	}

	if (k_sem_take(&data->pending, K_NO_WAIT) == 0) {
		data->handler(data->dev, data->trigger);
	}
	reflective_release(data->dev);

	/* Give other instances a turn between edges. */
	if (k_sem_count_get(&data->pending) != 0U) {
		reflective_submit(data);
	}
out:
	k_mutex_unlock(&data->lock);
}

static void reflective_interrupt(const struct device *port, struct gpio_callback *cb, uint32_t pins)
{
	struct reflective_data *data = CONTAINER_OF(cb, struct reflective_data, gpio_cb);

	/* A delayed runtime suspend leaves the comparator interrupt enabled. */
	if (reflective_suspending(data->dev)) {
		return;
	}

	/* Submissions of an already queued work item are coalesced. */
	k_sem_give(&data->pending);
	reflective_submit(data);
}

static int reflective_trigger_set(const struct device *dev, const struct sensor_trigger *trig,
				  sensor_trigger_handler_t handler)
{
	const struct reflective_config *cfg = dev->config;
	struct reflective_data *data = dev->data;
	int ret = 0;

	if (cfg->proximity.port == NULL || trig->type != SENSOR_TRIG_NEAR_FAR ||
	    trig->chan != SENSOR_CHAN_PROX) {
		return -ENOTSUP;
	}

	k_mutex_lock(&data->lock, K_FOREVER);
	if (!reflective_acquire(dev)) {
		k_mutex_unlock(&data->lock);
		return -EBUSY;
	}

	/* Leave polling available on GPIO controllers without callbacks. */
	if (handler != NULL && data->dev == NULL) {
		data->dev = dev;
		ret = gpio_add_callback(cfg->proximity.port, &data->gpio_cb);
		if (ret != 0) {
			data->dev = NULL;
			goto out;
		}
	}

	if (handler == NULL && data->handler != NULL) {
		ret = gpio_pin_interrupt_configure_dt(&cfg->proximity, GPIO_INT_DISABLE);
		if (ret != 0) {
			goto out;
		}
	}

	/*
	 * Discard old edges before enabling a new registration. A queued
	 * worker will take only edges counted after this point.
	 */
	k_sem_reset(&data->pending);
	if (handler != NULL && data->handler == NULL) {
		ret = gpio_pin_interrupt_configure_dt(&cfg->proximity, GPIO_INT_EDGE_BOTH);
	}

	if (ret == 0) {
		data->trigger = handler != NULL ? trig : NULL;
		data->handler = handler;
	}

out:
	reflective_release(dev);
	k_mutex_unlock(&data->lock);
	return ret;
}
#endif /* CONFIG_SENSOR_REFLECTIVE_OPTICAL_TRIGGER */

static int reflective_pm_trigger(const struct device *dev, bool enable)
{
#ifdef CONFIG_SENSOR_REFLECTIVE_OPTICAL_TRIGGER
	const struct reflective_config *cfg = dev->config;
	struct reflective_data *data = dev->data;
	int ret;

	if (data->handler != NULL) {
		if (enable) {
			/* Drop stale edges before the IRQ can deliver new ones. */
			k_sem_reset(&data->pending);
		}
		ret = gpio_pin_interrupt_configure_dt(&cfg->proximity, enable ? GPIO_INT_EDGE_BOTH
									      : GPIO_INT_DISABLE);
		return ret;
	}
#endif
	return 0;
}

static void reflective_activate(const struct device *dev)
{
	struct reflective_data *data = dev->data;

	if (!IS_ENABLED(CONFIG_PM_DEVICE)) {
		return;
	}

	K_SPINLOCK(&data->pm_lock) {
		data->active = true;
	}

#ifdef CONFIG_SENSOR_REFLECTIVE_OPTICAL_TRIGGER
	const struct reflective_config *cfg = dev->config;

	/* An edge can arrive while the GPIO driver is still enabling interrupts. */
	if (cfg->proximity.port != NULL && k_sem_count_get(&data->pending) != 0U) {
		reflective_submit(data);
	}
#endif
}

static int reflective_pm_action(const struct device *dev, enum pm_device_action action)
{
	const struct reflective_config *cfg = dev->config;
	struct reflective_data *data = dev->data;
	int ret = 0;

	switch (action) {
	case PM_DEVICE_ACTION_RESUME:
		if (cfg->emitter.port != NULL) {
			ret = gpio_pin_configure_dt(&cfg->emitter, GPIO_OUTPUT_ACTIVE);
			if (ret != 0) {
				return ret;
			}
		}
		if (cfg->delay_us > 0U) {
			if (IS_ENABLED(CONFIG_MULTITHREADING) && k_can_yield()) {
				k_sleep(K_USEC(cfg->delay_us));
			} else {
				k_busy_wait(cfg->delay_us);
			}
		}
		ret = reflective_pm_trigger(dev, true);
		if (ret == 0) {
			reflective_activate(dev);
		} else if (cfg->emitter.port != NULL) {
			(void)gpio_pin_set_dt(&cfg->emitter, 0);
		}
		return ret;
	case PM_DEVICE_ACTION_SUSPEND:
		K_SPINLOCK(&data->pm_lock) {
			if (data->users != 0U) {
				ret = -EBUSY;
			} else {
				data->active = false;
			}
		}
		if (ret != 0) {
			return ret;
		}

		/* Switching the emitter off can itself change the comparator output. */
		ret = reflective_pm_trigger(dev, false);
		if (ret != 0) {
			reflective_activate(dev);
			return ret;
		}
		if (cfg->emitter.port != NULL) {
			ret = gpio_pin_set_dt(&cfg->emitter, 0);
			if (ret != 0) {
				(void)reflective_pm_trigger(dev, true);
				reflective_activate(dev);
			}
		}
		return ret;
	default:
		return -ENOTSUP;
	}
}

static int reflective_init(const struct device *dev)
{
	const struct reflective_config *cfg = dev->config;
	uint16_t vref_mv;
	int ret;

	if (!adc_is_ready_dt(&cfg->adc)) {
		LOG_ERR_DEVICE_NOT_READY(cfg->adc.dev);
		return -ENODEV;
	}

	/* The voltage conversion helper takes a signed 32-bit sample. */
	if (!cfg->adc.channel_cfg_dt_node_exists || cfg->adc.channel_cfg.differential ||
	    cfg->adc.resolution == 0U || cfg->adc.resolution > 31U) {
		return -ENOTSUP;
	}

	ret = adc_channel_setup_dt(&cfg->adc);
	if (ret != 0) {
		return ret;
	}

	ret = reflective_get_vref(&cfg->adc, &vref_mv);
	if (ret != 0) {
		return ret;
	}

	if (cfg->emitter.port != NULL && !gpio_is_ready_dt(&cfg->emitter)) {
		LOG_ERR_DEVICE_NOT_READY(cfg->emitter.port);
		return -ENODEV;
	}

	if (cfg->proximity.port != NULL) {
		if (!gpio_is_ready_dt(&cfg->proximity)) {
			LOG_ERR_DEVICE_NOT_READY(cfg->proximity.port);
			return -ENODEV;
		}

		ret = gpio_pin_configure_dt(&cfg->proximity, GPIO_INPUT);
		if (ret != 0) {
			return ret;
		}

#ifdef CONFIG_SENSOR_REFLECTIVE_OPTICAL_TRIGGER
		struct reflective_data *data = dev->data;

		k_mutex_init(&data->lock);
		k_sem_init(&data->pending, 0, K_SEM_MAX_LIMIT);
#ifdef CONFIG_PM_DEVICE_RUNTIME
		k_work_init_delayable(&data->work, reflective_work);
#else
		k_work_init(&data->work, reflective_work);
#endif
		gpio_init_callback(&data->gpio_cb, reflective_interrupt, BIT(cfg->proximity.pin));
#endif
	}

	return pm_device_driver_init(dev, reflective_pm_action);
}

static DEVICE_API(sensor, reflective_api) = {
	.sample_fetch = reflective_fetch,
	.channel_get = reflective_get,
#ifdef CONFIG_SENSOR_REFLECTIVE_OPTICAL_TRIGGER
	.trigger_set = reflective_trigger_set,
#endif
};

#define REFLECTIVE_DEFINE(inst)                                                                    \
	static struct reflective_data reflective_data_##inst;                                      \
	static const struct reflective_config reflective_config_##inst = {                         \
		.adc = ADC_DT_SPEC_INST_GET(inst),                                                 \
		.proximity = GPIO_DT_SPEC_INST_GET_OR(inst, int_gpios, {0}),                       \
		.emitter = GPIO_DT_SPEC_INST_GET_OR(inst, emitter_gpios, {0}),                     \
		.pullup_ohm = DT_INST_PROP(inst, pullup_ohm),                                      \
		.pullup_uv = DT_INST_PROP(inst, pullup_uv),                                        \
		.delay_us = DT_INST_PROP_OR(inst, power_on_sample_delay_us, 0),                    \
	};                                                                                         \
	PM_DEVICE_DT_INST_DEFINE(inst, reflective_pm_action);                                      \
	SENSOR_DEVICE_DT_INST_DEFINE(inst, reflective_init, PM_DEVICE_DT_INST_GET(inst),           \
				     &reflective_data_##inst, &reflective_config_##inst,           \
				     POST_KERNEL, CONFIG_SENSOR_INIT_PRIORITY, &reflective_api);

DT_INST_FOREACH_STATUS_OKAY(REFLECTIVE_DEFINE)
