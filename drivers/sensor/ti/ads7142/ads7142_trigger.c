/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Swarovski Optik AG & Co. KG
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT ti_ads7142

#include <zephyr/device.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/sys/util.h>
#include <zephyr/kernel.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/sys/byteorder.h>

#include "ads7142.h"

#include <zephyr/logging/log.h>
LOG_MODULE_DECLARE(ADS7142, CONFIG_SENSOR_LOG_LEVEL);

/* Re-arm attempts while ALERT stays active after an alert (see ads7142_retry_stuck_alert) */
#define ADS7142_ALERT_MAX_RETRIES 3

/* Flag bits and ALERT_EN bits share the layout: bit 0 = CH0, bit 1 = CH1 */
BUILD_ASSERT(ADS7142_CMD_ALERT_EN_CH0 == ADS7142_CMD_RESET_CH0_FLAG &&
	     ADS7142_CMD_ALERT_EN_CH1 == ADS7142_CMD_RESET_CH1_FLAG);

/**
 * @brief Register layout of one DWC attribute (hysteresis or threshold).
 */
struct ads7142_attr_desc {
	/** Register address of CH0 at reg[0] / and CH1 at [1] */
	uint8_t reg[2];
	/** Highest allowed code. Always 2^n - 1. */
	uint16_t max;
	/** Register width in bytes: 1 hysteresis, 2 threshold */
	uint8_t len;
};

/**
 * @brief Channels whose comparator is armed.
 * @return Bit mask for ADS7142_REG_ALERT_CHEN, 0 if all channels are tripped.
 */
static inline uint8_t ads7142_armed_channels(const struct ads7142_config *cfg,
					     const struct ads7142_data *data)
{
	return ads7142_alert_chan_all(cfg) & ~(data->alert_low_flags | data->alert_high_flags);
}

static inline int setup_alert(const struct device *dev, bool enable)
{
	const struct ads7142_config *cfg = dev->config;

	return gpio_pin_interrupt_configure_dt(
		&cfg->alert_gpio, (enable ? GPIO_INT_EDGE_TO_ACTIVE : GPIO_INT_DISABLE));
}

/**
 * @brief Clear the latched low and high alert flags of both channels.
 * Releases the ALERT pin once no flag is left.
 * @return 0 on success, negative errno from the I2C driver otherwise.
 */
static int ads7142_clear_alert_flags(const struct device *dev)
{
	const uint8_t all_flags_mask = (ADS7142_CMD_RESET_CH0_FLAG | ADS7142_CMD_RESET_CH1_FLAG);
	int err = ads7142_reg_write(dev, ADS7142_REG_ALERT_LOW_FLAGS, all_flags_mask);

	if (err == 0) {
		err = ads7142_reg_write(dev, ADS7142_REG_ALERT_HIGH_FLAGS, all_flags_mask);
	}
	return err;
}

static int ads7142_chan_to_index(const struct ads7142_config *cfg, enum sensor_channel chan,
				 uint8_t *ch)
{
	switch ((int)chan) {
	case SENSOR_CHAN_VOLTAGE:
	case SENSOR_CHAN_ADS7142_VOLTAGE_CH0:
		*ch = 0;
		return 0;
	case SENSOR_CHAN_ADS7142_VOLTAGE_CH1:
		if (!cfg->dual_channel) {
			return -ENOTSUP;
		}
		*ch = 1;
		return 0;
	default:
		return -ENOTSUP;
	}
}

static int ads7142_attr_desc_get(enum sensor_attribute attr,
				 const struct ads7142_attr_desc **attr_desc)
{
	static const struct ads7142_attr_desc hys = {
		.reg = {ADS7142_REG_DWC_HYS_CH0, ADS7142_REG_DWC_HYS_CH1},
		.max = ADS7142_HYS_MAX,
		.len = 1,
	};
	static const struct ads7142_attr_desc hth = {
		.reg = {ADS7142_REG_DWC_HTH_CH0_LSB, ADS7142_REG_DWC_HTH_CH1_LSB},
		.max = ADS7142_CODE_MAX,
		.len = 2,
	};
	static const struct ads7142_attr_desc lth = {
		.reg = {ADS7142_REG_DWC_LTH_CH0_LSB, ADS7142_REG_DWC_LTH_CH1_LSB},
		.max = ADS7142_CODE_MAX,
		.len = 2,
	};

	switch (attr) {
	case SENSOR_ATTR_HYSTERESIS:
		*attr_desc = &hys;
		return 0;
	case SENSOR_ATTR_UPPER_THRESH:
		*attr_desc = &hth;
		return 0;
	case SENSOR_ATTR_LOWER_THRESH:
		*attr_desc = &lth;
		return 0;
	default:
		return -ENOTSUP;
	}
}

/**
 * @brief Write one DWC attribute register while the device is locked.
 *
 * Aborts a running sequence first, writes the register and restarts the
 * sequence only if a channel is left to monitor.
 * Caller holds data->lock.
 *
 * @param dev       ADS7142 device.
 * @param attr_desc Register layout of the attribute.
 * @param ch        Channel index (0 or 1).
 * @param code      Register code, already checked against attr_desc->max.
 *
 * @retval 0    Success.
 * @retval -EIO Abort, write or restart failed.
 */
static int ads7142_attr_set_locked(const struct device *dev,
				   const struct ads7142_attr_desc *attr_desc, uint8_t ch,
				   uint16_t code)
{
	const struct ads7142_config *cfg = dev->config;
	const struct ads7142_data *data = dev->data;
	bool alert_pending = (gpio_pin_get_dt(&cfg->alert_gpio) > 0);
	bool restart_channel = (data->alert_handler != NULL) &&
			       (ads7142_armed_channels(cfg, data) != 0 && !alert_pending);
	uint8_t buf[2];
	int err;

	/* TI recommends stopping the sequence before changing attributes (7.4.3).
	 * Also abort when all channels tripped: the chip is halted by the last
	 * alert but the sequence was never aborted.
	 */
	if ((data->alert_handler != NULL) && (ads7142_abort_sequence(dev) < 0)) {
		LOG_ERR("Could not abort sequence");
		return -EIO;
	}

	/* LSB first. Hysteresis writes only buf[0] (len 1), thresholds LSB + MSB.
	 * code <= max, so the reserved upper bits are written as 0.
	 */
	sys_put_le16(code, buf);
	err = ads7142_block_write(dev, attr_desc->reg[ch], buf, attr_desc->len);
	if (err < 0) {
		LOG_ERR("Could not set attr reg 0x%02x", attr_desc->reg[ch]);
	}

	/* Restart only if a channel is left to monitor, otherwise the channel that
	 * tripped last (still enabled in ALERT_CHEN) would alert again.
	 */
	if (restart_channel &&
	    (ads7142_reg_write(dev, ADS7142_REG_START_SEQUENCE, ADS7142_CMD_SEQ_START) < 0)) {
		LOG_ERR("Could not restart sequence");
		return -EIO;
	}

	return (err < 0) ? -EIO : 0;
}

int ads7142_attr_set(const struct device *dev, enum sensor_channel chan, enum sensor_attribute attr,
		     const struct sensor_value *val)
{
	const struct ads7142_config *cfg = dev->config;
	struct ads7142_data *data = dev->data;
	const struct ads7142_attr_desc *attr_desc;
	int64_t val_uv;
	int64_t code;
	uint8_t ch;
	int err;

	if (!cfg->alert_gpio.port || !IS_ENABLED(CONFIG_ADS7142_MODE_AUTONOMOUS)) {
		return -ENOTSUP;
	}

	err = ads7142_chan_to_index(cfg, chan, &ch);
	if (err < 0) {
		return err;
	}

	err = ads7142_attr_desc_get(attr, &attr_desc);
	if (err < 0) {
		return err;
	}

	val_uv = sensor_value_to_micro(val);
	code = ads7142_uv_to_code(cfg, val_uv);
	if ((val_uv < 0) || (code > attr_desc->max)) {
		LOG_DBG("attr %d: code %d out of range (0..0x%x)", attr, (int)code, attr_desc->max);
		return -EINVAL;
	}

	k_mutex_lock(&data->lock, K_FOREVER);
	err = ads7142_attr_set_locked(dev, attr_desc, ch, (uint16_t)code);
	k_mutex_unlock(&data->lock);

	return err;
}

/**
 * @brief Report which threshold a channel crossed since the last trigger_set().
 *
 * @param data ADS7142 data (flags accumulated by the worker).
 * @param ch   Channel index (0 or 1).
 * @param val  val1 = 1 upper, -1 lower, 0 none; val2 = 0.
 */
static void ads7142_alert_source_get(struct ads7142_data *data, uint8_t ch,
				     struct sensor_value *val)
{
	k_mutex_lock(&data->lock, K_FOREVER);
	if (data->alert_high_flags & BIT(ch)) {
		val->val1 = 1;
	} else if (data->alert_low_flags & BIT(ch)) {
		val->val1 = -1;
	} else {
		val->val1 = 0;
	}
	k_mutex_unlock(&data->lock);
	val->val2 = 0;
}

int ads7142_attr_get(const struct device *dev, enum sensor_channel chan, enum sensor_attribute attr,
		     struct sensor_value *val)
{
	const struct ads7142_config *cfg = dev->config;
	struct ads7142_data *data = dev->data;
	const struct ads7142_attr_desc *attr_desc;
	uint8_t buf[2] = {0};
	uint16_t code;
	uint8_t ch;
	int err;

	if (!cfg->alert_gpio.port || !IS_ENABLED(CONFIG_ADS7142_MODE_AUTONOMOUS)) {
		return -ENOTSUP;
	}

	err = ads7142_chan_to_index(cfg, chan, &ch);
	if (err < 0) {
		return err;
	}

	if ((int)attr == SENSOR_ATTR_ADS7142_ALERT_SOURCE) {
		ads7142_alert_source_get(data, ch, val);
		return 0;
	}

	err = ads7142_attr_desc_get(attr, &attr_desc);
	if (err < 0) {
		return err;
	}

	k_mutex_lock(&data->lock, K_FOREVER);
	err = ads7142_block_read(dev, attr_desc->reg[ch], buf, attr_desc->len);
	k_mutex_unlock(&data->lock);

	if (err < 0) {
		LOG_ERR("Could not read attr %d", attr);
		return -EIO;
	}

	/* LSB first. The mask drops the reserved bits. */
	code = sys_get_le16(buf) & attr_desc->max;

	/* Inverse of attr_set: code -> µV, rounded down like the write */
	return sensor_value_from_micro(val, ads7142_code_to_uv(cfg, code));
}

/**
 * @brief Read the pre-alert buffer and store the trip values.
 *
 * Waits until the device has stopped, then reads all buffered entries.
 * The last valid entry per channel is stored in ch0_raw / ch1_raw, only
 * for channels that tripped in this alert. Must run before SEQ_START,
 * which clears the buffer. Call with data->lock held.
 *
 * @param dev          ADS7142 device.
 * @param alert_source Channels that tripped in this alert (low | high flags).
 *
 * @retval 0        Success.
 * @retval -ENODATA Buffer empty.
 */
static int ads7142_read_alert_data(const struct device *dev, uint8_t alert_source)
{
	const struct ads7142_config *cfg = dev->config;
	struct ads7142_data *data = dev->data;
	uint8_t buf[2 * ADS7142_BUF_MAX_ENTRIES];
	uint8_t status;
	uint16_t entry;
	uint8_t ch;
	size_t count;
	int err;

	/* A read frame during an active sequence returns zeros (7.3.7.2) */
	err = ads7142_wait_ready(dev, ADS7142_SEQ_STOP_TIME_US);
	if (err == 0) {
		err = ads7142_reg_read(dev, ADS7142_REG_DATA_BUFFER_STATUS, &status);
	}
	if (err < 0) {
		return err;
	}

	count = MIN(FIELD_GET(ADS7142_BUF_WORDCOUNT_MASK, status), ADS7142_BUF_MAX_ENTRIES);
	if (count == 0) {
		return -ENODATA;
	}

	/* Plain read frame without opcode: the device returns the buffer as FIFO */
	err = i2c_read_dt(&cfg->i2c, buf, count * 2);
	if (err < 0) {
		return err;
	}

	for (size_t i = 0; i < count; i++) {
		entry = sys_get_be16(&buf[2 * i]);
		if (!(entry & ADS7142_BUF_ENTRY_VALID)) {
			continue;
		}

		/* Later entries overwrite earlier ones: the last one per channel wins.
		 * Channels that did not trip in this alert keep their value.
		 */
		ch = FIELD_GET(ADS7142_BUF_ENTRY_CH_ID, entry);
		if (ch > 1 || !(alert_source & BIT(ch))) {
			continue;
		}
		if (ch == 0) {
			data->ch0_raw = entry >> 4;
		} else {
			data->ch1_raw = entry >> 4;
		}
	}

	return 0;
}

static void ads7142_submit(struct ads7142_data *data)
{
#if defined(CONFIG_ADS7142_TRIGGER_OWN_THREAD)
	k_sem_give(&data->gpio_sem);
#elif defined(CONFIG_ADS7142_TRIGGER_GLOBAL_THREAD)
	k_work_submit(&data->work);
#endif
}

static void ads7142_gpio_callback(const struct device *dev, struct gpio_callback *cb, uint32_t pins)
{
	struct ads7142_data *data = CONTAINER_OF(cb, struct ads7142_data, alert_cb);

	ARG_UNUSED(dev);
	ARG_UNUSED(pins);

	(void)setup_alert(data->dev, false);
	ads7142_submit(data);
}

/**
 * @brief Store the flags of an alert, read the trip values, call the handler.
 *
 * Adds the low/high flags to the stored flags, reads the pre-alert buffer for
 * the tripped channels, clears the chip flags and calls the handler. Does
 * nothing if no flag is set (spurious interrupt or retry without new alert).
 *
 * @param dev ADS7142 device.
 */
static void ads7142_process_alert(const struct device *dev)
{
	struct ads7142_data *data = dev->data;
	uint8_t low = 0;
	uint8_t high = 0;
	int err;

	err = ads7142_reg_read(dev, ADS7142_REG_ALERT_LOW_FLAGS, &low);
	if (err == 0) {
		err = ads7142_reg_read(dev, ADS7142_REG_ALERT_HIGH_FLAGS, &high);
	}
	if (err < 0) {
		LOG_ERR("Could not read alert flags: %d", err);
		return;
	}
	if ((low | high) == 0) {
		/* prevent spurious edges from interrupt pin from latching false alerts */
		return;
	}

	data->alert_low_flags |= low;
	data->alert_high_flags |= high;

	err = ads7142_read_alert_data(dev, low | high);
	if (err < 0) {
		LOG_WRN("Could not read alert data: %d", err);
	}

	if (ads7142_clear_alert_flags(dev) < 0) {
		LOG_ERR("Could not clear alert flags");
	}
	if (data->alert_handler != NULL) {
		data->alert_handler(dev, data->alert_trigger);
	}
}

/**
 * @brief Re-arm monitoring for the channels that have not tripped yet.
 *
 * Re-arms only while monitoring is enabled and at least one channel has
 * not tripped yet. Tripped channels stay in the sequence, but their
 * comparator stays off in ALERT_CHEN until the next trigger_set().
 *
 * @param dev ADS7142 device.
 *
 * @retval true  Monitoring was re-armed (SEQ_START sent).
 * @retval false Nothing to re-arm, or masking failed and monitoring stopped.
 */
static bool ads7142_rearm(const struct device *dev)
{
	const struct ads7142_config *cfg = dev->config;
	const struct ads7142_data *data = dev->data;
	uint8_t armed = ads7142_armed_channels(cfg, data);

	if ((data->alert_handler == NULL) || (armed == 0)) {
		return false;
	}

	if (ads7142_reg_write(dev, ADS7142_REG_ALERT_CHEN, armed) < 0) {
		LOG_ERR("Could not mask tripped channel, monitoring stopped");
		return false;
	}
	if (setup_alert(dev, true) < 0) {
		LOG_ERR("Could not setup alert, monitoring stopped");
		return false;
	}
	if (ads7142_reg_write(dev, ADS7142_REG_START_SEQUENCE, ADS7142_CMD_SEQ_START) < 0) {
		LOG_ERR("Could not restart sequence");
	}
	return true;
}

/**
 * @brief Run the worker again if ALERT is still active after re-arming.
 *
 * The interrupt is edge triggered: if ALERT is still active (flags not
 * cleared), no new edge follows. Run the worker again a few times (the
 * handler is called again for the still pending alert), then give up with
 * the interrupt disabled.
 *
 * @param dev ADS7142 device.
 */
static void ads7142_retry_stuck_alert(const struct device *dev)
{
	const struct ads7142_config *cfg = dev->config;
	struct ads7142_data *data = dev->data;

	if (gpio_pin_get_dt(&cfg->alert_gpio) <= 0) {
		data->alert_retries = 0;
		return;
	}

	(void)setup_alert(dev, false);
	if (data->alert_retries < ADS7142_ALERT_MAX_RETRIES) {
		data->alert_retries++;
		ads7142_submit(data);
	} else {
		LOG_ERR("ALERT stuck active, monitoring stopped");
	}
}

/**
 * @brief Alert worker: process the alert, re-arm, retry a stuck ALERT.
 *
 * On an alert the flags are added to the stored flags, the trip values are
 * read, the handler is called and the chip flags are cleared. Re-arms only
 * while a handler is set and a channel is left: tripped channels are masked
 * in ALERT_CHEN, then SEQ_START. If ALERT is still active afterwards (no new
 * edge would come), the worker is run again, at most
 * ADS7142_ALERT_MAX_RETRIES times.
 *
 * @param dev ADS7142 device.
 */
static void ads7142_thread_cb(const struct device *dev)
{
	struct ads7142_data *data = dev->data;

	k_mutex_lock(&data->lock, K_FOREVER);
	ads7142_process_alert(dev);
	if (ads7142_rearm(dev)) {
		ads7142_retry_stuck_alert(dev);
	}
	k_mutex_unlock(&data->lock);
}

#ifdef CONFIG_ADS7142_TRIGGER_OWN_THREAD

static void ads7142_thread(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	struct ads7142_data *data = p1;

	while (1) {
		k_sem_take(&data->gpio_sem, K_FOREVER);
		ads7142_thread_cb(data->dev);
	}
}
#endif

#ifdef CONFIG_ADS7142_TRIGGER_GLOBAL_THREAD

static void ads7142_work_cb(struct k_work *work)
{
	const struct ads7142_data *data = CONTAINER_OF(work, struct ads7142_data, work);

	ads7142_thread_cb(data->dev);
}
#endif

int ads7142_trigger_set(const struct device *dev, const struct sensor_trigger *trig,
			sensor_trigger_handler_t handler)
{
	struct ads7142_data *data = dev->data;
	const struct ads7142_config *cfg = dev->config;
	int err = 0;

	if (!cfg->alert_gpio.port) {
		return -ENOTSUP;
	}

	if (trig->type != SENSOR_TRIG_THRESHOLD || !IS_ENABLED(CONFIG_ADS7142_MODE_AUTONOMOUS)) {
		return -ENOTSUP;
	}

	k_mutex_lock(&data->lock, K_FOREVER);

	(void)setup_alert(dev, false);

	err = ads7142_abort_sequence(dev);
	if (err == 0) {
		err = ads7142_clear_alert_flags(dev);
	}
	if (err < 0) {
		LOG_ERR("Could not stop monitoring: %d", err);
		k_mutex_unlock(&data->lock);
		return -EIO;
	}

	data->alert_trigger = trig;
	data->alert_handler = handler;
	data->alert_retries = 0;
	if (handler == NULL) {
		k_mutex_unlock(&data->lock);
		return 0;
	}

	/* (Re)start: arm all channels again and forget the previous alerts */
	data->alert_low_flags = 0;
	data->alert_high_flags = 0;

	err = ads7142_reg_write(dev, ADS7142_REG_ALERT_CHEN, ads7142_alert_chan_all(cfg));
	if (err == 0) {
		err = setup_alert(dev, true);
		if (err == 0) {
			err = ads7142_reg_write(dev, ADS7142_REG_START_SEQUENCE,
						ADS7142_CMD_SEQ_START);
		}
	}
	k_mutex_unlock(&data->lock);

	if (err < 0) {
		LOG_ERR("Could not start sequence: %d", err);
		return -EIO;
	}
	return 0;
}

int ads7142_init_interrupt(const struct device *dev)
{
	struct ads7142_data *data = dev->data;
	const struct ads7142_config *cfg = dev->config;
	int err = 0;

	if (!gpio_is_ready_dt(&cfg->alert_gpio)) {
		LOG_ERR_DEVICE_NOT_READY(cfg->alert_gpio.port);
		return -ENODEV;
	}

	err = gpio_pin_configure_dt(&cfg->alert_gpio, GPIO_INPUT);
	if (err < 0) {
		return err;
	}

	gpio_init_callback(&data->alert_cb, ads7142_gpio_callback, BIT(cfg->alert_gpio.pin));

	data->dev = dev;

	if (gpio_add_callback(cfg->alert_gpio.port, &data->alert_cb) < 0) {
		LOG_ERR("Could not set gpio callback");
		return -EIO;
	}

#if defined(CONFIG_ADS7142_TRIGGER_OWN_THREAD)
	k_sem_init(&data->gpio_sem, 0, K_SEM_MAX_LIMIT);

	k_thread_create(&data->thread, data->thread_stack, CONFIG_ADS7142_THREAD_STACK_SIZE,
			ads7142_thread, data, NULL, NULL,
			K_PRIO_COOP(CONFIG_ADS7142_THREAD_PRIORITY), 0, K_NO_WAIT);
#elif defined(CONFIG_ADS7142_TRIGGER_GLOBAL_THREAD)
	k_work_init(&data->work, ads7142_work_cb);
#endif

	return setup_alert(dev, true);
}

/**
 * @brief Write the high and low threshold of one channel in one block write.
 *
 * HTH LSB/MSB and LTH LSB/MSB are four consecutive registers.
 *
 * @param dev  ADS7142 device.
 * @param ch   Channel index (0 or 1).
 * @param high High threshold code (0..ADS7142_CODE_MAX).
 * @param low  Low threshold code (0..ADS7142_CODE_MAX).
 *
 * @retval 0       Success.
 * @retval -EINVAL Channel or code out of range.
 * @return Negative errno from the I2C driver otherwise.
 */
static int ads7142_set_thresholds(const struct device *dev, uint8_t ch, uint16_t high, uint16_t low)
{
	uint8_t buf[4];

	if (ch > 1 || high > ADS7142_CODE_MAX || low > ADS7142_CODE_MAX) {
		return -EINVAL;
	}

	/* HTH LSB, HTH MSB, LTH LSB, LTH MSB. Codes <= 0xFFF keep the reserved bits 0. */
	sys_put_le16(high, &buf[0]);
	sys_put_le16(low, &buf[2]);

	return ads7142_block_write(
		dev, ch == 0 ? ADS7142_REG_DWC_HTH_CH0_LSB : ADS7142_REG_DWC_HTH_CH1_LSB, buf,
		sizeof(buf));
}

/**
 * @brief Set up the digital window comparator for monitoring.
 *
 * Opens the init window (LTH 0, HTH max) on every configured channel, clears
 * the alert flags, enables ALERT for all channels and turns on the DWC block.
 *
 * @param dev ADS7142 device.
 *
 * @return 0 on success, negative errno otherwise.
 */
static int ads7142_init_dwc(const struct device *dev)
{
	const struct ads7142_config *cfg = dev->config;
	int err;

	err = ads7142_set_thresholds(dev, 0, ADS7142_CODE_MAX, 0);
	if ((err == 0) && cfg->dual_channel) {
		err = ads7142_set_thresholds(dev, 1, ADS7142_CODE_MAX, 0);
	}
	if (err == 0) {
		err = ads7142_clear_alert_flags(dev);
	}
	if (err == 0) {
		err = ads7142_reg_write(dev, ADS7142_REG_ALERT_CHEN, ads7142_alert_chan_all(cfg));
	}
	if (err == 0) {
		err = ads7142_reg_write(dev, ADS7142_REG_ALERT_DWC_EN, ADS7142_CMD_ALERT_DWC_EN);
	}
	return err;
}

int ads7142_autonomous_init(const struct device *dev)
{
	const struct ads7142_config *cfg = dev->config;
	int err = 0;

	if (cfg->alert_gpio.port == NULL) {
		LOG_ERR("Autonomous mode needs alert-gpios");
		return -EINVAL;
	}

	err = ads7142_setup_channels(dev, ADS7142_CMD_SEL_OPMODE_AUTO_MONITOR_AUTO_SEQ);
	if (err == 0) {
		err = ads7142_reg_write(dev, ADS7142_REG_OSC_SEL, ADS7142_CMD_OSC_LOW_POWER);
	}
	if (err == 0) {
		err = ads7142_reg_write(dev, ADS7142_REG_NCLK_SEL, ADS7142_CMD_OSC_NCLK_LP_FAST);
	}
	if (err == 0) {
		err = ads7142_reg_write(dev, ADS7142_REG_DATA_BUFFER_OPMODE,
					ADS7142_CMD_BUFFER_PRE_ALERT);
	}
	if (err == 0) {
		err = ads7142_reg_write(dev, ADS7142_REG_DOUT_FORMAT_CFG,
					ADS7142_CMD_DOUT_FORMAT_CH_ID_VALID);
	}
	if (err == 0) {
		err = ads7142_init_dwc(dev);
	}

	return err;
}
