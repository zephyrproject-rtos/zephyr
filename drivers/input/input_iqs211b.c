/*
 * Copyright (c) 2026 Dotcom IoT LLP
 * Copyright (c) 2026 Mahendra Sondagar <mahendra@dotcom.co.in>
 * Copyright (c) 2026 Milan Pipaliya <milan.pipaliya@dnkmail.in>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT azoteq_iqs211b

#include <zephyr/device.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/input/input.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/pm/device.h>
#include <zephyr/sys/util.h>

LOG_MODULE_REGISTER(input_iqs211b, CONFIG_INPUT_LOG_LEVEL);

#define IQS211B_REG_PRODUCT_NUM       0x00U
#define IQS211B_REG_SYSFLAGS0         0x10U
#define IQS211B_REG_PROX_SETTINGS0    0xC6U
#define IQS211B_REG_PROX_SETTINGS1    0xC7U
#define IQS211B_REG_PROX_SETTINGS2    0xC8U
#define IQS211B_REG_LP_PERIOD         0xCAU
#define IQS211B_REG_PROX_THRESHOLD    0xCBU
#define IQS211B_REG_TOUCH_THRESHOLD   0xCCU
#define IQS211B_REG_AUTO_RESEED_LIMIT 0xCEU

#define IQS211B_PRODUCT_NUM 0x3DU

#define IQS211B_SYSFLAGS0_TOUCH      BIT(4)
#define IQS211B_SYSFLAGS0_PROX       BIT(5)
#define IQS211B_SYSFLAGS0_SHOW_RESET BIT(3)
#define IQS211B_SYSFLAGS0_ATI_BUSY   BIT(2)

#define IQS211B_PS0_REDO_ATI BIT(4)

#define IQS211B_PS1_RESEED_IN_MIN BIT(7)
#define IQS211B_PS1_UI_MASK       GENMASK(2, 0)
/* I2C polling, no wake-up: the sensor only answers during its communication window */
#define IQS211B_PS1_UI_I2C_POLL   0x05U

#define IQS211B_PS2_PROX_TIMEOUT_20S BIT(7)
#define IQS211B_PS2_TOUCH_LATE_REL   BIT(3)

#define IQS211B_RETRY_INTERVAL_MS 1
#define IQS211B_ATI_POLL_MS       20
#define IQS211B_ATI_TIMEOUT_MS    1000

/* Sentinel for optional 8-bit settings missing from the devicetree */
#define IQS211B_NOT_SET (-1)

struct iqs211b_config {
	struct i2c_dt_spec i2c;
	uint16_t touch_code;
	uint16_t prox_code;
	int16_t touch_threshold;
	int16_t prox_threshold;
	int16_t lp_period;
	int16_t reseed_limit;
	bool has_prox_code;
	bool touch_late_release;
	bool prox_timeout_20s;
};

struct iqs211b_data {
	const struct device *dev;
	struct k_work_delayable work;
	int64_t retry_deadline;
	uint8_t flags;
};

/*
 * The sensor does not acknowledge its address outside of the communication
 * window that follows each conversion, so retry until it opens.
 */
static int iqs211b_reg_read(const struct device *dev, uint8_t reg, uint8_t *val)
{
	const struct iqs211b_config *config = dev->config;
	int64_t end = k_uptime_get() + CONFIG_INPUT_IQS211B_COMM_TIMEOUT_MS;
	int ret;

	do {
		ret = i2c_reg_read_byte_dt(&config->i2c, reg, val);
		if (ret == 0) {
			return 0;
		}
		k_msleep(IQS211B_RETRY_INTERVAL_MS);
	} while (k_uptime_get() < end);

	return ret;
}

static int iqs211b_reg_write(const struct device *dev, uint8_t reg, uint8_t val)
{
	const struct iqs211b_config *config = dev->config;
	int64_t end = k_uptime_get() + CONFIG_INPUT_IQS211B_COMM_TIMEOUT_MS;
	int ret;

	do {
		ret = i2c_reg_write_byte_dt(&config->i2c, reg, val);
		if (ret == 0) {
			return 0;
		}
		k_msleep(IQS211B_RETRY_INTERVAL_MS);
	} while (k_uptime_get() < end);

	return ret;
}

static int iqs211b_reg_update(const struct device *dev, uint8_t reg, uint8_t mask, uint8_t val)
{
	uint8_t cur;
	int ret;

	ret = iqs211b_reg_read(dev, reg, &cur);
	if (ret < 0) {
		return ret;
	}

	return iqs211b_reg_write(dev, reg, (cur & ~mask) | (val & mask));
}

/*
 * Datasheet: after changing the user interface bits of PROX_SETTINGS1, another
 * register must be read before the STOP condition or the new interface may
 * not become active. A write followed by a repeated START and a read does it.
 */
static int iqs211b_set_i2c_poll_mode(const struct device *dev)
{
	const struct iqs211b_config *config = dev->config;
	uint8_t ps1;
	uint8_t dummy;
	uint8_t wbuf[2];
	int64_t end;
	int ret;

	ret = iqs211b_reg_read(dev, IQS211B_REG_PROX_SETTINGS1, &ps1);
	if (ret < 0) {
		return ret;
	}

	wbuf[0] = IQS211B_REG_PROX_SETTINGS1;
	wbuf[1] = (ps1 & ~IQS211B_PS1_UI_MASK) | IQS211B_PS1_UI_I2C_POLL;

	end = k_uptime_get() + CONFIG_INPUT_IQS211B_COMM_TIMEOUT_MS;
	do {
		ret = i2c_write_read_dt(&config->i2c, wbuf, sizeof(wbuf), &dummy, 1);
		if (ret == 0) {
			return 0;
		}
		k_msleep(IQS211B_RETRY_INTERVAL_MS);
	} while (k_uptime_get() < end);

	return ret;
}

static int iqs211b_init_chip(const struct device *dev)
{
	const struct iqs211b_config *config = dev->config;
	bool redo_ati = false;
	uint8_t val;
	int64_t end;
	int ret;

	ret = iqs211b_reg_read(dev, IQS211B_REG_PRODUCT_NUM, &val);
	if (ret < 0) {
		LOG_ERR("Failed to read product number: %d", ret);
		return ret;
	}

	if (val != IQS211B_PRODUCT_NUM) {
		LOG_ERR("Unexpected product number 0x%02x", val);
		return -ENODEV;
	}

	ret = iqs211b_set_i2c_poll_mode(dev);
	if (ret < 0) {
		LOG_ERR("Failed to select the I2C polling interface: %d", ret);
		return ret;
	}

	if (config->reseed_limit != IQS211B_NOT_SET) {
		/* The limit is counted in seconds, not minutes */
		ret = iqs211b_reg_update(dev, IQS211B_REG_PROX_SETTINGS1, IQS211B_PS1_RESEED_IN_MIN,
					 0);
		if (ret == 0) {
			ret = iqs211b_reg_write(dev, IQS211B_REG_AUTO_RESEED_LIMIT,
						config->reseed_limit);
		}
		if (ret < 0) {
			return ret;
		}
		redo_ati = true;
	}

	if (config->touch_late_release || config->prox_timeout_20s) {
		val = (config->touch_late_release ? IQS211B_PS2_TOUCH_LATE_REL : 0U) |
		      (config->prox_timeout_20s ? IQS211B_PS2_PROX_TIMEOUT_20S : 0U);
		ret = iqs211b_reg_update(dev, IQS211B_REG_PROX_SETTINGS2,
					 IQS211B_PS2_TOUCH_LATE_REL | IQS211B_PS2_PROX_TIMEOUT_20S,
					 val);
		if (ret < 0) {
			return ret;
		}
		redo_ati = true;
	}

	if (config->lp_period != IQS211B_NOT_SET) {
		ret = iqs211b_reg_write(dev, IQS211B_REG_LP_PERIOD, config->lp_period);
		if (ret < 0) {
			return ret;
		}
		redo_ati = true;
	}

	if (config->prox_threshold != IQS211B_NOT_SET) {
		ret = iqs211b_reg_write(dev, IQS211B_REG_PROX_THRESHOLD, config->prox_threshold);
		if (ret < 0) {
			return ret;
		}
		redo_ati = true;
	}

	if (config->touch_threshold != IQS211B_NOT_SET) {
		ret = iqs211b_reg_write(dev, IQS211B_REG_TOUCH_THRESHOLD, config->touch_threshold);
		if (ret < 0) {
			return ret;
		}
		redo_ati = true;
	}

	if (redo_ati) {
		ret = iqs211b_reg_update(dev, IQS211B_REG_PROX_SETTINGS0, IQS211B_PS0_REDO_ATI,
					 IQS211B_PS0_REDO_ATI);
		if (ret < 0) {
			return ret;
		}

		/* The calibration is done when the busy flag clears */
		end = k_uptime_get() + IQS211B_ATI_TIMEOUT_MS;
		do {
			k_msleep(IQS211B_ATI_POLL_MS);
			ret = iqs211b_reg_read(dev, IQS211B_REG_SYSFLAGS0, &val);
			if ((ret == 0) && ((val & IQS211B_SYSFLAGS0_ATI_BUSY) == 0U)) {
				break;
			}
		} while (k_uptime_get() < end);

		if (k_uptime_get() >= end) {
			LOG_WRN("Timeout waiting for the calibration to finish");
		}
	}

	/* Acknowledge the reset so that the next one can be detected */
	ret = iqs211b_reg_update(dev, IQS211B_REG_SYSFLAGS0, IQS211B_SYSFLAGS0_SHOW_RESET, 0);
	if (ret < 0) {
		return ret;
	}

	return 0;
}

static void iqs211b_report(const struct device *dev, uint8_t flags)
{
	const struct iqs211b_config *config = dev->config;
	struct iqs211b_data *data = dev->data;
	uint8_t changed =
		(flags ^ data->flags) & (IQS211B_SYSFLAGS0_TOUCH | IQS211B_SYSFLAGS0_PROX);

	data->flags = flags;

	if (!config->has_prox_code) {
		changed &= ~IQS211B_SYSFLAGS0_PROX;
	}

	if ((changed & IQS211B_SYSFLAGS0_PROX) != 0U) {
		bool last = (changed & IQS211B_SYSFLAGS0_TOUCH) == 0U;

		input_report_key(dev, config->prox_code, (flags & IQS211B_SYSFLAGS0_PROX) != 0U,
				 last, K_FOREVER);
	}

	if ((changed & IQS211B_SYSFLAGS0_TOUCH) != 0U) {
		input_report_key(dev, config->touch_code, (flags & IQS211B_SYSFLAGS0_TOUCH) != 0U,
				 true, K_FOREVER);
	}
}

static void iqs211b_work_handler(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct iqs211b_data *data = CONTAINER_OF(dwork, struct iqs211b_data, work);
	const struct device *dev = data->dev;
	const struct iqs211b_config *config = dev->config;
	uint8_t flags;
	int ret;

	ret = i2c_reg_read_byte_dt(&config->i2c, IQS211B_REG_SYSFLAGS0, &flags);
	if (ret < 0) {
		/* Outside of the communication window: try again shortly, then give up */
		if (data->retry_deadline == 0) {
			data->retry_deadline =
				k_uptime_get() + CONFIG_INPUT_IQS211B_COMM_TIMEOUT_MS;
		}

		if (k_uptime_get() < data->retry_deadline) {
			k_work_reschedule(dwork, K_MSEC(IQS211B_RETRY_INTERVAL_MS));
			return;
		}

		LOG_ERR("Failed to read the status: %d", ret);
		data->retry_deadline = 0;
		k_work_reschedule(dwork, K_MSEC(CONFIG_INPUT_IQS211B_PERIOD_MS));
		return;
	}

	data->retry_deadline = 0;

	if ((flags & IQS211B_SYSFLAGS0_SHOW_RESET) != 0U) {
		/* The sensor lost its settings, configure it again */
		LOG_WRN("Sensor reset detected, reconfiguring");
		ret = iqs211b_init_chip(dev);
		if (ret < 0) {
			LOG_ERR("Failed to reconfigure the sensor: %d", ret);
		}
		k_work_reschedule(dwork, K_MSEC(CONFIG_INPUT_IQS211B_PERIOD_MS));
		return;
	}

	iqs211b_report(dev, flags);

	k_work_reschedule(dwork, K_MSEC(CONFIG_INPUT_IQS211B_PERIOD_MS));
}

static int iqs211b_pm_action(const struct device *dev, enum pm_device_action action)
{
	struct iqs211b_data *data = dev->data;
	struct k_work_sync sync;

	switch (action) {
	case PM_DEVICE_ACTION_SUSPEND:
		k_work_cancel_delayable_sync(&data->work, &sync);
		data->retry_deadline = 0;
		return 0;
	case PM_DEVICE_ACTION_RESUME:
		k_work_reschedule(&data->work, K_NO_WAIT);
		return 0;
	default:
		return -ENOTSUP;
	}
}

static int iqs211b_init(const struct device *dev)
{
	const struct iqs211b_config *config = dev->config;
	struct iqs211b_data *data = dev->data;
	int ret;

	if (!i2c_is_ready_dt(&config->i2c)) {
		LOG_ERR_DEVICE_NOT_READY(config->i2c.bus);
		return -ENODEV;
	}

	data->dev = dev;
	k_work_init_delayable(&data->work, iqs211b_work_handler);

	ret = iqs211b_init_chip(dev);
	if (ret < 0) {
		return ret;
	}

	return pm_device_driver_init(dev, iqs211b_pm_action);
}

#define IQS211B_OPT(n, prop)                                                                       \
	COND_CODE_1(DT_INST_NODE_HAS_PROP(n, prop),                           \
					 (DT_INST_PROP(n, prop)), (IQS211B_NOT_SET))

#define IQS211B_INIT(n)                                                                            \
	BUILD_ASSERT(IN_RANGE(IQS211B_OPT(n, touch_threshold), IQS211B_NOT_SET, UINT8_MAX),        \
		     "touch-threshold must be in the 0..255 range");                               \
	BUILD_ASSERT(IN_RANGE(IQS211B_OPT(n, prox_threshold), IQS211B_NOT_SET, UINT8_MAX),         \
		     "prox-threshold must be in the 0..255 range");                                \
	BUILD_ASSERT(IN_RANGE(IQS211B_OPT(n, low_power_period), IQS211B_NOT_SET, UINT8_MAX),       \
		     "low-power-period must be in the 0..255 range");                              \
	BUILD_ASSERT(                                                                              \
		IN_RANGE(IQS211B_OPT(n, auto_reseed_limit_seconds), IQS211B_NOT_SET, UINT8_MAX),   \
		"auto-reseed-limit-seconds must be in the 1..255 range");                          \
                                                                                                   \
	PM_DEVICE_DT_INST_DEFINE(n, iqs211b_pm_action);                                            \
                                                                                                   \
	static const struct iqs211b_config iqs211b_config_##n = {                                  \
		.i2c = I2C_DT_SPEC_INST_GET(n),                                                    \
		.touch_code = DT_INST_PROP(n, touch_code),                                         \
		.prox_code = DT_INST_PROP_OR(n, prox_code, 0),                                     \
		.has_prox_code = DT_INST_NODE_HAS_PROP(n, prox_code),                              \
		.touch_threshold = IQS211B_OPT(n, touch_threshold),                                \
		.prox_threshold = IQS211B_OPT(n, prox_threshold),                                  \
		.lp_period = IQS211B_OPT(n, low_power_period),                                     \
		.reseed_limit = IQS211B_OPT(n, auto_reseed_limit_seconds),                         \
		.touch_late_release = DT_INST_PROP(n, touch_late_release),                         \
		.prox_timeout_20s = DT_INST_PROP(n, prox_timeout_20s),                             \
	};                                                                                         \
                                                                                                   \
	static struct iqs211b_data iqs211b_data_##n;                                               \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(n, iqs211b_init, PM_DEVICE_DT_INST_GET(n), &iqs211b_data_##n,        \
			      &iqs211b_config_##n, POST_KERNEL, CONFIG_INPUT_INIT_PRIORITY, NULL);

DT_INST_FOREACH_STATUS_OKAY(IQS211B_INIT)
