/* ST Microelectronics LPS2XDF pressure and temperature sensor
 *
 * Copyright (c) 2023 STMicroelectronics
 * Copyright (c) 2023 PHYTEC Messtechnik GmbH
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Datasheet:
 * https://www.st.com/resource/en/datasheet/ilps22qs.pdf
 * https://www.st.com/resource/en/datasheet/lps22df.pdf
 * https://www.st.com/resource/en/datasheet/lps28df.pdf
 */

#include <zephyr/drivers/sensor.h>
#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/init.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/__assert.h>
#include <zephyr/logging/log.h>
#include <zephyr/pm/device.h>

#include "lps2xdf.h"

#if DT_HAS_COMPAT_STATUS_OKAY(st_ilps22qs)
#include "ilps22qs.h"
#endif

#if DT_HAS_COMPAT_STATUS_OKAY(st_lps22df)
#include "lps22df.h"
#endif

#if DT_HAS_COMPAT_STATUS_OKAY(st_lps28dfw)
#include "lps28dfw.h"
#endif

LOG_MODULE_REGISTER(LPS2XDF, CONFIG_SENSOR_LOG_LEVEL);

static const uint16_t lps2xdf_map[] = {0, 1, 4, 10, 25, 50, 75, 100, 200};

static int lps2xdf_odr_set(const struct device *dev, uint16_t freq)
{
	int odr;
	const struct lps2xdf_config *const cfg = dev->config;
	const struct lps2xdf_chip_api *chip_api = cfg->chip_api;
	struct lps2xdf_data *data = dev->data;

	for (odr = 0; odr < ARRAY_SIZE(lps2xdf_map); odr++) {
		if (freq == lps2xdf_map[odr]) {
			break;
		}
	}

	if (odr == ARRAY_SIZE(lps2xdf_map)) {
		LOG_DBG("bad frequency");
		return -EINVAL;
	}

	if (chip_api->mode_set_odr_raw(dev, odr)) {
		LOG_DBG("failed to set sampling rate");
		return -EIO;
	}

	/* Store odr for PM resume */
	data->odr = odr;

	return 0;
}

#ifdef CONFIG_LPS2XDF_STREAM
static int lps2xdf_watermark_set(const struct device *dev,
				enum sensor_channel chan,
				const struct sensor_value *val)
{
	const struct lps2xdf_config *cfg = dev->config;
	struct lps2xdf_data *data = dev->data;
	struct lps2xdf_async *a = &data->async;


	/*
	 * Streaming is enabled build-wide, but support depends on
	 * the individual device's bus, interrupt and chip capabilities.
	 */
	if (cfg->rtio_ctx == NULL || cfg->iodev == NULL ||
	    ON_I3C_BUS(cfg) || !cfg->trig_enabled ||
	    !gpio_is_ready_dt(&cfg->gpio_int)) {
		return -ENOTSUP;
	}

	if (!cfg->fifo_supported) {
		return -ENOTSUP;
	}

	if (chan != SENSOR_CHAN_ALL && chan != SENSOR_CHAN_PRESS) {
		return -ENOTSUP;
	}
	if (val->val2 != 0 || val->val1 < 1 || val->val1 > 127) {
		return -EINVAL;
	}

	/*
	 * Reserve the device while changing the runtime watermark.
	 * Update only the runtime setting; hardware is configured at stream start.
	 */
	if (!atomic_cas(&a->request_state, LPS2XDF_REQUEST_IDLE,
			LPS2XDF_REQUEST_CONFIG)) {
		return -EBUSY;
	}

	if (atomic_get(&a->submit_busy)) {
		atomic_set(&a->request_state, LPS2XDF_REQUEST_IDLE);
		return -EBUSY;
	}

	a->stream.watermark = (uint8_t)val->val1;
	atomic_set(&a->request_state, LPS2XDF_REQUEST_IDLE);

	return 0;
}
#endif

static int lps2xdf_attr_set(const struct device *dev, enum sensor_channel chan,
			    enum sensor_attribute attr, const struct sensor_value *val)
{
#ifdef CONFIG_LPS2XDF_STREAM
	if (attr == SENSOR_ATTR_FIFO_WATERMARK) {
		return lps2xdf_watermark_set(dev, chan, val);
	}
	if (atomic_get(&((struct lps2xdf_data *)dev->data)->async.stream.active)) {
		return -EBUSY;
	}
#endif
	if (chan != SENSOR_CHAN_ALL) {
		LOG_WRN("attr_set() not supported on this channel.");
		return -ENOTSUP;
	}

	switch (attr) {
	case SENSOR_ATTR_SAMPLING_FREQUENCY:
		return lps2xdf_odr_set(dev, val->val1);
	default:
		LOG_DBG("operation not supported.");
		return -ENOTSUP;
	}

	return 0;
}

static inline void lps2xdf_press_convert(const struct device *dev,
					 struct sensor_value *val,
					 int32_t raw_val)
{
	const struct lps2xdf_config *const cfg = dev->config;
	int32_t press_tmp = raw_val >> 8; /* raw value is left aligned (24 msb) */
	int divider, factor;

	/* Pressure sensitivity is:
	 * - 4096 LSB/hPa for Full-Scale of 260 - 1260 hPa:
	 * - 2048 LSB/hPa for Full-Scale of 260 - 4060 hPa:
	 * Also convert hPa into kPa
	 */
	if (cfg->fs == 0) {
		divider = 40960;
		/* For the decimal part use (3125 / 128) as a factor instead of
		 * (1000000 / 40960) to avoid int32 overflow
		 */
		factor = 3125;
	} else {
		divider = 20480;
		factor = 6250;
	}
	val->val1 = press_tmp / divider;
	val->val2 = (press_tmp % divider) * factor / 128;
}


static inline void lps2xdf_temp_convert(struct sensor_value *val, int16_t raw_val)
{
	/* Temperature sensitivity is 100 LSB/deg C */
	val->val1 = raw_val / 100;
	val->val2 = ((int32_t)raw_val % 100) * 10000;
}

static int lps2xdf_channel_get(const struct device *dev, enum sensor_channel chan,
			       struct sensor_value *val)
{
	struct lps2xdf_data *data = dev->data;

	if (chan == SENSOR_CHAN_PRESS) {
		lps2xdf_press_convert(dev, val, data->sample_press);
	} else if (chan == SENSOR_CHAN_AMBIENT_TEMP) {
		lps2xdf_temp_convert(val, data->sample_temp);
	} else {
		return -ENOTSUP;
	}

	return 0;
}

static int lps2xdf_sample_fetch(const struct device *dev, enum sensor_channel chan)
{
	const struct lps2xdf_config *const cfg = dev->config;
	const struct lps2xdf_chip_api *chip_api = cfg->chip_api;

#ifdef CONFIG_LPS2XDF_STREAM
	if (atomic_get(&((struct lps2xdf_data *)dev->data)->async.stream.active)) {
		return -EBUSY;
	}
#endif

	__ASSERT_NO_MSG(chan == SENSOR_CHAN_PRESS || chan == SENSOR_CHAN_ALL);

	return chip_api->sample_fetch(dev, chan);
}

static DEVICE_API(sensor, lps2xdf_driver_api) __unused = {
#ifdef CONFIG_SENSOR_ASYNC_API
	.submit = lps2xdf_submit,
	.get_decoder = lps2xdf_get_decoder,
#endif
	.attr_set = lps2xdf_attr_set,
	.sample_fetch = lps2xdf_sample_fetch,
	.channel_get = lps2xdf_channel_get,
#if CONFIG_LPS2XDF_TRIGGER
	.trigger_set = lps2xdf_trigger_set,
#endif
};

/*
 * Keep the generic Read & Decode path for instances without a native
 * RTIO backend. Its encoded data requires the default sensor decoder.
 */
static DEVICE_API(sensor, lps2xdf_fallback_driver_api) __unused = {
	.attr_set = lps2xdf_attr_set,
	.sample_fetch = lps2xdf_sample_fetch,
	.channel_get = lps2xdf_channel_get,
#if CONFIG_LPS2XDF_TRIGGER
	.trigger_set = lps2xdf_trigger_set,
#endif
};

static int lps2xdf_pm_control(const struct device *dev, enum pm_device_action action)
{
	const struct lps2xdf_config *const cfg = dev->config;
	const struct lps2xdf_chip_api *chip_api = cfg->chip_api;
	struct lps2xdf_data *data = dev->data;

#ifdef CONFIG_LPS2XDF_STREAM
	if (atomic_get(&data->async.stream.active)) {
		return -EBUSY;
	}
#endif

	switch (action) {
	case PM_DEVICE_ACTION_SUSPEND:
		/* Set ODR to 0 (power-down mode) */
		return chip_api->mode_set_odr_raw(dev, 0);
	case PM_DEVICE_ACTION_RESUME:
		/* Restore previous ODR */
		return chip_api->mode_set_odr_raw(dev, data->odr);
	case PM_DEVICE_ACTION_TURN_OFF:
		break;
	case PM_DEVICE_ACTION_TURN_ON:
		return chip_api->power_on(dev);
	default:
		return -ENOTSUP;
	}

	return 0;
}

static int lps2xdf_init(const struct device *dev)
{
#ifdef CONFIG_SENSOR_ASYNC_API
	int ret = pm_device_driver_init(dev, lps2xdf_pm_control);

	if (ret != 0) {
		return ret;
	}
	return lps2xdf_async_init(dev);
#else
	return pm_device_driver_init(dev, lps2xdf_pm_control);
#endif
}

#ifdef CONFIG_LPS2XDF_TRIGGER
#define LPS2XDF_CFG_IRQ(inst)                                                  \
	.trig_enabled = true,                                                  \
	.gpio_int = GPIO_DT_SPEC_INST_GET(inst, drdy_gpios),                   \
	.drdy_pulsed = DT_INST_PROP(inst, drdy_pulsed)
#else
#define LPS2XDF_CFG_IRQ(inst)
#endif /* CONFIG_LPS2XDF_TRIGGER */

#ifdef CONFIG_LPS2XDF_STREAM
#define LPS2XDF_FIFO_SUPPORTED(inst)                                       \
	((DT_NODE_HAS_COMPAT(DT_DRV_INST(inst), st_lps22df) &&              \
	  (DT_INST_ON_BUS(inst, i2c) || DT_INST_ON_BUS(inst, spi))) ||      \
	 (DT_NODE_HAS_COMPAT(DT_DRV_INST(inst), st_lps28dfw) &&             \
	  DT_INST_ON_BUS(inst, i2c)))
#endif

#define LPS2XDF_CONFIG_COMMON(inst, name)                                      \
	IF_ENABLED(CONFIG_LPS2XDF_STREAM,                                      \
		   (.fifo_supported = LPS2XDF_FIFO_SUPPORTED(inst),             \
		    .fifo_watermark =                                          \
			DT_INST_PROP_OR(inst, fifo_watermark, 32),))             \
	.odr = DT_INST_PROP(inst, odr),                                        \
	.lpf = DT_INST_PROP(inst, lpf),                                        \
	.avg = DT_INST_PROP(inst, avg),                                        \
	.chip_api = &name##_chip_api,                                          \
	IF_ENABLED(DT_INST_NODE_HAS_PROP(inst, fs),                            \
		   (.fs = DT_INST_PROP(inst, fs),))                            \
	IF_ENABLED(DT_INST_NODE_HAS_PROP(inst, drdy_gpios),                    \
		   (LPS2XDF_CFG_IRQ(inst)))

#define LPS2XDF_SPI_OPERATION (SPI_WORD_SET(8) | SPI_OP_MODE_CONTROLLER |      \
			       SPI_MODE_CPOL | SPI_MODE_CPHA)

#ifdef CONFIG_SENSOR_ASYNC_API
#ifdef CONFIG_LPS2XDF_STREAM
/* Eight FIFO chunks plus callback, with one preceding callback still live. */
#define LPS2XDF_RTIO_SQ_SIZE 18
#define LPS2XDF_RTIO_CQ_SIZE 16
#else
#define LPS2XDF_RTIO_SQ_SIZE 6
#define LPS2XDF_RTIO_CQ_SIZE 4
#endif

#define LPS2XDF_RTIO_SPI_DEFINE(inst, name)                                  \
	SPI_DT_IODEV_DEFINE(lps2xdf_iodev_##name##_##inst,                   \
			   DT_DRV_INST(inst), LPS2XDF_SPI_OPERATION);       \
	RTIO_DEFINE(lps2xdf_rtio_##name##_##inst,                             \
		    LPS2XDF_RTIO_SQ_SIZE, LPS2XDF_RTIO_CQ_SIZE);

#define LPS2XDF_RTIO_I2C_DEFINE(inst, name)                                  \
	I2C_DT_IODEV_DEFINE(lps2xdf_iodev_##name##_##inst,                   \
			   DT_DRV_INST(inst));                             \
	RTIO_DEFINE(lps2xdf_rtio_##name##_##inst,                             \
		    LPS2XDF_RTIO_SQ_SIZE, LPS2XDF_RTIO_CQ_SIZE);

#define LPS2XDF_RTIO_DEFINE(inst, name)                                      \
	COND_CODE_1(DT_INST_ON_BUS(inst, spi),                              \
		    (LPS2XDF_RTIO_SPI_DEFINE(inst, name)),                  \
		    (COND_CODE_1(DT_INST_ON_BUS(inst, i2c),                 \
				 (LPS2XDF_RTIO_I2C_DEFINE(inst, name)), ())))

#define LPS2XDF_RTIO_CFG(inst, name, bus)                                    \
	.rtio_ctx = &lps2xdf_rtio_##name##_##inst,                               \
	.iodev = &lps2xdf_iodev_##name##_##inst,                             \
	.bus_type = bus,
#else
#define LPS2XDF_RTIO_DEFINE(inst, name)
#define LPS2XDF_RTIO_CFG(inst, name, bus)
#endif

#define LPS2XDF_CONFIG_SPI(inst, name)                                         \
{                                                                              \
	IF_ENABLED(DT_INST_ON_BUS(inst, spi),                                  \
		  (LPS2XDF_RTIO_CFG(inst, name, RTIO_BUS_SPI)))                \
	STMEMSC_CTX_SPI(&lps2xdf_config_##name##_##inst.stmemsc_cfg),          \
	.stmemsc_cfg = {                                                       \
		.spi = SPI_DT_SPEC_INST_GET(inst, LPS2XDF_SPI_OPERATION),      \
	},                                                                     \
	LPS2XDF_CONFIG_COMMON(inst, name)                                      \
}

#define LPS2XDF_CONFIG_I2C(inst, name)                                         \
{                                                                              \
	IF_ENABLED(DT_INST_ON_BUS(inst, i2c),                                  \
		   (LPS2XDF_RTIO_CFG(inst, name, RTIO_BUS_I2C)))                \
	STMEMSC_CTX_I2C(&lps2xdf_config_##name##_##inst.stmemsc_cfg),          \
	.stmemsc_cfg = {                                                       \
		.i2c = I2C_DT_SPEC_INST_GET(inst),                             \
	},                                                                     \
	LPS2XDF_CONFIG_COMMON(inst, name)                                      \
}

#define LPS2XDF_CONFIG_I3C(inst, name)                                         \
{                                                                              \
	STMEMSC_CTX_I3C(&lps2xdf_config_##name##_##inst.stmemsc_cfg),          \
	.stmemsc_cfg = {                                                       \
		.i3c = &lps2xdf_data_##name##_##inst.i3c_dev,                  \
	},                                                                     \
	.i3c.bus = DEVICE_DT_GET(DT_INST_BUS(inst)),                           \
	.i3c.dev_id = I3C_DEVICE_ID_DT_INST(inst),                             \
	LPS2XDF_CONFIG_COMMON(inst, name)                                      \
}

#define LPS2XDF_CONFIG_I3C_OR_I2C(inst, name)                                  \
	COND_CODE_0(DT_INST_PROP_BY_IDX(inst, reg, 1),                         \
		    (LPS2XDF_CONFIG_I2C(inst, name)),                          \
		    (LPS2XDF_CONFIG_I3C(inst, name)))

#ifdef CONFIG_SENSOR_ASYNC_API
#define LPS2XDF_DRIVER_API(inst)                                      \
	COND_CODE_1(DT_INST_ON_BUS(inst, spi),                         \
		    (&lps2xdf_driver_api),                            \
		    (COND_CODE_1(DT_INST_ON_BUS(inst, i2c),            \
				 (&lps2xdf_driver_api),               \
				 (&lps2xdf_fallback_driver_api))))
#else
#define LPS2XDF_DRIVER_API(inst) (&lps2xdf_fallback_driver_api)
#endif

#define LPS2XDF_DEFINE(inst, name)                                                           \
	LPS2XDF_RTIO_DEFINE(inst, name)                                                     \
	static struct lps2xdf_data lps2xdf_data_##name##_##inst;                             \
	static const struct lps2xdf_config lps2xdf_config_##name##_##inst = COND_CODE_1(     \
		DT_INST_ON_BUS(inst, spi),                                                   \
		(LPS2XDF_CONFIG_SPI(inst, name)),                                            \
		(COND_CODE_1(DT_INST_ON_BUS(inst, i3c),                                      \
			     (LPS2XDF_CONFIG_I3C_OR_I2C(inst, name)),                        \
			     (LPS2XDF_CONFIG_I2C(inst, name)))));                            \
											     \
	PM_DEVICE_DT_INST_DEFINE(inst, lps2xdf_pm_control);                                  \
	SENSOR_DEVICE_DT_INST_DEFINE(inst, lps2xdf_init,                                     \
				     PM_DEVICE_DT_INST_GET(inst),                            \
				     &lps2xdf_data_##name##_##inst,                          \
				     &lps2xdf_config_##name##_##inst, POST_KERNEL,           \
				     CONFIG_SENSOR_INIT_PRIORITY, LPS2XDF_DRIVER_API(inst));

#define DT_DRV_COMPAT st_ilps22qs
DT_INST_FOREACH_STATUS_OKAY_VARGS(LPS2XDF_DEFINE, DT_DRV_COMPAT)
#undef DT_DRV_COMPAT

#define DT_DRV_COMPAT st_lps22df
DT_INST_FOREACH_STATUS_OKAY_VARGS(LPS2XDF_DEFINE, DT_DRV_COMPAT)
#undef DT_DRV_COMPAT

#define DT_DRV_COMPAT st_lps28dfw
DT_INST_FOREACH_STATUS_OKAY_VARGS(LPS2XDF_DEFINE, DT_DRV_COMPAT)
#undef DT_DRV_COMPAT
