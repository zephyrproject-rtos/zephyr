/*
 * Copyright (c) 2018 STMicroelectronics
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT st_lsm6dsl

#include <zephyr/device.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/sys/__assert.h>
#include <zephyr/sys/util.h>
#include <zephyr/kernel.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/logging/log.h>
#include "lsm6dsl.h"

LOG_MODULE_DECLARE(LSM6DSL, CONFIG_SENSOR_LOG_LEVEL);

static inline void setup_irq(const struct device *dev, bool enable)
{
	const struct lsm6dsl_config *config = dev->config;

	unsigned int flags = enable
		? GPIO_INT_EDGE_TO_ACTIVE
		: GPIO_INT_DISABLE;

	gpio_pin_interrupt_configure_dt(&config->int_gpio, flags);
}

static inline void handle_irq(const struct device *dev)
{
	struct lsm6dsl_data *drv_data = dev->data;

	setup_irq(dev, false);

#if defined(CONFIG_LSM6DSL_TRIGGER_OWN_THREAD)
	k_sem_give(&drv_data->gpio_sem);
#elif defined(CONFIG_LSM6DSL_TRIGGER_GLOBAL_THREAD)
	k_work_submit(&drv_data->work);
#endif
}

static int lsm6dsl_int1_route_for_chan(enum sensor_channel chan, uint8_t *route)
{
	switch (chan) {
	case SENSOR_CHAN_ACCEL_XYZ:
		*route = LSM6DSL_MASK_INT1_CTRL_DRDY_XL;
		break;
	case SENSOR_CHAN_GYRO_XYZ:
		*route = LSM6DSL_MASK_INT1_CTRL_DRDY_G;
		break;
	case SENSOR_CHAN_ALL:
		*route = LSM6DSL_MASK_INT1_CTRL_DRDY_XL |
			 LSM6DSL_MASK_INT1_CTRL_DRDY_G;
		break;
	default:
		return -ENOTSUP;
	}

	return 0;
}

int lsm6dsl_trigger_set(const struct device *dev,
			const struct sensor_trigger *trig,
			sensor_trigger_handler_t handler)
{
	const struct lsm6dsl_config *config = dev->config;
	struct lsm6dsl_data *drv_data = dev->data;
	uint8_t route;

	__ASSERT_NO_MSG(trig->type == SENSOR_TRIG_DATA_READY);

	/* If irq_gpio is not configured in DT just return error */
	if (!config->int_gpio.port) {
		LOG_ERR("triggers not supported");
		return -ENOTSUP;
	}

	if (lsm6dsl_int1_route_for_chan(trig->chan, &route) < 0) {
		LOG_ERR("Channel %d cannot be routed to INT1.", trig->chan);
		return -ENOTSUP;
	}

	setup_irq(dev, false);

	drv_data->data_ready_handler = NULL;

	if (drv_data->hw_tf->update_reg(dev,
				LSM6DSL_REG_INT1_CTRL,
				LSM6DSL_MASK_INT1_CTRL_DRDY_XL |
				LSM6DSL_MASK_INT1_CTRL_DRDY_G,
				handler != NULL ? route : 0U) < 0) {
		LOG_ERR("Could not configure the data-ready interrupt.");
		return -EIO;
	}

	if (handler == NULL) {
		return 0;
	}

	drv_data->data_ready_route = route;
	drv_data->data_ready_handler = handler;
	drv_data->data_ready_trigger = trig;

	setup_irq(dev, true);
	if (gpio_pin_get_dt(&config->int_gpio) > 0) {
		handle_irq(dev);
	}

	return 0;
}

static void lsm6dsl_gpio_callback(const struct device *dev,
				  struct gpio_callback *cb, uint32_t pins)
{
	struct lsm6dsl_data *drv_data =
		CONTAINER_OF(cb, struct lsm6dsl_data, gpio_cb);

	ARG_UNUSED(pins);

	handle_irq(drv_data->dev);
}

static void lsm6dsl_thread_cb(const struct device *dev)
{
	const struct lsm6dsl_config *config = dev->config;
	struct lsm6dsl_data *drv_data = dev->data;
	uint8_t consumed;

	(void)atomic_clear(&drv_data->data_ready_read);
	setup_irq(dev, true);

	if (drv_data->data_ready_handler != NULL) {
		drv_data->data_ready_handler(dev,
					     drv_data->data_ready_trigger);
	}

	consumed = (uint8_t)atomic_get(&drv_data->data_ready_read);

	if ((drv_data->data_ready_handler != NULL) &&
	    ((consumed & drv_data->data_ready_route) == drv_data->data_ready_route) &&
	    (gpio_pin_get_dt(&config->int_gpio) > 0)) {
		handle_irq(dev);
	}
}

#ifdef CONFIG_LSM6DSL_TRIGGER_OWN_THREAD
static void lsm6dsl_thread(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	const struct device *dev = p1;
	struct lsm6dsl_data *drv_data = dev->data;

	while (1) {
		k_sem_take(&drv_data->gpio_sem, K_FOREVER);
		lsm6dsl_thread_cb(dev);
	}
}
#endif

#ifdef CONFIG_LSM6DSL_TRIGGER_GLOBAL_THREAD
static void lsm6dsl_work_cb(struct k_work *work)
{
	struct lsm6dsl_data *drv_data =
		CONTAINER_OF(work, struct lsm6dsl_data, work);

	lsm6dsl_thread_cb(drv_data->dev);
}
#endif

int lsm6dsl_init_interrupt(const struct device *dev)
{
	const struct lsm6dsl_config *config = dev->config;
	struct lsm6dsl_data *drv_data = dev->data;

	if (!gpio_is_ready_dt(&config->int_gpio)) {
		LOG_ERR_DEVICE_NOT_READY(config->int_gpio.port);
		return -ENODEV;
	}

	gpio_pin_configure_dt(&config->int_gpio, GPIO_INPUT);

	gpio_init_callback(&drv_data->gpio_cb,
			   lsm6dsl_gpio_callback, BIT(config->int_gpio.pin));

	if (gpio_add_callback(config->int_gpio.port, &drv_data->gpio_cb) < 0) {
		LOG_ERR("Could not set gpio callback.");
		return -EIO;
	}

	drv_data->dev = dev;

#if defined(CONFIG_LSM6DSL_TRIGGER_OWN_THREAD)
	if (k_sem_init(&drv_data->gpio_sem, 0U, 1U) != 0) {
		LOG_ERR("Could not initialize the trigger semaphore.");
		return -EINVAL;
	}

	k_thread_create(&drv_data->thread, drv_data->thread_stack,
			CONFIG_LSM6DSL_THREAD_STACK_SIZE,
			lsm6dsl_thread, (void *)dev,
			NULL, NULL, K_PRIO_COOP(CONFIG_LSM6DSL_THREAD_PRIORITY),
			0, K_NO_WAIT);
#elif defined(CONFIG_LSM6DSL_TRIGGER_GLOBAL_THREAD)
	drv_data->work.handler = lsm6dsl_work_cb;
#endif

	return 0;
}
