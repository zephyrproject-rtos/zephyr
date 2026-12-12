/*
 * Copyright 2026 Testo SE & Co. KGaA
 * SPDX-License-Identifier: Apache-2.0
 *
 * Charger child device for the MPS MP2733.
 *
 * This device is a child of mps,mp2733 (the MFD) and implements the
 * standard charger_driver_api. ADC, USB type and safety timer functions
 * are accessed through the parent MFD's public API.
 */

#define DT_DRV_COMPAT mps_mp2733_charger

#include <errno.h>
#include <zephyr/device.h>
#include <zephyr/drivers/charger.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>

#include "mfd_mp2733.h"

LOG_MODULE_REGISTER(charger_mp2733, CONFIG_CHARGER_LOG_LEVEL);

/*---------------------------------------------------------------------------*
 * VSYS_MIN encoding / decoding                                              *
 *---------------------------------------------------------------------------*
 * Two encoding ranges, table from datasheet:
 *   000 = 3.0 V, 001 = 3.15 V, 010 = 3.3 V, 011 = 3.45 V   (step 150 mV)
 *   100 = 3.525 V, 101 = 3.6 V, 110 = 3.675 V, 111 = 3.75 V (step 75 mV)
 */
#define MP2733_VSYS_MIN_OFFSET_UV 3000000
#define MP2733_VSYS_MIN_STEP_UV   150000
#define MP2733_VSYS_MIN_SPLIT_UV  3450000
#define MP2733_VSYS_MIN_STEP2_UV  75000

static uint8_t mp2733_vsys_min_encode(uint32_t uv)
{
	if (uv < MP2733_VSYS_MIN_SPLIT_UV) {
		return (uint8_t)((uv - MP2733_VSYS_MIN_OFFSET_UV) / MP2733_VSYS_MIN_STEP_UV);
	}

	return (uint8_t)(3 + (uv - MP2733_VSYS_MIN_SPLIT_UV) / MP2733_VSYS_MIN_STEP2_UV);
}

/*---------------------------------------------------------------------------*
 * Config and data structures                                                *
 *---------------------------------------------------------------------------*/

struct charger_mp2733_config {
	const struct device *mfd;
	struct i2c_dt_spec i2c;
	struct gpio_dt_spec ce_gpio;
	uint32_t constant_charge_current_max_ua;
	uint32_t constant_charge_voltage_max_uv;
	uint32_t precharge_current_ua;
	uint32_t charge_term_current_ua;
	uint32_t min_sys_voltage_uv;
	uint32_t input_voltage_min_uv;
	uint32_t input_current_max_ua;
	uint32_t thermal_regulation_threshold;
	uint32_t enable_charge_ntc;
};

struct charger_mp2733_data {
	charger_status_notifier_t charger_status_notifier;
	charger_online_notifier_t charger_online_notifier;
};

/*---------------------------------------------------------------------------*
 * Internal helpers                                                          *
 *---------------------------------------------------------------------------*/

static int charger_mp2733_ce_gpio_set(const struct device *dev, bool set)
{
	const struct charger_mp2733_config *config = dev->config;

	if (config->ce_gpio.port == NULL) {
		return 0;
	}

	return gpio_pin_set_dt(&config->ce_gpio, set);
}

/*---------------------------------------------------------------------------*
 * Charge enable / disable                                                   *
 *---------------------------------------------------------------------------*/

static int charger_mp2733_charge_enable(const struct device *dev, const bool enable)
{
	const struct charger_mp2733_config *config = dev->config;
	int ret;

	/*
	 * Disable the watchdog before any charge operation so the chip
	 * does not stop charging if the host delays.
	 */
	ret = mfd_mp2733_reg_update(config->mfd, MP2733_REG08_TIMER, MP2733_TIMER_WATCHDOG_MASK,
				    FIELD_PREP(MP2733_TIMER_WATCHDOG_MASK, MP2733_TIMER_WDT_DIS));
	if (ret < 0) {
		return ret;
	}

	ret = mfd_mp2733_reg_update(config->mfd, MP2733_REG04_CHG_CTRL,
				    MP2733_CTRL4_CHG_CONFIG_MASK,
				    enable ? MP2733_CTRL4_CHG_ENABLE : MP2733_CTRL4_CHG_DISABLE);
	if (ret < 0) {
		return ret;
	}

	return charger_mp2733_ce_gpio_set(dev, enable);
}

/*---------------------------------------------------------------------------*
 * Online status                                                             *
 *---------------------------------------------------------------------------*/

static int charger_mp2733_get_online(const struct device *dev, enum charger_online *online)
{
	const struct charger_mp2733_config *config = dev->config;
	uint8_t status;
	int ret;

	ret = i2c_reg_read_byte_dt(&config->i2c, MP2733_REG0C_STATUS, &status);
	if (ret < 0) {
		return ret;
	}

	if (FIELD_GET(MP2733_STAT_VIN_STAT_MASK, status) != MP2733_STAT_VIN_NO_INPUT) {
		*online = CHARGER_ONLINE_FIXED;
	} else {
		*online = CHARGER_ONLINE_OFFLINE;
	}

	return 0;
}

/*---------------------------------------------------------------------------*
 * Charger status                                                            *
 *---------------------------------------------------------------------------*/

static int charger_mp2733_get_status(const struct device *dev, enum charger_status *charge_status)
{
	const struct charger_mp2733_config *config = dev->config;
	uint8_t status;
	int ret;

	ret = i2c_reg_read_byte_dt(&config->i2c, MP2733_REG0C_STATUS, &status);
	if (ret < 0) {
		return ret;
	}

	if (FIELD_GET(MP2733_STAT_VIN_STAT_MASK, status) == MP2733_STAT_VIN_NO_INPUT) {
		*charge_status = CHARGER_STATUS_DISCHARGING;
	} else {
		uint8_t chg_stat = FIELD_GET(MP2733_STAT_CHG_STAT_MASK, status);

		if (chg_stat == MP2733_STAT_CHG_NOT_CHARGING) {
			*charge_status = CHARGER_STATUS_NOT_CHARGING;
		} else if (chg_stat == MP2733_STAT_CHG_DONE) {
			*charge_status = CHARGER_STATUS_FULL;
		} else {
			*charge_status = CHARGER_STATUS_CHARGING;
		}
	}

	return 0;
}

/*---------------------------------------------------------------------------*
 * Charge type                                                               *
 *---------------------------------------------------------------------------*/

static int charger_mp2733_get_charge_type(const struct device *dev, enum charger_charge_type *type)
{
	const struct charger_mp2733_config *config = dev->config;
	uint8_t status;
	int ret;

	ret = i2c_reg_read_byte_dt(&config->i2c, MP2733_REG0C_STATUS, &status);
	if (ret < 0) {
		return ret;
	}

	if (FIELD_GET(MP2733_STAT_VIN_STAT_MASK, status) == MP2733_STAT_VIN_NO_INPUT) {
		*type = CHARGER_CHARGE_TYPE_NONE;
		return 0;
	}

	switch (FIELD_GET(MP2733_STAT_CHG_STAT_MASK, status)) {
	case MP2733_STAT_CHG_TRICKLE:
		*type = CHARGER_CHARGE_TYPE_TRICKLE;
		break;
	case MP2733_STAT_CHG_CC:
		*type = CHARGER_CHARGE_TYPE_FAST;
		break;
	case MP2733_STAT_CHG_DONE:
		*type = CHARGER_CHARGE_TYPE_STANDARD;
		break;
	case MP2733_STAT_CHG_NOT_CHARGING:
	default:
		*type = CHARGER_CHARGE_TYPE_NONE;
		break;
	}

	return 0;
}

/*---------------------------------------------------------------------------*
 * Health                                                                    *
 *---------------------------------------------------------------------------*/

static int charger_mp2733_get_health(const struct device *dev, enum charger_health *health)
{
	const struct charger_mp2733_config *config = dev->config;
	uint8_t fault;
	int ret;

	ret = i2c_reg_read_byte_dt(&config->i2c, MP2733_REG0D_FAULT, &fault);
	if (ret < 0) {
		return ret;
	}

	*health = CHARGER_HEALTH_UNKNOWN;

	if ((fault & MP2733_FAULT_TSHUT) != 0U) {
		*health = CHARGER_HEALTH_OVERHEAT;
		return 0;
	}

	switch (FIELD_GET(MP2733_FAULT_NTC_MASK, fault)) {
	case MP2733_FAULT_NTC_NORMAL:
		*health = CHARGER_HEALTH_GOOD;
		break;
	case MP2733_FAULT_NTC_COLD:
		*health = CHARGER_HEALTH_COLD;
		return 0;
	case MP2733_FAULT_NTC_COOL:
		*health = CHARGER_HEALTH_COOL;
		return 0;
	case MP2733_FAULT_NTC_WARM:
		*health = CHARGER_HEALTH_WARM;
		return 0;
	case MP2733_FAULT_NTC_HOT:
		*health = CHARGER_HEALTH_HOT;
		return 0;
	default:
		break;
	}

	if (*health == CHARGER_HEALTH_GOOD) {
		if ((fault & (MP2733_FAULT_BAT | MP2733_FAULT_OTG | MP2733_FAULT_WATCHDOG)) != 0U) {
			*health = CHARGER_HEALTH_UNSPEC_FAILURE;
			return 0;
		}

		enum charger_online online;

		ret = charger_mp2733_get_online(dev, &online);
		if (ret < 0) {
			return ret;
		}

		if (((fault & MP2733_FAULT_INPUT) != 0U) && (online == CHARGER_ONLINE_FIXED)) {
			*health = CHARGER_HEALTH_UNSPEC_FAILURE;
		}
	}

	return 0;
}

/*---------------------------------------------------------------------------*
 * Constant charge current                                                   *
 *---------------------------------------------------------------------------*/

static int charger_mp2733_get_const_charge_current(const struct device *dev, uint32_t *current_ua)
{
	const struct charger_mp2733_config *config = dev->config;
	uint8_t val;
	int ret;

	ret = i2c_reg_read_byte_dt(&config->i2c, MP2733_REG05_CHG_CURRENT, &val);
	if (ret < 0) {
		return ret;
	}

	*current_ua =
		MP2733_ICC_OFFSET_UA + ((uint32_t)(val & MP2733_ICC_MASK) * MP2733_ICC_STEP_UA);

	return 0;
}

static int charger_mp2733_set_const_charge_current(const struct device *dev, uint32_t current_ua)
{
	const struct charger_mp2733_config *config = dev->config;
	uint8_t val;

	current_ua = CLAMP(current_ua, MP2733_ICC_MIN_UA, MP2733_ICC_MAX_UA);
	val = (uint8_t)((current_ua - MP2733_ICC_OFFSET_UA) / MP2733_ICC_STEP_UA);

	return mfd_mp2733_reg_update(config->mfd, MP2733_REG05_CHG_CURRENT, MP2733_ICC_MASK,
				     FIELD_PREP(MP2733_ICC_MASK, val));
}

/*---------------------------------------------------------------------------*
 * Constant charge voltage                                                   *
 *---------------------------------------------------------------------------*/

static int charger_mp2733_get_const_charge_voltage(const struct device *dev, uint32_t *voltage_uv)
{
	const struct charger_mp2733_config *config = dev->config;
	uint8_t val;
	int ret;

	ret = i2c_reg_read_byte_dt(&config->i2c, MP2733_REG07_CHG_VOLTAGE, &val);
	if (ret < 0) {
		return ret;
	}

	*voltage_uv = MP2733_VBATT_REG_OFFSET_UV +
		      (((uint32_t)(val & MP2733_VBATT_REG_MASK) >> 1) * MP2733_VBATT_REG_STEP_UV);

	return 0;
}

static int charger_mp2733_set_const_charge_voltage(const struct device *dev, uint32_t voltage_uv)
{
	const struct charger_mp2733_config *config = dev->config;
	uint8_t val;

	voltage_uv = CLAMP(voltage_uv, MP2733_VBATT_REG_MIN_UV, MP2733_VBATT_REG_MAX_UV);
	val = (uint8_t)((voltage_uv - MP2733_VBATT_REG_OFFSET_UV) / MP2733_VBATT_REG_STEP_UV);

	return mfd_mp2733_reg_update(config->mfd, MP2733_REG07_CHG_VOLTAGE, MP2733_VBATT_REG_MASK,
				     FIELD_PREP(MP2733_VBATT_REG_MASK, val));
}

/*---------------------------------------------------------------------------*
 * Precharge current                                                         *
 *---------------------------------------------------------------------------*/

static int charger_mp2733_get_precharge_current(const struct device *dev, uint32_t *current_ua)
{
	const struct charger_mp2733_config *config = dev->config;
	uint8_t val;
	int ret;

	ret = i2c_reg_read_byte_dt(&config->i2c, MP2733_REG06_PRECHG_TERM, &val);
	if (ret < 0) {
		return ret;
	}

	*current_ua = MP2733_IPRE_OFFSET_UA +
		      ((uint32_t)((val & MP2733_IPRE_MASK) >> 4) * MP2733_IPRE_STEP_UA);

	return 0;
}

static int charger_mp2733_set_precharge_current(const struct device *dev, uint32_t current_ua)
{
	const struct charger_mp2733_config *config = dev->config;
	uint8_t val;

	current_ua = CLAMP(current_ua, MP2733_IPRE_MIN_UA, MP2733_IPRE_MAX_UA);
	val = (uint8_t)((current_ua - MP2733_IPRE_OFFSET_UA) / MP2733_IPRE_STEP_UA);

	return mfd_mp2733_reg_update(config->mfd, MP2733_REG06_PRECHG_TERM, MP2733_IPRE_MASK,
				     FIELD_PREP(MP2733_IPRE_MASK, val));
}

/*---------------------------------------------------------------------------*
 * Charge termination current                                                *
 *---------------------------------------------------------------------------*/

static int charger_mp2733_get_term_current(const struct device *dev, uint32_t *current_ua)
{
	const struct charger_mp2733_config *config = dev->config;
	uint8_t val;
	int ret;

	ret = i2c_reg_read_byte_dt(&config->i2c, MP2733_REG06_PRECHG_TERM, &val);
	if (ret < 0) {
		return ret;
	}

	*current_ua = MP2733_ITERM_OFFSET_UA +
		      ((uint32_t)(val & MP2733_ITERM_MASK) * MP2733_ITERM_STEP_UA);

	return 0;
}

static int charger_mp2733_set_term_current(const struct device *dev, uint32_t current_ua)
{
	const struct charger_mp2733_config *config = dev->config;
	uint8_t val;

	current_ua = CLAMP(current_ua, MP2733_ITERM_MIN_UA, MP2733_ITERM_MAX_UA);
	val = (uint8_t)((current_ua - MP2733_ITERM_OFFSET_UA) / MP2733_ITERM_STEP_UA);

	return mfd_mp2733_reg_update(config->mfd, MP2733_REG06_PRECHG_TERM, MP2733_ITERM_MASK,
				     FIELD_PREP(MP2733_ITERM_MASK, val));
}

/*---------------------------------------------------------------------------*
 * Input current limit                                                       *
 *---------------------------------------------------------------------------*/

static int charger_mp2733_get_input_current_limit(const struct device *dev, uint32_t *current_ua)
{
	const struct charger_mp2733_config *config = dev->config;
	uint8_t val;
	int ret;

	ret = i2c_reg_read_byte_dt(&config->i2c, MP2733_REG00_INPUT_LIMIT, &val);
	if (ret < 0) {
		return ret;
	}

	*current_ua = MP2733_IIN_LIM_OFFSET_UA +
		      ((uint32_t)(val & MP2733_IIN_LIM_MASK) * MP2733_IIN_LIM_STEP_UA);

	return 0;
}

static int charger_mp2733_set_input_current_limit(const struct device *dev, uint32_t current_ua)
{
	const struct charger_mp2733_config *config = dev->config;
	uint8_t val;

	current_ua = CLAMP(current_ua, MP2733_IIN_LIM_MIN_UA, MP2733_IIN_LIM_MAX_UA);
	val = (uint8_t)((current_ua - MP2733_IIN_LIM_OFFSET_UA) / MP2733_IIN_LIM_STEP_UA);

	return mfd_mp2733_reg_update(config->mfd, MP2733_REG00_INPUT_LIMIT, MP2733_IIN_LIM_MASK,
				     FIELD_PREP(MP2733_IIN_LIM_MASK, val));
}

/*---------------------------------------------------------------------------*
 * Input voltage limit                                                       *
 *---------------------------------------------------------------------------*/

static int charger_mp2733_get_input_voltage_limit(const struct device *dev, uint32_t *voltage_uv)
{
	const struct charger_mp2733_config *config = dev->config;
	uint8_t val;
	int ret;

	ret = i2c_reg_read_byte_dt(&config->i2c, MP2733_REG01_INPUT_VREG, &val);
	if (ret < 0) {
		return ret;
	}

	*voltage_uv = MP2733_VIN_MIN_OFFSET_UV +
		      ((uint32_t)(val & MP2733_VIN_MIN_MASK) * MP2733_VIN_MIN_STEP_UV);

	return 0;
}

static int charger_mp2733_set_input_voltage_limit(const struct device *dev, uint32_t voltage_uv)
{
	const struct charger_mp2733_config *config = dev->config;
	uint8_t val;

	voltage_uv = CLAMP(voltage_uv, MP2733_VIN_MIN_MIN_UV, MP2733_VIN_MIN_MAX_UV);
	val = (uint8_t)((voltage_uv - MP2733_VIN_MIN_OFFSET_UV) / MP2733_VIN_MIN_STEP_UV);

	return mfd_mp2733_reg_update(config->mfd, MP2733_REG01_INPUT_VREG, MP2733_VIN_MIN_MASK,
				     FIELD_PREP(MP2733_VIN_MIN_MASK, val));
}

/*---------------------------------------------------------------------------*
 * Interrupt handler (registered with MFD)                                  *
 *---------------------------------------------------------------------------*/

static void charger_mp2733_int_handler(const struct device *mfd, uint8_t status_reg)
{
	/*
	 * Called from the MFD's work context. The charger reads live
	 * register values for status/online, so get_property always
	 * returns current state. Dispatch of the registered notifiers
	 * (CHARGER_PROP_STATUS_NOTIFICATION and
	 * CHARGER_PROP_ONLINE_NOTIFICATION) from interrupt context is
	 * a future enhancement that needs a child→notifier lookup
	 * mechanism.
	 *
	 * Simply logging the status byte here allows debugging without
	 * the wiring overhead.
	 */
	(void)mfd;
	(void)status_reg;
}

/*---------------------------------------------------------------------------*
 * Driver API                                                                *
 *---------------------------------------------------------------------------*/

static int charger_mp2733_get_prop(const struct device *dev, const charger_prop_t prop,
				   union charger_propval *val)
{
	switch (prop) {
	case CHARGER_PROP_ONLINE:
		return charger_mp2733_get_online(dev, &val->online);
	case CHARGER_PROP_STATUS:
		return charger_mp2733_get_status(dev, &val->status);
	case CHARGER_PROP_CHARGE_TYPE:
		return charger_mp2733_get_charge_type(dev, &val->charge_type);
	case CHARGER_PROP_HEALTH:
		return charger_mp2733_get_health(dev, &val->health);
	case CHARGER_PROP_CONSTANT_CHARGE_CURRENT_UA:
		return charger_mp2733_get_const_charge_current(dev, &val->const_charge_current_ua);
	case CHARGER_PROP_CONSTANT_CHARGE_VOLTAGE_UV:
		return charger_mp2733_get_const_charge_voltage(dev, &val->const_charge_voltage_uv);
	case CHARGER_PROP_PRECHARGE_CURRENT_UA:
		return charger_mp2733_get_precharge_current(dev, &val->precharge_current_ua);
	case CHARGER_PROP_CHARGE_TERM_CURRENT_UA:
		return charger_mp2733_get_term_current(dev, &val->charge_term_current_ua);
	case CHARGER_PROP_INPUT_REGULATION_CURRENT_UA:
		return charger_mp2733_get_input_current_limit(
			dev, &val->input_current_regulation_current_ua);
	case CHARGER_PROP_INPUT_REGULATION_VOLTAGE_UV:
		return charger_mp2733_get_input_voltage_limit(
			dev, &val->input_voltage_regulation_voltage_uv);
	default:
		return -ENOTSUP;
	}
}

static int charger_mp2733_set_prop(const struct device *dev, const charger_prop_t prop,
				   const union charger_propval *val)
{
	switch (prop) {
	case CHARGER_PROP_STATUS_NOTIFICATION: {
		struct charger_mp2733_data *data = dev->data;
		data->charger_status_notifier = val->status_notification;
		break;
	}
	case CHARGER_PROP_ONLINE_NOTIFICATION: {
		struct charger_mp2733_data *data = dev->data;
		data->charger_online_notifier = val->online_notification;
		break;
	}
	case CHARGER_PROP_CONSTANT_CHARGE_CURRENT_UA:
		return charger_mp2733_set_const_charge_current(dev, val->const_charge_current_ua);
	case CHARGER_PROP_CONSTANT_CHARGE_VOLTAGE_UV:
		return charger_mp2733_set_const_charge_voltage(dev, val->const_charge_voltage_uv);
	case CHARGER_PROP_PRECHARGE_CURRENT_UA:
		return charger_mp2733_set_precharge_current(dev, val->precharge_current_ua);
	case CHARGER_PROP_CHARGE_TERM_CURRENT_UA:
		return charger_mp2733_set_term_current(dev, val->charge_term_current_ua);
	case CHARGER_PROP_INPUT_REGULATION_CURRENT_UA:
		return charger_mp2733_set_input_current_limit(
			dev, val->input_current_regulation_current_ua);
	case CHARGER_PROP_INPUT_REGULATION_VOLTAGE_UV:
		return charger_mp2733_set_input_voltage_limit(
			dev, val->input_voltage_regulation_voltage_uv);
	default:
		return -EINVAL;
	}

	return 0;
}

static DEVICE_API(charger, charger_mp2733_api) = {
	.get_property = charger_mp2733_get_prop,
	.set_property = charger_mp2733_set_prop,
	.charge_enable = charger_mp2733_charge_enable,
};

/*---------------------------------------------------------------------------*
 * Init                                                                      *
 *---------------------------------------------------------------------------*/

static int charger_mp2733_init(const struct device *dev)
{
	const struct charger_mp2733_config *config = dev->config;
	int ret;

	if (!device_is_ready(config->mfd)) {
		LOG_ERR("Parent MFD device not ready");
		return -ENODEV;
	}

	/* Register interrupt handler with the MFD */
	mfd_mp2733_register_int_notify(config->mfd, charger_mp2733_int_handler);

	/* Configure CE GPIO */
	if (config->ce_gpio.port != NULL) {
		if (!gpio_is_ready_dt(&config->ce_gpio)) {
			LOG_ERR("CE GPIO device not ready");
			return -ENODEV;
		}

		ret = gpio_pin_configure_dt(&config->ce_gpio, GPIO_OUTPUT_INACTIVE);
		if (ret < 0) {
			LOG_ERR("Could not configure CE GPIO: %d", ret);
			return ret;
		}
	} else {
		LOG_DBG("Assuming charge enable pin is pulled low");
	}

	/* Start with charging disabled */
	ret = charger_mp2733_charge_enable(dev, false);
	if (ret < 0) {
		return ret;
	}

	/* Set input current limit from DT (REG00) and enable DPM */
	ret = mfd_mp2733_reg_update(
		config->mfd, MP2733_REG00_INPUT_LIMIT, MP2733_IIN_LIM_MASK | MP2733_EN_LIM,
		FIELD_PREP(MP2733_IIN_LIM_MASK,
			   (config->input_current_max_ua - MP2733_IIN_LIM_OFFSET_UA) /
				   MP2733_IIN_LIM_STEP_UA) |
			MP2733_EN_LIM);
	if (ret < 0) {
		return ret;
	}

	/* Set input voltage limit from DT (REG01) */
	ret = mfd_mp2733_reg_update(
		config->mfd, MP2733_REG01_INPUT_VREG, MP2733_VIN_MIN_MASK,
		FIELD_PREP(MP2733_VIN_MIN_MASK,
			   (config->input_voltage_min_uv - MP2733_VIN_MIN_OFFSET_UV) /
				   MP2733_VIN_MIN_STEP_UV));
	if (ret < 0) {
		return ret;
	}

	/* Enable NTC monitoring during charge from DT (REG02 bit 4) */
	ret = mfd_mp2733_reg_update(config->mfd, MP2733_REG02_NTC, MP2733_NTC_EN_CHG,
				    FIELD_PREP(MP2733_NTC_EN_CHG, config->enable_charge_ntc));
	if (ret < 0) {
		return ret;
	}

	/* Set thermal regulation threshold (REG02 NTC_TJ_REG) */
	ret = mfd_mp2733_reg_update(
		config->mfd, MP2733_REG02_NTC, MP2733_NTC_TJ_REG_MASK,
		FIELD_PREP(MP2733_NTC_TJ_REG_MASK, config->thermal_regulation_threshold));
	if (ret < 0) {
		return ret;
	}

	/* Set minimum system voltage from DT (REG04 VSYS_MIN bits[3:1]) */
	ret = mfd_mp2733_reg_update(config->mfd, MP2733_REG04_CHG_CTRL, MP2733_CTRL4_VSYS_MIN_MASK,
				    FIELD_PREP(MP2733_CTRL4_VSYS_MIN_MASK,
					       mp2733_vsys_min_encode(config->min_sys_voltage_uv)));
	if (ret < 0) {
		return ret;
	}

	/* Program init-time charger parameters from DT */
	ret = charger_mp2733_set_const_charge_current(dev, config->constant_charge_current_max_ua);
	if (ret < 0) {
		return ret;
	}

	ret = charger_mp2733_set_const_charge_voltage(dev, config->constant_charge_voltage_max_uv);
	if (ret < 0) {
		return ret;
	}

	ret = charger_mp2733_set_precharge_current(dev, config->precharge_current_ua);
	if (ret < 0) {
		return ret;
	}

	ret = charger_mp2733_set_term_current(dev, config->charge_term_current_ua);
	if (ret < 0) {
		return ret;
	}

	LOG_DBG("MP2733 charger initialised: ICC=%u uA, VREG=%u uV",
		config->constant_charge_current_max_ua, config->constant_charge_voltage_max_uv);

	return 0;
}

/*---------------------------------------------------------------------------*
 * Device definition                                                         *
 *---------------------------------------------------------------------------*/

#define CHARGER_MP2733_DEFINE(inst)                                                                \
	static const struct charger_mp2733_config charger_mp2733_config_##inst = {                 \
		.mfd = DEVICE_DT_GET(DT_INST_PARENT(inst)),                                        \
		.i2c = I2C_DT_SPEC_GET(DT_INST_PARENT(inst)),                                      \
		.ce_gpio = GPIO_DT_SPEC_INST_GET_OR(inst, ce_gpios, {0}),                          \
		.constant_charge_current_max_ua =                                                  \
			DT_INST_PROP(inst, constant_charge_current_max_microamp),                  \
		.constant_charge_voltage_max_uv =                                                  \
			DT_INST_PROP(inst, constant_charge_voltage_max_microvolt),                 \
		.precharge_current_ua = DT_INST_PROP(inst, precharge_current_microamp),            \
		.charge_term_current_ua = DT_INST_PROP(inst, charge_term_current_microamp),        \
		.min_sys_voltage_uv = DT_INST_PROP(inst, mps_min_sys_voltage_microvolt),           \
		.input_voltage_min_uv = DT_INST_PROP(inst, mps_input_voltage_limit_microvolt),     \
		.input_current_max_ua = DT_INST_PROP(inst, mps_input_current_limit_microamp),      \
		.thermal_regulation_threshold =                                                    \
			DT_INST_PROP(inst, mps_thermal_regulation_threshold),                      \
		.enable_charge_ntc = DT_INST_PROP(inst, mps_enable_charge_ntc),                    \
	};                                                                                         \
	static struct charger_mp2733_data charger_mp2733_data_##inst;                              \
	DEVICE_DT_INST_DEFINE(inst, charger_mp2733_init, NULL, &charger_mp2733_data_##inst,        \
			      &charger_mp2733_config_##inst, POST_KERNEL,                          \
			      CONFIG_CHARGER_INIT_PRIORITY, &charger_mp2733_api);

DT_INST_FOREACH_STATUS_OKAY(CHARGER_MP2733_DEFINE)
