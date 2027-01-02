/**
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT ti_bq40z50

#include "bq40z50.h"

#include <zephyr/kernel.h>
#include <zephyr/drivers/fuel_gauge.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>
#include <errno.h>

LOG_MODULE_REGISTER(BQ40Z50);

/* BatteryMode() CAPACITY_MODE bit: capacity values are in 10 mWh when set, mAh when clear */
#define BQ40Z50_BATTERYMODE_CAPACITY_MODE BIT(15)

/* MAC commands */
#define BQ40Z50_MAC_CMD_DEVICE_TYPE  0X0001
#define BQ40Z50_MAC_CMD_FIRMWARE_VER 0X0002
#define BQ40Z50_MAC_CMD_SHUTDOWNMODE 0X0010
#define BQ40Z50_MAC_CMD_SLEEPMODE    0X0011
#define BQ40Z50_MAC_CMD_GAUGING      0X0021

/* first byte is the length of the data received from the block access and the next two bytes are
 * the cmd.
 */
#define BQ40Z50_MAC_META_DATA_LEN    3
#define BQ40Z50_FIRMWARE_VERSION_LEN 11

#define BQ40Z50_LEN_BYTE      1
#define BQ40Z50_LEN_HALF_WORD 2
#define BQ40Z50_LEN_WORD      4

/* Bit 14 of Operational status (0x54) is XCHG (charging disabled) */
#define BQ40Z50_OPERATION_STATUS_XCHG_BIT 14

struct bq40z50_config {
	struct i2c_dt_spec i2c;
};

struct bq40z50_data {
	struct k_mutex lock;
	uint8_t major_version;
	uint8_t minor_version;
};

static int bq40z50_i2c_read(const struct device *dev, uint8_t reg_addr, uint8_t *value, size_t len)
{
	const struct bq40z50_config *cfg = dev->config;
	int ret = i2c_burst_read_dt(&cfg->i2c, reg_addr, value, len);

	if (ret) {
		LOG_ERR("i2c_burst_read_dt failed for address %d: %d", reg_addr, ret);
	}
	return ret;
}

static int bq40z50_i2c_write(const struct device *dev, uint8_t reg_addr, uint8_t *value, size_t len)
{
	const struct bq40z50_config *cfg = dev->config;
	int ret = i2c_burst_write_dt(&cfg->i2c, reg_addr, value, len);

	if (ret) {
		LOG_ERR("i2c_burst_write_dt failed for address %d: %d", reg_addr, ret);
	}
	return ret;
}

static int bq40z50_i2c_write_mfr_blk_access(const struct device *dev, uint16_t cmd, uint8_t *value,
					    size_t len)
{
	const struct bq40z50_config *cfg = dev->config;
	/* Manufacturer Block Access (0x44) is standard for bq40zxy family.*/
	uint8_t mac_cmd = BQ40Z50_MANUFACTURERBLOCKACCESS;
	struct i2c_msg msg[4];
	uint8_t total_len = sizeof(cmd) + len;

	/* As per Datasheet, use SMBus block protocol to write/read using
	 * Manufacturer Block Access (0x44).
	 * SMBus block write requires writing command followed by number of
	 * bytes that will follow and then actual bytes to write.
	 */
	msg[0].buf = &mac_cmd;
	msg[0].len = 1U;
	msg[0].flags = I2C_MSG_WRITE;

	msg[1].buf = &total_len;
	msg[1].len = 1U;
	msg[1].flags = I2C_MSG_WRITE;

	msg[2].buf = (uint8_t *)&cmd;
	msg[2].len = sizeof(cmd);
	msg[2].flags = I2C_MSG_WRITE;

	msg[3].buf = value;
	msg[3].len = len;
	msg[3].flags = I2C_MSG_WRITE | I2C_MSG_STOP;

	/* For battery cutoff, we only need to send the command. */
	int ret = i2c_transfer_dt(&cfg->i2c, msg, ((value == NULL) ? 3 : 4));

	if (ret) {
		LOG_ERR("i2c_burst_write_dt returned %d", ret);
	}
	return ret;
}

static int bq40z50_battery_cutoff(const struct device *dev)
{
	struct bq40z50_data *data = dev->data;
	int ret = 0;

	/*
	 * As per TRM (RevB.) (section 14.1.10), in order to enter shutdown mode
	 * we need to send BQ40Z50_MAC_CMD_SHUTDOWNMODE command twice irrespective of access mode.
	 * The first command will arm the shutdown sequence and second command will confirm it.
	 */

	if (IS_ENABLED(CONFIG_MULTITHREADING)) {
		k_mutex_lock(&data->lock, K_FOREVER);
	}
	ret = bq40z50_i2c_write_mfr_blk_access(dev, (uint16_t)BQ40Z50_MAC_CMD_SHUTDOWNMODE, NULL,
					       0);

	ret |= bq40z50_i2c_write_mfr_blk_access(dev, (uint16_t)BQ40Z50_MAC_CMD_SHUTDOWNMODE, NULL,
						0);
	if (IS_ENABLED(CONFIG_MULTITHREADING)) {
		k_mutex_unlock(&data->lock);
	}
	return ret;
}

static int bq40z50_get_buffer_prop(const struct device *dev, fuel_gauge_prop_t prop_type, void *dst,
				   size_t dst_len)
{
	int ret = 0;

	if (dst == NULL) {
		return -EINVAL;
	}

	switch (prop_type) {
	case FUEL_GAUGE_MANUFACTURER_NAME:
		if (dst_len == sizeof(struct sbs_gauge_manufacturer_name)) {
			ret = bq40z50_i2c_read(dev, BQ40Z50_MANUFACTURERNAME, dst, dst_len);
			struct sbs_gauge_manufacturer_name *mfgname =
				(struct sbs_gauge_manufacturer_name *)dst;

			mfgname->manufacturer_name[mfgname->manufacturer_name_length] = '\0';
		} else {
			ret = -EINVAL;
		}
		break;

	case FUEL_GAUGE_DEVICE_NAME:
		if (dst_len == sizeof(struct sbs_gauge_device_name)) {
			ret = bq40z50_i2c_read(dev, BQ40Z50_DEVICENAME, dst, dst_len);
			struct sbs_gauge_device_name *devname = (struct sbs_gauge_device_name *)dst;

			devname->device_name[devname->device_name_length] = '\0';
		} else {
			ret = -EINVAL;
		}
		break;

	case FUEL_GAUGE_DEVICE_CHEMISTRY:
		if (dst_len == sizeof(struct sbs_gauge_device_chemistry)) {
			ret = bq40z50_i2c_read(dev, BQ40Z50_DEVICECHEMISTRY, dst, dst_len);
			struct sbs_gauge_device_chemistry *devchem =
				(struct sbs_gauge_device_chemistry *)dst;

			devchem->device_chemistry[devchem->device_chemistry_length] = '\0';
		} else {
			ret = -EINVAL;
		}
		break;

	default:
		ret = -ENOTSUP;
		break;
	}
	return ret;
}

static int bq40z50_set_prop(const struct device *dev, fuel_gauge_prop_t prop,
			    union fuel_gauge_prop_val val)
{
	int ret = 0;

	switch (prop) {
	case FUEL_GAUGE_SBS_REMAINING_CAPACITY_ALARM:
		ret = bq40z50_i2c_write(dev, BQ40Z50_REMAININGCAPACITYALARM,
					(uint8_t *)&val.sbs_remaining_capacity_alarm,
					sizeof(val.sbs_remaining_capacity_alarm));
		break;

	case FUEL_GAUGE_SBS_REMAINING_TIME_ALARM_MINS:
		ret = bq40z50_i2c_write(dev, BQ40Z50_REMAININGTIMEALARM,
					(uint8_t *)&val.sbs_remaining_time_alarm_mins,
					sizeof(val.sbs_remaining_time_alarm_mins));
		break;

	case FUEL_GAUGE_SBS_MODE: {
		struct bq40z50_data *data = dev->data;

		/* Serialize with the mode check in bq40z50_read_capacity(). */
		if (IS_ENABLED(CONFIG_MULTITHREADING)) {
			k_mutex_lock(&data->lock, K_FOREVER);
		}
		ret = bq40z50_i2c_write(dev, BQ40Z50_BATTERYMODE, (uint8_t *)&val.sbs_mode,
					sizeof(val.sbs_mode));
		if (IS_ENABLED(CONFIG_MULTITHREADING)) {
			k_mutex_unlock(&data->lock);
		}
		break;
	}

	case FUEL_GAUGE_SBS_ATRATE:
		ret = bq40z50_i2c_write(dev, BQ40Z50_ATRATE, (uint8_t *)&val.sbs_at_rate,
					sizeof(val.sbs_at_rate));
		break;

	case FUEL_GAUGE_SBS_MFR_ACCESS:
		ret = bq40z50_i2c_write(dev, BQ40Z50_MANUFACTURERACCESS,
					(uint8_t *)&val.sbs_mfr_access_word,
					sizeof(val.sbs_mfr_access_word));
		break;
	default:
		ret = -ENOTSUP;
		break;
	}

	return ret;
}

/* The lock keeps a BatteryMode write from landing between the mode check and the capacity read. */
static int bq40z50_read_capacity(const struct device *dev, uint8_t reg, bool energy,
				 uint16_t *value)
{
	struct bq40z50_data *data = dev->data;
	uint8_t buf[2];
	bool energy_mode;
	int ret;

	if (IS_ENABLED(CONFIG_MULTITHREADING)) {
		k_mutex_lock(&data->lock, K_FOREVER);
	}

	ret = bq40z50_i2c_read(dev, BQ40Z50_BATTERYMODE, buf, sizeof(buf));
	if (ret == 0) {
		energy_mode = (sys_get_le16(buf) & BQ40Z50_BATTERYMODE_CAPACITY_MODE) != 0;
		if (energy_mode != energy) {
			/* The register holds the other quantity. */
			ret = -ENODATA;
		}
	}

	if (ret == 0) {
		ret = bq40z50_i2c_read(dev, reg, buf, sizeof(buf));
	}

	if (IS_ENABLED(CONFIG_MULTITHREADING)) {
		k_mutex_unlock(&data->lock);
	}

	if (ret == 0) {
		*value = sys_get_le16(buf);
	}

	return ret;
}

static int bq40z50_get_prop(const struct device *dev, fuel_gauge_prop_t prop,
			    union fuel_gauge_prop_val *val)
{
	int ret = 0;
	uint16_t tmp_val = 0;

	switch (prop) {
	case FUEL_GAUGE_AVG_CURRENT_UA:
		ret = bq40z50_i2c_read(dev, BQ40Z50_AVERAGECURRENT, (uint8_t *)&tmp_val,
				       BQ40Z50_LEN_HALF_WORD);
		/* convert mA to uA */
		val->avg_current_ua = (int16_t)tmp_val * 1000;
		break;

	case FUEL_GAUGE_CURRENT_UA:
		ret = bq40z50_i2c_read(dev, BQ40Z50_CURRENT, (uint8_t *)&tmp_val,
				       BQ40Z50_LEN_HALF_WORD);
		/* convert mA to uA */
		val->current_ua = (int16_t)tmp_val * 1000;
		break;

	case FUEL_GAUGE_CHARGE_CUTOFF:
		ret = bq40z50_i2c_read(dev, BQ40Z50_MANUFACTURERACCESS, (uint8_t *)&tmp_val,
				       BQ40Z50_LEN_HALF_WORD);
		val->cutoff = IS_BIT_SET(tmp_val, BQ40Z50_OPERATION_STATUS_XCHG_BIT);
		break;

	case FUEL_GAUGE_CYCLE_COUNT:
		ret = bq40z50_i2c_read(dev, BQ40Z50_CYCLECOUNT, (uint8_t *)&tmp_val,
				       BQ40Z50_LEN_HALF_WORD);
		val->cycle_count = tmp_val;
		break;

	case FUEL_GAUGE_FULL_CHARGE_CAPACITY_UAH:
	case FUEL_GAUGE_FULL_ENERGY_10_UWH:
		ret = bq40z50_read_capacity(dev, BQ40Z50_FULLCHARGECAPACITY,
					    prop == FUEL_GAUGE_FULL_ENERGY_10_UWH, &tmp_val);
		if (ret == 0) {
			/* Scale SBS mAh to uAh, or 10 mWh to 10 uWh. */
			if (prop == FUEL_GAUGE_FULL_ENERGY_10_UWH) {
				val->full_energy_10_uwh = tmp_val * 1000U;
			} else {
				val->full_charge_capacity_uah = tmp_val * 1000U;
			}
		}
		break;

	case FUEL_GAUGE_REMAINING_CAPACITY_UAH:
	case FUEL_GAUGE_REMAINING_ENERGY_10_UWH:
		ret = bq40z50_read_capacity(dev, BQ40Z50_REMAININGCAPACITY,
					    prop == FUEL_GAUGE_REMAINING_ENERGY_10_UWH, &tmp_val);
		if (ret == 0) {
			/* Scale SBS mAh to uAh, or 10 mWh to 10 uWh. */
			if (prop == FUEL_GAUGE_REMAINING_ENERGY_10_UWH) {
				val->remaining_energy_10_uwh = tmp_val * 1000U;
			} else {
				val->remaining_capacity_uah = tmp_val * 1000U;
			}
		}
		break;

	case FUEL_GAUGE_RUNTIME_TO_EMPTY_MINS:
		ret = bq40z50_i2c_read(dev, BQ40Z50_RUNTIMETOEMPTY, (uint8_t *)&tmp_val,
				       BQ40Z50_LEN_HALF_WORD);
		val->runtime_to_empty_mins = tmp_val;
		break;

	case FUEL_GAUGE_SBS_MFR_ACCESS:
		ret = bq40z50_i2c_read(dev, BQ40Z50_MANUFACTURERACCESS, (uint8_t *)&tmp_val,
				       BQ40Z50_LEN_HALF_WORD);
		val->sbs_mfr_access_word = tmp_val;
		break;

	case FUEL_GAUGE_ABSOLUTE_STATE_OF_CHARGE_PCT:
		ret = bq40z50_i2c_read(dev, BQ40Z50_ABSOLUTESTATEOFCHARGE, (uint8_t *)&tmp_val,
				       BQ40Z50_LEN_BYTE);
		val->absolute_state_of_charge_pct = tmp_val;
		break;

	case FUEL_GAUGE_RELATIVE_STATE_OF_CHARGE_PCT:
		ret = bq40z50_i2c_read(dev, BQ40Z50_RELATIVESTATEOFCHARGE, (uint8_t *)&tmp_val,
				       BQ40Z50_LEN_BYTE);
		val->relative_state_of_charge_pct = tmp_val;
		break;

	case FUEL_GAUGE_TEMPERATURE_DK:
		ret = bq40z50_i2c_read(dev, BQ40Z50_TEMPERATURE, (uint8_t *)&tmp_val,
				       BQ40Z50_LEN_HALF_WORD);
		val->temperature_dk = tmp_val;
		break;

	case FUEL_GAUGE_VOLTAGE_UV:
		ret = bq40z50_i2c_read(dev, BQ40Z50_VOLTAGE, (uint8_t *)&tmp_val,
				       BQ40Z50_LEN_HALF_WORD);
		/* change mV to uV */
		val->voltage_uv = tmp_val * 1000;
		break;

	case FUEL_GAUGE_SBS_MODE:
		ret = bq40z50_i2c_read(dev, BQ40Z50_BATTERYMODE, (uint8_t *)&tmp_val,
				       BQ40Z50_LEN_HALF_WORD);
		val->sbs_mode = tmp_val;
		break;

	case FUEL_GAUGE_CHARGE_CURRENT_UA:
		ret = bq40z50_i2c_read(dev, BQ40Z50_CHARGINGCURRENT, (uint8_t *)&tmp_val,
				       BQ40Z50_LEN_HALF_WORD);
		/* change mA to uA */
		val->chg_current_ua = (int16_t)tmp_val * 1000;
		break;

	case FUEL_GAUGE_CHARGE_VOLTAGE_UV:
		ret = bq40z50_i2c_read(dev, BQ40Z50_CHARGINGVOLTAGE, (uint8_t *)&tmp_val,
				       BQ40Z50_LEN_HALF_WORD);
		/* change mV to uV */
		val->chg_voltage_uv = tmp_val * 1000;
		break;

	case FUEL_GAUGE_STATUS:
		ret = bq40z50_i2c_read(dev, BQ40Z50_BATTERYSTATUS, (uint8_t *)&tmp_val,
				       BQ40Z50_LEN_HALF_WORD);
		val->fg_status = tmp_val;
		break;

	case FUEL_GAUGE_DESIGN_CAPACITY_MAH:
	case FUEL_GAUGE_DESIGN_ENERGY_10_UWH:
		ret = bq40z50_read_capacity(dev, BQ40Z50_DESIGNCAPACITY,
					    prop == FUEL_GAUGE_DESIGN_ENERGY_10_UWH, &tmp_val);
		if (ret == 0) {
			/* Retain design charge in mAh and scale 10 mWh to 10 uWh. */
			if (prop == FUEL_GAUGE_DESIGN_ENERGY_10_UWH) {
				val->design_energy_10_uwh = tmp_val * 1000U;
			} else {
				val->design_cap_mah = tmp_val;
			}
		}
		break;

	case FUEL_GAUGE_DESIGN_VOLTAGE_MV:
		ret = bq40z50_i2c_read(dev, BQ40Z50_DESIGNVOLTAGE, (uint8_t *)&tmp_val,
				       BQ40Z50_LEN_HALF_WORD);
		val->design_volt_mv = tmp_val;
		break;

	case FUEL_GAUGE_SBS_ATRATE:
		ret = bq40z50_i2c_read(dev, BQ40Z50_ATRATE, (uint8_t *)&tmp_val,
				       BQ40Z50_LEN_HALF_WORD);
		val->sbs_at_rate = (int16_t)tmp_val;
		break;

	case FUEL_GAUGE_SBS_ATRATE_TIME_TO_FULL_MINS:
		ret = bq40z50_i2c_read(dev, BQ40Z50_ATRATETIMETOFULL, (uint8_t *)&tmp_val,
				       BQ40Z50_LEN_HALF_WORD);
		val->sbs_at_rate_time_to_full_mins = tmp_val;
		break;

	case FUEL_GAUGE_SBS_ATRATE_TIME_TO_EMPTY_MINS:
		ret = bq40z50_i2c_read(dev, BQ40Z50_ATRATETIMETOEMPTY, (uint8_t *)&tmp_val,
				       BQ40Z50_LEN_HALF_WORD);
		val->sbs_at_rate_time_to_empty_mins = tmp_val;
		break;

	case FUEL_GAUGE_SBS_ATRATE_OK:
		ret = bq40z50_i2c_read(dev, BQ40Z50_ATRATEOK, (uint8_t *)&tmp_val,
				       BQ40Z50_LEN_HALF_WORD);
		val->sbs_at_rate_ok = tmp_val;
		break;

	case FUEL_GAUGE_SBS_REMAINING_CAPACITY_ALARM:
		ret = bq40z50_i2c_read(dev, BQ40Z50_REMAININGCAPACITYALARM, (uint8_t *)&tmp_val,
				       BQ40Z50_LEN_HALF_WORD);
		val->sbs_remaining_capacity_alarm = tmp_val;
		break;

	case FUEL_GAUGE_SBS_REMAINING_TIME_ALARM_MINS:
		ret = bq40z50_i2c_read(dev, BQ40Z50_REMAININGTIMEALARM, (uint8_t *)&tmp_val,
				       BQ40Z50_LEN_HALF_WORD);
		val->sbs_remaining_time_alarm_mins = tmp_val;
		break;

	case FUEL_GAUGE_STATE_OF_HEALTH:
		ret = bq40z50_i2c_read(dev, BQ40Z50_STATEOFHEALTH, (uint8_t *)&tmp_val,
				       BQ40Z50_LEN_BYTE);
		val->state_of_health = tmp_val;
		break;

	default:
		ret = -ENOTSUP;
		break;
	}

	return ret;
}

static int bq40z50_init(const struct device *dev)
{
	const struct bq40z50_config *cfg = (const struct bq40z50_config *)dev->config;
	struct bq40z50_data *data = dev->data;

	if (IS_ENABLED(CONFIG_MULTITHREADING)) {
		k_mutex_init(&data->lock);
	}

	if (!device_is_ready(cfg->i2c.bus)) {
		LOG_ERR("Bus device is not ready");
		return -ENODEV;
	}

	return 0;
}

static DEVICE_API(fuel_gauge,
		  bq40z50_driver_api) = {.get_property = &bq40z50_get_prop,
					 .get_buffer_property = &bq40z50_get_buffer_prop,
					 .set_property = &bq40z50_set_prop,
					 .battery_cutoff = &bq40z50_battery_cutoff};

#define BQ40Z50_INIT(inst)                                                                         \
	struct bq40z50_config bq40z50_config_##inst = {.i2c = I2C_DT_SPEC_INST_GET(inst)};         \
	struct bq40z50_data bq40z50_data_##inst = {.major_version = 0x00, .minor_version = 0x00};  \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(inst, bq40z50_init, NULL, &bq40z50_data_##inst,                      \
			      &bq40z50_config_##inst, POST_KERNEL,                                 \
			      CONFIG_FUEL_GAUGE_INIT_PRIORITY, &bq40z50_driver_api);

DT_INST_FOREACH_STATUS_OKAY(BQ40Z50_INIT)
