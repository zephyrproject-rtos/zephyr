/*
 * Copyright (c) 2026 Analog Devices, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/sys/util.h>
#include <zephyr/kernel.h>
#include <zephyr/drivers/sensor.h>

#include "maxm86161.h"

#include <zephyr/logging/log.h>
LOG_MODULE_DECLARE(MAXM86161, CONFIG_SENSOR_LOG_LEVEL);

#define TRIG_INDEX(trig_type) ((trig_type) - SENSOR_TRIG_PRIV_START)

struct maxm86161_trigger_mapping {
	enum sensor_trigger_type type;
	/* Index of the STATUS/INT_ENABLE register pair: 0 for STATUS1, 1 for STATUS2 */
	uint8_t reg_index;
	uint8_t bit_mask;
	uint8_t enable_mask;
};

/* Interrupt source of each supported trigger type, looked up by linear search */
static const struct maxm86161_trigger_mapping trigger_map[] = {
	{SENSOR_TRIG_DATA_READY, 0, MAXM86161_MSK_INT_STATUS1_DATA_RDY,
	 MAXM86161_MSK_INT_ENABLE1_DATA_RDY_EN},
	{SENSOR_TRIG_FIFO_WATERMARK, 0, MAXM86161_MSK_INT_STATUS1_A_FULL,
	 MAXM86161_MSK_INT_ENABLE1_A_FULL_EN},
	{(enum sensor_trigger_type)SENSOR_TRIG_MAXM86161_ALC_OVERFLOW, 0,
	 MAXM86161_MSK_INT_STATUS1_ALC_OVF, MAXM86161_MSK_INT_ENABLE1_ALC_OVF_EN},
	{(enum sensor_trigger_type)SENSOR_TRIG_MAXM86161_PROXIMITY, 0,
	 MAXM86161_MSK_INT_STATUS1_PROX_INT, MAXM86161_MSK_INT_ENABLE1_PROX_INT_EN},
	{(enum sensor_trigger_type)SENSOR_TRIG_MAXM86161_LED_COMPB, 0,
	 MAXM86161_MSK_INT_STATUS1_LED_COMPB, MAXM86161_MSK_INT_ENABLE1_LED_COMPB_EN},
	{(enum sensor_trigger_type)SENSOR_TRIG_MAXM86161_SHA_DONE, 1,
	 MAXM86161_MSK_INT_STATUS2_SHA_DONE, MAXM86161_MSK_INT_ENABLE2_SHA_DONE_EN},
};

BUILD_ASSERT(ARRAY_SIZE(trigger_map) ==
	     MAXM86161_COMMON_TRIGGER_COUNT + MAXM86161_CUSTOM_TRIGGER_COUNT,
	     "trigger_map must have one entry per trigger slot");

static inline bool maxm86161_is_custom_trigger(enum sensor_trigger_type type)
{
	return type >= SENSOR_TRIG_PRIV_START &&
	       type < (SENSOR_TRIG_PRIV_START + MAXM86161_CUSTOM_TRIGGER_COUNT);
}

static int maxm86161_get_trigger_mapping(enum sensor_trigger_type type,
					 const struct maxm86161_trigger_mapping **map)
{
	for (size_t i = 0U; i < ARRAY_SIZE(trigger_map); i++) {
		if (trigger_map[i].type == type) {
			*map = &trigger_map[i];
			return 0;
		}
	}

	return -ENOTSUP;
}

static struct maxm86161_trigger *maxm86161_get_trigger_slot(struct maxm86161_data *data,
							    enum sensor_trigger_type type)
{
	if (maxm86161_is_custom_trigger(type)) {
		return &data->custom_trigs[TRIG_INDEX(type)];
	}

	switch (type) {
	case SENSOR_TRIG_DATA_READY:
		return &data->common_trigs[0];
	case SENSOR_TRIG_FIFO_WATERMARK:
		return &data->common_trigs[1];
	default:
		return NULL;
	}
}

/* Hand an INT assertion to the trigger thread or work queue. */
static void maxm86161_trigger_dispatch(struct maxm86161_data *data)
{
#if defined(CONFIG_SENSOR_MAXM86161_TRIGGER_OWN_THREAD)
	k_sem_give(&data->gpio_sem);
#elif defined(CONFIG_SENSOR_MAXM86161_TRIGGER_GLOBAL_THREAD)
	k_work_submit(&data->work);
#else
	ARG_UNUSED(data);
#endif
}

/*
 * Arm the INT edge interrupt for trigger dispatch. INT stays low until the
 * status registers are read, dispatch it if INT is already asserted after the GPIO is armed.
 */
static int maxm86161_trigger_arm_irq(const struct device *dev)
{
	const struct maxm86161_config *config = dev->config;
	int ret;

	ret = gpio_pin_interrupt_configure_dt(&config->interrupt_gpio, GPIO_INT_EDGE_FALLING);
	if (ret != 0) {
		return ret;
	}

	ret = gpio_pin_get_dt(&config->interrupt_gpio);
	if (ret < 0) {
		return ret;
	}

	/*
	 * An edge between the configuration above and the level read is also
	 * dispatched by the GPIO callback; the extra pass reads cleared status.
	 */
	if (ret == 1) {
		(void)gpio_pin_interrupt_configure_dt(&config->interrupt_gpio, GPIO_INT_DISABLE);
		maxm86161_trigger_dispatch(dev->data);
	}

	return 0;
}

#if defined(CONFIG_SENSOR_MAXM86161_TRIGGER_OWN_THREAD) ||                                         \
	defined(CONFIG_SENSOR_MAXM86161_TRIGGER_GLOBAL_THREAD)
static void maxm86161_thread_cb(const struct device *dev)
{
	const struct maxm86161_config *config = dev->config;
	struct maxm86161_data *data = dev->data;
	uint8_t status[2] = { 0 };
	int ret;

	/* Read and clear the interrupt status registers (STATUS1, STATUS2) */
	if (data->status1_cache_ready) {
		status[0] = data->status1_cache;
		ret = i2c_reg_read_byte_dt(&config->i2c, MAXM86161_REG_INT_STATUS2, &status[1]);
		if (ret) {
			LOG_ERR("Failed to read STATUS2 register: %d", ret);
			goto re_enable;
		}
		data->status1_cache_ready = false;
	} else {
		ret = i2c_burst_read_dt(&config->i2c, MAXM86161_REG_INT_STATUS1,
					status, sizeof(status));
		if (ret < 0) {
			LOG_ERR("Failed to read interrupt status: %d", ret);
			goto re_enable;
		}
	}
	data->status1_cache = status[0];

	k_mutex_lock(&data->trigger_mutex, K_FOREVER);

	/* Track proximity object-detection transitions */
	if (status[0] & MAXM86161_MSK_INT_STATUS1_PROX_INT) {
		data->prox_attr.object_detected = !data->prox_attr.object_detected;
		if (data->prox_attr.object_detected) {
			data->prox_attr.prox_transition_time = k_uptime_get();
		}
	}

	/* Die-temperature data-ready */
	if ((status[0] & MAXM86161_MSK_INT_STATUS1_DIE_TEMP_RDY) &&
	    data->die_drdy_trigger.trig_handler != NULL) {
		data->die_drdy_trigger.trig_handler(dev, data->die_drdy_trigger.trig);
	}

	/* Data-ready (common trigger slot 0) */
	if ((status[0] & MAXM86161_MSK_INT_STATUS1_DATA_RDY) &&
	    data->common_trigs[0].trig_handler != NULL) {
		data->common_trigs[0].trig_handler(dev, data->common_trigs[0].trig);
	}

	/* FIFO almost-full / watermark (common trigger slot 1) */
	if ((status[0] & MAXM86161_MSK_INT_STATUS1_A_FULL) &&
	    data->common_trigs[1].trig_handler != NULL) {
		/*
		 * Picket-fence settling: while proximity mode is active, suppress
		 * the FIFO burst that immediately follows a proximity transition
		 * since those samples are not yet stable.
		 */
		if (data->prox_attr.enabled &&
		    (k_uptime_get() - data->prox_attr.prox_transition_time) <
		    MAXM86161_PROX_SETTLE_MS) {
			i2c_reg_update_byte_dt(&config->i2c, MAXM86161_REG_FIFO_CONFIG2,
					       MAXM86161_MSK_FIFO_FLUSH,
					       FIELD_PREP(MAXM86161_MSK_FIFO_FLUSH, true));
		} else {
			data->common_trigs[1].trig_handler(dev, data->common_trigs[1].trig);
		}
	}

	/* Custom (private) triggers */
	for (size_t i = 0U; i < ARRAY_SIZE(trigger_map); i++) {
		const struct maxm86161_trigger_mapping *map = &trigger_map[i];
		struct maxm86161_trigger *slot;

		if (!maxm86161_is_custom_trigger(map->type)) {
			continue;
		}

		slot = &data->custom_trigs[TRIG_INDEX(map->type)];
		if (((status[map->reg_index] & map->bit_mask) != 0U) &&
		    (slot->trig_handler != NULL)) {
			slot->trig_handler(dev, slot->trig);
		}
	}

	k_mutex_unlock(&data->trigger_mutex);

re_enable:
#ifdef CONFIG_SENSOR_MAXM86161_STREAM
	if (atomic_test_bit(&data->stream_mode, 0)) {
		return;
	}
#endif /* CONFIG_SENSOR_MAXM86161_STREAM */
	ret = maxm86161_trigger_arm_irq(dev);
	if (ret != 0) {
		LOG_ERR("Failed to re-enable interrupt: %d", ret);
	}
}
#endif /* CONFIG_SENSOR_MAXM86161_TRIGGER_{OWN,GLOBAL}_THREAD */

static void maxm86161_gpio_callback(const struct device *dev, struct gpio_callback *cb,
				    uint32_t pins)
{
	struct maxm86161_data *data = CONTAINER_OF(cb, struct maxm86161_data, gpio_cb);
	const struct maxm86161_config *config = data->dev->config;

	gpio_pin_interrupt_configure_dt(&config->interrupt_gpio, GPIO_INT_DISABLE);
#ifdef CONFIG_SENSOR_MAXM86161_STREAM
	int ret;

	if (atomic_test_bit(&data->stream_mode, 0)) {
		data->status1_cache_ready = false;

		if (data->iodev_sqe != NULL) {
			maxm86161_stream_irq_handler(data->dev);
		} else {
			LOG_DBG("Stream IRQ with no pending SQE - interrupt dropped");
			ret = gpio_pin_interrupt_configure_dt(&config->interrupt_gpio,
							      GPIO_INT_EDGE_FALLING);
			if (ret) {
				LOG_ERR("Failed to re-enable interrupt: %d", ret);
			}
		}
		return;
	}
#endif

	maxm86161_trigger_dispatch(data);
}

#if defined(CONFIG_SENSOR_MAXM86161_TRIGGER_OWN_THREAD)
/**
 * @brief Dedicated interrupt processing thread entry point.
 *
 * @param data Pointer to the driver data structure.
 */
static void maxm86161_thread(struct maxm86161_data *data)
{
	while (true) {
		k_sem_take(&data->gpio_sem, K_FOREVER);
		maxm86161_thread_cb(data->dev);
	}
}

#elif defined(CONFIG_SENSOR_MAXM86161_TRIGGER_GLOBAL_THREAD)
/**
 * @brief System workqueue callback for interrupt processing.
 *
 * @param work Pointer to the work item.
 */
static void maxm86161_work_cb(struct k_work *work)
{
	struct maxm86161_data *data = CONTAINER_OF(work, struct maxm86161_data, work);

	maxm86161_thread_cb(data->dev);
}
#endif

int maxm86161_trigger_set(const struct device *dev, const struct sensor_trigger *trig,
			  sensor_trigger_handler_t handler)
{
	struct maxm86161_data *data = dev->data;
	const struct maxm86161_config *config = dev->config;
	const struct maxm86161_trigger_mapping *map;
	struct maxm86161_trigger *slot;
	uint8_t int_en_reg;
	uint8_t enable_mask;
	int ret;

	/* Without a trigger thread no handler is dispatched (stream-only build) */
	if (!IS_ENABLED(CONFIG_SENSOR_MAXM86161_TRIGGER_OWN_THREAD) &&
	    !IS_ENABLED(CONFIG_SENSOR_MAXM86161_TRIGGER_GLOBAL_THREAD)) {
		return -ENOTSUP;
	}

	if (!config->interrupt_gpio.port) {
		LOG_ERR("No interrupt GPIO configured");
		return -ENOTSUP;
	}

	/* Die-temperature data-ready is a dedicated interrupt source. */
	if (trig->type == SENSOR_TRIG_DATA_READY && trig->chan == SENSOR_CHAN_DIE_TEMP) {
		slot = &data->die_drdy_trigger;
		int_en_reg = MAXM86161_REG_INT_ENABLE1;
		enable_mask = MAXM86161_MSK_INT_ENABLE1_DIE_TEMP_RDY_EN;
	} else {
		ret = maxm86161_get_trigger_mapping(trig->type, &map);
		if (ret < 0) {
			LOG_ERR("Unsupported trigger type: %d", trig->type);
			return ret;
		}

		slot = maxm86161_get_trigger_slot(data, trig->type);
		if (slot == NULL) {
			return -ENOTSUP;
		}

		int_en_reg = MAXM86161_REG_INT_ENABLE1 + map->reg_index;
		enable_mask = map->enable_mask;
	}

	/* Serialize with trigger dispatch and stream submission */
	k_mutex_lock(&data->trigger_mutex, K_FOREVER);

#ifdef CONFIG_SENSOR_MAXM86161_STREAM
	/*
	 * While a stream is active, every interrupt is routed to the streaming
	 * chain, which disables and re-arms the interrupt line itself.
	 */
	if (atomic_test_bit(&data->stream_mode, 0)) {
		LOG_ERR("Cannot set a trigger while streaming");
		ret = -EBUSY;
		goto unlock;
	}

	/* Clearing A_FULL_EN makes the next stream submission set it again */
	if (trig->type == SENSOR_TRIG_FIFO_WATERMARK && handler == NULL) {
		data->fifo_watermark = 0U;
	}
#endif /* CONFIG_SENSOR_MAXM86161_STREAM */

	ret = gpio_pin_interrupt_configure_dt(&config->interrupt_gpio, GPIO_INT_DISABLE);
	if (ret < 0) {
		LOG_ERR("Failed to disable interrupt: %d", ret);
		goto unlock;
	}

	ret = i2c_reg_update_byte_dt(&config->i2c, int_en_reg, enable_mask,
				     FIELD_PREP(enable_mask, (handler != NULL) ? 1U : 0U));
	if (ret < 0) {
		LOG_ERR("Failed to update INT_ENABLE register 0x%02x: %d", int_en_reg, ret);
		(void)maxm86161_trigger_arm_irq(dev);
		goto unlock;
	}

	slot->trig = (handler != NULL) ? trig : NULL;
	slot->trig_handler = handler;

	/*
	 * Proximity mode is active only while PROX_INT is enabled. Track it so
	 * settle-suppression and picket-fence handling apply at runtime.
	 */
	if (trig->type == (enum sensor_trigger_type)SENSOR_TRIG_MAXM86161_PROXIMITY) {
		data->prox_attr.enabled = (handler != NULL);
		if (!data->prox_attr.enabled) {
			data->prox_attr.object_detected = false;
			data->prox_attr.prox_transition_time = 0;
		}
	}

	ret = maxm86161_trigger_arm_irq(dev);

unlock:
	k_mutex_unlock(&data->trigger_mutex);

	return ret;
}

int maxm86161_restore_interrupts(const struct device *dev)
{
	const struct maxm86161_config *config = dev->config;
	struct maxm86161_data *data = dev->data;
	uint8_t int_en[2] = {0};
	int ret;

	k_mutex_lock(&data->trigger_mutex, K_FOREVER);

	/* Triggers with a registered handler */
	for (size_t i = 0U; i < ARRAY_SIZE(trigger_map); i++) {
		const struct maxm86161_trigger_mapping *map = &trigger_map[i];
		const struct maxm86161_trigger *slot = maxm86161_get_trigger_slot(data, map->type);

		if ((slot != NULL) && (slot->trig_handler != NULL)) {
			int_en[map->reg_index] |= map->enable_mask;
		}
	}

	/* Die-temperature data-ready */
	if (data->die_drdy_trigger.trig_handler != NULL) {
		int_en[0] |= MAXM86161_MSK_INT_ENABLE1_DIE_TEMP_RDY_EN;
	}

#ifdef CONFIG_SENSOR_MAXM86161_STREAM
	/* A_FULL_EN left set by the last stream submission */
	if (data->fifo_watermark != 0U) {
		int_en[0] |= MAXM86161_MSK_INT_ENABLE1_A_FULL_EN;
	}
#endif /* CONFIG_SENSOR_MAXM86161_STREAM */

	/* The reset restarts proximity detection and discards pending status */
	data->prox_attr.object_detected = false;
	data->prox_attr.prox_transition_time = 0;
	data->status1_cache_ready = false;

	ret = i2c_reg_write_byte_dt(&config->i2c, MAXM86161_REG_INT_ENABLE1, int_en[0]);
	if (ret < 0) {
		LOG_ERR("Failed to restore INT_ENABLE1: %d", ret);
		goto unlock;
	}

	ret = i2c_reg_write_byte_dt(&config->i2c, MAXM86161_REG_INT_ENABLE2, int_en[1]);
	if (ret < 0) {
		LOG_ERR("Failed to restore INT_ENABLE2: %d", ret);
	}

unlock:
	k_mutex_unlock(&data->trigger_mutex);

	return ret;
}

int maxm86161_init_interrupt(const struct device *dev)
{
	const struct maxm86161_config *config = dev->config;
	struct maxm86161_data *data = dev->data;
	int ret = 0;

	k_mutex_init(&data->trigger_mutex);

	if (!gpio_is_ready_dt(&config->interrupt_gpio)) {
		LOG_ERR_DEVICE_NOT_READY(config->interrupt_gpio.port);
		return -ENODEV;
	}

	ret = gpio_pin_configure_dt(&config->interrupt_gpio, GPIO_INPUT);
	if (ret < 0) {
		return ret;
	}

	gpio_init_callback(&data->gpio_cb, maxm86161_gpio_callback,
			   BIT(config->interrupt_gpio.pin));

	ret = gpio_add_callback(config->interrupt_gpio.port, &data->gpio_cb);
	if (ret < 0) {
		return ret;
	}

	data->dev = dev;

#if defined(CONFIG_SENSOR_MAXM86161_TRIGGER_OWN_THREAD)
	k_sem_init(&data->gpio_sem, 0, K_SEM_MAX_LIMIT);

	k_thread_create(&data->thread, data->thread_stack,
			CONFIG_SENSOR_MAXM86161_THREAD_STACK_SIZE,
			(k_thread_entry_t)maxm86161_thread, data, NULL, NULL,
			K_PRIO_COOP(CONFIG_SENSOR_MAXM86161_THREAD_PRIORITY), 0, K_NO_WAIT);

	k_thread_name_set(&data->thread, dev->name);
#elif defined(CONFIG_SENSOR_MAXM86161_TRIGGER_GLOBAL_THREAD)
	data->work.handler = maxm86161_work_cb;
#endif

	return ret;
}
