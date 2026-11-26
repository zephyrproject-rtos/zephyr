/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * Datasheet: https://www.ti.com/lit/ds/symlink/bq27220.pdf
 * Technical Reference Manual: https://www.ti.com/lit/ug/sluubd4a/sluubd4a.pdf
 */

#define DT_DRV_COMPAT ti_bq27220

#include <zephyr/device.h>
#include <zephyr/drivers/fuel_gauge.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>

#include "bq27220.h"

LOG_MODULE_REGISTER(bq27220, CONFIG_FUEL_GAUGE_LOG_LEVEL);

/*
 * Bus free time the gauge needs after every packet addressed to it when SCL is above 100 kHz
 * (datasheet, I2C Command Waiting Time). It is applied at all bus speeds.
 */
#define BQ27220_BUS_FREE_US 66

/*
 * The 66us are not enough between the two bytes of a subcommand: the gauge then drops the
 * subcommand without an error. About 70us were measured to be needed, so writes are followed by
 * a longer wait with some margin.
 */
#define BQ27220_WRITE_FREE_US 250

/*
 * The datasheet does not give the time a subcommand takes. The response is polled until the
 * gauge echoes the subcommand.
 */
#define BQ27220_SUBCMD_POLL_MS    1
#define BQ27220_SUBCMD_TIMEOUT_MS 100

/* Echo of the subcommand and the first 16-bit word of its response */
#define BQ27220_SUBCMD_ECHO_LEN 4

/*
 * The CFGUPDATE flag must not be read earlier than 2s after ENTER_CFG_UPDATE. OperationStatus()
 * is then polled at 2Hz, the highest rate the datasheet allows for a standard command.
 */
#define BQ27220_CFG_UPDATE_ENTER_MS 2000
#define BQ27220_CFG_UPDATE_POLL_MS  500
#define BQ27220_CFG_UPDATE_POLLS    10

struct bq27220_config {
	struct i2c_dt_spec i2c;
	/* 0 if the design capacity of the gauge is left unchanged */
	uint16_t design_capacity_mah;
};

struct bq27220_data {
	/* Serializes transfers so that the bus free time is kept between them */
	struct k_mutex lock;
};

static int bq27220_read(const struct device *dev, uint8_t cmd, uint8_t *buf, size_t len)
{
	const struct bq27220_config *config = dev->config;
	int ret;

	ret = i2c_burst_read_dt(&config->i2c, cmd, buf, len);
	k_busy_wait(BQ27220_BUS_FREE_US);

	return ret;
}

/* Above 100 kHz the gauge only accepts writes of a single data byte */
static int bq27220_write8(const struct device *dev, uint8_t cmd, uint8_t value)
{
	const struct bq27220_config *config = dev->config;
	int ret;

	ret = i2c_reg_write_byte_dt(&config->i2c, cmd, value);
	k_busy_wait(BQ27220_WRITE_FREE_US);

	return ret;
}

/* A 16-bit value is written one byte at a time, low byte first */
static int bq27220_write16(const struct device *dev, uint8_t cmd, uint16_t value)
{
	int ret;

	ret = bq27220_write8(dev, cmd, value & 0xFFU);
	if (ret < 0) {
		return ret;
	}

	return bq27220_write8(dev, cmd + 1U, value >> 8);
}

static int bq27220_read16(const struct device *dev, uint8_t cmd, uint16_t *value)
{
	struct bq27220_data *data = dev->data;
	uint8_t buf[2];
	int ret;

	k_mutex_lock(&data->lock, K_FOREVER);
	ret = bq27220_read(dev, cmd, buf, sizeof(buf));
	k_mutex_unlock(&data->lock);

	if (ret < 0) {
		LOG_ERR("Failed to read command 0x%02x: %d", cmd, ret);
		return ret;
	}

	*value = sys_get_le16(buf);

	return 0;
}

/*
 * Runs a Control() subcommand and waits until the gauge has executed it, which it shows by
 * echoing the subcommand. buf receives the echo and the first 16-bit word of the response. An
 * echo left by an earlier run of the same subcommand is accepted as well. The caller holds the
 * lock.
 */
static int bq27220_subcmd_run(const struct device *dev, uint16_t subcmd,
			      uint8_t buf[BQ27220_SUBCMD_ECHO_LEN])
{
	int ret;

	ret = bq27220_write16(dev, BQ27220_MAC, subcmd);

	/* The subcommand is echoed before its response once it has been executed */
	for (int polls = 0; ret == 0; polls++) {
		ret = bq27220_read(dev, BQ27220_MAC, buf, BQ27220_SUBCMD_ECHO_LEN);
		if (ret < 0) {
			break;
		}

		if (sys_get_le16(buf) == subcmd) {
			LOG_DBG("Subcommand 0x%04x done after %d polls", subcmd, polls);
			break;
		}

		if (polls >= BQ27220_SUBCMD_TIMEOUT_MS / BQ27220_SUBCMD_POLL_MS) {
			LOG_ERR("Subcommand 0x%04x timed out, echo 0x%04x", subcmd,
				sys_get_le16(buf));
			ret = -ETIMEDOUT;
			break;
		}

		k_msleep(BQ27220_SUBCMD_POLL_MS);
	}

	return ret;
}

/*
 * Runs a Control() subcommand and reads the first 16-bit word of its response. Only use this for
 * subcommands whose response does not change, see bq27220_subcmd_run().
 */
static int bq27220_subcmd_read16(const struct device *dev, uint16_t subcmd, uint16_t *value)
{
	struct bq27220_data *data = dev->data;
	uint8_t buf[BQ27220_SUBCMD_ECHO_LEN];
	int ret;

	k_mutex_lock(&data->lock, K_FOREVER);
	ret = bq27220_subcmd_run(dev, subcmd, buf);
	k_mutex_unlock(&data->lock);

	if (ret < 0) {
		return ret;
	}

	*value = sys_get_le16(&buf[2]);

	return 0;
}

/* Runs a Control() subcommand that has no response */
static int bq27220_subcmd(const struct device *dev, uint16_t subcmd)
{
	struct bq27220_data *data = dev->data;
	int ret;

	k_mutex_lock(&data->lock, K_FOREVER);
	ret = bq27220_write16(dev, BQ27220_MAC, subcmd);
	k_mutex_unlock(&data->lock);

	return ret;
}

/*
 * Writes a block of data memory. The address works like a subcommand: the gauge reads the block
 * into MACData() and only then echoes the address. The new data is written after the echo, or the
 * read would overwrite it. The gauge stores the block once the checksum and then the length have
 * been written, and only in CONFIG UPDATE mode.
 */
static int bq27220_dm_write(const struct device *dev, uint16_t addr, const uint8_t *buf, size_t len)
{
	struct bq27220_data *data = dev->data;
	uint8_t sum = (addr & 0xFFU) + (addr >> 8);
	uint8_t echo[BQ27220_SUBCMD_ECHO_LEN];
	int ret;

	__ASSERT_NO_MSG(len <= BQ27220_MAC_DATA_SUM - BQ27220_MAC_DATA);

	k_mutex_lock(&data->lock, K_FOREVER);

	ret = bq27220_subcmd_run(dev, addr, echo);

	for (size_t i = 0; ret == 0 && i < len; i++) {
		ret = bq27220_write8(dev, BQ27220_MAC_DATA + i, buf[i]);
		sum += buf[i];
	}

	if (ret == 0) {
		ret = bq27220_write8(dev, BQ27220_MAC_DATA_SUM, ~sum);
	}

	if (ret == 0) {
		ret = bq27220_write8(dev, BQ27220_MAC_DATA_LEN, len + BQ27220_MAC_DATA_LEN_EXTRA);
	}

	k_mutex_unlock(&data->lock);

	return ret;
}

static int bq27220_wait_cfg_update(const struct device *dev, bool active)
{
	uint16_t status;
	int ret;

	for (int polls = 0; polls < BQ27220_CFG_UPDATE_POLLS; polls++) {
		k_msleep(BQ27220_CFG_UPDATE_POLL_MS);

		ret = bq27220_read16(dev, BQ27220_OPERATION_STATUS, &status);
		if (ret < 0) {
			return ret;
		}

		if (((status & BQ27220_OPERATION_STATUS_CFGUPDATE) != 0U) == active) {
			return 0;
		}
	}

	LOG_ERR("Timed out waiting to %s CONFIG UPDATE mode", active ? "enter" : "exit");

	return -ETIMEDOUT;
}

static int bq27220_set_design_capacity(const struct device *dev)
{
	const struct bq27220_config *config = dev->config;
	uint16_t capacity;
	uint16_t status;
	uint8_t buf[4];
	int ret;
	int err;

	ret = bq27220_read16(dev, BQ27220_DESIGN_CAPACITY, &capacity);
	if (ret < 0) {
		return ret;
	}

	if (capacity == config->design_capacity_mah) {
		return 0;
	}

	ret = bq27220_read16(dev, BQ27220_OPERATION_STATUS, &status);
	if (ret < 0) {
		return ret;
	}

	if (FIELD_GET(BQ27220_OPERATION_STATUS_SEC_MASK, status) ==
	    BQ27220_OPERATION_STATUS_SEC_SEALED) {
		LOG_WRN("Gauge is sealed, design capacity left at %u mAh", capacity);
		return 0;
	}

	LOG_INF("Setting the design capacity from %u to %u mAh", capacity,
		config->design_capacity_mah);

	ret = bq27220_subcmd(dev, BQ27220_SUBCMD_ENTER_CFG_UPDATE);
	if (ret < 0) {
		return ret;
	}

	k_msleep(BQ27220_CFG_UPDATE_ENTER_MS - BQ27220_CFG_UPDATE_POLL_MS);

	ret = bq27220_wait_cfg_update(dev, true);
	if (ret == 0) {
		BUILD_ASSERT(BQ27220_DM_DESIGN_CAPACITY == BQ27220_DM_FULL_CHARGE_CAPACITY + 2);
		sys_put_be16(config->design_capacity_mah, &buf[0]);
		sys_put_be16(config->design_capacity_mah, &buf[2]);
		ret = bq27220_dm_write(dev, BQ27220_DM_FULL_CHARGE_CAPACITY, buf, sizeof(buf));
	}

	/* Leave CONFIG UPDATE mode even after an error, gauging is suspended until then */
	err = bq27220_subcmd(dev, BQ27220_SUBCMD_EXIT_CFG_UPDATE_REINIT);
	if (err == 0) {
		err = bq27220_wait_cfg_update(dev, false);
	}

	if (ret == 0) {
		ret = err;
	}

	if (ret < 0) {
		return ret;
	}

	ret = bq27220_read16(dev, BQ27220_DESIGN_CAPACITY, &capacity);
	if (ret < 0) {
		return ret;
	}

	if (capacity != config->design_capacity_mah) {
		LOG_ERR("Design capacity is %u mAh after the update", capacity);
		return -EIO;
	}

	return 0;
}

static int bq27220_get_prop(const struct device *dev, fuel_gauge_prop_t prop,
			    union fuel_gauge_prop_val *val)
{
	uint16_t raw;
	int ret;

	switch (prop) {
	case FUEL_GAUGE_AVG_CURRENT_UA:
		ret = bq27220_read16(dev, BQ27220_AVERAGE_CURRENT, &raw);
		val->avg_current_ua = (int16_t)raw * 1000;
		break;
	case FUEL_GAUGE_CURRENT_UA:
		ret = bq27220_read16(dev, BQ27220_CURRENT, &raw);
		val->current_ua = (int16_t)raw * 1000;
		break;
	case FUEL_GAUGE_CYCLE_COUNT:
		ret = bq27220_read16(dev, BQ27220_CYCLE_COUNT, &raw);
		val->cycle_count = raw;
		break;
	case FUEL_GAUGE_FULL_CHARGE_CAPACITY_UAH:
		ret = bq27220_read16(dev, BQ27220_FULL_CHARGE_CAPACITY, &raw);
		val->full_charge_capacity_uah = raw * 1000U;
		break;
	case FUEL_GAUGE_PRESENT_STATE:
		ret = bq27220_read16(dev, BQ27220_BATTERY_STATUS, &raw);
		val->present_state = (raw & BQ27220_BATTERY_STATUS_BATTPRES) != 0U;
		break;
	case FUEL_GAUGE_REMAINING_CAPACITY_UAH:
		ret = bq27220_read16(dev, BQ27220_REMAINING_CAPACITY, &raw);
		val->remaining_capacity_uah = raw * 1000U;
		break;
	case FUEL_GAUGE_RUNTIME_TO_EMPTY_MINS:
		ret = bq27220_read16(dev, BQ27220_TIME_TO_EMPTY, &raw);
		val->runtime_to_empty_mins = raw;
		break;
	case FUEL_GAUGE_RUNTIME_TO_FULL_MINS:
		ret = bq27220_read16(dev, BQ27220_TIME_TO_FULL, &raw);
		val->runtime_to_full_mins = raw;
		break;
	case FUEL_GAUGE_RELATIVE_STATE_OF_CHARGE_PCT:
		ret = bq27220_read16(dev, BQ27220_STATE_OF_CHARGE, &raw);
		val->relative_state_of_charge_pct = (uint8_t)raw;
		break;
	case FUEL_GAUGE_TEMPERATURE_DK:
		ret = bq27220_read16(dev, BQ27220_TEMPERATURE, &raw);
		val->temperature_dk = raw;
		break;
	case FUEL_GAUGE_VOLTAGE_UV:
		ret = bq27220_read16(dev, BQ27220_VOLTAGE, &raw);
		val->voltage_uv = raw * 1000;
		break;
	case FUEL_GAUGE_SBS_ATRATE:
		ret = bq27220_read16(dev, BQ27220_AT_RATE, &raw);
		val->sbs_at_rate = (int16_t)raw;
		break;
	case FUEL_GAUGE_SBS_ATRATE_TIME_TO_EMPTY_MINS:
		ret = bq27220_read16(dev, BQ27220_AT_RATE_TIME_TO_EMPTY, &raw);
		val->sbs_at_rate_time_to_empty_mins = raw;
		break;
	case FUEL_GAUGE_CHARGE_VOLTAGE_UV:
		ret = bq27220_read16(dev, BQ27220_CHARGING_VOLTAGE, &raw);
		val->chg_voltage_uv = raw * 1000U;
		break;
	case FUEL_GAUGE_CHARGE_CURRENT_UA:
		ret = bq27220_read16(dev, BQ27220_CHARGING_CURRENT, &raw);
		val->chg_current_ua = raw * 1000U;
		break;
	case FUEL_GAUGE_STATUS:
		ret = bq27220_read16(dev, BQ27220_BATTERY_STATUS, &raw);
		val->fg_status = raw;
		break;
	case FUEL_GAUGE_DESIGN_CAPACITY:
		ret = bq27220_read16(dev, BQ27220_DESIGN_CAPACITY, &raw);
		val->design_cap = raw;
		break;
	case FUEL_GAUGE_STATE_OF_HEALTH:
		ret = bq27220_read16(dev, BQ27220_STATE_OF_HEALTH, &raw);
		val->state_of_health = (uint8_t)raw;
		break;
	default:
		return -ENOTSUP;
	}

	return ret;
}

static int bq27220_set_prop(const struct device *dev, fuel_gauge_prop_t prop,
			    union fuel_gauge_prop_val val)
{
	struct bq27220_data *data = dev->data;
	int ret;

	switch (prop) {
	case FUEL_GAUGE_SBS_ATRATE:
		k_mutex_lock(&data->lock, K_FOREVER);
		ret = bq27220_write16(dev, BQ27220_AT_RATE, (uint16_t)val.sbs_at_rate);
		k_mutex_unlock(&data->lock);
		break;
	default:
		return -ENOTSUP;
	}

	return ret;
}

static int bq27220_init(const struct device *dev)
{
	const struct bq27220_config *config = dev->config;
	struct bq27220_data *data = dev->data;
	uint16_t device_number;
	int ret;

	k_mutex_init(&data->lock);

	if (!i2c_is_ready_dt(&config->i2c)) {
		LOG_ERR_DEVICE_NOT_READY(config->i2c.bus);
		return -ENODEV;
	}

	ret = bq27220_subcmd_read16(dev, BQ27220_SUBCMD_DEVICE_NUMBER, &device_number);
	if (ret < 0) {
		LOG_ERR("Failed to read the device number: %d", ret);
		return ret;
	}

	if (device_number != BQ27220_DEVICE_NUMBER) {
		LOG_ERR("Unexpected device number 0x%04x", device_number);
		return -ENODEV;
	}

	if (config->design_capacity_mah != 0U) {
		ret = bq27220_set_design_capacity(dev);
		if (ret < 0) {
			LOG_ERR("Failed to set the design capacity: %d", ret);
			return ret;
		}
	}

	return 0;
}

static DEVICE_API(fuel_gauge, bq27220_driver_api) = {
	.get_property = bq27220_get_prop,
	.set_property = bq27220_set_prop,
};

#define BQ27220_DESIGN_CAPACITY_UAH(inst)                                                          \
	DT_INST_PROP_OR(inst, charge_full_design_microamp_hours, 0)

#define BQ27220_DEFINE(inst)                                                                       \
	BUILD_ASSERT(BQ27220_DESIGN_CAPACITY_UAH(inst) % 1000 == 0 &&                              \
			     BQ27220_DESIGN_CAPACITY_UAH(inst) <= 32767000,                        \
		     "charge-full-design-microamp-hours must be whole mAh up to 32767 mAh");       \
                                                                                                   \
	static const struct bq27220_config bq27220_config_##inst = {                               \
		.i2c = I2C_DT_SPEC_INST_GET(inst),                                                 \
		.design_capacity_mah = BQ27220_DESIGN_CAPACITY_UAH(inst) / 1000,                   \
	};                                                                                         \
                                                                                                   \
	static struct bq27220_data bq27220_data_##inst;                                            \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(inst, bq27220_init, NULL, &bq27220_data_##inst,                      \
			      &bq27220_config_##inst, POST_KERNEL,                                 \
			      CONFIG_FUEL_GAUGE_INIT_PRIORITY, &bq27220_driver_api);

DT_INST_FOREACH_STATUS_OKAY(BQ27220_DEFINE)
