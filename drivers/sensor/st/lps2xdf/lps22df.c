/* ST Microelectronics LPS22DF pressure and temperature sensor
 *
 * Copyright (c) 2023 STMicroelectronics
 * Copyright (c) 2023 PHYTEC Messtechnik GmbH
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "lps2xdf.h"
#include "lps22df.h"
#include <zephyr/logging/log.h>

LOG_MODULE_DECLARE(LPS2XDF, CONFIG_SENSOR_LOG_LEVEL);

static inline int lps22df_mode_set_odr_raw(const struct device *dev, uint8_t odr)
{
	const struct lps2xdf_config *const cfg = dev->config;
	stmdev_ctx_t *ctx = (stmdev_ctx_t *)&cfg->ctx;
	lps22df_md_t md;

	md.odr = odr;
	md.avg = cfg->avg;
	md.lpf = cfg->lpf;

	return lps22df_mode_set(ctx, &md);
}

static int lps22df_sample_fetch(const struct device *dev, enum sensor_channel chan)
{
	struct lps2xdf_data *data = dev->data;
	const struct lps2xdf_config *const cfg = dev->config;
	stmdev_ctx_t *ctx = (stmdev_ctx_t *)&cfg->ctx;
	lps22df_data_t raw_data;

	if (lps22df_data_get(ctx, &raw_data) < 0) {
		LOG_DBG("Failed to read sample");
		return -EIO;
	}

	data->sample_press = raw_data.pressure.raw;
	data->sample_temp = raw_data.heat.raw;
	LOG_DBG("Raw press data %d, Raw temp data %d",
		data->sample_press, data->sample_temp);

	return 0;
}

#ifdef CONFIG_LPS2XDF_TRIGGER
/**
 * lps22df_config_interrupt - config the interrupt mode
 */
static int lps22df_config_interrupt(const struct device *dev)
{
	const struct lps2xdf_config *const cfg = dev->config;
	stmdev_ctx_t *ctx = (stmdev_ctx_t *)&cfg->ctx;
	lps22df_int_mode_t mode;

	if (lps22df_interrupt_mode_get(ctx, &mode) < 0) {
		return -EIO;
	}

	mode.drdy_latched = ~cfg->drdy_pulsed;

	return lps22df_interrupt_mode_set(ctx, &mode);
}

/**
 * lps22df_handle_interrupt - handle the drdy event
 * read data and call handler if registered any
 */
static void lps22df_handle_interrupt(const struct device *dev)
{
	int ret;
	struct lps2xdf_data *lps22df = dev->data;
	const struct lps2xdf_config *cfg = dev->config;
	stmdev_ctx_t *ctx = (stmdev_ctx_t *)&cfg->ctx;
	lps22df_all_sources_t status;

	if (lps22df_all_sources_get(ctx, &status) < 0) {
		LOG_DBG("failed reading status reg");
		goto exit;
	}

	if (status.drdy_pres == 0) {
		goto exit; /* spurious interrupt */
	}

	if (lps22df->handler_drdy != NULL) {
		lps22df->handler_drdy(dev, lps22df->data_ready_trigger);
	}

	if (ON_I3C_BUS(cfg)) {
		/*
		 * I3C IBI does not rely on GPIO.
		 * So no need to enable GPIO pin for interrupt trigger.
		 */
		return;
	}

exit:
	ret = gpio_pin_interrupt_configure_dt(&cfg->gpio_int,
					      GPIO_INT_EDGE_TO_ACTIVE);
	if (ret < 0) {
		LOG_ERR("%s: Not able to configure pin_int", dev->name);
	}
}

/**
 * lps22df_enable_int - enable selected int pin to generate interrupt
 */
static int lps22df_enable_int(const struct device *dev, int enable)
{
	const struct lps2xdf_config * const cfg = dev->config;
	stmdev_ctx_t *ctx = (stmdev_ctx_t *)&cfg->ctx;
	lps22df_pin_int_route_t int_route;

	/* set interrupt */
	lps22df_pin_int_route_get(ctx, &int_route);
	int_route.drdy_pres = enable;
	return lps22df_pin_int_route_set(ctx, &int_route);
}

/**
 * lps22df_trigger_set - link external trigger to event data ready
 */
static int lps22df_trigger_set(const struct device *dev,
			  const struct sensor_trigger *trig,
			  sensor_trigger_handler_t handler)
{
	struct lps2xdf_data *lps22df = dev->data;
	const struct lps2xdf_config * const cfg = dev->config;
	stmdev_ctx_t *ctx = (stmdev_ctx_t *)&cfg->ctx;
	lps22df_data_t raw_data;

	if (trig->chan != SENSOR_CHAN_ALL) {
		LOG_WRN("trigger set not supported on this channel.");
		return -ENOTSUP;
	}

	lps22df->handler_drdy = handler;
	lps22df->data_ready_trigger = trig;
	if (handler) {
		/* dummy read: re-trigger interrupt */
		if (lps22df_data_get(ctx, &raw_data) < 0) {
			LOG_DBG("Failed to read sample");
			return -EIO;
		}
		return lps22df_enable_int(dev, 1);
	} else {
		return lps22df_enable_int(dev, 0);
	}

	return -ENOTSUP;
}
#endif /* CONFIG_LPS2XDF_TRIGGER */

#if defined(CONFIG_LPS2XDF_STREAM) && \
	(DT_HAS_COMPAT_ON_BUS_STATUS_OKAY(st_lps22df, i2c) || \
	 DT_HAS_COMPAT_ON_BUS_STATUS_OKAY(st_lps22df, spi))
static int lps22df_stream_pin_route_set(const struct device *dev,
				      enum lps2xdf_irq_route selection)
{
	const struct lps2xdf_config *cfg = dev->config;
	const stmdev_ctx_t *ctx = &cfg->ctx;
	lps22df_pin_int_route_t route;
	lps22df_ctrl_reg4_t ctrl_reg4;
	int ret;

	if (selection != LPS2XDF_IRQ_ROUTE_NONE &&
	    selection != LPS2XDF_IRQ_ROUTE_FIFO_WATERMARK &&
	    selection != LPS2XDF_IRQ_ROUTE_DRDY) {
		return -EINVAL;
	}

	ret = lps22df_pin_int_route_get(ctx, &route);
	if (ret != 0) {
		return ret;
	}

	/* Select one acquisition source, preserving other register settings. */
	route.drdy_pres = 0;
	route.fifo_th = 0;
	route.fifo_ovr = 0;
	route.fifo_full = 0;

	switch (selection) {
	case LPS2XDF_IRQ_ROUTE_NONE:
		break;
	case LPS2XDF_IRQ_ROUTE_FIFO_WATERMARK:
		route.fifo_th = 1;
		break;
	case LPS2XDF_IRQ_ROUTE_DRDY:
		route.drdy_pres = 1;
		break;
	default:
		return -EINVAL;
	}

	ret = lps22df_pin_int_route_set(ctx, &route);
	if (ret != 0) {
		return ret;
	}
	/*
	 * The supplied HAL route setter does not update int_en.
	 * Complete the configuration through the STMEMSC backend.
	 */
	ret = lps22df_read_reg(ctx, LPS22DF_CTRL_REG4,
			      (uint8_t *)&ctrl_reg4, 1);
	if (ret != 0) {
		return ret;
	}
	ctrl_reg4.int_en = selection == LPS2XDF_IRQ_ROUTE_FIFO_WATERMARK;
	return lps22df_write_reg(ctx, LPS22DF_CTRL_REG4,
				(uint8_t *)&ctrl_reg4, 1);
}

static int lps22df_stream_fifo_configure(const struct device *dev,
				       uint8_t watermark, bool enable)
{
	const struct lps2xdf_config *cfg = dev->config;
	const stmdev_ctx_t *ctx = &cfg->ctx;
	lps22df_fifo_ctrl_t fifo_ctrl;
	int ret;

	if (enable && (watermark == 0 || watermark > 127)) {
		return -EINVAL;
	}

	ret = lps22df_fifo_mode_set(ctx, LPS22DF_BYPASS);
	if (ret != 0) {
		return ret;
	}
	/*
	 * The supplied HAL stop-on-watermark setter compares its pointer
	 * argument instead of the event value. Use the STMEMSC backend.
	 */
	ret = lps22df_read_reg(ctx, LPS22DF_FIFO_CTRL,
			      (uint8_t *)&fifo_ctrl, 1);
	if (ret != 0) {
		return ret;
	}
	fifo_ctrl.stop_on_wtm = 0;
	ret = lps22df_write_reg(ctx, LPS22DF_FIFO_CTRL,
			       (uint8_t *)&fifo_ctrl, 1);
	if (ret != 0) {
		return ret;
	}
	if (!enable) {
		return 0;
	}

	ret = lps22df_fifo_watermark_set(ctx, watermark);
	if (ret != 0) {
		return ret;
	}
	return lps22df_fifo_mode_set(ctx, LPS22DF_STREAM);
}

static int lps22df_stream_drdy_latched_set(const struct device *dev)
{
	const struct lps2xdf_config *cfg = dev->config;
	const stmdev_ctx_t *ctx = &cfg->ctx;
	lps22df_int_mode_t mode;
	int ret;

	ret = lps22df_interrupt_mode_get(ctx, &mode);
	if (ret != 0) {
		return ret;
	}
	mode.drdy_latched = 1;
	return lps22df_interrupt_mode_set(ctx, &mode);
}
#endif /* CONFIG_LPS2XDF_STREAM */

static int st_lps22df_init(const struct device *dev)
{
	const struct lps2xdf_config *const cfg = dev->config;
	stmdev_ctx_t *ctx = (stmdev_ctx_t *)&cfg->ctx;
	lps22df_id_t id;
	lps22df_stat_t status;
	uint8_t tries = 10;
	int ret;

#if DT_HAS_COMPAT_ON_BUS_STATUS_OKAY(st_lps22df, i3c)
	if (cfg->i3c.bus != NULL) {
		struct lps2xdf_data *data = dev->data;
		/*
		 * Need to grab the pointer to the I3C device descriptor
		 * before we can talk to the sensor.
		 */
		data->i3c_dev = i3c_device_find(cfg->i3c.bus, &cfg->i3c.dev_id);
		if (data->i3c_dev == NULL) {
			LOG_ERR("Cannot find I3C device descriptor");
			return -ENODEV;
		}
	}
#endif

	if (lps22df_id_get(ctx, &id) < 0) {
		LOG_ERR("%s: Not able to read dev id", dev->name);
		return -EIO;
	}

	if (id.whoami != LPS22DF_ID) {
		LOG_ERR("%s: Invalid chip ID 0x%02x", dev->name, id.whoami);
		return -EIO;
	}

	LOG_DBG("%s: chip id 0x%x", dev->name, id.whoami);

	/* Restore default configuration */
	if (lps22df_init_set(ctx, LPS22DF_RESET) < 0) {
		LOG_ERR("%s: Not able to reset device", dev->name);
		return -EIO;
	}

	do {
		if (!--tries) {
			LOG_DBG("sw reset timed out");
			return -ETIMEDOUT;
		}
		k_usleep(LPS2XDF_SWRESET_WAIT_TIME_US);

		if (lps22df_status_get(ctx, &status) < 0) {
			return -EIO;
		}
	} while (status.sw_reset);

	/* Set bdu and if_inc recommended for driver usage */
	if (lps22df_init_set(ctx, LPS22DF_DRV_RDY) < 0) {
		LOG_ERR("%s: Not able to set device to ready state", dev->name);
		return -EIO;
	}

	if (ON_I3C_BUS(cfg)) {
		lps22df_bus_mode_t bus_mode;

		/* Select bus interface */
		lps22df_bus_mode_get(ctx, &bus_mode);
		bus_mode.filter = LPS22DF_FILTER_AUTO;
		bus_mode.interface = LPS22DF_SEL_BY_HW;
		lps22df_bus_mode_set(ctx, &bus_mode);
	}

	/* set sensor default odr */
	LOG_DBG("%s: odr: %d", dev->name, cfg->odr);
	ret = lps22df_mode_set_odr_raw(dev, cfg->odr);
	if (ret < 0) {
		LOG_ERR("%s: Failed to set odr %d", dev->name, cfg->odr);
		return ret;
	}

	/* Store odr for PM resume */
	((struct lps2xdf_data *)dev->data)->odr = cfg->odr;

#ifdef CONFIG_LPS2XDF_TRIGGER
	if (cfg->trig_enabled) {
		if (lps2xdf_init_interrupt(dev, DEVICE_VARIANT_LPS22DF) < 0) {
			LOG_ERR("Failed to initialize interrupt.");
			return -EIO;
		}
	}
#endif

	return 0;
}

const struct lps2xdf_chip_api st_lps22df_chip_api = {
	.mode_set_odr_raw = lps22df_mode_set_odr_raw,
	.sample_fetch = lps22df_sample_fetch,
	.power_on = st_lps22df_init,
#if defined(CONFIG_LPS2XDF_STREAM) && \
	(DT_HAS_COMPAT_ON_BUS_STATUS_OKAY(st_lps22df, i2c) || \
	 DT_HAS_COMPAT_ON_BUS_STATUS_OKAY(st_lps22df, spi))
	.pin_route_set = lps22df_stream_pin_route_set,
	.fifo_configure = lps22df_stream_fifo_configure,
	.drdy_latched_set = lps22df_stream_drdy_latched_set,
#endif
#if CONFIG_LPS2XDF_TRIGGER
	.config_interrupt = lps22df_config_interrupt,
	.handle_interrupt = lps22df_handle_interrupt,
	.trigger_set = lps22df_trigger_set,
#endif
};
