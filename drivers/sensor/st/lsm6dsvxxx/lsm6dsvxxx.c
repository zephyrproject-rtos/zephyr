/* ST Microelectronics LSM6DSVXXX family IMU sensor
 *
 * Copyright (c) 2025 STMicroelectronics
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Datasheet:
 * https://www.st.com/resource/en/datasheet/lsm6dsv320x.pdf
 */

#include <zephyr/drivers/sensor.h>
#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/init.h>
#include <string.h>
#include <zephyr/sys/__assert.h>
#include <zephyr/logging/log.h>

#include "lsm6dsvxxx.h"
#include "lsm6dsvxxx_rtio.h"

#if DT_HAS_COMPAT_STATUS_OKAY(st_lsm6dsv320x)
#include "lsm6dsv320x.h"
#endif

#if DT_HAS_COMPAT_STATUS_OKAY(st_lsm6dsv80x)
#include "lsm6dsv80x.h"
#endif

#if DT_HAS_COMPAT_STATUS_OKAY(st_ism6hg256x)
#include "ism6hg256x.h"
#endif

#if DT_HAS_COMPAT_STATUS_OKAY(st_lsm6dsk320x)
#include "lsm6dsk320x.h"
#endif

#if DT_HAS_COMPAT_STATUS_OKAY(st_ism6hgk256x)
#include "ism6hgk256x.h"
#endif

LOG_MODULE_REGISTER(LSM6DSVXXX, CONFIG_SENSOR_LOG_LEVEL);

static int lsm6dsvxxx_accel_config(const struct device *dev,
				enum sensor_channel chan,
				enum sensor_attribute attr,
				const struct sensor_value *val)
{
	const struct lsm6dsvxxx_config *cfg = dev->config;

	switch (attr) {
	case SENSOR_ATTR_FULL_SCALE:
		return cfg->chip_api->accel_fs_set(dev, sensor_ms2_to_g(val));
	case SENSOR_ATTR_SAMPLING_FREQUENCY:
		return cfg->chip_api->accel_odr_set(dev, val->val1);
	case SENSOR_ATTR_CONFIGURATION:
		return cfg->chip_api->accel_mode_set(dev, val->val1);
	default:
		LOG_DBG("Accel attribute not supported.");
		return -ENOTSUP;
	}

	return 0;
}

static int lsm6dsvxxx_gyro_config(const struct device *dev,
			       enum sensor_channel chan,
			       enum sensor_attribute attr,
			       const struct sensor_value *val)
{
	const struct lsm6dsvxxx_config *cfg = dev->config;

	switch (attr) {
	case SENSOR_ATTR_FULL_SCALE:
		return cfg->chip_api->gyro_fs_set(dev, sensor_rad_to_degrees(val));
	case SENSOR_ATTR_SAMPLING_FREQUENCY:
		return cfg->chip_api->gyro_odr_set(dev, val->val1);
	case SENSOR_ATTR_CONFIGURATION:
		return cfg->chip_api->gyro_mode_set(dev, val->val1);
	default:
		LOG_DBG("Gyro attribute not supported.");
		return -ENOTSUP;
	}

	return 0;
}

static int lsm6dsvxxx_attr_set(const struct device *dev,
			    enum sensor_channel chan,
			    enum sensor_attribute attr,
			    const struct sensor_value *val)
{
	switch (chan) {
	case SENSOR_CHAN_ACCEL_XYZ:
		return lsm6dsvxxx_accel_config(dev, chan, attr, val);
	case SENSOR_CHAN_GYRO_XYZ:
		return lsm6dsvxxx_gyro_config(dev, chan, attr, val);
#ifdef CONFIG_LSM6DSVXXX_STREAM
	case SENSOR_CHAN_GBIAS_XYZ:
		return lsm6dsvxxx_gbias_config(dev, chan, attr, val);
#endif /* CONFIG_LSM6DSVXXX_STREAM */
	default:
		LOG_WRN("attr_set() not supported on this channel.");
		return -ENOTSUP;
	}

	return 0;
}

static int lsm6dsvxxx_accel_get_config(const struct device *dev,
				       enum sensor_channel chan,
				       enum sensor_attribute attr,
				       struct sensor_value *val)
{
	const struct lsm6dsvxxx_config *cfg = dev->config;

	switch (attr) {
	case SENSOR_ATTR_CONFIGURATION:
		return cfg->chip_api->accel_mode_get(dev, &val->val1);
	default:
		LOG_DBG("Accel attribute not supported.");
		return -ENOTSUP;
	}

	return 0;
}

static int lsm6dsvxxx_gyro_get_config(const struct device *dev,
				      enum sensor_channel chan,
				      enum sensor_attribute attr,
				      struct sensor_value *val)
{
	const struct lsm6dsvxxx_config *cfg = dev->config;

	switch (attr) {
	case SENSOR_ATTR_CONFIGURATION:
		return cfg->chip_api->gyro_mode_get(dev, &val->val1);
	default:
		LOG_DBG("Gyro attribute not supported.");
		return -ENOTSUP;
	}

	return 0;
}

static int lsm6dsvxxx_attr_get(const struct device *dev, enum sensor_channel chan,
			       enum sensor_attribute attr, struct sensor_value *val)
{
	switch (chan) {
	case SENSOR_CHAN_ACCEL_XYZ:
		return lsm6dsvxxx_accel_get_config(dev, chan, attr, val);
	case SENSOR_CHAN_GYRO_XYZ:
		return lsm6dsvxxx_gyro_get_config(dev, chan, attr, val);
#ifdef CONFIG_LSM6DSVXXX_STREAM
	case SENSOR_CHAN_GBIAS_XYZ:
		return lsm6dsvxxx_gbias_get_config(dev, chan, attr, val);
#endif /* CONFIG_LSM6DSVXXX_STREAM */
	default:
		LOG_WRN("attr_get() not supported on this channel.");
		return -ENOTSUP;
	}

	return 0;
}

static void lsm6dsvxxx_polling_drive(const struct device *dev);

static void lsm6dsvxxx_polling_complete(const struct device *dev,
				       struct rtio_iodev_sqe *request, int result)
{
	struct lsm6dsvxxx_data *data = dev->data;
	struct lsm6dsvxxx_polling *p = &data->polling;
	k_spinlock_key_t key;

	if (result == 0 && rtio_iodev_sqe_is_canceled(request)) {
		result = -ECANCELED;
	}

	/*
	 * Inline completion only publishes its result. Runner ownership
	 * prevents starting another chain before the helper returns.
	 */
	key = k_spin_lock(&p->lock);
	p->result = result;
	p->done = true;
	k_spin_unlock(&p->lock, key);

	lsm6dsvxxx_polling_drive(dev);
}

static void lsm6dsvxxx_one_shot_complete_cb(struct rtio *ctx,
					    const struct rtio_sqe *sqe,
					    int result, void *arg)
{
	const struct device *dev = arg;
	struct rtio_iodev_sqe *request = sqe->userdata;
	int queued_result = rtio_flush_completion_queue(ctx);

	lsm6dsvxxx_polling_complete(dev, request,
				    result < 0 ? result : queued_result);
}

static void lsm6dsvxxx_submit_one_shot(const struct device *dev, struct rtio_iodev_sqe *iodev_sqe)
{
	const struct lsm6dsvxxx_config *config = dev->config;
	const struct sensor_read_config *cfg = iodev_sqe->sqe.iodev->data;
	const struct sensor_chan_spec *const channels = cfg->channels;
	const size_t num_channels = cfg->count;
	uint32_t min_buf_len = sizeof(struct lsm6dsvxxx_rtio_data);
	uint64_t cycles;
	int rc = 0;
	uint8_t *buf;
	uint32_t buf_len;
	struct lsm6dsvxxx_rtio_data *edata;
	struct lsm6dsvxxx_data *data = dev->data;
	struct rtio_regs_list regs_list[3];
	struct rtio_regs regs;

	if (rtio_iodev_sqe_is_canceled(iodev_sqe)) {
		lsm6dsvxxx_polling_complete(dev, iodev_sqe, -ECANCELED);
		return;
	}

	/* Get the buffer for the frame, it may be allocated dynamically by the rtio context */
	rc = rtio_sqe_rx_buf(iodev_sqe, min_buf_len, min_buf_len, &buf, &buf_len);
	if (rc != 0) {
		LOG_ERR("Failed to get a read buffer of size %u bytes", min_buf_len);
		lsm6dsvxxx_polling_complete(dev, iodev_sqe, rc);
		return;
	}

	edata = (struct lsm6dsvxxx_rtio_data *)buf;

	edata->has_accel = 0;
	edata->has_gyro = 0;
	edata->has_temp = 0;

	rc = sensor_clock_get_cycles(&cycles);
	if (rc != 0) {
		LOG_ERR("Failed to get sensor clock cycles");
		lsm6dsvxxx_polling_complete(dev, iodev_sqe, rc);
		return;
	}

	edata->header.cfg = config;
	edata->header.is_fifo = false;
	edata->header.accel_fs = data->accel_fs;
	edata->header.gyro_fs = data->gyro_fs;
	edata->header.timestamp = sensor_clock_cycles_to_ns(cycles);

	regs.rtio_regs_list = regs_list;
	regs.rtio_regs_num = 0;

	for (int i = 0; i < num_channels; i++) {
		switch (channels[i].chan_type) {
		case SENSOR_CHAN_ACCEL_X:
		case SENSOR_CHAN_ACCEL_Y:
		case SENSOR_CHAN_ACCEL_Z:
		case SENSOR_CHAN_ACCEL_XYZ:
			if (edata->has_accel) {
				break;
			}
			edata->has_accel = 1;

			/*
			 * Read LSM6DSVXXX_OUTX_L_A register where accelerometer
			 * data is available.
			 *
			 * STMEMSC API equivalent code:
			 *
			 *   int16_t accel_raw[6];
			 *
			 *   lsm6dsvxxx_acceleration_raw_get(&dev_ctx, accel_raw);
			 */
			regs_list[regs.rtio_regs_num].reg_addr =
				lsm6dsvxxx_bus_reg(data->bus_type, data->out_xl);
			regs_list[regs.rtio_regs_num].bufp = (uint8_t *)edata->accel;
			regs_list[regs.rtio_regs_num].len = 6;
			regs.rtio_regs_num++;
			break;

		case SENSOR_CHAN_GYRO_X:
		case SENSOR_CHAN_GYRO_Y:
		case SENSOR_CHAN_GYRO_Z:
		case SENSOR_CHAN_GYRO_XYZ:
			if (edata->has_gyro) {
				break;
			}
			edata->has_gyro = 1;

			/*
			 * Read LSM6DSVXXX_OUTX_L_G register where gyroscope
			 * data is available.
			 *
			 * STMEMSC API equivalent code:
			 *
			 *   int16_t gyro_raw[6];
			 *
			 *   lsm6dsvxxx_angular_rate_raw_get(&dev_ctx, gyro_raw);
			 */
			regs_list[regs.rtio_regs_num].reg_addr =
				lsm6dsvxxx_bus_reg(data->bus_type, data->out_gy);
			regs_list[regs.rtio_regs_num].bufp = (uint8_t *)edata->gyro;
			regs_list[regs.rtio_regs_num].len = 6;
			regs.rtio_regs_num++;
			break;

#if defined(CONFIG_LSM6DSVXXX_ENABLE_TEMP)
		case SENSOR_CHAN_DIE_TEMP:
			if (edata->has_temp) {
				break;
			}
			edata->has_temp = 1;

			/*
			 * Read LSM6DSVXX0X_OUT_TEMP_L register where temperature
			 * data is available.
			 *
			 * STMEMSC API equivalent code:
			 *
			 *   int16_t val;
			 *
			 *   lsm6dsvxxx_temperature_raw_get(&dev_ctx, &val);
			 */
			regs_list[regs.rtio_regs_num].reg_addr =
				lsm6dsvxxx_bus_reg(data->bus_type, data->out_tp);
			regs_list[regs.rtio_regs_num].bufp = (uint8_t *)&edata->temp;
			regs_list[regs.rtio_regs_num].len = 2;
			regs.rtio_regs_num++;
			break;
#endif

		default:
			continue;
		}
	}

	if (regs.rtio_regs_num == 0) {
		lsm6dsvxxx_polling_complete(dev, iodev_sqe, -EIO);
		return;
	}

	/*
	 * Prepare rtio enabled bus to read all requested registers in a single
	 * chain, so that lsm6dsvxxx_one_shot_complete_cb callback is invoked
	 * exactly once when the whole transaction is complete.
	 */
	/*
	 * The runner is the sole polling producer of the private context.
	 * Preflight avoids the helper completing the Sensor SQE directly
	 * on allocation failure, which would bypass queue advancement.
	 */
	if (rtio_sqe_acquirable(data->rtio_ctx) < 2U * regs.rtio_regs_num + 1U) {
		lsm6dsvxxx_polling_complete(dev, iodev_sqe, -ENOMEM);
		return;
	}

	rtio_read_regs_async(data->rtio_ctx, data->iodev, data->bus_type, &regs, iodev_sqe,
			     dev, lsm6dsvxxx_one_shot_complete_cb);
}

/*
 * Service polling requests iteratively, including immediate failures.
 * Bus operations and Sensor SQE completion are always outside the lock.
 */
static void lsm6dsvxxx_polling_drive(const struct device *dev)
{
	struct lsm6dsvxxx_data *data = dev->data;
	struct lsm6dsvxxx_polling *p = &data->polling;
	struct rtio_iodev_sqe *request;
	struct mpsc_node *node;
	k_spinlock_key_t key;
	int result;

	key = k_spin_lock(&p->lock);
	if (p->driving) {
		k_spin_unlock(&p->lock, key);
		return;
	}
	p->driving = true;

	for (;;) {
		if (p->active != NULL) {
			if (!p->done) {
				/* The asynchronous bus callback will resume the runner. */
				p->driving = false;
				k_spin_unlock(&p->lock, key);
				return;
			}

			request = p->active;
			result = p->result;
			p->active = NULL;
			p->done = false;
			k_spin_unlock(&p->lock, key);

			/*
			 * Keep driving set during notification. A reentrant sensor
			 * submit enqueues work without recursively starting it.
			 * Do not access request after completion.
			 */
			if (result == 0) {
				rtio_iodev_sqe_ok(request, 0);
			} else {
				rtio_iodev_sqe_err(request, result);
			}

			key = k_spin_lock(&p->lock);
			continue;
		}

		node = mpsc_pop(&p->queue);
		if (node == NULL) {
			/*
			 * Enqueue uses this same lock, so releasing ownership
			 * after observing an empty queue cannot lose a wakeup.
			 */
			p->driving = false;
			k_spin_unlock(&p->lock, key);
			return;
		}

		request = CONTAINER_OF(node, struct rtio_iodev_sqe, q);
		p->active = request;
		p->done = false;
		p->result = 0;
		k_spin_unlock(&p->lock, key);

		lsm6dsvxxx_submit_one_shot(dev, request);

		/* Inspect device state only; the helper may have completed inline. */
		key = k_spin_lock(&p->lock);
	}
}

static void lsm6dsvxxx_enqueue_polling(const struct device *dev,
				      struct rtio_iodev_sqe *request)
{
	struct lsm6dsvxxx_data *data = dev->data;
	struct lsm6dsvxxx_polling *p = &data->polling;
	k_spinlock_key_t key;

	if (data->rtio_ctx == NULL || data->iodev == NULL ||
	    (request->sqe.flags & RTIO_SQE_MULTISHOT) != 0) {
		rtio_iodev_sqe_err(request, -ENOTSUP);
		return;
	}

	key = k_spin_lock(&p->lock);
	mpsc_push(&p->queue, &request->q);
	k_spin_unlock(&p->lock, key);

	lsm6dsvxxx_polling_drive(dev);
}

void lsm6dsvxxx_submit(const struct device *dev, struct rtio_iodev_sqe *iodev_sqe)
{
	const struct sensor_read_config *cfg = iodev_sqe->sqe.iodev->data;

	if (!cfg->is_streaming) {
		lsm6dsvxxx_enqueue_polling(dev, iodev_sqe);
	} else if (IS_ENABLED(CONFIG_LSM6DSVXXX_STREAM)) {
		lsm6dsvxxx_submit_stream(dev, iodev_sqe);
	} else {
		rtio_iodev_sqe_err(iodev_sqe, -ENOTSUP);
	}
}

static DEVICE_API(sensor, lsm6dsvxxx_driver_api) = {
	.attr_set = lsm6dsvxxx_attr_set,
	.attr_get = lsm6dsvxxx_attr_get,
#ifdef CONFIG_SENSOR_ASYNC_API
	.get_decoder = lsm6dsvxxx_get_decoder,
	.submit = lsm6dsvxxx_submit,
#endif
};

static int lsm6dsvxxx_init(const struct device *dev)
{
	const struct lsm6dsvxxx_config *cfg = dev->config;
	struct lsm6dsvxxx_data *data = dev->data;

	mpsc_init(&data->polling.queue);

	LOG_INF("Initialize device %s", dev->name);
	data->dev = dev;

	if (cfg->chip_api->init_chip(dev) < 0) {
		LOG_DBG("failed to initialize chip");
		return -EIO;
	}

#ifdef CONFIG_LSM6DSVXXX_TRIGGER
	if (cfg->trig_enabled && (lsm6dsvxxx_init_interrupt(dev) < 0)) {
		LOG_ERR("Failed to initialize interrupt.");
		return -EIO;
	}
#endif

	return 0;
}

#if defined(CONFIG_PM_DEVICE)
static int lsm6dsvxxx_pm_action(const struct device *dev, enum pm_device_action action)
{
	const struct lsm6dsvxxx_config *cfg = dev->config;

	return cfg->chip_api->pm_action(dev, action);
}
#endif /* CONFIG_PM_DEVICE */

/*
 * Device creation macro, shared by LSM6DSVXXX_DEFINE_SPI() and
 * LSM6DSVXXX_DEFINE_I2C().
 */

/* clang-format off */

#define LSM6DSVXXX_DEVICE_INIT(inst, prefix)							\
	PM_DEVICE_DT_INST_DEFINE(inst, lsm6dsvxxx_pm_action);					\
	SENSOR_DEVICE_DT_INST_DEFINE(inst, lsm6dsvxxx_init, PM_DEVICE_DT_INST_GET(inst),	\
				     &prefix##_data_##inst, &prefix##_config_##inst,		\
				     POST_KERNEL, CONFIG_SENSOR_INIT_PRIORITY,			\
				     &lsm6dsvxxx_driver_api);

#ifdef CONFIG_LSM6DSVXXX_TRIGGER
#define LSM6DSVXXX_CFG_IRQ(inst)					\
	.trig_enabled = true,						\
	.int1_gpio = GPIO_DT_SPEC_INST_GET_OR(inst, int1_gpios, { 0 }),	\
	.int2_gpio = GPIO_DT_SPEC_INST_GET_OR(inst, int2_gpios, { 0 }),	\
	.drdy_pulsed = DT_INST_PROP(inst, drdy_pulsed),                 \
	.drdy_pin = DT_INST_PROP(inst, drdy_pin)
#else
#define LSM6DSVXXX_CFG_IRQ(inst)
#endif /* CONFIG_LSM6DSVXXX_TRIGGER */

#define LSM6DSVXXX_CONFIG_COMMON(inst, prefix)					\
	.chip_api = &prefix##_chip_api,						\
	.accel_bit_shift = prefix##_accel_bit_shift,				\
	.temp_sensitivity = (DT_NODE_HAS_COMPAT(DT_DRV_INST(inst), st_lsm6dsk320x) || DT_NODE_HAS_COMPAT(DT_DRV_INST(inst), st_ism6hgk256x)) ? 256 : 355, \
	.accel_scaler = prefix##_accel_scaler,					\
	.accel_odr = DT_INST_PROP(inst, accel_odr),				\
	IF_ENABLED(DT_INST_NODE_HAS_PROP(inst, accel_hg_odr),			\
		(.accel_hg_odr = DT_INST_PROP(inst, accel_hg_odr),))		\
	.accel_range = DT_INST_ENUM_IDX(inst, accel_range),			\
	.gyro_odr = DT_INST_PROP(inst, gyro_odr),				\
	.gyro_range = DT_INST_PROP(inst, gyro_range),				\
										\
	IF_ENABLED(CONFIG_LSM6DSVXXX_STREAM,					\
		   (.fifo_wtm = DT_INST_PROP(inst, fifo_watermark),		\
		    .accel_batch  = DT_INST_PROP(inst, accel_fifo_batch_rate),	\
		    .gyro_batch  = DT_INST_PROP(inst, gyro_fifo_batch_rate),	\
		    .sflp_odr  = DT_INST_PROP(inst, sflp_odr),			\
		    .sflp_fifo_en  = DT_INST_PROP(inst, sflp_fifo_enable),	\
		    .temp_batch  = DT_INST_PROP(inst, temp_fifo_batch_rate),))	\
										\
	IF_ENABLED(UTIL_OR(DT_INST_NODE_HAS_PROP(inst, int1_gpios),		\
			   DT_INST_NODE_HAS_PROP(inst, int2_gpios)),		\
		   (LSM6DSVXXX_CFG_IRQ(inst)))

/* RTIO sqe/cqe queue size */
#define LSM6DSVXXX_RTIO_SQE_POLL_SIZE  12
#define LSM6DSVXXX_RTIO_CQE_POLL_SIZE  12

/*
 * Instantiation macros used when a device is on a SPI bus.
 */

#define LSM6DSVXXX_SPI_OP  (SPI_WORD_SET(8) |				\
			 SPI_OP_MODE_CONTROLLER |			\
			 SPI_MODE_CPOL |				\
			 SPI_MODE_CPHA)					\

#define LSM6DSVXXX_SPI_RTIO_DEFINE(inst, prefix)			\
	SPI_DT_IODEV_DEFINE(prefix##_iodev_##inst,			\
		DT_DRV_INST(inst), LSM6DSVXXX_SPI_OP);			\
	RTIO_DEFINE(prefix##_rtio_ctx_##inst,				\
			LSM6DSVXXX_RTIO_SQE_POLL_SIZE,			\
			LSM6DSVXXX_RTIO_CQE_POLL_SIZE);


#define LSM6DSVXXX_CONFIG_SPI(inst, prefix)				\
	{								\
		STMEMSC_CTX_SPI(&prefix##_config_##inst.stmemsc_cfg),	\
		.stmemsc_cfg = {					\
			.spi = SPI_DT_SPEC_INST_GET(inst,		\
					   LSM6DSVXXX_SPI_OP),		\
		},							\
									\
		LSM6DSVXXX_CONFIG_COMMON(inst, prefix)			\
	}

#define LSM6DSVXXX_DEFINE_SPI(inst, prefix)				\
	IF_ENABLED(CONFIG_SPI_RTIO,					\
		   (LSM6DSVXXX_SPI_RTIO_DEFINE(inst, prefix)));		\
	static struct lsm6dsvxxx_data prefix##_data_##inst =	{	\
		IF_ENABLED(CONFIG_SPI_RTIO,				\
			(.rtio_ctx = &prefix##_rtio_ctx_##inst,		\
			 .iodev = &prefix##_iodev_##inst,		\
			 .bus_type = RTIO_BUS_SPI,))			\
	};								\
	static const struct lsm6dsvxxx_config prefix##_config_##inst =	\
		LSM6DSVXXX_CONFIG_SPI(inst, prefix);

/*
 * Instantiation macros used when a device is on an I2C bus.
 */

#define LSM6DSVXXX_I2C_RTIO_DEFINE(inst, prefix)			\
	I2C_DT_IODEV_DEFINE(prefix##_iodev_##inst, DT_DRV_INST(inst));	\
	RTIO_DEFINE(prefix##_rtio_ctx_##inst,				\
			LSM6DSVXXX_RTIO_SQE_POLL_SIZE,			\
			LSM6DSVXXX_RTIO_CQE_POLL_SIZE);

#define LSM6DSVXXX_CONFIG_I2C(inst, prefix)				\
	{								\
		STMEMSC_CTX_I2C(&prefix##_config_##inst.stmemsc_cfg),	\
		.stmemsc_cfg = {					\
			.i2c = I2C_DT_SPEC_INST_GET(inst),		\
		},							\
		LSM6DSVXXX_CONFIG_COMMON(inst, prefix)			\
	}

#define LSM6DSVXXX_DEFINE_I2C(inst, prefix)				\
	IF_ENABLED(CONFIG_I2C_RTIO,					\
		   (LSM6DSVXXX_I2C_RTIO_DEFINE(inst, prefix)));		\
	static struct lsm6dsvxxx_data prefix##_data_##inst =	{	\
		IF_ENABLED(CONFIG_I2C_RTIO,				\
			(.rtio_ctx = &prefix##_rtio_ctx_##inst,		\
			 .iodev = &prefix##_iodev_##inst,		\
			 .bus_type = RTIO_BUS_I2C,))			\
	};								\
	static const struct lsm6dsvxxx_config prefix##_config_##inst =	\
		LSM6DSVXXX_CONFIG_I2C(inst, prefix);

/*
 * Instantiation macros used when a device is on an I3C bus.
 */

#define LSM6DSVXXX_I3C_RTIO_DEFINE(inst, prefix)				\
	I3C_DT_IODEV_DEFINE(prefix##_i3c_iodev_##inst, DT_DRV_INST(inst));	\
	RTIO_DEFINE(prefix##_rtio_ctx_##inst,					\
			LSM6DSVXXX_RTIO_SQE_POLL_SIZE,				\
			LSM6DSVXXX_RTIO_CQE_POLL_SIZE);

#define LSM6DSVXXX_CONFIG_I3C(inst, prefix)						\
	{										\
		STMEMSC_CTX_I3C(&prefix##_config_##inst.stmemsc_cfg),			\
		.stmemsc_cfg = {							\
			.i3c = &prefix##_data_##inst.i3c_dev,				\
		},									\
		.i3c.bus = DEVICE_DT_GET(DT_INST_BUS(inst)),				\
		.i3c.dev_id = I3C_DEVICE_ID_DT_INST(inst),				\
		IF_ENABLED(CONFIG_LSM6DSVXXX_TRIGGER,					\
			  (.int_en_i3c = DT_INST_PROP(inst, int_en_i3c),		\
			   .bus_act_sel = DT_INST_ENUM_IDX(inst, bus_act_sel_us),))	\
		LSM6DSVXXX_CONFIG_COMMON(inst, prefix)					\
	}

#define LSM6DSVXXX_DEFINE_I3C(inst, prefix)				\
	IF_ENABLED(CONFIG_I3C_RTIO,					\
		   (LSM6DSVXXX_I3C_RTIO_DEFINE(inst, prefix)));		\
	static struct lsm6dsvxxx_data prefix##_data_##inst = {		\
		IF_ENABLED(CONFIG_I3C_RTIO,				\
			(.rtio_ctx = &prefix##_rtio_ctx_##inst,		\
			 .iodev = &prefix##_i3c_iodev_##inst,		\
			 .bus_type = RTIO_BUS_I3C,))			\
	};								\
	static const struct lsm6dsvxxx_config prefix##_config_##inst =	\
		LSM6DSVXXX_CONFIG_I3C(inst, prefix);

#define LSM6DSVXXX_DEFINE_I3C_OR_I2C(inst, prefix)			\
	COND_CODE_0(DT_INST_PROP_BY_IDX(inst, reg, 1),			\
		    (LSM6DSVXXX_DEFINE_I2C(inst, prefix)),		\
		    (LSM6DSVXXX_DEFINE_I3C(inst, prefix)))

/*
 * Main instantiation macro. Use of COND_CODE_1() selects the right
 * bus-specific macro at preprocessor time.
 */

#define LSM6DSVXXX_DEFINE(inst, prefix)						\
	COND_CODE_1(DT_INST_ON_BUS(inst, spi),					\
		(LSM6DSVXXX_DEFINE_SPI(inst, prefix)),				\
		(COND_CODE_1(DT_INST_ON_BUS(inst, i3c),				\
			     (LSM6DSVXXX_DEFINE_I3C_OR_I2C(inst, prefix)),	\
			     (LSM6DSVXXX_DEFINE_I2C(inst, prefix)))));		\
	LSM6DSVXXX_DEVICE_INIT(inst, prefix)

/* clang-format on */

#define DT_DRV_COMPAT st_lsm6dsv320x
DT_INST_FOREACH_STATUS_OKAY_VARGS(LSM6DSVXXX_DEFINE, DT_DRV_COMPAT)
#undef DT_DRV_COMPAT

#define DT_DRV_COMPAT st_lsm6dsv80x
DT_INST_FOREACH_STATUS_OKAY_VARGS(LSM6DSVXXX_DEFINE, DT_DRV_COMPAT)
#undef DT_DRV_COMPAT

#define DT_DRV_COMPAT st_ism6hg256x
DT_INST_FOREACH_STATUS_OKAY_VARGS(LSM6DSVXXX_DEFINE, DT_DRV_COMPAT)
#undef DT_DRV_COMPAT

#define DT_DRV_COMPAT st_lsm6dsk320x
DT_INST_FOREACH_STATUS_OKAY_VARGS(LSM6DSVXXX_DEFINE, DT_DRV_COMPAT)
#undef DT_DRV_COMPAT

#define DT_DRV_COMPAT st_ism6hgk256x
DT_INST_FOREACH_STATUS_OKAY_VARGS(LSM6DSVXXX_DEFINE, DT_DRV_COMPAT)
#undef DT_DRV_COMPAT
