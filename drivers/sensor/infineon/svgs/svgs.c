/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Infineon Technologies AG,
 * SPDX-FileCopyrightText: or an affiliate of Infineon Technologies AG. All rights reserved.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @brief Sensor driver for the Infineon Supply Voltage Glitch Sensor (SVGS).
 */

#define DT_DRV_COMPAT infineon_svgs

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/drivers/sensor/infineon_svgs.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/pm/device.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

#include <cy_syslib.h>

LOG_MODULE_REGISTER(svgs_infineon, CONFIG_SENSOR_LOG_LEVEL);

/* SVGS register offsets */
#define SVGS_CTL_OFFSET         0x00U
#define SVGS_STATUS_OFFSET      0x04U
#define SVGS_CMP_CFG_RO_OFFSET  0x08U
#define SVGS_INTR_OFFSET        0x20U
#define SVGS_INTR_MASK_OFFSET   0x28U
#define SVGS_INTR_MASKED_OFFSET 0x2CU

/* SVGS_CTL fields */
#define SVGS_CTL_ENABLE_MASK 0x0000000FU
#define SVGS_CTL_ENABLE_VAL  0x1U
#define SVGS_CTL_DISABLE_VAL 0x5U

/* SVGS_STATUS fields */
#define SVGS_STATUS_EN_SEQ_ACTIVE BIT(8)
#define SVGS_STATUS_SVGS_ENABLED  BIT(9)

/* SVGS_CMP_CFG_RO fields */
#define SVGS_CMP_CFG_RO_UVC_EN  BIT(0)
#define SVGS_CMP_CFG_RO_OVC_EN  BIT(1)
#define SVGS_CMP_CFG_RO_UVFC_EN BIT(2)
#define SVGS_CMP_CFG_RO_NVC_EN  BIT(3)
#define SVGS_CMP_CFG_RO_EN_MASK                                                                    \
	(SVGS_CMP_CFG_RO_UVC_EN | SVGS_CMP_CFG_RO_OVC_EN | SVGS_CMP_CFG_RO_UVFC_EN |               \
	 SVGS_CMP_CFG_RO_NVC_EN)

/* SVGS_INTR / SVGS_INTR_MASK / SVGS_INTR_MASKED fields */
#define SVGS_INTR_UVC_GLITCH  BIT(0)
#define SVGS_INTR_OVC_GLITCH  BIT(1)
#define SVGS_INTR_UVFC_GLITCH BIT(2)
#define SVGS_INTR_NVC_GLITCH  BIT(3)
#define SVGS_INTR_HVC_GLITCH  BIT(4)
#define SVGS_INTR_ALL                                                                              \
	(SVGS_INTR_UVC_GLITCH | SVGS_INTR_OVC_GLITCH | SVGS_INTR_UVFC_GLITCH |                     \
	 SVGS_INTR_NVC_GLITCH | SVGS_INTR_HVC_GLITCH)

/* Enable sequence timeout in microseconds and retry count before faulting. */
#define SVGS_INFINEON_ENABLE_TIMEOUT_US 1000U
#define SVGS_INFINEON_ENABLE_RETRIES    3U

struct svgs_infineon_config {
	mm_reg_t base;
	void (*irq_config_func)(const struct device *dev);
};

struct svgs_infineon_data {
	const struct device *dev;
	struct k_mutex cb_lock;
	struct k_spinlock lock;
	struct k_work work;
	uint32_t pending_events;
	uint32_t fetched_events;
	const struct sensor_trigger *trigger;
	sensor_trigger_handler_t handler;
	bool notify_pending;
	bool rearm_pending;
	bool faulted;
	bool suspended; /* True while OFF or SUSPENDED; guarded by lock after init. */
	bool cmp_cfg_checked;
};

/* Public event flags mirror the SVGS_INTR bit layout. */
BUILD_ASSERT((SVGS_INFINEON_GLITCH_UVC == SVGS_INTR_UVC_GLITCH) &&
		     (SVGS_INFINEON_GLITCH_OVC == SVGS_INTR_OVC_GLITCH) &&
		     (SVGS_INFINEON_GLITCH_UVFC == SVGS_INTR_UVFC_GLITCH) &&
		     (SVGS_INFINEON_GLITCH_NVC == SVGS_INTR_NVC_GLITCH) &&
		     (SVGS_INFINEON_GLITCH_HVC == SVGS_INTR_HVC_GLITCH),
	     "SVGS public event flags must match SVGS_INTR bits");

static void svgs_infineon_set_ctl_enable(mm_reg_t base, uint32_t mode)
{
	uint32_t ctl = sys_read32(base + SVGS_CTL_OFFSET);

	ctl = (ctl & ~SVGS_CTL_ENABLE_MASK) | (mode & SVGS_CTL_ENABLE_MASK);
	sys_write32(ctl, base + SVGS_CTL_OFFSET);
}

static int svgs_infineon_wait_enabled(mm_reg_t base)
{
	const uint32_t seq_mask = SVGS_STATUS_EN_SEQ_ACTIVE | SVGS_STATUS_SVGS_ENABLED;

	/*
	 * Use Cy_SysLib_DelayUs() rather than k_busy_wait()/WAIT_FOR() because
	 * PM resume runs before SysTick restarts (k_cycle_get_32() is stopped).
	 */
	for (uint32_t us = 0U; us < SVGS_INFINEON_ENABLE_TIMEOUT_US; us++) {
		if ((sys_read32(base + SVGS_STATUS_OFFSET) & seq_mask) ==
		    SVGS_STATUS_SVGS_ENABLED) {
			return 0;
		}
		Cy_SysLib_DelayUs(1U);
	}

	return -ETIMEDOUT;
}

/*
 * Retry enable up to SVGS_INFINEON_ENABLE_RETRIES times (worst case ~3 ms
 * busy-wait). Retries issue a fresh DISABLE -> ENABLE cycle before polling.
 */
static int svgs_infineon_enable_verified(mm_reg_t base, bool write_enable_first)
{
	int err = -ETIMEDOUT;

	for (uint32_t i = 0U; (i < SVGS_INFINEON_ENABLE_RETRIES) && (err < 0); i++) {
		if (i > 0U) {
			svgs_infineon_set_ctl_enable(base, SVGS_CTL_DISABLE_VAL);
			(void)sys_read32(base + SVGS_CTL_OFFSET);
		}

		if (write_enable_first || (i > 0U)) {
			svgs_infineon_set_ctl_enable(base, SVGS_CTL_ENABLE_VAL);
		}

		err = svgs_infineon_wait_enabled(base);
	}

	return err;
}

static void svgs_infineon_isr(const struct device *dev)
{
	const struct svgs_infineon_config *config = dev->config;
	struct svgs_infineon_data *data = dev->data;
	mm_reg_t base = config->base;
	uint32_t hw_intr = sys_read32(base + SVGS_INTR_MASKED_OFFSET);
	uint32_t events;
	k_spinlock_key_t key;
	int err;

	if (hw_intr == 0U) {
		return;
	}

	/*
	 * Latched events clear only across a disable/enable cycle; the readback
	 * orders DISABLE before ENABLE. Restart immediately in the ISR so the
	 * worker only checks SVGS_ENABLED and unmasks.
	 */
	sys_write32(0U, base + SVGS_INTR_MASK_OFFSET);
	svgs_infineon_set_ctl_enable(base, SVGS_CTL_DISABLE_VAL);
	sys_write32(hw_intr, base + SVGS_INTR_OFFSET);
	(void)sys_read32(base + SVGS_INTR_OFFSET);
	svgs_infineon_set_ctl_enable(base, SVGS_CTL_ENABLE_VAL);

	events = hw_intr & SVGS_INTR_ALL;

	key = k_spin_lock(&data->lock);
	data->pending_events |= events;
	data->rearm_pending = true;
	if (data->handler != NULL) {
		data->notify_pending = true;
	}
	k_spin_unlock(&data->lock, key);

	err = k_work_submit(&data->work);
	if (err < 0) {
		/* Leave interrupts masked as a terminal fault state to avoid an IRQ storm. */
		key = k_spin_lock(&data->lock);
		data->faulted = true;
		data->rearm_pending = false;
		data->notify_pending = false;
		k_spin_unlock(&data->lock, key);
		LOG_ERR("SVGS work submit failed (%d), detection off until reset", err);
	}
}

static void svgs_infineon_work_handler(struct k_work *item)
{
	struct svgs_infineon_data *data = CONTAINER_OF(item, struct svgs_infineon_data, work);
	const struct device *dev = data->dev;
	const struct svgs_infineon_config *config = dev->config;
	mm_reg_t base = config->base;
	const struct sensor_trigger *trigger = NULL;
	sensor_trigger_handler_t handler = NULL;
	bool should_rearm;
	k_spinlock_key_t key;
	int err = 0;

	key = k_spin_lock(&data->lock);
	should_rearm = data->rearm_pending && !data->suspended;
	data->rearm_pending = false;
	k_spin_unlock(&data->lock, key);

	if (should_rearm) {
		err = svgs_infineon_enable_verified(base, false);
	}

	/*
	 * Hold cb_lock until the callback finishes so unregistration waits
	 * cleanly, and clear notify_pending before unmasking interrupts so
	 * a new IRQ schedules another callback run.
	 */
	k_mutex_lock(&data->cb_lock, K_FOREVER);

	key = k_spin_lock(&data->lock);
	if (should_rearm) {
		data->faulted = (err < 0);
		if ((err == 0) && !data->suspended) {
			/* Unmask under the lock so a concurrent SUSPEND cannot be undone. */
			sys_write32(SVGS_INTR_ALL, base + SVGS_INTR_MASK_OFFSET);
		}
	}
	if (data->notify_pending && (data->handler != NULL)) {
		data->notify_pending = false;
		handler = data->handler;
		trigger = data->trigger;
	}
	k_spin_unlock(&data->lock, key);

	if (should_rearm && (err < 0)) {
		LOG_ERR("SVGS re-enable timed out (%d), detection off until reset", err);
	}

	if (handler != NULL) {
		handler(dev, trigger);
	}

	k_mutex_unlock(&data->cb_lock);
}

static int svgs_infineon_sample_fetch(const struct device *dev, enum sensor_channel chan)
{
	struct svgs_infineon_data *data = dev->data;
	k_spinlock_key_t key;
	uint32_t captured;
	bool is_faulted;

	if ((chan != SENSOR_CHAN_ALL) && ((int16_t)chan != SENSOR_CHAN_INFINEON_SVGS_EVENTS)) {
		return -ENOTSUP;
	}

	key = k_spin_lock(&data->lock);
	captured = data->pending_events;
	data->fetched_events = captured;
	data->pending_events = 0U;
	is_faulted = data->faulted;
	k_spin_unlock(&data->lock, key);

	if (is_faulted && (captured == 0U)) {
		return -EIO;
	}

	return 0;
}

static int svgs_infineon_channel_get(const struct device *dev, enum sensor_channel chan,
				     struct sensor_value *val)
{
	struct svgs_infineon_data *data = dev->data;
	k_spinlock_key_t key;
	uint32_t captured;

	if (val == NULL) {
		return -EINVAL;
	}

	if ((int16_t)chan != SENSOR_CHAN_INFINEON_SVGS_EVENTS) {
		return -ENOTSUP;
	}

	key = k_spin_lock(&data->lock);
	captured = data->fetched_events;
	k_spin_unlock(&data->lock, key);

	val->val1 = (int32_t)captured;
	val->val2 = 0;

	return 0;
}

static int svgs_infineon_trigger_set(const struct device *dev, const struct sensor_trigger *trig,
				     sensor_trigger_handler_t handler)
{
	struct svgs_infineon_data *data = dev->data;
	const struct sensor_trigger *prev_trigger;
	sensor_trigger_handler_t prev_handler;
	bool prev_notify;
	bool should_notify;
	k_spinlock_key_t key;
	int err = 0;

	if (trig == NULL) {
		return -EINVAL;
	}

	if ((int16_t)trig->type != SENSOR_TRIG_INFINEON_SVGS_GLITCH) {
		return -ENOTSUP;
	}

	if (((int16_t)trig->chan != SENSOR_CHAN_ALL) &&
	    ((int16_t)trig->chan != SENSOR_CHAN_INFINEON_SVGS_EVENTS)) {
		return -ENOTSUP;
	}

	k_mutex_lock(&data->cb_lock, K_FOREVER);

	key = k_spin_lock(&data->lock);
	prev_handler = data->handler;
	prev_trigger = data->trigger;
	prev_notify = data->notify_pending;
	data->handler = handler;
	data->trigger = (handler != NULL) ? trig : NULL;
	should_notify = (handler != NULL) && (data->pending_events != 0U);
	data->notify_pending = should_notify;
	k_spin_unlock(&data->lock, key);

	if (should_notify) {
		err = k_work_submit(&data->work);
		if (err < 0) {
			key = k_spin_lock(&data->lock);
			data->handler = prev_handler;
			data->trigger = prev_trigger;
			data->notify_pending = prev_notify;
			k_spin_unlock(&data->lock, key);
			LOG_ERR("Failed to submit SVGS notification work (%d)", err);
		} else {
			err = 0;
		}
	}

	k_mutex_unlock(&data->cb_lock);

	return err;
}

static DEVICE_API(sensor, svgs_infineon_api) = {
	.sample_fetch = svgs_infineon_sample_fetch,
	.channel_get = svgs_infineon_channel_get,
	.trigger_set = svgs_infineon_trigger_set,
};

static int svgs_infineon_pm_action(const struct device *dev, enum pm_device_action action)
{
	const struct svgs_infineon_config *config = dev->config;
	struct svgs_infineon_data *data = dev->data;
	mm_reg_t base = config->base;
	k_spinlock_key_t key;
	bool is_faulted;
	int err;

	switch (action) {
	case PM_DEVICE_ACTION_SUSPEND:
	case PM_DEVICE_ACTION_TURN_OFF:
		/*
		 * Mask only; keep SVGS enabled. Hardware disables it in DeepSleep, and if
		 * the SoC stays Active (e.g. DeepSleep entry rejected) events still latch
		 * in SVGS_INTR and are delivered when RESUME unmasks.
		 */
		key = k_spin_lock(&data->lock);
		data->suspended = true;
		sys_write32(0U, base + SVGS_INTR_MASK_OFFSET);
		k_spin_unlock(&data->lock, key);
		break;
	case PM_DEVICE_ACTION_TURN_ON:
	case PM_DEVICE_ACTION_RESUME:
		key = k_spin_lock(&data->lock);
		if (action == PM_DEVICE_ACTION_TURN_ON) {
			data->suspended = true;
		}
		is_faulted = data->faulted;
		k_spin_unlock(&data->lock, key);
		if (is_faulted) {
			if (action == PM_DEVICE_ACTION_RESUME) {
				/* PM state transitions to ACTIVE; keep flag in sync. */
				key = k_spin_lock(&data->lock);
				data->suspended = false;
				k_spin_unlock(&data->lock, key);
			}
			break;
		}

		/*
		 * TURN_ON brings SVGS up into SUSPENDED (enabled, interrupts masked);
		 * RESUME re-verifies enable (HW disables SVGS in DeepSleep) and unmasks.
		 */
		err = svgs_infineon_enable_verified(base, true);
		if (err < 0) {
			key = k_spin_lock(&data->lock);
			data->faulted = true;
			k_spin_unlock(&data->lock, key);
			LOG_ERR("SVGS enable timed out (%d), detection off until reset", err);
			return err;
		}

		if ((action == PM_DEVICE_ACTION_TURN_ON) && !data->cmp_cfg_checked) {
			uint32_t cmp_cfg = sys_read32(base + SVGS_CMP_CFG_RO_OFFSET);

			data->cmp_cfg_checked = true;
			if ((cmp_cfg & SVGS_CMP_CFG_RO_EN_MASK) == 0U) {
				LOG_WRN("No comparator enabled in SVGS_CMP_CFG_RO, "
					"device may be unprovisioned");
			}
		}

		if (action == PM_DEVICE_ACTION_RESUME) {
			key = k_spin_lock(&data->lock);
			data->suspended = false;
			sys_write32(SVGS_INTR_ALL, base + SVGS_INTR_MASK_OFFSET);
			k_spin_unlock(&data->lock, key);
		}
		break;
	default:
		return -ENOTSUP;
	}

	return 0;
}

static int svgs_infineon_init(const struct device *dev)
{
	const struct svgs_infineon_config *config = dev->config;
	struct svgs_infineon_data *data = dev->data;
	int ret;

	data->dev = dev;
	data->suspended = true;
	k_mutex_init(&data->cb_lock);
	k_work_init(&data->work, svgs_infineon_work_handler);

	ret = pm_device_driver_init(dev, svgs_infineon_pm_action);
	if (ret < 0) {
		return ret;
	}

	config->irq_config_func(dev);

	return 0;
}

#define SVGS_INFINEON_INIT(inst)                                                                   \
	static void svgs_infineon_irq_config_##inst(const struct device *dev)                      \
	{                                                                                          \
		IRQ_CONNECT(DT_INST_IRQN(inst), DT_INST_IRQ(inst, priority), svgs_infineon_isr,    \
			    DEVICE_DT_INST_GET(inst), 0);                                          \
		irq_enable(DT_INST_IRQN(inst));                                                    \
	}                                                                                          \
                                                                                                   \
	static struct svgs_infineon_data svgs_infineon_data_##inst;                                \
                                                                                                   \
	static const struct svgs_infineon_config svgs_infineon_config_##inst = {                   \
		.base = DT_INST_REG_ADDR(inst),                                                    \
		.irq_config_func = svgs_infineon_irq_config_##inst,                                \
	};                                                                                         \
                                                                                                   \
	PM_DEVICE_DT_INST_DEFINE(inst, svgs_infineon_pm_action);                                   \
                                                                                                   \
	SENSOR_DEVICE_DT_INST_DEFINE(inst, svgs_infineon_init, PM_DEVICE_DT_INST_GET(inst),        \
				     &svgs_infineon_data_##inst, &svgs_infineon_config_##inst,     \
				     POST_KERNEL, CONFIG_SENSOR_INIT_PRIORITY,                     \
				     &svgs_infineon_api);

DT_INST_FOREACH_STATUS_OKAY(SVGS_INFINEON_INIT)
