/*
 * Copyright (c) 2026 Google LLC
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdint.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/drivers/sensor/pac193x.h>
#include <zephyr/dt-bindings/sensor/pac193x.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/math_extras.h>
#include <zephyr/sys/util.h>
#include "pac193x.h"

LOG_MODULE_REGISTER(PAC193X, CONFIG_SENSOR_LOG_LEVEL);

struct pac193x_channel_config {
	bool configured;
	uint32_t shunt_resistor_uohm;
	uint8_t vbus_mode;
	uint8_t vsense_mode;
	const char *label;
};

struct pac193x_chip_info {
	uint8_t product_id;
	uint8_t phys_channels;
};

struct pac193x_config {
	struct i2c_dt_spec i2c;
	uint8_t refresh_mode;
	struct pac193x_channel_config channels[PAC193X_MAX_CHANNELS];
};

struct pac193x_data_channel {
	uint64_t vacc;
	uint16_t vbus;
	uint16_t vsense;
	bool enabled;
};

struct pac193x_data {
	struct pac193x_data_channel channels[PAC193X_MAX_CHANNELS];
	const struct pac193x_chip_info *info;
	uint32_t acc_count;
	uint8_t refresh_mode;
	uint8_t channel_dis;
	uint8_t neg_pwr;
	uint8_t chip_rev;
};

static const char *pac193x_sense_mode_name_get(uint8_t mode)
{
	switch (mode) {
	case PAC193X_UNIPOLAR_FSR:
		return "PAC193X_UNIPOLAR_FSR";
	case PAC193X_BIPOLAR_FSR:
		return "PAC193X_BIPOLAR_FSR";
	default:
		return "UNKNOWN";
	}
}

static inline uint8_t pac193x_sensor_channel_to_chan_id(enum sensor_channel chan)
{
	switch ((enum pac193x_sensor_channel)chan) {
	case PAC193X_CHAN_VBUS1:
	case PAC193X_CHAN_CURR1:
	case PAC193X_CHAN_ACC1:
	case PAC193X_CHAN_ACC1_AVG:
		return 0U;
	case PAC193X_CHAN_VBUS2:
	case PAC193X_CHAN_CURR2:
	case PAC193X_CHAN_ACC2:
	case PAC193X_CHAN_ACC2_AVG:
		return 1U;
	case PAC193X_CHAN_VBUS3:
	case PAC193X_CHAN_CURR3:
	case PAC193X_CHAN_ACC3:
	case PAC193X_CHAN_ACC3_AVG:
		return 2U;
	case PAC193X_CHAN_VBUS4:
	case PAC193X_CHAN_CURR4:
	case PAC193X_CHAN_ACC4:
	case PAC193X_CHAN_ACC4_AVG:
		return 3U;
	default:
		return 0xFFU;
	}
}

static bool pac193x_has_refresh_errata(const struct pac193x_data *data)
{
	return (data->chip_rev == PAC193X_ERRATA_REV_2) ||
	       (data->chip_rev == PAC193X_ERRATA_REV_3);
}

static int pac193x_cmd_refresh(const struct device *dev)
{
	const struct pac193x_config *config = dev->config;
	const struct pac193x_data *data = dev->data;
	uint8_t cmd = PAC193X_REG_REFRESH;
	bool rev_errata = pac193x_has_refresh_errata(data);
	int ret;

	/*
	 * Workaround for silicon errata DS80000836A on revisions 2 and 3:
	 * rewrite NEG_PWR immediately before and after REFRESH so bidirectional
	 * configuration stays intact.
	 */
	if (rev_errata) {
		ret = i2c_reg_write_byte_dt(&config->i2c, PAC193X_REG_NEG_PWR, data->neg_pwr);
		if (ret != 0) {
			return ret;
		}
	}

	ret = i2c_write_dt(&config->i2c, &cmd, sizeof(cmd));
	if (ret != 0) {
		return ret;
	}

	if (rev_errata) {
		ret = i2c_reg_write_byte_dt(&config->i2c, PAC193X_REG_NEG_PWR, data->neg_pwr);
		if (ret != 0) {
			return ret;
		}
	}

	return 0;
}

/*
 * Broadcast REFRESH_G command to I2C General Call address 0x00.
 * Not all I2C controllers allow transactions to address 0x00.
 */
static int pac193x_cmd_refresh_all(const struct device *dev)
{
	const struct pac193x_config *config = dev->config;
	const struct pac193x_data *data = dev->data;
	uint8_t cmd = PAC193X_REG_REFRESH_G;
	bool rev_errata = pac193x_has_refresh_errata(data);
	int ret;

	if (rev_errata) {
		ret = i2c_reg_write_byte_dt(&config->i2c, PAC193X_REG_NEG_PWR, data->neg_pwr);
		if (ret != 0) {
			return ret;
		}
	}

	/* Devices may not ACK the general call address (-EIO). */
	ret = i2c_write(config->i2c.bus, &cmd, sizeof(cmd), PAC193X_I2C_GENERAL_CALL_ADDR);
	if (ret == -EIO) {
		LOG_DBG("General call REFRESH_G not ACKed");
	} else if (ret != 0) {
		return ret;
	}

	if (rev_errata) {
		ret = i2c_reg_write_byte_dt(&config->i2c, PAC193X_REG_NEG_PWR, data->neg_pwr);
		if (ret != 0) {
			return ret;
		}
	}

	return 0;
}

static int pac193x_read_16(const struct device *dev, uint8_t reg, uint16_t *out)
{
	const struct pac193x_config *config = dev->config;
	uint8_t buf[2];
	int ret;

	ret = i2c_burst_read_dt(&config->i2c, reg, buf, sizeof(buf));
	if (ret != 0) {
		return ret;
	}

	*out = sys_get_be16(buf);

	return 0;
}

static int pac193x_read_24(const struct device *dev, uint8_t reg, uint32_t *out)
{
	const struct pac193x_config *config = dev->config;
	uint8_t buf[3];
	int ret;

	ret = i2c_burst_read_dt(&config->i2c, reg, buf, sizeof(buf));
	if (ret != 0) {
		return ret;
	}

	*out = sys_get_be24(buf);

	return 0;
}

static int pac193x_read_48(const struct device *dev, uint8_t reg, uint64_t *out)
{
	const struct pac193x_config *config = dev->config;
	uint8_t buf[6];
	int ret;

	ret = i2c_burst_read_dt(&config->i2c, reg, buf, sizeof(buf));
	if (ret != 0) {
		return ret;
	}

	*out = sys_get_be48(buf);

	return 0;
}

static int pac193x_sample_fetch(const struct device *dev, enum sensor_channel chan)
{
	struct pac193x_data *data = dev->data;
	int chan_int = (int)chan;
	uint8_t chan_id;
	int ret;

	chan_id = pac193x_sensor_channel_to_chan_id(chan);
	if ((chan_int >= (int)PAC193X_CHAN_VBUS1) && (chan_int <= (int)PAC193X_CHAN_VBUS4)) {
		if (chan_id >= data->info->phys_channels) {
			return -ENOTSUP;
		}
		if (!data->channels[chan_id].enabled) {
			return -ENODATA;
		}
		return pac193x_read_16(dev, (uint8_t)(PAC193X_REG_VBUS1 + chan_id),
				       &data->channels[chan_id].vbus);
	}

	if ((chan_int >= (int)PAC193X_CHAN_CURR1) && (chan_int <= (int)PAC193X_CHAN_CURR4)) {
		if (chan_id >= data->info->phys_channels) {
			return -ENOTSUP;
		}
		if (!data->channels[chan_id].enabled) {
			return -ENODATA;
		}
		return pac193x_read_16(dev, (uint8_t)(PAC193X_REG_VSENSE1 + chan_id),
				       &data->channels[chan_id].vsense);
	}

	if ((chan_int >= (int)PAC193X_CHAN_ACC1) && (chan_int <= (int)PAC193X_CHAN_ACC4_AVG)) {
		if (chan_id >= data->info->phys_channels) {
			return -ENOTSUP;
		}
		if (!data->channels[chan_id].enabled) {
			return -ENODATA;
		}
		ret = pac193x_read_48(dev, (uint8_t)(PAC193X_REG_VPOWER1_ACC + chan_id),
				      &data->channels[chan_id].vacc);
		if (ret != 0) {
			return ret;
		}
		if (chan_int >= (int)PAC193X_CHAN_ACC1_AVG) {
			return pac193x_read_24(dev, PAC193X_REG_ACC_COUNT, &data->acc_count);
		}
		return 0;
	}

	if (chan_int == (int)PAC193X_CHAN_ACC_COUNT) {
		return pac193x_read_24(dev, PAC193X_REG_ACC_COUNT, &data->acc_count);
	}

	if (chan == SENSOR_CHAN_ALL) {
		/*
		 * Trigger REFRESH in AUTO_WAIT mode and wait at least 1 ms
		 * (t_REFRESH) for latched registers to become valid.
		 */
		if (data->refresh_mode == (uint8_t)PAC193X_SENSOR_ATTR_REFRESH_MODE_AUTO_WAIT) {
			ret = pac193x_cmd_refresh(dev);
			if (ret != 0) {
				return ret;
			}
			k_msleep(PAC193X_REFRESH_DELAY_MS);
		}

		for (uint8_t i = 0U; i < data->info->phys_channels; i++) {
			if (!data->channels[i].enabled) {
				continue;
			}

			ret = pac193x_read_16(dev, (uint8_t)(PAC193X_REG_VBUS1 + i),
					      &data->channels[i].vbus);
			if (ret != 0) {
				return ret;
			}

			ret = pac193x_read_16(dev, (uint8_t)(PAC193X_REG_VSENSE1 + i),
					      &data->channels[i].vsense);
			if (ret != 0) {
				return ret;
			}

			ret = pac193x_read_48(dev, (uint8_t)(PAC193X_REG_VPOWER1_ACC + i),
					      &data->channels[i].vacc);
			if (ret != 0) {
				return ret;
			}
		}

		ret = pac193x_read_24(dev, PAC193X_REG_ACC_COUNT, &data->acc_count);
		if (ret != 0) {
			return ret;
		}

		/*
		 * In AUTO_NOWAIT mode, trigger REFRESH after reading latched
		 * data so fresh values are latched for the next sample fetch.
		 */
		if (data->refresh_mode == (uint8_t)PAC193X_SENSOR_ATTR_REFRESH_MODE_AUTO_NOWAIT) {
			ret = pac193x_cmd_refresh(dev);
			if (ret != 0) {
				return ret;
			}
		}

		return 0;
	}

	return -ENOTSUP;
}

static int64_t pac193x_scale_raw_16(int64_t fsr, uint8_t mode, uint16_t raw)
{
	if (mode == PAC193X_UNIPOLAR_FSR) {
		return (int64_t)(((uint64_t)raw * (uint64_t)fsr) >> 16);
	}

	return ((int64_t)(int16_t)raw * fsr) / 32768LL;
}

static int pac193x_parse_sensor_vbus(const struct device *dev, uint8_t ch_idx,
				     struct sensor_value *val)
{
	const struct pac193x_config *config = dev->config;
	const struct pac193x_data *data = dev->data;
	int64_t vbus_uv;

	if (!data->channels[ch_idx].enabled) {
		return -ENODATA;
	}

	vbus_uv = pac193x_scale_raw_16(PAC193X_VBUS_FSR_UV,
				       config->channels[ch_idx].vbus_mode,
				       data->channels[ch_idx].vbus);
	val->val1 = (int32_t)(vbus_uv / 1000000LL);
	val->val2 = (int32_t)(vbus_uv % 1000000LL);

	return 0;
}

static int pac193x_parse_sensor_vsense(const struct device *dev, uint8_t ch_idx,
				       struct sensor_value *val)
{
	const struct pac193x_config *config = dev->config;
	const struct pac193x_data *data = dev->data;
	const struct pac193x_channel_config *channel = &config->channels[ch_idx];
	int64_t current_ua;

	if (!data->channels[ch_idx].enabled) {
		return -ENODATA;
	}

	/*
	 * Scale VSENSE (100 mV FSR) to microamperes before dividing by shunt
	 * resistance to preserve sub-microvolt precision.
	 */
	if (channel->vsense_mode == PAC193X_UNIPOLAR_FSR) {
		current_ua = (int64_t)(((uint64_t)data->channels[ch_idx].vsense *
					(uint64_t)(PAC193X_VSENSE_FSR_UV * 1000000LL)) >> 16) /
			     (int64_t)channel->shunt_resistor_uohm;
	} else {
		current_ua = ((int64_t)(int16_t)data->channels[ch_idx].vsense *
			      (PAC193X_VSENSE_FSR_UV * 1000000LL)) /
			     32768LL / (int64_t)channel->shunt_resistor_uohm;
	}

	val->val1 = (int32_t)(current_ua / 1000000LL);
	val->val2 = (int32_t)(current_ua % 1000000LL);

	return 0;
}

static int pac193x_parse_sensor_acc(const struct device *dev, uint8_t ch_idx,
				    struct sensor_value *val, bool is_avg)
{
	const struct pac193x_config *config = dev->config;
	const struct pac193x_data *data = dev->data;
	const struct pac193x_channel_config *channel = &config->channels[ch_idx];
	bool is_bipolar;
	uint8_t denominator;
	int64_t vacc;
	int64_t power_fsr_uw;
	int128_t i128;
	uint64_t raw_res;
	uint64_t high_rem;
	int64_t res_uw;
	int64_t watts;

	if (!data->channels[ch_idx].enabled) {
		return -ENODATA;
	}

	is_bipolar = (channel->vbus_mode == PAC193X_BIPOLAR_FSR) ||
		     (channel->vsense_mode == PAC193X_BIPOLAR_FSR);

	/*
	 * VPOWER_ACC is 48-bit unsigned when both VBUS and VSENSE are unipolar
	 * (denominator 2^28), and 48-bit two's complement signed when either
	 * input is configured bipolar (denominator 2^27).
	 */
	if (is_bipolar) {
		vacc = sign_extend_64(data->channels[ch_idx].vacc, 47U);
		denominator = 27U;
	} else {
		vacc = (int64_t)data->channels[ch_idx].vacc;
		denominator = 28U;
	}

	if (is_avg && (data->acc_count == 0U)) {
		return -EAGAIN;
	}

	power_fsr_uw = (PAC193X_VBUS_FSR_UV * PAC193X_VSENSE_FSR_UV) /
		       (int64_t)channel->shunt_resistor_uohm;

	i128_multiply_i64_i64(vacc, power_fsr_uw, &i128);
	raw_res = (i128.low >> denominator) | (i128.high << (64U - denominator));
	res_uw = (int64_t)raw_res;

	high_rem = i128.high >> denominator;
	if (((res_uw >= 0) && (high_rem != 0ULL)) ||
	    ((res_uw < 0) && (high_rem != (UINT64_MAX >> denominator)))) {
		LOG_ERR("Accumulated power exceeds 64-bit range");
		return -E2BIG;
	}

	if (is_avg) {
		res_uw /= (int64_t)data->acc_count;
	}

	watts = res_uw / 1000000LL;
	if ((watts > (int64_t)INT32_MAX) || (watts < (int64_t)INT32_MIN)) {
		LOG_ERR("Accumulated power exceeds sensor_value range");
		return -E2BIG;
	}

	val->val1 = (int32_t)watts;
	val->val2 = (int32_t)(res_uw % 1000000LL);

	return 0;
}

static int pac193x_channel_get(const struct device *dev, enum sensor_channel chan,
			       struct sensor_value *val)
{
	enum pac193x_sensor_channel chan_priv = (enum pac193x_sensor_channel)chan;
	const struct pac193x_data *data = dev->data;
	uint8_t ch_idx;

	if (chan_priv == PAC193X_CHAN_ACC_COUNT) {
		/* ACC_COUNT is 24-bit unsigned and always fits in int32_t. */
		val->val1 = (int32_t)data->acc_count;
		val->val2 = 0;
		return 0;
	}

	ch_idx = pac193x_sensor_channel_to_chan_id(chan);
	if (ch_idx >= data->info->phys_channels) {
		return -ENOTSUP;
	}

	if ((chan_priv >= PAC193X_CHAN_VBUS1) && (chan_priv <= PAC193X_CHAN_VBUS4)) {
		return pac193x_parse_sensor_vbus(dev, ch_idx, val);
	}

	if ((chan_priv >= PAC193X_CHAN_CURR1) && (chan_priv <= PAC193X_CHAN_CURR4)) {
		return pac193x_parse_sensor_vsense(dev, ch_idx, val);
	}

	if ((chan_priv >= PAC193X_CHAN_ACC1) && (chan_priv <= PAC193X_CHAN_ACC4)) {
		return pac193x_parse_sensor_acc(dev, ch_idx, val, false);
	}

	if ((chan_priv >= PAC193X_CHAN_ACC1_AVG) && (chan_priv <= PAC193X_CHAN_ACC4_AVG)) {
		return pac193x_parse_sensor_acc(dev, ch_idx, val, true);
	}

	return -ENOTSUP;
}

static int pac193x_freq_to_mode(int32_t freq)
{
	switch (freq) {
	case 1024:
		return (int)PAC193X_CTRL_SAMPLE_1024;
	case 256:
		return (int)PAC193X_CTRL_SAMPLE_256;
	case 64:
		return (int)PAC193X_CTRL_SAMPLE_64;
	case 8:
		return (int)PAC193X_CTRL_SAMPLE_8;
	default:
		return -EINVAL;
	}
}

static int pac193x_attr_set(const struct device *dev, enum sensor_channel chan,
			    enum sensor_attribute attr, const struct sensor_value *val)
{
	const struct pac193x_config *config = dev->config;
	struct pac193x_data *data = dev->data;
	int mode = val->val1;
	int ret;

	switch ((int)attr) {
	case SENSOR_ATTR_SAMPLING_FREQUENCY:
		mode = pac193x_freq_to_mode(val->val1);
		__fallthrough;
	case PAC193X_SENSOR_ATTR_SAMPLING_FREQUENCY_RAW:
		if (chan != SENSOR_CHAN_ALL) {
			return -ENOTSUP;
		}
		if ((mode < 0) || (mode > (int)PAC193X_CTRL_SAMPLE_8)) {
			return -EINVAL;
		}

		ret = i2c_reg_update_byte_dt(&config->i2c, PAC193X_REG_CTRL,
					     PAC193X_CTRL_SAMPLE_RATE_MASK,
					     (uint8_t)((uint32_t)mode <<
						       PAC193X_CTRL_SAMPLE_RATE_POS));
		if (ret != 0) {
			return ret;
		}

		/*
		 * CTRL changes only take effect after a REFRESH command,
		 * which also resets the accumulators.
		 */
		ret = pac193x_cmd_refresh(dev);
		if (ret != 0) {
			return ret;
		}

		k_msleep(PAC193X_REFRESH_DELAY_MS);
		return 0;
	case PAC193X_SENSOR_ATTR_CHANNEL_ENABLED: {
		uint8_t chan_id = pac193x_sensor_channel_to_chan_id(chan);
		bool enable;
		uint8_t next_channel_dis = data->channel_dis;

		if ((val->val1 != 0) && (val->val1 != 1)) {
			return -EINVAL;
		}
		enable = (val->val1 == 1);

		if ((chan_id >= data->info->phys_channels) ||
		    (chan_id >= PAC193X_MAX_CHANNELS) ||
		    !config->channels[chan_id].configured) {
			return -ENOTSUP;
		}

		if (enable) {
			next_channel_dis &= (uint8_t)~PAC193X_CHANNEL_DIS_CH_OFF(chan_id);
			/*
			 * Re-apply NEG_PWR when enabling channels so polarity
			 * settings survive if the PAC rail was power-cycled.
			 */
			ret = i2c_reg_write_byte_dt(&config->i2c, PAC193X_REG_NEG_PWR,
						    data->neg_pwr);
			if (ret != 0) {
				return ret;
			}
		} else {
			next_channel_dis |= (uint8_t)PAC193X_CHANNEL_DIS_CH_OFF(chan_id);
		}

		ret = i2c_reg_write_byte_dt(&config->i2c, PAC193X_REG_CHANNEL_DIS,
					    next_channel_dis);
		if (ret != 0) {
			return ret;
		}

		data->channel_dis = next_channel_dis;
		data->channels[chan_id].enabled = enable;

		ret = pac193x_cmd_refresh(dev);
		if (ret != 0) {
			return ret;
		}

		/* Wait at least 1 ms (t_REFRESH) for the refresh cycle to complete. */
		k_msleep(PAC193X_REFRESH_DELAY_MS);
		return 0;
	}
	case PAC193X_SENSOR_ATTR_REFRESH_MODE:
		if (chan != SENSOR_CHAN_ALL) {
			return -ENOTSUP;
		}
		switch (val->val1) {
		case PAC193X_SENSOR_ATTR_REFRESH_MODE_AUTO_NOWAIT:
		case PAC193X_SENSOR_ATTR_REFRESH_MODE_AUTO_WAIT:
		case PAC193X_SENSOR_ATTR_REFRESH_MODE_MANUAL:
			data->refresh_mode = (uint8_t)val->val1;
			return 0;
		default:
			return -EINVAL;
		}
	case PAC193X_SENSOR_ATTR_FORCE_REFRESH_CMD:
		if (chan != SENSOR_CHAN_ALL) {
			return -ENOTSUP;
		}
		switch (val->val1) {
		case PAC193X_SENSOR_ATTR_FORCE_REFRESH_CMD_SINGLE:
			return pac193x_cmd_refresh(dev);
		case PAC193X_SENSOR_ATTR_FORCE_REFRESH_CMD_ALL:
			return pac193x_cmd_refresh_all(dev);
		default:
			return -EINVAL;
		}
	default:
		return -ENOTSUP;
	}
}

static DEVICE_API(sensor, pac193x_api_funcs) = {
	.sample_fetch = pac193x_sample_fetch,
	.channel_get = pac193x_channel_get,
	.attr_set = pac193x_attr_set,
};

static int pac193x_chip_identify(const struct device *dev)
{
	static const struct pac193x_chip_info pac193x_chip_info_table[] = {
		{
			.product_id = PAC193X_PRODUCT_ID_1931,
			.phys_channels = 1U,
		},
		{
			.product_id = PAC193X_PRODUCT_ID_1932,
			.phys_channels = 2U,
		},
		{
			.product_id = PAC193X_PRODUCT_ID_1933,
			.phys_channels = 3U,
		},
		{
			.product_id = PAC193X_PRODUCT_ID_1934,
			.phys_channels = 4U,
		},
	};
	const struct pac193x_config *config = dev->config;
	struct pac193x_data *data = dev->data;
	uint8_t id_buf[3];
	int ret;

	ret = i2c_burst_read_dt(&config->i2c, PAC193X_REG_PRODUCT_ID, id_buf, sizeof(id_buf));
	if (ret != 0) {
		return ret;
	}

	LOG_DBG("PID=0x%02x MID=0x%02x REV=0x%02x", id_buf[0], id_buf[1], id_buf[2]);

	if (id_buf[1] != PAC193X_MANUF_ID_MICROCHIP) {
		LOG_ERR("Unexpected manufacturer ID 0x%02x", id_buf[1]);
		return -ENODEV;
	}

	for (size_t i = 0U; i < ARRAY_SIZE(pac193x_chip_info_table); i++) {
		if (pac193x_chip_info_table[i].product_id == id_buf[0]) {
			data->info = &pac193x_chip_info_table[i];
			data->chip_rev = id_buf[2];
			return 0;
		}
	}

	LOG_ERR("Unknown product ID 0x%02x", id_buf[0]);
	return -ENODEV;
}

static void pac193x_dump_config(const struct device *dev)
{
	const struct pac193x_config *config = dev->config;

	LOG_DBG("PAC193x at I2C 0x%02x:", config->i2c.addr);

	for (uint8_t i = 0U; i < PAC193X_MAX_CHANNELS; i++) {
		const struct pac193x_channel_config *ch = &config->channels[i];

		if (!ch->configured) {
			LOG_DBG("  Channel %u: [DISABLED]", i + 1U);
			continue;
		}

		LOG_DBG("  Channel %u: [CONFIGURED] label=%s shunt=%u uOhm vbus=%s vsense=%s",
			i + 1U, (ch->label != NULL) ? ch->label : "N/A", ch->shunt_resistor_uohm,
			pac193x_sense_mode_name_get(ch->vbus_mode),
			pac193x_sense_mode_name_get(ch->vsense_mode));
	}
}

static void pac193x_configure_refresh(const struct device *dev)
{
	const struct pac193x_config *config = dev->config;
	struct pac193x_data *data = dev->data;

	switch (config->refresh_mode) {
	case PAC193X_REFRESH_AUTO_NOWAIT:
		data->refresh_mode = (uint8_t)PAC193X_SENSOR_ATTR_REFRESH_MODE_AUTO_NOWAIT;
		break;
	case PAC193X_REFRESH_AUTO_WAIT:
		data->refresh_mode = (uint8_t)PAC193X_SENSOR_ATTR_REFRESH_MODE_AUTO_WAIT;
		break;
	case PAC193X_REFRESH_MANUAL:
	default:
		data->refresh_mode = (uint8_t)PAC193X_SENSOR_ATTR_REFRESH_MODE_MANUAL;
		break;
	}
}

static int pac193x_configure_channels(const struct device *dev)
{
	const struct pac193x_config *config = dev->config;
	struct pac193x_data *data = dev->data;
	uint8_t neg_pwr = 0U;
	uint8_t channel_dis = PAC193X_CHANNEL_DIS_CH_OFF_MASK;
	int ret;

	if (IS_ENABLED(CONFIG_SENSOR_LOG_LEVEL_DBG)) {
		pac193x_dump_config(dev);
	}

	for (uint8_t i = 0U; i < PAC193X_MAX_CHANNELS; i++) {
		if (!config->channels[i].configured) {
			continue;
		}

		if (i >= data->info->phys_channels) {
			LOG_ERR("Channel %u exceeds %u physical channels", i + 1U,
				data->info->phys_channels);
			return -EINVAL;
		}

		if (config->channels[i].vsense_mode == PAC193X_BIPOLAR_FSR) {
			neg_pwr |= (uint8_t)PAC193X_NEG_PWR_CH_BIDI(i);
		}
		if (config->channels[i].vbus_mode == PAC193X_BIPOLAR_FSR) {
			neg_pwr |= (uint8_t)PAC193X_NEG_PWR_CH_BIDV(i);
		}

		channel_dis &= (uint8_t)~PAC193X_CHANNEL_DIS_CH_OFF(i);
		data->channels[i].enabled = true;
	}

	data->neg_pwr = neg_pwr;
	data->channel_dis = channel_dis;

	/* Reset CTRL so warm resets cannot leave the device in SLEEP or single-shot mode. */
	ret = i2c_reg_write_byte_dt(&config->i2c, PAC193X_REG_CTRL, PAC193X_CTRL_DEFAULT);
	if (ret != 0) {
		return ret;
	}

	ret = i2c_reg_write_byte_dt(&config->i2c, PAC193X_REG_NEG_PWR, neg_pwr);
	if (ret != 0) {
		return ret;
	}

	ret = i2c_reg_write_byte_dt(&config->i2c, PAC193X_REG_CHANNEL_DIS, channel_dis);
	if (ret != 0) {
		return ret;
	}

	/* Clear POR flag and disable SLOW-pin triggered refreshes. */
	ret = i2c_reg_write_byte_dt(&config->i2c, PAC193X_REG_SLOW, 0x00U);
	if (ret != 0) {
		return ret;
	}

	ret = pac193x_cmd_refresh(dev);
	if (ret != 0) {
		return ret;
	}

	k_msleep(PAC193X_REFRESH_DELAY_MS);

	return 0;
}

static int pac193x_init(const struct device *dev)
{
	const struct pac193x_config *config = dev->config;
	int ret;

	if (!i2c_is_ready_dt(&config->i2c)) {
		LOG_ERR("I2C bus not ready");
		return -ENODEV;
	}

	ret = pac193x_chip_identify(dev);
	if (ret != 0) {
		LOG_ERR("Failed to identify chip (%d)", ret);
		return ret;
	}

	pac193x_configure_refresh(dev);

	ret = pac193x_configure_channels(dev);
	if (ret != 0) {
		LOG_ERR("Failed to configure channels (%d)", ret);
		return ret;
	}

	LOG_DBG("Initialized PAC193x at 0x%02x", config->i2c.addr);

	return 0;
}

#define PAC193X_VALIDATE_CHANNEL(node_id)							\
	BUILD_ASSERT((DT_REG_ADDR(node_id) >= 1) &&						\
		     (DT_REG_ADDR(node_id) <= PAC193X_MAX_CHANNELS),				\
		     "PAC193x channel reg must be in range 1..4");				\
	BUILD_ASSERT(DT_PROP(node_id, microchip_shunt_resistor_micro_ohms) > 0,			\
		     "PAC193x shunt resistor must be positive");

#define PAC193X_SET_CHANNEL(node_id)								\
	[DT_REG_ADDR(node_id) - 1] = {								\
		.configured = true,								\
		.shunt_resistor_uohm = DT_PROP(node_id, microchip_shunt_resistor_micro_ohms),	\
		.label = DT_PROP_OR(node_id, friendly_name, NULL),				\
		.vbus_mode = DT_PROP(node_id, microchip_vbus_mode),				\
		.vsense_mode = DT_PROP(node_id, microchip_vsense_mode),				\
	},

#define PAC193X_DEFINE(inst)									\
	DT_INST_FOREACH_CHILD_STATUS_OKAY(inst, PAC193X_VALIDATE_CHANNEL)			\
												\
	static struct pac193x_data pac193x_data_##inst;						\
												\
	static const struct pac193x_config pac193x_config_##inst = {				\
		.i2c = I2C_DT_SPEC_INST_GET(inst),						\
		.refresh_mode = DT_INST_PROP(inst, microchip_refresh_mode),			\
		.channels = {									\
			DT_INST_FOREACH_CHILD_STATUS_OKAY(inst, PAC193X_SET_CHANNEL)		\
		},										\
	};											\
												\
	SENSOR_DEVICE_DT_INST_DEFINE(inst, pac193x_init, NULL, &pac193x_data_##inst,		\
				     &pac193x_config_##inst, POST_KERNEL,			\
				     CONFIG_SENSOR_INIT_PRIORITY, &pac193x_api_funcs);

#define DT_DRV_COMPAT microchip_pac193x
DT_INST_FOREACH_STATUS_OKAY(PAC193X_DEFINE)
