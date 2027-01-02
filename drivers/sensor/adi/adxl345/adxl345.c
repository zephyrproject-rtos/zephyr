/*
 * Copyright (c) 2020 Antmicro <www.antmicro.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT adi_adxl345

#include <zephyr/drivers/sensor.h>
#include <zephyr/init.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/logging/log.h>
#include <zephyr/pm/device.h>
#include <zephyr/sys/__assert.h>

#include "adxl345.h"

LOG_MODULE_REGISTER(ADXL345, CONFIG_SENSOR_LOG_LEVEL);

#if DT_ANY_INST_ON_BUS_STATUS_OKAY(i2c)
static bool adxl345_bus_is_ready_i2c(const union adxl345_bus *bus)
{
	return device_is_ready(bus->i2c.bus);
}

static int adxl345_reg_access_i2c(const struct device *dev, uint8_t cmd, uint8_t reg_addr,
				  uint8_t *data, size_t length)
{
	const struct adxl345_dev_config *cfg = dev->config;

	if (cmd == ADXL345_READ_CMD) {
		return i2c_burst_read_dt(&cfg->bus.i2c, reg_addr, data, length);
	} else {
		return i2c_burst_write_dt(&cfg->bus.i2c, reg_addr, data, length);
	}
}
#endif /* DT_ANY_INST_ON_BUS_STATUS_OKAY(i2c) */

#if DT_ANY_INST_ON_BUS_STATUS_OKAY(spi)
static bool adxl345_bus_is_ready_spi(const union adxl345_bus *bus)
{
	return spi_is_ready_dt(&bus->spi);
}

int adxl345_reg_access_spi(const struct device *dev, uint8_t cmd, uint8_t reg_addr,
				  uint8_t *data, size_t length)
{
	const struct adxl345_dev_config *cfg = dev->config;
	uint8_t access = reg_addr | cmd | (length == 1 ? 0 : ADXL345_MULTIBYTE_FLAG);
	const struct spi_buf buf[2] = {{.buf = &access, .len = 1}, {.buf = data, .len = length}};
	const struct spi_buf_set rx = {.buffers = buf, .count = ARRAY_SIZE(buf)};
	struct spi_buf_set tx = {
		.buffers = buf,
		.count = 2,
	};
	int ret;

	if (cmd == ADXL345_READ_CMD) {
		tx.count = 1;
		ret = spi_transceive_dt(&cfg->bus.spi, &tx, &rx);
		return ret;
	} else {
		ret = spi_write_dt(&cfg->bus.spi, &tx);
		return ret;
	}
}
#endif /* DT_ANY_INST_ON_BUS_STATUS_OKAY(spi) */

int adxl345_reg_access(const struct device *dev, uint8_t cmd, uint8_t addr,
				     uint8_t *data, size_t len)
{
	const struct adxl345_dev_config *cfg = dev->config;

	return cfg->reg_access(dev, cmd, addr, data, len);
}

int adxl345_reg_write(const struct device *dev, uint8_t addr, uint8_t *data,
				    uint8_t len)
{

	return adxl345_reg_access(dev, ADXL345_WRITE_CMD, addr, data, len);
}

int adxl345_reg_read(const struct device *dev, uint8_t addr, uint8_t *data,
				   uint8_t len)
{

	return adxl345_reg_access(dev, ADXL345_READ_CMD, addr, data, len);
}

int adxl345_reg_write_byte(const struct device *dev, uint8_t addr, uint8_t val)
{
	return adxl345_reg_write(dev, addr, &val, 1);
}

int adxl345_reg_read_byte(const struct device *dev, uint8_t addr, uint8_t *buf)

{
	return adxl345_reg_read(dev, addr, buf, 1);
}

int adxl345_reg_write_mask(const struct device *dev,
			       uint8_t reg_addr,
			       uint8_t mask,
			       uint8_t data)
{
	int ret;
	uint8_t tmp;

	ret = adxl345_reg_read_byte(dev, reg_addr, &tmp);
	if (ret) {
		return ret;
	}

	tmp &= ~mask;
	tmp |= (data & mask);

	return adxl345_reg_write_byte(dev, reg_addr, tmp);
}

static inline bool adxl345_bus_is_ready(const struct device *dev)
{
	const struct adxl345_dev_config *cfg = dev->config;

	return cfg->bus_is_ready(&cfg->bus);
}

int adxl345_get_status(const struct device *dev,
			   uint8_t *status1,
			   uint16_t *fifo_entries)
{
	uint8_t buf[2], length = 1U;
	int ret;

	ret = adxl345_reg_read(dev, ADXL345_INT_SOURCE, buf, length);

	*status1 = buf[0];
	ret = adxl345_reg_read(dev, ADXL345_FIFO_STATUS_REG, buf+1, length);
	if (fifo_entries) {
		*fifo_entries = buf[1] & 0x3F;
	}

	return ret;
}

/**
 * Configure the operating parameters for the FIFO.
 * @param dev - The device structure.
 * @param mode - FIFO Mode. Specifies FIFO operating mode.
 *		Accepted values: ADXL345_FIFO_BYPASSED
 *				 ADXL345_FIFO_STREAMED
 *				 ADXL345_FIFO_TRIGGERED
 *				 ADXL345_FIFO_OLD_SAVED
 * @param trigger - FIFO trigger. Links trigger event to appropriate INT.
 *		Accepted values: ADXL345_INT1
 *				 ADXL345_INT2
 * @param fifo_samples - FIFO Samples. Watermark number of FIFO samples that
 *			triggers a FIFO_FULL condition when reached.
 *			Values range from 0 to 32.

 * @return 0 in case of success, negative error code otherwise.
 */
int adxl345_configure_fifo(const struct device *dev,
				  enum adxl345_fifo_mode mode,
				  enum adxl345_fifo_trigger trigger,
				  uint16_t fifo_samples)
{
	struct adxl345_dev_data *data = dev->data;
	uint8_t fifo_config;
	int ret;

	if (fifo_samples > 32) {
		return -EINVAL;
	}

	fifo_config = (ADXL345_FIFO_CTL_TRIGGER_MODE(trigger) |
		       ADXL345_FIFO_CTL_MODE_MODE(mode) |
		       ADXL345_FIFO_CTL_SAMPLES_MODE(fifo_samples));

	ret = adxl345_reg_write_byte(dev, ADXL345_FIFO_CTL_REG, fifo_config);
	if (ret) {
		return ret;
	}

	data->fifo_config.fifo_trigger = trigger;
	data->fifo_config.fifo_mode = mode;
	data->fifo_config.fifo_samples = fifo_samples;

	return 0;
}

/**
 * Set the mode of operation.
 * @param dev - The device structure.
 * @param op_mode - Mode of operation.
 *		Accepted values: ADXL345_STANDBY
 *				 ADXL345_MEASURE
 * @return 0 in case of success, negative error code otherwise.
 */
int adxl345_set_op_mode(const struct device *dev, enum adxl345_op_mode op_mode)
{
	return adxl345_reg_write_mask(dev, ADXL345_POWER_CTL_REG,
					   ADXL345_POWER_CTL_MEASURE_MSK,
					   ADXL345_POWER_CTL_MEASURE_MODE(op_mode));
}

/**
 * Set Output data rate.
 * @param dev - The device structure.
 * @param odr - Output data rate.
 *		Accepted values: ADXL345_ODR_12_5HZ
 *				 ADXL345_ODR_25HZ
 *				 ADXL345_ODR_50HZ
 *				 ADXL345_ODR_100HZ
 *				 ADXL345_ODR_200HZ
 *				 ADXL345_ODR_400HZ
 * @return 0 in case of success, negative error code otherwise.
 */
static int adxl345_set_odr(const struct device *dev, enum adxl345_odr odr)
{
	return adxl345_reg_write_mask(dev, ADXL345_RATE_REG,
					   ADXL345_ODR_MSK,
					   ADXL345_ODR_MODE(odr));
}

static int adxl345_attr_set_odr(const struct device *dev,
				enum sensor_channel chan,
				enum sensor_attribute attr,
				const struct sensor_value *val)
{
	enum adxl345_odr odr;
	struct adxl345_dev_data *data = dev->data;

	switch (val->val1) {
	case 12:
		odr = ADXL345_ODR_12_5HZ;
		break;
	case 25:
		odr = ADXL345_ODR_25HZ;
		break;
	case 50:
		odr = ADXL345_ODR_50HZ;
		break;
	case 100:
		odr = ADXL345_ODR_100HZ;
		break;
	case 200:
		odr = ADXL345_ODR_200HZ;
		break;
	case 400:
		odr = ADXL345_ODR_400HZ;
		break;
	default:
		return -EINVAL;
	}

	int ret = adxl345_set_odr(dev, odr);

	if (ret == 0) {
		data->odr = odr;
	}

	return ret;
}

static int adxl345_get_odr(const struct device *dev, enum adxl345_odr *odr)
{
	int ret;
	uint8_t rate;

	ret = adxl345_reg_read_byte(dev, ADXL345_RATE_REG, &rate);

	if (ret < 0) {
		return ret;
	}

	*odr = ADXL345_ODR_MSK & rate;

	return 0;
}

static int adxl345_attr_get_odr(const struct device *dev,
				enum sensor_channel chan,
				enum sensor_attribute attr,
				struct sensor_value *val)
{
	enum adxl345_odr odr;
	int ret;

	ret = adxl345_get_odr(dev, &odr);

	if (ret < 0) {
		return ret;
	}

	val->val2 = 0;

	switch (odr) {
	case ADXL345_ODR_12_5HZ:
		val->val1 = 12;
		val->val2 = 500000;
		break;
	case ADXL345_ODR_25HZ:
		val->val1 = 25;
		break;
	case ADXL345_ODR_50HZ:
		val->val1 = 50;
		break;
	case ADXL345_ODR_100HZ:
		val->val1 = 100;
		break;
	case ADXL345_ODR_200HZ:
		val->val1 = 200;
		break;
	case ADXL345_ODR_400HZ:
		val->val1 = 400;
		break;
	default:
		return -EINVAL;
	}

	return 0;
}

static int adxl345_set_range(const struct device *dev, uint8_t range)
{
	int rc;
	struct adxl345_dev_data *data = dev->data;

	rc = adxl345_reg_write_mask(dev, ADXL345_DATA_FORMAT_REG, ADXL345_DATA_FORMAT_RANGE_MSK,
				    range);
	if (rc < 0) {
		LOG_ERR("Failed to set range.");
		return -EIO;
	}

	data->selected_range = range;

	return 0;
}

#if defined(CONFIG_ADXL345_ACCEL_RANGE_RUNTIME)
static const struct adxl345_range {
	uint8_t range;
	uint8_t reg_val;
} adxl345_acc_range_map[] = {
	{2,	ADXL345_RANGE_2G},
	{4,	ADXL345_RANGE_4G},
	{8,	ADXL345_RANGE_8G},
	{16, ADXL345_RANGE_16G},
};

static int adxl345_range_to_reg_val(uint8_t range)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(adxl345_acc_range_map); i++) {
		if (range <= adxl345_acc_range_map[i].range) {
			return adxl345_acc_range_map[i].reg_val;
		}
	}

	return -EINVAL;
}

static int adxl345_reg_val_to_range(uint8_t reg_val)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(adxl345_acc_range_map); i++) {
		if (reg_val == adxl345_acc_range_map[i].reg_val) {
			return adxl345_acc_range_map[i].range;
		}
	}

	return -EINVAL;
}

static int adxl345_attr_set_range(const struct device *dev, int32_t range)
{
	int range_reg;

	range_reg = adxl345_range_to_reg_val(range);
	if (range_reg < 0) {
		LOG_ERR("Invalid range %d g", range);
		return -ENOTSUP;
	}

	LOG_DBG("Range set to ±%d g", range);

	return adxl345_set_range(dev, range_reg);
}

static int adxl345_get_range(const struct device *dev, uint32_t *range)
{
	int rc;
	uint8_t reg_val;

	rc = adxl345_reg_read(dev, ADXL345_DATA_FORMAT_REG, &reg_val, 1);
	if (rc < 0) {
		LOG_ERR("Failed to get range.");
		return -EIO;
	}

	*range = adxl345_reg_val_to_range(reg_val);
	if (range < 0) {
		return -EIO;
	}

	return 0;
}

static int adxl345_attr_get_range(const struct device *dev, struct sensor_value *val)
{
	int ret;
	uint32_t range;

	ret = adxl345_get_range(dev, &range);
	if (ret < 0) {
		LOG_ERR("Unable to fetch range reg (%d)", ret);
		return ret;
	}

	sensor_g_to_ms2(range, val);
	return 0;
}

#endif /* CONFIG_ADXL345_ACCEL_RANGE_RUNTIME */

static int adxl345_attr_set(const struct device *dev,
			    enum sensor_channel chan,
			    enum sensor_attribute attr,
			    const struct sensor_value *val)
{
	switch (attr) {
	case SENSOR_ATTR_SAMPLING_FREQUENCY:
		return adxl345_attr_set_odr(dev, chan, attr, val);
#if defined(CONFIG_ADXL345_ACCEL_RANGE_RUNTIME)
	case SENSOR_ATTR_FULL_SCALE:
		return adxl345_attr_set_range(dev, sensor_ms2_to_g(val));
#endif /* CONFIG_ADXL345_ACCEL_RANGE_RUNTIME */
	case SENSOR_ATTR_UPPER_THRESH:
		return adxl345_reg_write_byte(dev, ADXL345_THRESH_ACT_REG, val->val1);
	default:
		return -ENOTSUP;
	}
}

static int adxl345_attr_get(const struct device *dev,
			    enum sensor_channel chan,
			    enum sensor_attribute attr,
			    struct sensor_value *val)
{
	uint8_t thresh;
	int ret;

	switch (attr) {
	case SENSOR_ATTR_SAMPLING_FREQUENCY:
		return adxl345_attr_get_odr(dev, chan, attr, val);
#if defined(CONFIG_ADXL345_ACCEL_RANGE_RUNTIME)
	case SENSOR_ATTR_FULL_SCALE:
		return adxl345_attr_get_range(dev, val);
#endif /* CONFIG_ADXL345_ACCEL_RANGE_RUNTIME */
	case SENSOR_ATTR_UPPER_THRESH:
		ret = adxl345_reg_read_byte(dev, ADXL345_THRESH_ACT_REG, &thresh);
		if (ret < 0) {
			return ret;
		}

		val->val1 = thresh;

		return 0;
	default:
		return -ENOTSUP;
	}
}

int adxl345_read_sample(const struct device *dev,
			       struct adxl345_sample *sample)
{
	int16_t raw_x, raw_y, raw_z;
	uint8_t axis_data[6], status1;
	struct adxl345_dev_data *data = dev->data;
	int rc;

	if (!IS_ENABLED(CONFIG_ADXL345_TRIGGER)) {
		k_timepoint_t end = sys_timepoint_calc(K_MSEC(ADXL345_DATA_RDY_TIMEOUT_MS));
		bool expired;

		do {
			/* Check the time first, so the status is read once more after it expires */
			expired = sys_timepoint_expired(end);

			rc = adxl345_reg_read_byte(dev, ADXL345_INT_SOURCE, &status1);
			if (rc < 0) {
				LOG_ERR("Status read failed with rc=%d", rc);
				return rc;
			}
		} while ((ADXL345_STATUS_DATA_RDY(status1) == 0) && !expired);

		if (ADXL345_STATUS_DATA_RDY(status1) == 0) {
			LOG_ERR("Timed out waiting for data");
			return -ETIMEDOUT;
		}
	}

	rc = adxl345_reg_read(dev, ADXL345_X_AXIS_DATA_0_REG, axis_data, 6);

	if (rc < 0) {
		LOG_ERR("Samples read failed with rc=%d\n", rc);
		return rc;
	}

	raw_x = axis_data[0] | (axis_data[1] << 8);
	raw_y = axis_data[2] | (axis_data[3] << 8);
	raw_z = axis_data[4] | (axis_data[5] << 8);

	sample->x = raw_x;
	sample->y = raw_y;
	sample->z = raw_z;

	sample->selected_range = data->selected_range;
	sample->is_full_res = data->is_full_res;
#ifdef CONFIG_ADXL345_STREAM
	sample->is_fifo = 0;
#endif /* CONFIG_ADXL345_STREAM */

	return 0;
}

static void adxl345_accel_convert(struct sensor_value *val, int16_t sample,
				  uint8_t selected_range)
{
	const int32_t sensitivity[] = {
		[ADXL345_RANGE_2G] = INT32_C(SENSOR_G / 256),
		[ADXL345_RANGE_4G] = INT32_C(SENSOR_G / 128),
		[ADXL345_RANGE_8G] = INT32_C(SENSOR_G / 64),
		[ADXL345_RANGE_16G] = INT32_C(SENSOR_G / 32),
	};

	if (sample & BIT(9)) {
		sample |= ADXL345_COMPLEMENT;
	}

	val->val1 = (sample * sensitivity[selected_range]) / 1000000;
	val->val2 = (sample * sensitivity[selected_range]) % 1000000;
}

static int adxl345_sample_fetch(const struct device *dev,
				enum sensor_channel chan)
{
	struct adxl345_dev_data *data = dev->data;
	struct adxl345_sample sample;
	int rc;

	rc = adxl345_read_sample(dev, &sample);
	if (rc < 0) {
		LOG_ERR("Failed to fetch sample rc=%d\n", rc);
		return rc;
	}
	data->samples.x = sample.x;
	data->samples.y = sample.y;
	data->samples.z = sample.z;

	return 0;
}

static int adxl345_channel_get(const struct device *dev,
			       enum sensor_channel chan,
			       struct sensor_value *val)
{
	struct adxl345_dev_data *data = dev->data;

	switch (chan) {
	case SENSOR_CHAN_ACCEL_X:
		adxl345_accel_convert(val, data->samples.x,
				      data->selected_range);
		break;
	case SENSOR_CHAN_ACCEL_Y:
		adxl345_accel_convert(val, data->samples.y,
				      data->selected_range);
		break;
	case SENSOR_CHAN_ACCEL_Z:
		adxl345_accel_convert(val, data->samples.z,
				      data->selected_range);
		break;
	case SENSOR_CHAN_ACCEL_XYZ:
		adxl345_accel_convert(val, data->samples.x,
				      data->selected_range);
		val++;
		adxl345_accel_convert(val, data->samples.y,
				      data->selected_range);
		val++;
		adxl345_accel_convert(val, data->samples.z,
				      data->selected_range);
		break;
	default:
		return -ENOTSUP;
	}

	return 0;
}

static DEVICE_API(sensor, adxl345_api_funcs) = {
	.attr_set = adxl345_attr_set,
	.attr_get = adxl345_attr_get,
	.sample_fetch = adxl345_sample_fetch,
	.channel_get = adxl345_channel_get,
#ifdef CONFIG_ADXL345_TRIGGER
	.trigger_set = adxl345_trigger_set,
#endif
#ifdef CONFIG_SENSOR_ASYNC_API
	.submit = adxl345_submit,
	.get_decoder = adxl345_get_decoder,
#endif
};

static int adxl345_init(const struct device *dev)
{
	int rc;
	struct adxl345_dev_data *data = dev->data;
	const struct adxl345_dev_config *cfg = dev->config;
	uint8_t dev_id, full_res;

	if (!adxl345_bus_is_ready(dev)) {
		LOG_ERR_DEVICE_NOT_READY(dev);
		return -ENODEV;
	}

	rc = adxl345_reg_read_byte(dev, ADXL345_DEVICE_ID_REG, &dev_id);
	if (rc < 0 || dev_id != ADXL345_PART_ID) {
		LOG_ERR("Read PART ID failed: 0x%x\n", rc);
		return -ENODEV;
	}

#if CONFIG_ADXL345_STREAM
	rc = adxl345_reg_write_byte(dev, ADXL345_FIFO_CTL_REG, ADXL345_FIFO_STREAM_MODE);
	if (rc < 0) {
		LOG_ERR("FIFO enable failed\n");
		return -EIO;
	}
#endif

	rc = adxl345_set_range(dev, cfg->range);
	if (rc < 0) {
		return -EIO;
	}

	rc = adxl345_reg_write_byte(dev, ADXL345_RATE_REG, ADXL345_RATE_25HZ);
	if (rc < 0) {
		LOG_ERR("Rate setting failed\n");
		return -EIO;
	}

	rc = adxl345_configure_fifo(dev,
				    IS_ENABLED(CONFIG_ADXL345_STREAM) ? ADXL345_FIFO_STREAMED :
									ADXL345_FIFO_BYPASSED,
				    ADXL345_INT2,
				    cfg->fifo_config.fifo_samples);
	if (rc) {
		return rc;
	}

	rc = adxl345_reg_write_byte(dev, ADXL345_POWER_CTL_REG, ADXL345_ENABLE_MEASURE_BIT);
	if (rc < 0) {
		LOG_ERR("Enable measure bit failed\n");
		return -EIO;
	}

	/* Initialize op_mode to reflect current state */
	data->op_mode = ADXL345_MEASURE;

#ifdef CONFIG_ADXL345_TRIGGER
	rc = adxl345_init_interrupt(dev);
	if (rc < 0) {
		LOG_ERR("Failed to initialize interrupt!");
		return -EIO;
	}

	rc = adxl345_set_odr(dev, cfg->odr);
	if (rc) {
		return rc;
	}

	data->odr = cfg->odr;
#endif

	rc = adxl345_reg_read_byte(dev, ADXL345_DATA_FORMAT_REG, &full_res);
	uint8_t is_full_res_set = (full_res & ADXL345_DATA_FORMAT_FULL_RES) != 0;

	data->is_full_res = is_full_res_set;
	return 0;
}

#ifdef CONFIG_PM_DEVICE
static int adxl345_pm_action(const struct device *dev,
			     enum pm_device_action action)
{
	struct adxl345_dev_data *data = dev->data;
	int rc;

	switch (action) {
	case PM_DEVICE_ACTION_RESUME:
		/* Resume to measurement mode */
		rc = adxl345_set_op_mode(dev, ADXL345_MEASURE);
		if (rc == 0) {
			data->op_mode = ADXL345_MEASURE;
		}
		return rc;
	case PM_DEVICE_ACTION_SUSPEND:
		/* Enter standby mode for low power */
		rc = adxl345_set_op_mode(dev, ADXL345_STANDBY);
		if (rc == 0) {
			data->op_mode = ADXL345_STANDBY;
		}
		return rc;
	default:
		return -ENOTSUP;
	}
}
#endif /* CONFIG_PM_DEVICE */

#ifdef CONFIG_ADXL345_TRIGGER

#define ADXL345_CFG_IRQ(inst)									   \
	COND_CODE_1(DT_INST_NODE_HAS_PROP(inst, int1_gpios),					   \
		(										   \
			.interrupt = GPIO_DT_SPEC_INST_GET(inst, int1_gpios),			   \
			.route_to_int2 = false,							   \
		),										   \
		(										   \
			.interrupt = GPIO_DT_SPEC_INST_GET(inst, int2_gpios),			   \
			.route_to_int2 = true,							   \
		))

#else
#define ADXL345_CFG_IRQ(inst)
#endif /* CONFIG_ADXL345_TRIGGER */

#define ADXL345_RTIO_SPI_DEFINE(inst)								   \
	COND_CODE_1(CONFIG_SPI_RTIO,								   \
			(SPI_DT_IODEV_DEFINE(adxl345_iodev_##inst, DT_DRV_INST(inst),		   \
			SPI_WORD_SET(8) | SPI_TRANSFER_MSB |					   \
			SPI_MODE_CPOL | SPI_MODE_CPHA);),					   \
			())

#define ADXL345_RTIO_I2C_DEFINE(inst)								   \
	COND_CODE_1(CONFIG_I2C_RTIO,								   \
			(I2C_DT_IODEV_DEFINE(adxl345_iodev_##inst, DT_DRV_INST(inst));),	   \
			())

	/** RTIO SQE/CQE pool size depends on the fifo-watermark because we
	 * can't just burst-read all the fifo data at once. Datasheet specifies
	 * we need to get one frame at a time (through the Data registers),
	 * therefore, we set all the sequence at once to properly pull each
	 * frame, and then end up calling the completion event so the
	 * application receives it).
	 */
#define ADXL345_RTIO_DEFINE(inst)								   \
	/* Conditionally include SPI and/or I2C parts based on their presence */		   \
	COND_CODE_1(DT_INST_ON_BUS(inst, spi),							   \
				(ADXL345_RTIO_SPI_DEFINE(inst)),				   \
				())								   \
	COND_CODE_1(DT_INST_ON_BUS(inst, i2c),							   \
				(ADXL345_RTIO_I2C_DEFINE(inst)),				   \
				())								   \
	RTIO_DEFINE(adxl345_rtio_ctx_##inst,							   \
		    2 * DT_INST_PROP(inst, fifo_watermark) + 2,					   \
		    2 * DT_INST_PROP(inst, fifo_watermark) + 2);

#define ADXL345_CONFIG(inst)									   \
		.odr = DT_INST_PROP(inst, odr),							   \
		.range = DT_INST_PROP(inst, range),						   \
		.fifo_config.fifo_mode = ADXL345_FIFO_STREAMED,					   \
		.fifo_config.fifo_trigger = ADXL345_INT2,					   \
		.fifo_config.fifo_samples = DT_INST_PROP_OR(inst, fifo_watermark, 0),

#define ADXL345_CONFIG_SPI(inst)								   \
	{											   \
		.bus = {.spi = SPI_DT_SPEC_INST_GET(inst,					   \
						    SPI_WORD_SET(8) |				   \
						    SPI_TRANSFER_MSB |				   \
						    SPI_MODE_CPOL |				   \
						    SPI_MODE_CPHA)},				   \
		.bus_is_ready = adxl345_bus_is_ready_spi,					   \
		.reg_access = adxl345_reg_access_spi,						   \
		.bus_type = ADXL345_BUS_SPI,							   \
		ADXL345_CONFIG(inst)								   \
		COND_CODE_1(UTIL_OR(DT_INST_NODE_HAS_PROP(inst, int1_gpios),			   \
				    DT_INST_NODE_HAS_PROP(inst, int2_gpios)),			   \
		(ADXL345_CFG_IRQ(inst)), ())							   \
	}

#define ADXL345_CONFIG_I2C(inst)								   \
	{											   \
		.bus = {.i2c = I2C_DT_SPEC_INST_GET(inst)},					   \
		.bus_is_ready = adxl345_bus_is_ready_i2c,					   \
		.reg_access = adxl345_reg_access_i2c,						   \
		.bus_type = ADXL345_BUS_I2C,							   \
		ADXL345_CONFIG(inst)								   \
		COND_CODE_1(UTIL_OR(DT_INST_NODE_HAS_PROP(inst, int1_gpios),			   \
				    DT_INST_NODE_HAS_PROP(inst, int2_gpios)),			   \
		(ADXL345_CFG_IRQ(inst)), ())							   \
	}

#define ADXL345_DEFINE(inst)									   \
												   \
	BUILD_ASSERT(!IS_ENABLED(CONFIG_ADXL345_STREAM) ||					   \
		     DT_INST_NODE_HAS_PROP(inst, fifo_watermark),				   \
		     "Streaming requires fifo-watermark property. Please set it in the"		   \
		     "device-tree node properties");						   \
												   \
	IF_ENABLED(CONFIG_ADXL345_STREAM, (ADXL345_RTIO_DEFINE(inst)));				   \
	static struct adxl345_dev_data adxl345_data_##inst = {					   \
	IF_ENABLED(CONFIG_ADXL345_STREAM, (.rtio_ctx = &adxl345_rtio_ctx_##inst,		   \
				.iodev = &adxl345_iodev_##inst,))				   \
	};											   \
	static const struct adxl345_dev_config adxl345_config_##inst =				   \
		COND_CODE_1(DT_INST_ON_BUS(inst, spi), (ADXL345_CONFIG_SPI(inst)),		   \
			    (ADXL345_CONFIG_I2C(inst)));					   \
												   \
	PM_DEVICE_DT_INST_DEFINE(inst, adxl345_pm_action);					   \
	SENSOR_DEVICE_DT_INST_DEFINE(inst, adxl345_init, PM_DEVICE_DT_INST_GET(inst),		   \
			      &adxl345_data_##inst, &adxl345_config_##inst, POST_KERNEL,	   \
			      CONFIG_SENSOR_INIT_PRIORITY, &adxl345_api_funcs);

DT_INST_FOREACH_STATUS_OKAY(ADXL345_DEFINE)
