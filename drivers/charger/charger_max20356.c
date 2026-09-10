/*
 * Copyright (c) 2026 Analog Devices, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT adi_max20356_charger

#include <errno.h>

#include <zephyr/device.h>
#include <zephyr/drivers/charger.h>
#include <zephyr/drivers/charger/max20356.h>
#include <zephyr/drivers/mfd/max20356.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/linear_range.h>
#include <zephyr/sys/util.h>

#include "mfd_max20356.h"

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(charger_max20356, CONFIG_CHARGER_LOG_LEVEL);

BUILD_ASSERT(CONFIG_CHARGER_MAX20356_INIT_PRIORITY > CONFIG_MFD_INIT_PRIORITY,
	     "The charger must initialize after its MFD parent");

/* ChgStat[3:0] (Status0) charger-state encoding. */
#define MAX20356_CHGSTAT_OFF          0x0U
#define MAX20356_CHGSTAT_IDLE         0x1U
#define MAX20356_CHGSTAT_PRECHARGE    0x2U
#define MAX20356_CHGSTAT_CC1          0x3U
#define MAX20356_CHGSTAT_CC2          0x4U
#define MAX20356_CHGSTAT_CV           0x5U
#define MAX20356_CHGSTAT_MAINTAIN     0x6U
#define MAX20356_CHGSTAT_MAINTAIN_TMO 0x7U
#define MAX20356_CHGSTAT_FAULT_PCHG   0x8U
#define MAX20356_CHGSTAT_FAULT_SAFETY 0x9U
#define MAX20356_CHGSTAT_TEMP_SUSPEND 0xFU

/* ThmStat[2:0] (Status0) thermistor-zone encoding. */
#define MAX20356_THMSTAT_COLD    0x0U
#define MAX20356_THMSTAT_COOL    0x1U
#define MAX20356_THMSTAT_ROOM    0x2U
#define MAX20356_THMSTAT_WARM    0x3U
#define MAX20356_THMSTAT_HOT     0x4U
#define MAX20356_THMSTAT_NO_THM  0x5U

/* CC1IFChg/CC2IFChg fast-charge current, 4mA..500mA (ChgCur0/ChgCur1); codes above 0x64
 * also select 500mA. Requests round down to a code, so 130mA..139.999mA selects 130mA.
 */
#define MAX20356_ICHG_MIN_UA 4000U
#define MAX20356_ICHG_MAX_UA 500000U
static const struct linear_range ichg_ua_range[] = {
	LINEAR_RANGE_INIT(4000, 2000, 0x00U, 0x3FU),
	LINEAR_RANGE_INIT(140000, 10000, 0x40U, 0x64U),
	LINEAR_RANGE_INIT(500000, 0, 0x65U, 0x7FU),
};

/* ChgBatReg battery regulation voltage, 4.15V..4.70V (ChgCntl1); codes above 0x37 also
 * select 4.70V.
 */
#define MAX20356_VBATREG_MIN_UV 4150000U
#define MAX20356_VBATREG_MAX_UV 4700000U
static const struct linear_range vbatreg_uv_range[] = {
	LINEAR_RANGE_INIT(4150000, 10000, 0x00U, 0x37U),
	LINEAR_RANGE_INIT(4700000, 0, 0x38U, 0x3FU),
};

/* One masked register write applied at init from devicetree config properties. */
struct charger_max20356_init_reg {
	uint8_t reg;
	uint8_t mask;
	uint8_t val;
};

struct charger_max20356_config {
	const struct device *mfd_dev;
	const struct charger_max20356_init_reg *init_regs;
	uint8_t num_init_regs;
	/* A CHGIN rising edge resets the configuration (adi,reset-on-chgin-rise). */
	bool reset_on_chgin_rise;
};

struct charger_max20356_data {
	/* Serializes the setters against charger_max20356_reapply_config(). */
	struct k_mutex lock;
	/* Requested settings that a reapply writes back; 0 means not requested. */
	uint32_t ichg_ua;
	uint32_t vbatreg_uv;
	uint32_t cc2_ua;
	bool charger_enabled;
	charger_status_notifier_t status_notifier;
	charger_online_notifier_t online_notifier;
#ifdef CONFIG_MFD_MAX20356_TRIGGER
	bool cb_chg_active;
	bool cb_thm_active;
	bool cb_usb_active;
#endif /* CONFIG_MFD_MAX20356_TRIGGER */
};

static int charger_max20356_get_status(const struct device *dev, enum charger_status *status)
{
	const struct charger_max20356_config *cfg = dev->config;
	uint8_t val;
	int ret;

	ret = mfd_max20356_reg_read(cfg->mfd_dev, MAX20356_REG_STATUS0, &val);
	if (ret != 0) {
		return ret;
	}

	switch (FIELD_GET(MAX20356_STATUS0_CHGSTAT_MSK, val)) {
	case MAX20356_CHGSTAT_OFF:
	case MAX20356_CHGSTAT_IDLE:
	case MAX20356_CHGSTAT_FAULT_PCHG:
	case MAX20356_CHGSTAT_FAULT_SAFETY:
	case MAX20356_CHGSTAT_TEMP_SUSPEND:
		*status = CHARGER_STATUS_NOT_CHARGING;
		break;
	case MAX20356_CHGSTAT_PRECHARGE:
	case MAX20356_CHGSTAT_CC1:
	case MAX20356_CHGSTAT_CC2:
	case MAX20356_CHGSTAT_CV:
	case MAX20356_CHGSTAT_MAINTAIN:
		*status = CHARGER_STATUS_CHARGING;
		break;
	case MAX20356_CHGSTAT_MAINTAIN_TMO:
		*status = CHARGER_STATUS_FULL;
		break;
	default:
		*status = CHARGER_STATUS_UNKNOWN;
		break;
	}

	return 0;
}

static int charger_max20356_get_charge_type(const struct device *dev,
					    enum charger_charge_type *charge_type)
{
	const struct charger_max20356_config *cfg = dev->config;
	uint8_t val;
	int ret;

	ret = mfd_max20356_reg_read(cfg->mfd_dev, MAX20356_REG_STATUS0, &val);
	if (ret != 0) {
		return ret;
	}

	switch (FIELD_GET(MAX20356_STATUS0_CHGSTAT_MSK, val)) {
	case MAX20356_CHGSTAT_OFF:
	case MAX20356_CHGSTAT_IDLE:
	case MAX20356_CHGSTAT_MAINTAIN_TMO:
	case MAX20356_CHGSTAT_FAULT_PCHG:
	case MAX20356_CHGSTAT_FAULT_SAFETY:
	case MAX20356_CHGSTAT_TEMP_SUSPEND:
		*charge_type = CHARGER_CHARGE_TYPE_NONE;
		break;
	case MAX20356_CHGSTAT_PRECHARGE:
	case MAX20356_CHGSTAT_MAINTAIN:
		*charge_type = CHARGER_CHARGE_TYPE_TRICKLE;
		break;
	case MAX20356_CHGSTAT_CC1:
	case MAX20356_CHGSTAT_CC2:
	case MAX20356_CHGSTAT_CV:
		*charge_type = CHARGER_CHARGE_TYPE_FAST;
		break;
	default:
		*charge_type = CHARGER_CHARGE_TYPE_UNKNOWN;
		break;
	}

	return 0;
}

/* Online when CHGIN is valid: [UsbOVP, UsbOk] = 01. */
static enum charger_online charger_max20356_online(uint8_t status1)
{
	if ((FIELD_GET(MAX20356_STATUS1_USBOK_MSK, status1)) &&
	    (!FIELD_GET(MAX20356_STATUS1_USBOVP_MSK, status1))) {
		return CHARGER_ONLINE_FIXED;
	}

	return CHARGER_ONLINE_OFFLINE;
}

static int charger_max20356_get_online(const struct device *dev, enum charger_online *online)
{
	const struct charger_max20356_config *cfg = dev->config;
	uint8_t val;
	int ret;

	ret = mfd_max20356_reg_read(cfg->mfd_dev, MAX20356_REG_STATUS1, &val);
	if (ret != 0) {
		return ret;
	}

	*online = charger_max20356_online(val);

	return 0;
}

static int charger_max20356_get_health(const struct device *dev, enum charger_health *health)
{
	const struct charger_max20356_config *cfg = dev->config;
	uint8_t status0, status1;
	int ret;

	ret = mfd_max20356_reg_read(cfg->mfd_dev, MAX20356_REG_STATUS0, &status0);
	if (ret != 0) {
		return ret;
	}

	ret = mfd_max20356_reg_read(cfg->mfd_dev, MAX20356_REG_STATUS1, &status1);
	if (ret != 0) {
		return ret;
	}

	/* Overvoltage / thermal-shutdown faults take precedence over the zone. */
	if ((status1 & MAX20356_STATUS1_USBOVP_MSK) != 0U) {
		*health = CHARGER_HEALTH_OVERVOLTAGE;
		return 0;
	}

	if (((status1 & MAX20356_STATUS1_THMSD_MSK) != 0U) ||
	    ((status1 & MAX20356_STATUS1_CHGJEITASD_MSK) != 0U)) {
		*health = CHARGER_HEALTH_OVERHEAT;
		return 0;
	}

	switch (FIELD_GET(MAX20356_STATUS0_THMSTAT_MSK, status0)) {
	case MAX20356_THMSTAT_COLD:
		*health = CHARGER_HEALTH_COLD;
		break;
	case MAX20356_THMSTAT_COOL:
		*health = CHARGER_HEALTH_COOL;
		break;
	case MAX20356_THMSTAT_WARM:
		*health = CHARGER_HEALTH_WARM;
		break;
	case MAX20356_THMSTAT_HOT:
		*health = CHARGER_HEALTH_HOT;
		break;
	default:
		*health = CHARGER_HEALTH_GOOD;
		break;
	}

	return 0;
}

/*
 * Index of the largest value in the range group that does not exceed val, so a request between
 * two codes selects the lower one. val must not be below the first range.
 */
static uint16_t charger_max20356_range_floor_index(const struct linear_range *r, size_t r_cnt,
						   uint32_t val)
{
	uint16_t idx = r[0].min_idx;

	for (size_t i = 0U; i < r_cnt; i++) {
		uint32_t offset = 0U;

		if (val < (uint32_t)r[i].min) {
			break;
		}

		if (r[i].step != 0U) {
			offset = MIN((val - (uint32_t)r[i].min) / r[i].step,
				     (uint32_t)(r[i].max_idx - r[i].min_idx));
		}

		idx = r[i].min_idx + (uint16_t)offset;

		/* The codes of a later constant range repeat this range's maximum */
		if (val <= (uint32_t)linear_range_get_max_value(&r[i])) {
			break;
		}
	}

	return idx;
}

/* Write a fast-charge current to CC1IFChg (ChgCur0) or CC2IFChg (ChgCur1). */
static int charger_max20356_write_current(const struct device *dev, uint8_t reg, uint8_t mask,
					  uint32_t current_ua)
{
	const struct charger_max20356_config *cfg = dev->config;
	uint16_t idx;

	if ((current_ua < MAX20356_ICHG_MIN_UA) || (current_ua > MAX20356_ICHG_MAX_UA)) {
		return -EINVAL;
	}

	idx = charger_max20356_range_floor_index(ichg_ua_range, ARRAY_SIZE(ichg_ua_range),
						 current_ua);

	return mfd_max20356_reg_update(cfg->mfd_dev, reg, mask, (uint8_t)FIELD_PREP(mask, idx));
}

static int charger_max20356_write_vbatreg(const struct device *dev, uint32_t voltage_uv)
{
	const struct charger_max20356_config *cfg = dev->config;
	uint16_t idx;

	if ((voltage_uv < MAX20356_VBATREG_MIN_UV) || (voltage_uv > MAX20356_VBATREG_MAX_UV)) {
		return -EINVAL;
	}

	idx = charger_max20356_range_floor_index(vbatreg_uv_range, ARRAY_SIZE(vbatreg_uv_range),
						 voltage_uv);

	return mfd_max20356_reg_update(cfg->mfd_dev, MAX20356_REG_CHGCNTL1,
				       MAX20356_CHGCNTL1_CHGBATREG_MSK,
				       FIELD_PREP(MAX20356_CHGCNTL1_CHGBATREG_MSK, idx));
}

static int charger_max20356_write_chgen(const struct device *dev, bool enable)
{
	const struct charger_max20356_config *cfg = dev->config;

	return mfd_max20356_reg_update(cfg->mfd_dev, MAX20356_REG_CHGCNTL0,
				       MAX20356_CHGCNTL0_CHGEN_MSK,
				       enable ? MAX20356_CHGCNTL0_CHGEN_MSK : 0U);
}

/* Read a fast-charge current from CC1IFChg (ChgCur0) or CC2IFChg (ChgCur1). */
static int charger_max20356_read_current(const struct device *dev, uint8_t reg, uint8_t mask,
					 uint32_t *current_ua)
{
	const struct charger_max20356_config *cfg = dev->config;
	int32_t value;
	uint8_t val;
	int ret;

	ret = mfd_max20356_reg_read(cfg->mfd_dev, reg, &val);
	if (ret != 0) {
		return ret;
	}

	ret = linear_range_group_get_value(ichg_ua_range, ARRAY_SIZE(ichg_ua_range),
					   FIELD_GET(mask, val), &value);
	if (ret != 0) {
		return ret;
	}

	*current_ua = (uint32_t)value;
	return 0;
}

static int charger_max20356_read_vbatreg(const struct device *dev, uint32_t *voltage_uv)
{
	const struct charger_max20356_config *cfg = dev->config;
	int32_t value;
	uint8_t val;
	int ret;

	ret = mfd_max20356_reg_read(cfg->mfd_dev, MAX20356_REG_CHGCNTL1, &val);
	if (ret != 0) {
		return ret;
	}

	ret = linear_range_group_get_value(vbatreg_uv_range, ARRAY_SIZE(vbatreg_uv_range),
					   FIELD_GET(MAX20356_CHGCNTL1_CHGBATREG_MSK, val), &value);
	if (ret != 0) {
		return ret;
	}

	*voltage_uv = (uint32_t)value;
	return 0;
}

static int charger_max20356_set_constant_charge_current(const struct device *dev,
							uint32_t current_ua)
{
	struct charger_max20356_data *data = dev->data;
	int ret;

	k_mutex_lock(&data->lock, K_FOREVER);
	ret = charger_max20356_write_current(dev, MAX20356_REG_CHGCUR0,
					     MAX20356_CHGCUR0_CC1IFCHG_MSK, current_ua);
	if (ret == 0) {
		data->ichg_ua = current_ua;
	}
	k_mutex_unlock(&data->lock);

	return ret;
}

static int charger_max20356_set_cc2_current(const struct device *dev, uint32_t current_ua)
{
	struct charger_max20356_data *data = dev->data;
	int ret;

	k_mutex_lock(&data->lock, K_FOREVER);
	ret = charger_max20356_write_current(dev, MAX20356_REG_CHGCUR1,
					     MAX20356_CHGCUR1_CC2IFCHG_MSK, current_ua);
	if (ret == 0) {
		data->cc2_ua = current_ua;
	}
	k_mutex_unlock(&data->lock);

	return ret;
}

static int charger_max20356_set_constant_charge_voltage(const struct device *dev,
							uint32_t voltage_uv)
{
	struct charger_max20356_data *data = dev->data;
	int ret;

	k_mutex_lock(&data->lock, K_FOREVER);
	ret = charger_max20356_write_vbatreg(dev, voltage_uv);
	if (ret == 0) {
		data->vbatreg_uv = voltage_uv;
	}
	k_mutex_unlock(&data->lock);

	return ret;
}

static int charger_max20356_charge_enable(const struct device *dev, const bool enable)
{
	struct charger_max20356_data *data = dev->data;
	int ret;

	k_mutex_lock(&data->lock, K_FOREVER);
	ret = charger_max20356_write_chgen(dev, enable);
	if (ret == 0) {
		data->charger_enabled = enable;
	}
	k_mutex_unlock(&data->lock);

	return ret;
}

static int charger_max20356_init_regs(const struct device *dev)
{
	const struct charger_max20356_config *cfg = dev->config;
	int ret;

	for (uint8_t i = 0U; i < cfg->num_init_regs; i++) {
		const struct charger_max20356_init_reg *e = &cfg->init_regs[i];

		if (e->mask == 0U) {
			continue;
		}

		ret = mfd_max20356_reg_update(cfg->mfd_dev, e->reg, e->mask, e->val);
		if (ret != 0) {
			LOG_ERR("Failed to init reg 0x%02x: %d", e->reg, ret);
			return ret;
		}
	}

	return 0;
}

/* Write the devicetree register table and the requested charge settings; lock held. */
static int charger_max20356_apply_config(const struct device *dev)
{
	struct charger_max20356_data *data = dev->data;
	int ret;

	ret = charger_max20356_init_regs(dev);
	if (ret != 0) {
		return ret;
	}

	if (data->ichg_ua != 0U) {
		ret = charger_max20356_write_current(dev, MAX20356_REG_CHGCUR0,
						     MAX20356_CHGCUR0_CC1IFCHG_MSK, data->ichg_ua);
		if (ret != 0) {
			LOG_ERR("Failed to set CC1 fast-charge current: %d", ret);
			return ret;
		}
	}

	if (data->cc2_ua != 0U) {
		ret = charger_max20356_write_current(dev, MAX20356_REG_CHGCUR1,
						     MAX20356_CHGCUR1_CC2IFCHG_MSK, data->cc2_ua);
		if (ret != 0) {
			LOG_ERR("Failed to set CC2 fast-charge current: %d", ret);
			return ret;
		}
	}

	if (data->vbatreg_uv != 0U) {
		ret = charger_max20356_write_vbatreg(dev, data->vbatreg_uv);
		if (ret != 0) {
			LOG_ERR("Failed to set battery regulation voltage: %d", ret);
			return ret;
		}
	}

	return 0;
}

int charger_max20356_reapply_config(const struct device *dev)
{
	const struct charger_max20356_config *cfg = dev->config;
	struct charger_max20356_data *data = dev->data;
	int ret;

	ret = mfd_max20356_reapply_config(cfg->mfd_dev);
	if (ret != 0) {
		return ret;
	}

	k_mutex_lock(&data->lock, K_FOREVER);
	/* ChgEn first, so a disabled charger stops before the rest is rewritten. */
	ret = charger_max20356_write_chgen(dev, data->charger_enabled);
	if (ret == 0) {
		ret = charger_max20356_apply_config(dev);
	}
	k_mutex_unlock(&data->lock);

	return ret;
}

static int charger_max20356_get_prop(const struct device *dev, charger_prop_t prop,
				     union charger_propval *val)
{
	switch (prop) {
	case CHARGER_PROP_ONLINE:
		return charger_max20356_get_online(dev, &val->online);
	case CHARGER_PROP_STATUS:
		return charger_max20356_get_status(dev, &val->status);
	case CHARGER_PROP_CHARGE_TYPE:
		return charger_max20356_get_charge_type(dev, &val->charge_type);
	case CHARGER_PROP_HEALTH:
		return charger_max20356_get_health(dev, &val->health);
	case CHARGER_PROP_CONSTANT_CHARGE_CURRENT_UA:
		return charger_max20356_read_current(dev, MAX20356_REG_CHGCUR0,
						     MAX20356_CHGCUR0_CC1IFCHG_MSK,
						     &val->const_charge_current_ua);
	case CHARGER_PROP_CONSTANT_CHARGE_VOLTAGE_UV:
		return charger_max20356_read_vbatreg(dev, &val->const_charge_voltage_uv);
	case MAX20356_CHARGER_PROP_CC2_CURRENT_UA:
		return charger_max20356_read_current(dev, MAX20356_REG_CHGCUR1,
						     MAX20356_CHGCUR1_CC2IFCHG_MSK,
						     &val->custom_uint);
	default:
		return -ENOTSUP;
	}
}

#ifdef CONFIG_MFD_MAX20356_TRIGGER
/*
 * INTB event handler: charger/USB/thermal sources feed the status and online
 * notifiers so consumers see interrupt-driven state changes. With
 * adi,reset-on-chgin-rise, a USB event that finds UsbOk set also rewrites the
 * configuration the CHGIN edge reset.
 */
static void charger_max20356_evt(const struct device *mfd_dev, enum max20356_event evt, void *user)
{
	const struct device *dev = user;
	const struct charger_max20356_config *cfg = dev->config;
	struct charger_max20356_data *data = dev->data;
	int ret;

	ARG_UNUSED(mfd_dev);

	if ((evt == MAX20356_EVT_CHARGER) || (evt == MAX20356_EVT_THERMAL)) {
		enum charger_status status;

		ret = charger_max20356_get_status(dev, &status);
		if ((ret == 0) && (data->status_notifier != NULL)) {
			data->status_notifier(status);
		}
	}

	if (evt == MAX20356_EVT_USB) {
		uint8_t status1;

		ret = mfd_max20356_reg_read(cfg->mfd_dev, MAX20356_REG_STATUS1, &status1);
		if (ret != 0) {
			LOG_ERR("Failed to read Status1: %d", ret);
			return;
		}

		if (cfg->reset_on_chgin_rise &&
		    (FIELD_GET(MAX20356_STATUS1_USBOK_MSK, status1) != 0U)) {
			ret = charger_max20356_reapply_config(dev);
			if (ret != 0) {
				LOG_ERR("Failed to reapply configuration: %d", ret);
			}
		}

		if (data->online_notifier != NULL) {
			data->online_notifier(charger_max20356_online(status1));
		}
	}
}

/* Add or drop the INTB callback for one event group so that *active tracks @p enable. */
static int charger_max20356_set_group(const struct device *dev, enum max20356_event evt,
				      bool *active, bool enable)
{
	const struct charger_max20356_config *cfg = dev->config;
	int ret;

	if (enable == *active) {
		return 0;
	}

	if (enable) {
		ret = mfd_max20356_add_callback(cfg->mfd_dev, evt, charger_max20356_evt,
						(void *)dev);
		if (ret != 0) {
			return ret;
		}
	} else {
		(void)mfd_max20356_remove_callback(cfg->mfd_dev, evt, charger_max20356_evt);
	}

	*active = enable;

	return 0;
}

/* Reconcile INTB callback registration with the installed notifiers: the status
 * notifier needs the CHARGER and THERMAL groups; the online notifier and
 * adi,reset-on-chgin-rise need USB.
 */
static int charger_max20356_sync_callbacks(const struct device *dev)
{
	const struct charger_max20356_config *cfg = dev->config;
	struct charger_max20356_data *data = dev->data;
	bool en_status = data->status_notifier != NULL;
	bool en_usb = (data->online_notifier != NULL) || cfg->reset_on_chgin_rise;
	int ret;

	ret = charger_max20356_set_group(dev, MAX20356_EVT_CHARGER, &data->cb_chg_active,
					 en_status);
	if (ret != 0) {
		return ret;
	}

	ret = charger_max20356_set_group(dev, MAX20356_EVT_THERMAL, &data->cb_thm_active,
					 en_status);
	if (ret != 0) {
		return ret;
	}

	return charger_max20356_set_group(dev, MAX20356_EVT_USB, &data->cb_usb_active, en_usb);
}
#else
static int charger_max20356_sync_callbacks(const struct device *dev)
{
	ARG_UNUSED(dev);

	return -ENOTSUP;
}
#endif /* CONFIG_MFD_MAX20356_TRIGGER */

static int charger_max20356_set_prop(const struct device *dev, charger_prop_t prop,
				     const union charger_propval *val)
{
	struct charger_max20356_data *data = dev->data;
	int ret;

	switch (prop) {
	case CHARGER_PROP_CONSTANT_CHARGE_CURRENT_UA:
		return charger_max20356_set_constant_charge_current(dev,
								    val->const_charge_current_ua);
	case CHARGER_PROP_CONSTANT_CHARGE_VOLTAGE_UV:
		return charger_max20356_set_constant_charge_voltage(dev,
								    val->const_charge_voltage_uv);
	case MAX20356_CHARGER_PROP_CC2_CURRENT_UA:
		return charger_max20356_set_cc2_current(dev, val->custom_uint);
	case CHARGER_PROP_STATUS_NOTIFICATION: {
		charger_status_notifier_t prev = data->status_notifier;

		data->status_notifier = val->status_notification;
		ret = charger_max20356_sync_callbacks(dev);
		if (ret != 0) {
			data->status_notifier = prev;
			(void)charger_max20356_sync_callbacks(dev);
		}
		return ret;
	}
	case CHARGER_PROP_ONLINE_NOTIFICATION: {
		charger_online_notifier_t prev = data->online_notifier;

		data->online_notifier = val->online_notification;
		ret = charger_max20356_sync_callbacks(dev);
		if (ret != 0) {
			data->online_notifier = prev;
			(void)charger_max20356_sync_callbacks(dev);
		}
		return ret;
	}
	default:
		return -ENOTSUP;
	}
}

static int charger_max20356_init(const struct device *dev)
{
	const struct charger_max20356_config *cfg = dev->config;
	struct charger_max20356_data *data = dev->data;
	uint8_t chgcntl0;
	int ret;

	if (!device_is_ready(cfg->mfd_dev)) {
		LOG_ERR("MFD parent device not ready");
		return -ENODEV;
	}

	k_mutex_init(&data->lock);

	/* A reapply keeps the boot ChgEn state until charge_enable() changes it. */
	ret = mfd_max20356_reg_read(cfg->mfd_dev, MAX20356_REG_CHGCNTL0, &chgcntl0);
	if (ret != 0) {
		LOG_ERR("Failed to read ChgCntl0: %d", ret);
		return ret;
	}

	data->charger_enabled = (chgcntl0 & MAX20356_CHGCNTL0_CHGEN_MSK) != 0U;

	ret = charger_max20356_apply_config(dev);
	if (ret != 0) {
		return ret;
	}

	/*
	 * Claims the USB event group when adi,reset-on-chgin-rise is set. Without INTB trigger
	 * support (-ENOTSUP) the application calls charger_max20356_reapply_config() itself.
	 */
	ret = charger_max20356_sync_callbacks(dev);
	if ((ret != 0) && (ret != -ENOTSUP)) {
		LOG_ERR("Failed to register USB event callback: %d", ret);
		return ret;
	}

	return 0;
}

static DEVICE_API(charger, charger_max20356_driver_api) = {
	.get_property = charger_max20356_get_prop,
	.set_property = charger_max20356_set_prop,
	.charge_enable = charger_max20356_charge_enable,
};

/* Devicetree field-contribution helpers for the init register block. A field
 * enters the mask only when its property is present, so an absent property
 * leaves the field untouched. The value is the enum index, whose order matches
 * the register encoding; single-bit properties use enum [0, 1].
 */
#define MAX20356_DT_ENUM_MASK(inst, prop, msk)                                                     \
	(DT_INST_NODE_HAS_PROP(inst, prop) ? (uint8_t)(msk) : 0U)
#define MAX20356_DT_ENUM_VALUE(inst, prop, msk)                                                    \
	((uint8_t)FIELD_PREP(msk, DT_INST_ENUM_IDX_OR(inst, prop, 0)))

/* Single-bit fields per register; fn is MAX20356_DT_ENUM_MASK or MAX20356_DT_ENUM_VALUE. */
#define MAX20356_CHGCNTL0_FIELDS(inst, fn)                                                         \
	(fn(inst, adi_charge_autostop, MAX20356_CHGCNTL0_CHGAUTOSTOP_MSK) |                        \
	 fn(inst, adi_charge_auto_restart, MAX20356_CHGCNTL0_CHGAUTORESTA_MSK) |                   \
	 fn(inst, adi_force_recharge_monitor, MAX20356_CHGCNTL0_FRCRCHGMONEN_MSK) |                \
	 fn(inst, adi_cc1_room_only, MAX20356_CHGCNTL0_CC1ROOMONLY_MSK) |                          \
	 fn(inst, adi_cc1_timer_limit, MAX20356_CHGCNTL0_CC1TMOLIMIT_MSK) |                        \
	 fn(inst, adi_cc1_enable, MAX20356_CHGCNTL0_CC1ENABLE_MSK))
#define MAX20356_CHGCTR1_FIELDS(inst, fn) fn(inst, adi_charge_fresh, MAX20356_CHGCTR1_CHGFRESH_MSK)
#define MAX20356_CHGCTR2_FIELDS(inst, fn)                                                          \
	(fn(inst, adi_battery_pulldown, MAX20356_CHGCTR2_BATTPULLDOWN_MSK) |                       \
	 fn(inst, adi_force_precharge, MAX20356_CHGCTR2_FRCPCHG_MSK))

/* Build one init register entry: register address,
 * the mask of the fields whose properties are present, and the values of those fields.
 */
#define MAX20356_INIT_ENTRY(regname, m_expr, v_expr) {regname, (m_expr), (v_expr)}

#define CHARGER_MAX20356_DEFINE(inst)                                                              \
	static const struct charger_max20356_init_reg charger_max20356_init_regs_##inst[] = {      \
		MAX20356_INIT_ENTRY(MAX20356_REG_CHGCNTL0,                                         \
				    MAX20356_CHGCNTL0_FIELDS(inst, MAX20356_DT_ENUM_MASK),         \
				    MAX20356_CHGCNTL0_FIELDS(inst, MAX20356_DT_ENUM_VALUE)),       \
		MAX20356_INIT_ENTRY(                                                               \
			MAX20356_REG_CHGCNTL1,                                                     \
			MAX20356_DT_ENUM_MASK(inst, re_charge_voltage_microvolt,                   \
					   MAX20356_CHGCNTL1_BATRECHG_MSK),                        \
			MAX20356_DT_ENUM_VALUE(inst, re_charge_voltage_microvolt,                  \
					   MAX20356_CHGCNTL1_BATRECHG_MSK)),                       \
		MAX20356_INIT_ENTRY(                                                               \
			MAX20356_REG_CHGCNTL2,                                                     \
			MAX20356_DT_ENUM_MASK(inst, adi_precharge_voltage_microvolt,               \
					   MAX20356_CHGCNTL2_VPCHG_MSK) |                          \
				MAX20356_DT_ENUM_MASK(inst, adi_precharge_current_percent,         \
						   MAX20356_CHGCNTL2_IPCHG_MSK) |                  \
				MAX20356_DT_ENUM_MASK(inst, adi_charge_done_current_percent,       \
						   MAX20356_CHGCNTL2_ICHGDONE_MSK),                \
			MAX20356_DT_ENUM_VALUE(inst, adi_precharge_voltage_microvolt,              \
					   MAX20356_CHGCNTL2_VPCHG_MSK) |                          \
				MAX20356_DT_ENUM_VALUE(inst, adi_precharge_current_percent,        \
						   MAX20356_CHGCNTL2_IPCHG_MSK) |                  \
				MAX20356_DT_ENUM_VALUE(inst, adi_charge_done_current_percent,      \
						   MAX20356_CHGCNTL2_ICHGDONE_MSK)),               \
		MAX20356_INIT_ENTRY(                                                               \
			MAX20356_REG_CHGTMR,                                                       \
			MAX20356_DT_ENUM_MASK(inst, adi_maintain_charge_timer_minutes,             \
					   MAX20356_CHGTMR_MTCHGTMR_MSK) |                         \
				MAX20356_DT_ENUM_MASK(inst, adi_precharge_timer_minutes,           \
						   MAX20356_CHGTMR_PCHGTMR_MSK) |                  \
				MAX20356_DT_ENUM_MASK(inst, adi_cc1_fastcharge_timer_minutes,      \
						   MAX20356_CHGTMR_CC1FCHGTMR_MSK) |               \
				MAX20356_DT_ENUM_MASK(inst, adi_safety_timer_minutes,              \
						   MAX20356_CHGTMR_CHGTMR_MSK),                    \
			MAX20356_DT_ENUM_VALUE(inst, adi_maintain_charge_timer_minutes,            \
					   MAX20356_CHGTMR_MTCHGTMR_MSK) |                         \
				MAX20356_DT_ENUM_VALUE(inst, adi_precharge_timer_minutes,          \
						   MAX20356_CHGTMR_PCHGTMR_MSK) |                  \
				MAX20356_DT_ENUM_VALUE(inst, adi_cc1_fastcharge_timer_minutes,     \
						   MAX20356_CHGTMR_CC1FCHGTMR_MSK) |               \
				MAX20356_DT_ENUM_VALUE(inst, adi_safety_timer_minutes,             \
						   MAX20356_CHGTMR_CHGTMR_MSK)),                   \
		MAX20356_INIT_ENTRY(                                                               \
			MAX20356_REG_CHGCFG0,                                                      \
			MAX20356_DT_ENUM_MASK(inst, adi_step_charge_hysteresis_microvolt,          \
					   MAX20356_CHGCFG0_CHGSTEPHYST_MSK) |                     \
				MAX20356_DT_ENUM_MASK(inst, adi_step_charge_rise_microvolt,        \
						   MAX20356_CHGCFG0_CHGSTEPRISE_MSK),              \
			MAX20356_DT_ENUM_VALUE(inst, adi_step_charge_hysteresis_microvolt,         \
					   MAX20356_CHGCFG0_CHGSTEPHYST_MSK) |                     \
				MAX20356_DT_ENUM_VALUE(inst, adi_step_charge_rise_microvolt,       \
						   MAX20356_CHGCFG0_CHGSTEPRISE_MSK)),             \
		MAX20356_INIT_ENTRY(                                                               \
			MAX20356_REG_THMCFG0,                                                      \
			MAX20356_DT_ENUM_MASK(inst, adi_cool_cc1_current_percent,                  \
					   MAX20356_THMCFG0_CHGCOOLCC1IFCHG_MSK) |                 \
				MAX20356_DT_ENUM_MASK(inst, adi_cool_batreg_offset_microvolt,      \
						   MAX20356_THMCFG0_CHGCOOLBATREG_MSK) |           \
				MAX20356_DT_ENUM_MASK(inst, adi_cool_cc2_current_percent,          \
						   MAX20356_THMCFG0_CHGCOOLCC2IFCHG_MSK),          \
			MAX20356_DT_ENUM_VALUE(inst, adi_cool_cc1_current_percent,                 \
					   MAX20356_THMCFG0_CHGCOOLCC1IFCHG_MSK) |                 \
				MAX20356_DT_ENUM_VALUE(inst, adi_cool_batreg_offset_microvolt,     \
						   MAX20356_THMCFG0_CHGCOOLBATREG_MSK) |           \
				MAX20356_DT_ENUM_VALUE(inst, adi_cool_cc2_current_percent,         \
						   MAX20356_THMCFG0_CHGCOOLCC2IFCHG_MSK)),         \
		MAX20356_INIT_ENTRY(                                                               \
			MAX20356_REG_THMCFG1,                                                      \
			MAX20356_DT_ENUM_MASK(inst, adi_room_cc1_current_percent,                  \
					   MAX20356_THMCFG1_CHGROOMCC1IFCHG_MSK) |                 \
				MAX20356_DT_ENUM_MASK(inst, adi_room_batreg_offset_microvolt,      \
						   MAX20356_THMCFG1_CHGROOMBATREG_MSK) |           \
				MAX20356_DT_ENUM_MASK(inst, adi_room_cc2_current_percent,          \
						   MAX20356_THMCFG1_CHGROOMCC2IFCHG_MSK),          \
			MAX20356_DT_ENUM_VALUE(inst, adi_room_cc1_current_percent,                 \
					   MAX20356_THMCFG1_CHGROOMCC1IFCHG_MSK) |                 \
				MAX20356_DT_ENUM_VALUE(inst, adi_room_batreg_offset_microvolt,     \
						   MAX20356_THMCFG1_CHGROOMBATREG_MSK) |           \
				MAX20356_DT_ENUM_VALUE(inst, adi_room_cc2_current_percent,         \
						   MAX20356_THMCFG1_CHGROOMCC2IFCHG_MSK)),         \
		MAX20356_INIT_ENTRY(                                                               \
			MAX20356_REG_THMCFG2,                                                      \
			MAX20356_DT_ENUM_MASK(inst, adi_warm_cc1_current_percent,                  \
					   MAX20356_THMCFG2_CHGWARMCC1IFCHG_MSK) |                 \
				MAX20356_DT_ENUM_MASK(inst, adi_warm_batreg_offset_microvolt,      \
						   MAX20356_THMCFG2_CHGWARMBATREG_MSK) |           \
				MAX20356_DT_ENUM_MASK(inst, adi_warm_cc2_current_percent,          \
						   MAX20356_THMCFG2_CHGWARMCC2IFCHG_MSK),          \
			MAX20356_DT_ENUM_VALUE(inst, adi_warm_cc1_current_percent,                 \
					   MAX20356_THMCFG2_CHGWARMCC1IFCHG_MSK) |                 \
				MAX20356_DT_ENUM_VALUE(inst, adi_warm_batreg_offset_microvolt,     \
						   MAX20356_THMCFG2_CHGWARMBATREG_MSK) |           \
				MAX20356_DT_ENUM_VALUE(inst, adi_warm_cc2_current_percent,         \
						   MAX20356_THMCFG2_CHGWARMCC2IFCHG_MSK)),         \
		MAX20356_INIT_ENTRY(                                                               \
			MAX20356_REG_THMCFG3,                                                      \
			MAX20356_DT_ENUM_MASK(inst, adi_jeita_t1_def_celsius,                      \
					   MAX20356_THMCFG3_CHGT1THRDEF_MSK) |                     \
				MAX20356_DT_ENUM_MASK(inst, adi_jeita_t1_cc1_celsius,              \
						   MAX20356_THMCFG3_CHGT1THRCC1_MSK),              \
			MAX20356_DT_ENUM_VALUE(inst, adi_jeita_t1_def_celsius,                     \
					   MAX20356_THMCFG3_CHGT1THRDEF_MSK) |                     \
				MAX20356_DT_ENUM_VALUE(inst, adi_jeita_t1_cc1_celsius,             \
						   MAX20356_THMCFG3_CHGT1THRCC1_MSK)),             \
		MAX20356_INIT_ENTRY(                                                               \
			MAX20356_REG_THMCFG4,                                                      \
			MAX20356_DT_ENUM_MASK(inst, adi_jeita_t2_def_celsius,                      \
					   MAX20356_THMCFG4_CHGT2THRDEF_MSK) |                     \
				MAX20356_DT_ENUM_MASK(inst, adi_jeita_t2_cc1_celsius,              \
						   MAX20356_THMCFG4_CHGT2THRCC1_MSK),              \
			MAX20356_DT_ENUM_VALUE(inst, adi_jeita_t2_def_celsius,                     \
					   MAX20356_THMCFG4_CHGT2THRDEF_MSK) |                     \
				MAX20356_DT_ENUM_VALUE(inst, adi_jeita_t2_cc1_celsius,             \
						   MAX20356_THMCFG4_CHGT2THRCC1_MSK)),             \
		MAX20356_INIT_ENTRY(                                                               \
			MAX20356_REG_THMCFG5,                                                      \
			MAX20356_DT_ENUM_MASK(inst, adi_jeita_t3_def_celsius,                      \
					   MAX20356_THMCFG5_CHGT3THRDEF_MSK) |                     \
				MAX20356_DT_ENUM_MASK(inst, adi_jeita_t3_cc1_celsius,              \
						   MAX20356_THMCFG5_CHGT3THRCC1_MSK),              \
			MAX20356_DT_ENUM_VALUE(inst, adi_jeita_t3_def_celsius,                     \
					   MAX20356_THMCFG5_CHGT3THRDEF_MSK) |                     \
				MAX20356_DT_ENUM_VALUE(inst, adi_jeita_t3_cc1_celsius,             \
						   MAX20356_THMCFG5_CHGT3THRCC1_MSK)),             \
		MAX20356_INIT_ENTRY(                                                               \
			MAX20356_REG_THMCFG6,                                                      \
			MAX20356_DT_ENUM_MASK(inst, adi_jeita_t4_def_celsius,                      \
					   MAX20356_THMCFG6_CHGT4THRDEF_MSK) |                     \
				MAX20356_DT_ENUM_MASK(inst, adi_jeita_t4_cc1_celsius,              \
						   MAX20356_THMCFG6_CHGT4THRCC1_MSK),              \
			MAX20356_DT_ENUM_VALUE(inst, adi_jeita_t4_def_celsius,                     \
					   MAX20356_THMCFG6_CHGT4THRDEF_MSK) |                     \
				MAX20356_DT_ENUM_VALUE(inst, adi_jeita_t4_cc1_celsius,             \
						   MAX20356_THMCFG6_CHGT4THRCC1_MSK)),             \
		MAX20356_INIT_ENTRY(                                                               \
			MAX20356_REG_THMCFG7,                                                      \
			MAX20356_DT_ENUM_MASK(inst, adi_thermal_limit_celsius,                     \
					   MAX20356_THMCFG7_CHGTHRMLIM_MSK) |                      \
				MAX20356_DT_ENUM_MASK(inst, adi_thermistor_pullup_ohms,            \
						   MAX20356_THMCFG7_THMPUSEL_MSK) |                \
				MAX20356_DT_ENUM_MASK(inst, adi_thermistor_monitoring_mode,        \
						   MAX20356_THMCFG7_THMEN_MSK),                    \
			MAX20356_DT_ENUM_VALUE(inst, adi_thermal_limit_celsius,                    \
					   MAX20356_THMCFG7_CHGTHRMLIM_MSK) |                      \
				MAX20356_DT_ENUM_VALUE(inst, adi_thermistor_pullup_ohms,           \
						   MAX20356_THMCFG7_THMPUSEL_MSK) |                \
				MAX20356_DT_ENUM_VALUE(inst, adi_thermistor_monitoring_mode,       \
						   MAX20356_THMCFG7_THMEN_MSK)),                   \
		MAX20356_INIT_ENTRY(MAX20356_REG_CHGCTR1,                                          \
				    MAX20356_CHGCTR1_FIELDS(inst, MAX20356_DT_ENUM_MASK),          \
				    MAX20356_CHGCTR1_FIELDS(inst, MAX20356_DT_ENUM_VALUE)),        \
		MAX20356_INIT_ENTRY(MAX20356_REG_CHGCTR2,                                          \
				    MAX20356_CHGCTR2_FIELDS(inst, MAX20356_DT_ENUM_MASK),          \
				    MAX20356_CHGCTR2_FIELDS(inst, MAX20356_DT_ENUM_VALUE)),        \
		MAX20356_INIT_ENTRY(                                                               \
			MAX20356_REG_HRVBATCFG0,                                                   \
			MAX20356_DT_ENUM_MASK(inst, adi_harvester_mode,                            \
					   MAX20356_HRVBATCFG0_HRVMODCFG_MSK) |                    \
				MAX20356_DT_ENUM_MASK(inst, adi_harvester_thermistor_mode,         \
						   MAX20356_HRVBATCFG0_HRVTHMEN_MSK) |             \
				MAX20356_DT_ENUM_MASK(inst, adi_harvester_thermistor_diode,        \
						      MAX20356_HRVBATCFG0_HRVTHMDIO_MSK) |         \
				MAX20356_DT_ENUM_MASK(inst, adi_harvester_free_mpc,                \
						      MAX20356_HRVBATCFG0_HRVFREEMPC_MSK),         \
			MAX20356_DT_ENUM_VALUE(inst, adi_harvester_mode,                           \
					   MAX20356_HRVBATCFG0_HRVMODCFG_MSK) |                    \
				MAX20356_DT_ENUM_VALUE(inst, adi_harvester_thermistor_mode,        \
						   MAX20356_HRVBATCFG0_HRVTHMEN_MSK) |             \
				MAX20356_DT_ENUM_VALUE(inst, adi_harvester_thermistor_diode,       \
						       MAX20356_HRVBATCFG0_HRVTHMDIO_MSK) |        \
				MAX20356_DT_ENUM_VALUE(inst, adi_harvester_free_mpc,               \
						       MAX20356_HRVBATCFG0_HRVFREEMPC_MSK)),       \
	};                                                                                         \
                                                                                                   \
	static struct charger_max20356_data charger_max20356_data_##inst = {                       \
		.ichg_ua = DT_INST_PROP_OR(inst, constant_charge_current_max_microamp, 0),         \
		.vbatreg_uv = DT_INST_PROP_OR(inst, constant_charge_voltage_max_microvolt, 0),     \
		.cc2_ua = DT_INST_PROP_OR(inst, adi_cc2_charge_current_microamp, 0),               \
	};                                                                                         \
                                                                                                   \
	static const struct charger_max20356_config charger_max20356_config_##inst = {             \
		.mfd_dev = DEVICE_DT_GET(DT_INST_PARENT(inst)),                                    \
		.init_regs = charger_max20356_init_regs_##inst,                                    \
		.num_init_regs = ARRAY_SIZE(charger_max20356_init_regs_##inst),                    \
		.reset_on_chgin_rise = DT_INST_PROP(inst, adi_reset_on_chgin_rise),                \
	};                                                                                         \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(inst, &charger_max20356_init, NULL, &charger_max20356_data_##inst,   \
			      &charger_max20356_config_##inst, POST_KERNEL,                        \
			      CONFIG_CHARGER_MAX20356_INIT_PRIORITY,                               \
			      &charger_max20356_driver_api);

DT_INST_FOREACH_STATUS_OKAY(CHARGER_MAX20356_DEFINE)
