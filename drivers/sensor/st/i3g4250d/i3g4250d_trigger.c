/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 RAKwireless Technology Limited
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT st_i3g4250d

#include <zephyr/kernel.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/logging/log.h>

#include "i3g4250d.h"

LOG_MODULE_DECLARE(i3g4250d, CONFIG_SENSOR_LOG_LEVEL);

/* The data ready signal can only be routed to the INT2/DRDY pin. */
static int i3g4250d_enable_drdy_int(const struct device *dev, bool enable)
{
	const struct i3g4250d_device_config *cfg = dev->config;
	stmdev_ctx_t *ctx = (stmdev_ctx_t *)&cfg->ctx;
	i3g4250d_int2_route_t int_route;
	int ret;

	ret = i3g4250d_pin_int2_route_get(ctx, &int_route);
	if (ret != 0) {
		return ret;
	}

	int_route.i2_drdy = enable ? 1U : 0U;

	return i3g4250d_pin_int2_route_set(ctx, int_route);
}

int i3g4250d_trigger_set(const struct device *dev, const struct sensor_trigger *trig,
			 sensor_trigger_handler_t handler)
{
	const struct i3g4250d_device_config *cfg = dev->config;
	stmdev_ctx_t *ctx = (stmdev_ctx_t *)&cfg->ctx;
	struct i3g4250d_data *data = dev->data;
	int16_t raw[3];
	bool enable = (handler != NULL);
	int ret;

	if (!cfg->trig_enabled) {
		LOG_ERR("trigger_set op not supported");
		return -ENOTSUP;
	}

	if (trig->type != SENSOR_TRIG_DATA_READY) {
		LOG_ERR("Unsupported sensor trigger %d", trig->type);
		return -ENOTSUP;
	}

	if ((trig->chan != SENSOR_CHAN_ALL) && (trig->chan != SENSOR_CHAN_GYRO_XYZ)) {
		LOG_ERR("Unsupported trigger channel %d", trig->chan);
		return -ENOTSUP;
	}

	ret = gpio_pin_interrupt_configure_dt(&cfg->gpio_drdy, GPIO_INT_DISABLE);
	if (ret != 0) {
		return ret;
	}

	data->drdy_handler = handler;
	data->drdy_trig = trig;

	ret = i3g4250d_enable_drdy_int(dev, enable);
	if (ret != 0) {
		return ret;
	}

	if (!enable) {
		return 0;
	}

	/* Clear a pending sample so that the line edges on the next one. */
	ret = i3g4250d_angular_rate_raw_get(ctx, raw);
	if (ret != 0) {
		return ret;
	}

	return gpio_pin_interrupt_configure_dt(&cfg->gpio_drdy, GPIO_INT_EDGE_TO_ACTIVE);
}

static void i3g4250d_handle_interrupt(const struct device *dev)
{
	const struct i3g4250d_device_config *cfg = dev->config;
	struct i3g4250d_data *data = dev->data;

	if (data->drdy_handler != NULL) {
		data->drdy_handler(dev, data->drdy_trig);
	}

	gpio_pin_interrupt_configure_dt(&cfg->gpio_drdy, GPIO_INT_EDGE_TO_ACTIVE);
}

static void i3g4250d_gpio_callback(const struct device *port, struct gpio_callback *cb,
				   uint32_t pins)
{
	struct i3g4250d_data *data = CONTAINER_OF(cb, struct i3g4250d_data, gpio_cb);
	const struct i3g4250d_device_config *cfg = data->dev->config;

	ARG_UNUSED(port);
	ARG_UNUSED(pins);

	gpio_pin_interrupt_configure_dt(&cfg->gpio_drdy, GPIO_INT_DISABLE);

#if defined(CONFIG_SENSOR_I3G4250D_TRIGGER_OWN_THREAD)
	k_sem_give(&data->gpio_sem);
#elif defined(CONFIG_SENSOR_I3G4250D_TRIGGER_GLOBAL_THREAD)
	k_work_submit(&data->work);
#endif /* CONFIG_SENSOR_I3G4250D_TRIGGER_OWN_THREAD */
}

#ifdef CONFIG_SENSOR_I3G4250D_TRIGGER_OWN_THREAD
static void i3g4250d_thread(void *p1, void *p2, void *p3)
{
	struct i3g4250d_data *data = p1;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	while (true) {
		k_sem_take(&data->gpio_sem, K_FOREVER);
		i3g4250d_handle_interrupt(data->dev);
	}
}
#endif /* CONFIG_SENSOR_I3G4250D_TRIGGER_OWN_THREAD */

#ifdef CONFIG_SENSOR_I3G4250D_TRIGGER_GLOBAL_THREAD
static void i3g4250d_work_cb(struct k_work *work)
{
	struct i3g4250d_data *data = CONTAINER_OF(work, struct i3g4250d_data, work);

	i3g4250d_handle_interrupt(data->dev);
}
#endif /* CONFIG_SENSOR_I3G4250D_TRIGGER_GLOBAL_THREAD */

int i3g4250d_init_interrupt(const struct device *dev)
{
	const struct i3g4250d_device_config *cfg = dev->config;
	struct i3g4250d_data *data = dev->data;
	int ret;

	data->dev = dev;

	if (!gpio_is_ready_dt(&cfg->gpio_drdy)) {
		LOG_ERR_DEVICE_NOT_READY(cfg->gpio_drdy.port);
		return -ENODEV;
	}

#if defined(CONFIG_SENSOR_I3G4250D_TRIGGER_OWN_THREAD)
	k_sem_init(&data->gpio_sem, 0, K_SEM_MAX_LIMIT);

	k_thread_create(&data->thread, data->thread_stack, CONFIG_SENSOR_I3G4250D_THREAD_STACK_SIZE,
			i3g4250d_thread, data, NULL, NULL,
			K_PRIO_COOP(CONFIG_SENSOR_I3G4250D_THREAD_PRIORITY), 0, K_NO_WAIT);
	k_thread_name_set(&data->thread, dev->name);
#elif defined(CONFIG_SENSOR_I3G4250D_TRIGGER_GLOBAL_THREAD)
	data->work.handler = i3g4250d_work_cb;
#endif /* CONFIG_SENSOR_I3G4250D_TRIGGER_OWN_THREAD */

	ret = gpio_pin_configure_dt(&cfg->gpio_drdy, GPIO_INPUT);
	if (ret != 0) {
		LOG_ERR("Failed configuring the data ready pin: %d", ret);
		return ret;
	}

	gpio_init_callback(&data->gpio_cb, i3g4250d_gpio_callback, BIT(cfg->gpio_drdy.pin));

	ret = gpio_add_callback(cfg->gpio_drdy.port, &data->gpio_cb);
	if (ret != 0) {
		LOG_ERR("Failed adding the data ready callback: %d", ret);
		return ret;
	}

	return i3g4250d_enable_drdy_int(dev, false);
}
