/*
 * Copyright (c) 2026 Nainaiu Rakhaine
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT maxim_max30003

#include <string.h>

#include <zephyr/logging/log.h>

#include "max30003.h"

LOG_MODULE_DECLARE(MAX30003, CONFIG_SENSOR_LOG_LEVEL);

#define MAX30003_INT_MAX_LOOPS 4
/* INTB still active after the loops: look again after this delay. */
#define MAX30003_INT_RETRY   K_MSEC(10)
/* After a bus error: retry this often. */
#define MAX30003_ERROR_RETRY K_MSEC(100)
/* While a level condition is masked: check whether it ended this often. */
#define MAX30003_LEVEL_POLL  K_MSEC(100)

#define NUM_TRIGGERS 7

/* STATUS bit for each trigger slot (see trig_index()). */
static const uint32_t trig_bit[NUM_TRIGGERS] = {
	MAX30003_INT_SAMP,   MAX30003_INT_EINT,   MAX30003_INT_RRINT,  MAX30003_INT_DCLOFFINT,
	MAX30003_INT_LONINT, MAX30003_INT_FSTINT, MAX30003_INT_PLLINT,
};

#ifdef CONFIG_SENSOR_MAX30003_TRIGGER_OWN_THREAD
static K_KERNEL_STACK_DEFINE(max30003_stack, CONFIG_SENSOR_MAX30003_THREAD_STACK_SIZE);
static struct k_work_q max30003_work_q;
static bool max30003_work_q_started;
#endif

static int trig_index(int type)
{
	switch (type) {
	case SENSOR_TRIG_DATA_READY:
		return 0;
	case SENSOR_TRIG_FIFO_WATERMARK:
		return 1;
	case SENSOR_TRIG_MAX30003_RR:
	case SENSOR_TRIG_MAX30003_LEAD_OFF:
	case SENSOR_TRIG_MAX30003_LEAD_ON:
	case SENSOR_TRIG_MAX30003_FAST_RECOVERY:
	case SENSOR_TRIG_MAX30003_PLL_UNLOCK:
		return 2 + (type - SENSOR_TRIG_MAX30003_RR);
	default:
		return -ENOTSUP;
	}
}

static void max30003_schedule_work(struct max30003_data *data, k_timeout_t delay)
{
#ifdef CONFIG_SENSOR_MAX30003_TRIGGER_OWN_THREAD
	(void)k_work_reschedule_for_queue(&max30003_work_q, &data->work, delay);
#else
	(void)k_work_reschedule(&data->work, delay);
#endif
}

static void max30003_gpio_callback(const struct device *port, struct gpio_callback *cb,
				   gpio_port_pins_t pins)
{
	struct max30003_data *data = CONTAINER_OF(cb, struct max30003_data, gpio_cb);

	ARG_UNUSED(port);
	ARG_UNUSED(pins);
	data->int_timestamp_ns = k_ticks_to_ns_floor64(k_uptime_ticks());
	max30003_schedule_work(data, K_NO_WAIT);
}

/* STATUS bits with a consumer: trigger handlers and a pending stream. */
static uint32_t used_bits(const struct max30003_data *data)
{
#ifdef CONFIG_SENSOR_MAX30003_STREAM
	return data->trig_enable | data->stream_enable;
#else
	return data->trig_enable;
#endif
}

int max30003_write_int_enable_locked(const struct device *dev)
{
	struct max30003_data *data = dev->data;
	uint32_t en = used_bits(data) & ~data->level_masked;

	/* Overflow is always handled while any trigger or stream is active. */
	if (used_bits(data) != 0) {
		en |= MAX30003_INT_EOVF;
	}
	return max30003_reg_write(dev, MAX30003_REG_EN_INT,
				  en | FIELD_PREP(MAX30003_EN_INT_INTB_TYPE,
						  MAX30003_INTB_OD_PULLUP));
}

/* Edge-type STATUS bits that matter for the enabled triggers. */
static uint32_t edge_bits(uint32_t enable)
{
	return (enable & ~MAX30003_INT_LEVEL) | (enable != 0 ? MAX30003_INT_EOVF : 0);
}

void max30003_note_status_locked(const struct device *dev, uint32_t status)
{
	struct max30003_data *data = dev->data;

	data->trig_pending |= status & edge_bits(used_bits(data));
}

void max30003_clear_pending_locked(const struct device *dev)
{
	struct max30003_data *data = dev->data;

	data->trig_pending = 0;
}

/*
 * Read STATUS once and work out which handlers to call. Level conditions are
 * masked after they fire and unmasked once STATUS shows they ended.
 */
static int process_status_locked(const struct device *dev, uint32_t *fire, uint32_t *stream)
{
	struct max30003_data *data = dev->data;
	uint32_t old_masked = data->level_masked;
	uint32_t status, events, ended, started;
	int ret;

	ret = max30003_reg_read(dev, MAX30003_REG_STATUS, &status);
	if (ret < 0) {
		return ret;
	}
	data->status_cache |= status;

	/* Edge events from this read plus those an earlier read kept. */
	events = (status & edge_bits(used_bits(data))) | data->trig_pending;
	data->trig_pending = 0;

	ended = data->level_masked & ~status;
	started = status & data->trig_enable & MAX30003_INT_LEVEL & ~data->level_masked;
	*fire = (events & data->trig_enable) | started;
#ifdef CONFIG_SENSOR_MAX30003_STREAM
	*stream = events & (data->stream_enable | (data->stream_enable ? MAX30003_INT_EOVF : 0));
#else
	*stream = 0;
#endif

	/* Includes an RRINT kept because its RTOR read failed. */
	if (((status | events) & MAX30003_INT_RRINT) && data->cur.rtor_enable) {
		ret = max30003_update_rr_locked(dev);
	}
	if (ret == 0 && (events & MAX30003_INT_EOVF)) {
		ret = max30003_handle_overflow(dev);
	}
	if (ret == 0 && (ended | started) != 0) {
		data->level_masked = (data->level_masked & ~ended) | started;
		ret = max30003_write_int_enable_locked(dev);
	}
	if (ret < 0) {
		/* Reading STATUS cleared the flags: keep the events for the retry. */
		data->trig_pending |= events;
		data->level_masked = old_masked;
	}
	return ret;
}

static void max30003_work_handler(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct max30003_data *data = CONTAINER_OF(dwork, struct max30003_data, work);
	const struct device *dev = data->dev;
	const struct max30003_config *cfg = dev->config;
	sensor_trigger_handler_t handler[NUM_TRIGGERS];
	const struct sensor_trigger *trigger[NUM_TRIGGERS];
	bool active = false;
	bool level_masked;

	for (int i = 0; i < MAX30003_INT_MAX_LOOPS; i++) {
		uint32_t fire = 0;
		uint32_t stream = 0;
		int ret;

		/*
		 * Copy the handler/trigger pairs under the lock: trigger_set() may
		 * change them while the handlers run without the lock held.
		 */
		k_mutex_lock(&data->lock, K_FOREVER);
		ret = process_status_locked(dev, &fire, &stream);
		memcpy(handler, data->handler, sizeof(handler));
		memcpy(trigger, data->trigger, sizeof(trigger));
		k_mutex_unlock(&data->lock);
		if (ret < 0) {
			/*
			 * INTB may still be active, and then no new edge comes:
			 * retry instead of waiting for one.
			 */
			LOG_ERR("%s: interrupt handling failed (%d)", dev->name, ret);
			max30003_schedule_work(data, MAX30003_ERROR_RETRY);
			return;
		}
		if (fire & MAX30003_INT_PLLINT) {
			LOG_WRN("%s: PLL unlocked: check FCLK", dev->name);
		}
		for (int t = 0; t < NUM_TRIGGERS; t++) {
			if ((fire & trig_bit[t]) && handler[t] != NULL) {
				handler[t](dev, trigger[t]);
			}
		}
#ifdef CONFIG_SENSOR_MAX30003_STREAM
		if (stream != 0) {
			max30003_stream_irq(dev, stream);
		}
#endif
		active = gpio_pin_get_dt(&cfg->int_gpio) > 0;
		if (!active) {
			break;
		}
	}

	k_mutex_lock(&data->lock, K_FOREVER);
	level_masked = data->level_masked != 0;
	k_mutex_unlock(&data->lock);

	if (active) {
		max30003_schedule_work(data, MAX30003_INT_RETRY);
	} else if (level_masked) {
		max30003_schedule_work(data, MAX30003_LEVEL_POLL);
	}
}

int max30003_trigger_set(const struct device *dev, const struct sensor_trigger *trig,
			 sensor_trigger_handler_t handler)
{
	const struct max30003_config *cfg = dev->config;
	struct max30003_data *data = dev->data;
	int idx = trig_index((int)trig->type);
	uint32_t status, old_enable;
	int ret;

	if (cfg->int_gpio.port == NULL) {
		LOG_ERR("%s: int-gpios not set in devicetree", dev->name);
		return -ENOTSUP;
	}
	if (idx < 0) {
		return idx;
	}

	k_mutex_lock(&data->lock, K_FOREVER);
	old_enable = used_bits(data);
	data->handler[idx] = handler;
	data->trigger[idx] = trig;
	if (handler != NULL) {
		data->trig_enable |= trig_bit[idx];
	} else {
		data->trig_enable &= ~trig_bit[idx];
		data->level_masked &= ~trig_bit[idx];
	}
	ret = max30003_write_int_enable_locked(dev);
	if (ret == 0) {
		/*
		 * Reading STATUS clears the latched flags, so the next INTB edge
		 * belongs to a new event. The flags are kept for
		 * max30003_read_status() (not lost to this internal read).
		 */
		ret = max30003_reg_read(dev, MAX30003_REG_STATUS, &status);
		if (ret == 0) {
			data->status_cache |= status;
			/* Keep events of triggers that were already enabled. */
			data->trig_pending |= status & edge_bits(old_enable);
			data->trig_pending &= ~trig_bit[idx];
		}
	}
	k_mutex_unlock(&data->lock);

	if (ret == 0 && gpio_pin_get_dt(&cfg->int_gpio) > 0) {
		max30003_schedule_work(data, K_NO_WAIT);
	}
	return ret;
}

#ifdef CONFIG_SENSOR_MAX30003_STREAM
void max30003_trigger_kick(const struct device *dev)
{
	const struct max30003_config *cfg = dev->config;

	if (gpio_pin_get_dt(&cfg->int_gpio) > 0) {
		max30003_schedule_work(dev->data, K_NO_WAIT);
	}
}
#endif

int max30003_init_interrupt(const struct device *dev)
{
	const struct max30003_config *cfg = dev->config;
	struct max30003_data *data = dev->data;
	int ret;

	data->dev = dev;
	k_work_init_delayable(&data->work, max30003_work_handler);

#ifdef CONFIG_SENSOR_MAX30003_TRIGGER_OWN_THREAD
	if (!max30003_work_q_started) {
		const struct k_work_queue_config wq_cfg = {.name = "max30003"};

		k_work_queue_start(&max30003_work_q, max30003_stack,
				   K_KERNEL_STACK_SIZEOF(max30003_stack),
				   CONFIG_SENSOR_MAX30003_THREAD_PRIORITY, &wq_cfg);
		max30003_work_q_started = true;
	}
#endif

	if (cfg->int_gpio.port == NULL) {
		return 0;
	}
	if (!gpio_is_ready_dt(&cfg->int_gpio)) {
		LOG_ERR("%s: INT GPIO not ready", dev->name);
		return -ENODEV;
	}
	ret = gpio_pin_configure_dt(&cfg->int_gpio, GPIO_INPUT);
	if (ret == 0) {
		gpio_init_callback(&data->gpio_cb, max30003_gpio_callback,
				   BIT(cfg->int_gpio.pin));
		ret = gpio_add_callback(cfg->int_gpio.port, &data->gpio_cb);
	}
	if (ret == 0) {
		ret = gpio_pin_interrupt_configure_dt(&cfg->int_gpio, GPIO_INT_EDGE_TO_ACTIVE);
	}
	if (ret < 0) {
		LOG_ERR("%s: INT GPIO setup failed (%d)", dev->name, ret);
	}
	return ret;
}
