/*
 * Copyright 2026 Testo SE & Co. KGaA
 * SPDX-License-Identifier: Apache-2.0
 *
 * Driver for the MPS MP2733 I2C controlled 1-Cell 1.5A Buck Charger.
 *
 * This is the MFD (Multi-Function Device) layer. It owns the I2C bus,
 * provides locked register access for child devices, and exposes the
 * chip's ADC, USB type and safety timer functions through its public
 * API.
 *
 * Register map based on MP2733GQC datasheet Rev.1.1 (5/18/2023)
 */

#define DT_DRV_COMPAT mps_mp2733

#include <errno.h>
#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>

#include "mfd_mp2733.h"

LOG_MODULE_REGISTER(mfd_mp2733, CONFIG_MFD_LOG_LEVEL);

/*---------------------------------------------------------------------------*
 * Watchdog timeout encoding                                                 *
 *---------------------------------------------------------------------------*
 *   REG08h bits[5:4]: 00 = disabled, 01 = 40 s, 10 = 80 s, 11 = 160 s
 */
static uint8_t mp2733_wdt_ms_to_reg(uint32_t ms)
{
	switch (ms) {
	case 40000:
		return MP2733_TIMER_WDT_40S;
	case 80000:
		return MP2733_TIMER_WDT_80S;
	case 160000:
		return MP2733_TIMER_WDT_160S;
	default:
		return MP2733_TIMER_WDT_DIS;
	}
}

/*---------------------------------------------------------------------------*
 * Register access (locked)                                                  *
 *---------------------------------------------------------------------------*/

int mfd_mp2733_reg_read(const struct device *dev, uint8_t reg, uint8_t *val)
{
	const struct mfd_mp2733_config *config = dev->config;
	struct mfd_mp2733_data *data = dev->data;
	int ret;

	(void)k_mutex_lock(&data->lock, K_FOREVER);
	ret = i2c_reg_read_byte_dt(&config->i2c, reg, val);
	(void)k_mutex_unlock(&data->lock);

	return ret;
}

int mfd_mp2733_reg_write(const struct device *dev, uint8_t reg, uint8_t val)
{
	const struct mfd_mp2733_config *config = dev->config;
	struct mfd_mp2733_data *data = dev->data;
	int ret;

	(void)k_mutex_lock(&data->lock, K_FOREVER);
	ret = i2c_reg_write_byte_dt(&config->i2c, reg, val);
	(void)k_mutex_unlock(&data->lock);

	return ret;
}

int mfd_mp2733_reg_update(const struct device *dev, uint8_t reg, uint8_t mask, uint8_t val)
{
	const struct mfd_mp2733_config *config = dev->config;
	struct mfd_mp2733_data *data = dev->data;
	int ret;

	(void)k_mutex_lock(&data->lock, K_FOREVER);
	ret = i2c_reg_update_byte_dt(&config->i2c, reg, mask, val);
	(void)k_mutex_unlock(&data->lock);

	return ret;
}

/*---------------------------------------------------------------------------*
 * Interrupt handling                                                        *
 *---------------------------------------------------------------------------*/

static int mfd_mp2733_enable_interrupt_pin(const struct device *dev, bool enable)
{
	const struct mfd_mp2733_config *config = dev->config;
	gpio_flags_t flags;

	if (config->int_gpio.port == NULL) {
		return 0;
	}

	flags = enable ? GPIO_INT_EDGE_TO_ACTIVE : GPIO_INT_DISABLE;

	return gpio_pin_interrupt_configure_dt(&config->int_gpio, flags);
}

static void mfd_mp2733_int_routine_work_handler(struct k_work *work)
{
	struct mfd_mp2733_data *data = CONTAINER_OF(work, struct mfd_mp2733_data, int_routine_work);
	uint8_t status_reg = 0;
	int ret;

	/* Read REG0C to clear the sticky status and get the current value */
	ret = mfd_mp2733_reg_read(data->dev, MP2733_REG0C_STATUS, &status_reg);
	if ((ret == 0) && (data->int_notify != NULL)) {
		data->int_notify(data->dev, status_reg);
	}

	mfd_mp2733_enable_interrupt_pin(data->dev, true);
}

static void mfd_mp2733_gpio_callback(const struct device *dev, struct gpio_callback *cb,
				     uint32_t pins)
{
	struct mfd_mp2733_data *data = CONTAINER_OF(cb, struct mfd_mp2733_data, gpio_cb);

	mfd_mp2733_enable_interrupt_pin(data->dev, false);

	if (k_work_submit(&data->int_routine_work) < 0) {
		mfd_mp2733_enable_interrupt_pin(data->dev, true);
	}
}

static int mfd_mp2733_configure_interrupt(const struct device *dev)
{
	const struct mfd_mp2733_config *config = dev->config;
	struct mfd_mp2733_data *data = dev->data;
	int ret;

	k_work_init(&data->int_routine_work, mfd_mp2733_int_routine_work_handler);

	if (!gpio_is_ready_dt(&config->int_gpio)) {
		LOG_ERR("INT GPIO device not ready");
		return -ENODEV;
	}

	ret = gpio_pin_configure_dt(&config->int_gpio, GPIO_INPUT);
	if (ret < 0) {
		LOG_ERR("Could not configure INT GPIO: %d", ret);
		return ret;
	}

	gpio_init_callback(&data->gpio_cb, mfd_mp2733_gpio_callback, BIT(config->int_gpio.pin));
	ret = gpio_add_callback_dt(&config->int_gpio, &data->gpio_cb);
	if (ret < 0) {
		LOG_ERR("Could not add INT GPIO callback: %d", ret);
		return ret;
	}

	/* Enable interrupt mask for safety timer and battery fault */
	ret = mfd_mp2733_reg_update(dev, MP2733_REG0B_INT_USB, MP2733_INT_MASK_MASK,
				    MP2733_INT_SAFETY_TIMER | MP2733_INT_BAT_FAULT);
	if (ret < 0) {
		return ret;
	}

	return mfd_mp2733_enable_interrupt_pin(dev, true);
}

/*---------------------------------------------------------------------------*
 * Hardware initialisation (chip-level config only)                          *
 *---------------------------------------------------------------------------*/

static int mfd_mp2733_hw_init(const struct device *dev)
{
	const struct mfd_mp2733_config *config = dev->config;
	int ret;

	/* Soft reset via REG01 bit[7] */
	ret = mfd_mp2733_reg_update(dev, MP2733_REG01_INPUT_VREG, MP2733_REGISTER_RESET,
				    MP2733_REGISTER_RESET);
	if (ret < 0) {
		return ret;
	}
	k_msleep(MP2733_TIMEOUT_MS);

	/* Enable or disable the charge safety timer from DT (REG08 bit 0) */
	ret = mfd_mp2733_reg_update(dev, MP2733_REG08_TIMER, MP2733_TIMER_EN,
				    FIELD_PREP(MP2733_TIMER_EN, config->enable_safety_timer));
	if (ret < 0) {
		return ret;
	}

	/* Set watchdog timeout from DT (REG08 bits[5:4]) */
	ret = mfd_mp2733_reg_update(dev, MP2733_REG08_TIMER, MP2733_TIMER_WATCHDOG_MASK,
				    FIELD_PREP(MP2733_TIMER_WATCHDOG_MASK,
					       mp2733_wdt_ms_to_reg(config->watchdog_timeout_ms)));
	if (ret < 0) {
		return ret;
	}

	/* Set the ADC conversion mode from DT (REG03 bits[7:6]) */
	ret = mfd_mp2733_set_adc_mode(dev, (enum mp2733_adc_mode)config->adc_mode);
	if (ret < 0) {
		return ret;
	}

	return 0;
}

/*---------------------------------------------------------------------------*
 * Initialisation                                                            *
 *---------------------------------------------------------------------------*/

static int mfd_mp2733_init(const struct device *dev)
{
	const struct mfd_mp2733_config *config = dev->config;
	struct mfd_mp2733_data *data = dev->data;
	uint8_t val = 0;
	int ret;

	(void)k_mutex_init(&data->lock);
	data->dev = dev;

	if (!i2c_is_ready_dt(&config->i2c)) {
		LOG_ERR("I2C bus device not ready");
		return -ENODEV;
	}

	ret = mfd_mp2733_hw_init(dev);
	if (ret < 0) {
		LOG_ERR("HW init failed: %d", ret);
		return ret;
	}

	if (config->int_gpio.port != NULL) {
		ret = mfd_mp2733_configure_interrupt(dev);
		if (ret < 0) {
			LOG_ERR("Interrupt configuration failed: %d", ret);
			return ret;
		}
	}

	return 0;
}

/*---------------------------------------------------------------------------*
 * Public API -- ADC                                                         *
 *---------------------------------------------------------------------------*/

int mfd_mp2733_get_vbat_adc(const struct device *dev, uint32_t *vbat_uv)
{
	uint8_t adc_val;
	int ret;

	ret = mfd_mp2733_reg_read(dev, MP2733_REG0E_VBAT_ADC, &adc_val);
	if (ret < 0) {
		return ret;
	}

	*vbat_uv = (uint32_t)adc_val * MP2733_VBAT_ADC_STEP_UV;

	return 0;
}

int mfd_mp2733_get_ibat_adc(const struct device *dev, int32_t *ibat_ua)
{
	uint8_t adc_val;
	int ret;

	ret = mfd_mp2733_reg_read(dev, MP2733_REG12_ICHG_ADC, &adc_val);
	if (ret < 0) {
		return ret;
	}

	*ibat_ua = (int32_t)adc_val * MP2733_ICHG_ADC_STEP_UA;

	return 0;
}

int mfd_mp2733_get_vbus_adc(const struct device *dev, uint32_t *vbus_uv)
{
	uint8_t adc_val;
	int ret;

	ret = mfd_mp2733_reg_read(dev, MP2733_REG11_VIN_ADC, &adc_val);
	if (ret < 0) {
		return ret;
	}

	*vbus_uv = (uint32_t)adc_val * MP2733_VIN_ADC_STEP_UV;

	return 0;
}

int mfd_mp2733_get_ibus_adc(const struct device *dev, int32_t *ibus_ua)
{
	uint8_t adc_val;
	int ret;

	ret = mfd_mp2733_reg_read(dev, MP2733_REG13_IIN_ADC, &adc_val);
	if (ret < 0) {
		return ret;
	}

	*ibus_ua = (int32_t)adc_val * MP2733_IIN_ADC_STEP_UA;

	return 0;
}

/*---------------------------------------------------------------------------*
 * Public API -- USB type                                                    *
 *---------------------------------------------------------------------------*/

int mfd_mp2733_get_usb_type(const struct device *dev, enum mp2733_usb_type *type)
{
	uint8_t status;
	int ret;

	ret = mfd_mp2733_reg_read(dev, MP2733_REG0C_STATUS, &status);
	if (ret < 0) {
		return ret;
	}

	switch (FIELD_GET(MP2733_STAT_VIN_STAT_MASK, status)) {
	case MP2733_STAT_VIN_NO_INPUT:
		*type = MP2733_USB_TYPE_NONE;
		break;
	case MP2733_STAT_VIN_UNKNOWN:
		*type = MP2733_USB_TYPE_UNKNOWN;
		break;
	case MP2733_STAT_VIN_APPLE_1A:
		*type = MP2733_USB_TYPE_APPLE_1A;
		break;
	case MP2733_STAT_VIN_APPLE_2P1A:
		*type = MP2733_USB_TYPE_APPLE_2P1A;
		break;
	case MP2733_STAT_VIN_APPLE_2P4A:
		*type = MP2733_USB_TYPE_APPLE_2P4A;
		break;
	case MP2733_STAT_VIN_SDP:
		*type = MP2733_USB_TYPE_SDP;
		break;
	case MP2733_STAT_VIN_CDP:
		*type = MP2733_USB_TYPE_CDP;
		break;
	case MP2733_STAT_VIN_DCP:
		*type = MP2733_USB_TYPE_DCP;
		break;
	default:
		*type = MP2733_USB_TYPE_NONE;
		break;
	}

	return 0;
}

/*---------------------------------------------------------------------------*
 * Public API -- Safety timer                                                *
 *---------------------------------------------------------------------------*/

int mfd_mp2733_get_safety_timer_status(const struct device *dev, enum mp2733_timer_state *state)
{
	uint8_t timer_status;
	int ret;

	ret = mfd_mp2733_reg_read(dev, MP2733_REG17_SAFETY_TIMER, &timer_status);
	if (ret < 0) {
		return ret;
	}

	if ((timer_status & MP2733_ST17_SAFETY_TIMER_EXP) != 0U) {
		*state = MP2733_TMR_STATE_TIMER_EXPIRED;
	} else {
		*state = MP2733_TMR_STATE_NORMAL;
	}

	return 0;
}

/*---------------------------------------------------------------------------*
 * Public API -- ADC mode                                                    *
 *---------------------------------------------------------------------------*/

int mfd_mp2733_get_adc_mode(const struct device *dev, enum mp2733_adc_mode *mode)
{
	uint8_t reg_value;
	int ret;

	ret = mfd_mp2733_reg_read(dev, MP2733_REG03_ADC_OTG, &reg_value);
	if (ret < 0) {
		return ret;
	}

	if (!(reg_value & MP2733_ADC_START)) {
		*mode = MP2733_ADC_DISABLE;
	} else if (reg_value & MP2733_ADC_RATE) {
		*mode = MP2733_ADC_CONTINUOUS;
	} else {
		*mode = MP2733_ADC_ONCE;
	}

	return 0;
}

int mfd_mp2733_set_adc_mode(const struct device *dev, enum mp2733_adc_mode mode)
{
	uint8_t reg_value;

	switch (mode) {
	case MP2733_ADC_DISABLE:
		reg_value = 0;
		break;
	case MP2733_ADC_ONCE:
		reg_value = MP2733_ADC_START;
		break;
	case MP2733_ADC_CONTINUOUS:
		reg_value = MP2733_ADC_START | MP2733_ADC_RATE;
		break;
	default:
		return -EINVAL;
	}

	return mfd_mp2733_reg_update(dev, MP2733_REG03_ADC_OTG, MP2733_ADC_START | MP2733_ADC_RATE,
				     reg_value);
}

/*---------------------------------------------------------------------------*
 * Public API -- Watchdog                                                    *
 *---------------------------------------------------------------------------*/

int mfd_mp2733_feed_watchdog(const struct device *dev)
{
	/*
	 * Set WDT_RESET (REG08 bit 3); the bit self-clears when the timer
	 * reloads.
	 */
	return mfd_mp2733_reg_update(dev, MP2733_REG08_TIMER, MP2733_TIMER_WDT_RESET,
				     MP2733_TIMER_WDT_RESET);
}

/*---------------------------------------------------------------------------*
 * Public API -- Interrupt callback registration                             *
 *---------------------------------------------------------------------------*/

void mfd_mp2733_register_int_notify(const struct device *dev, mfd_mp2733_int_notify_t notify)
{
	struct mfd_mp2733_data *data = dev->data;

	data->int_notify = notify;
}

/*---------------------------------------------------------------------------*
 * Device definition                                                         *
 *---------------------------------------------------------------------------*/

#define MFD_MP2733_DEFINE(inst)                                                                    \
	static const struct mfd_mp2733_config mfd_mp2733_config_##inst = {                         \
		.i2c = I2C_DT_SPEC_INST_GET(inst),                                                 \
		.int_gpio = GPIO_DT_SPEC_INST_GET_OR(inst, int_gpios, {0}),                        \
		.enable_safety_timer = DT_INST_PROP(inst, mps_enable_safety_timer),                \
		.watchdog_timeout_ms = DT_INST_PROP(inst, mps_watchdog_timeout_ms),                \
		.adc_mode = DT_INST_PROP(inst, mps_adc_mode),                                      \
	};                                                                                         \
	static struct mfd_mp2733_data mfd_mp2733_data_##inst;                                      \
	DEVICE_DT_INST_DEFINE(inst, mfd_mp2733_init, NULL, &mfd_mp2733_data_##inst,                \
			      &mfd_mp2733_config_##inst, POST_KERNEL, CONFIG_MFD_INIT_PRIORITY,    \
			      NULL);

DT_INST_FOREACH_STATUS_OKAY(MFD_MP2733_DEFINE)
