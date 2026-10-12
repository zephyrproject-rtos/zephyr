/*
 * Copyright (c) 2026 Mahendra Sondagar <mahendra@dotcom.co.in>
 * Copyright (c) 2026 Parin Baudhanwala <parin.baudhanwala@dnkmail.in>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Data-ready (DRDY) trigger and RTIO streaming support of the STHS34PF80
 * driver.
 *
 * Supports interrupt-driven RTIO streaming via sensor_stream() as well as the
 * traditional sensor_trigger_set() callback path.
 */

#define DT_DRV_COMPAT st_sths34pf80

#include "sths34pf80.h"
#include "sths34pf80_rtio.h"
#include <errno.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/rtio/rtio.h>

LOG_MODULE_DECLARE(STHS34PF80, CONFIG_SENSOR_LOG_LEVEL);

static void sths34pf80_stream_stop_isr(struct sths34pf80_data *data, int err)
{
	const struct sths34pf80_config *cfg = data->dev->config;
	struct rtio_iodev_sqe *sqe = data->streaming_sqe;

	(void)gpio_pin_interrupt_configure_dt(&cfg->int_gpio, GPIO_INT_DISABLE);
	data->streaming_sqe = NULL;
	data->armed_sqe = NULL;
	atomic_clear(&data->busy);

	if (sqe != NULL) {
		if (err != 0) {
			rtio_iodev_sqe_err(sqe, err);
		} else {
			rtio_iodev_sqe_ok(sqe, 0);
		}
	}
}

static void sths34pf80_stream_irq_handler(struct sths34pf80_data *data)
{
	struct rtio_iodev_sqe *sqe = data->streaming_sqe;
	uint16_t want;
	int rc;

	if (sqe == NULL) {
		return;
	}

	/* A read already in flight completes (and re-arms) from its callback */
	if (!atomic_cas(&data->busy, 0, 1)) {
		return;
	}

	if (rtio_iodev_sqe_is_canceled(sqe)) {
		sths34pf80_stream_stop_isr(data, -ECANCELED);
		return;
	}

	want = (data->stream_opt == SENSOR_STREAM_DATA_INCLUDE) ? STHS34PF80_ALL_VALUES : 0U;

	rc = sths34pf80_async_read(data->dev, sqe, want, true);
	if (rc != 0) {
		sths34pf80_stream_stop_isr(data, rc);
	}
}

static void sths34pf80_work_handler(struct k_work *work)
{
	struct sths34pf80_data *data = CONTAINER_OF(work, struct sths34pf80_data, work);

	if (data->handler != NULL) {
		data->handler(data->dev, data->trig);
	}
}

static void sths34pf80_gpio_callback(const struct device *port, struct gpio_callback *cb,
				     uint32_t pins)
{
	struct sths34pf80_data *data = CONTAINER_OF(cb, struct sths34pf80_data, gpio_cb);

	ARG_UNUSED(port);
	ARG_UNUSED(pins);

	if (data->streaming_sqe != NULL) {
		sths34pf80_stream_irq_handler(data);
		return;
	}

	if (data->handler != NULL) {
		k_work_submit(&data->work);
	}
}

void sths34pf80_stream_submit(const struct device *dev, struct rtio_iodev_sqe *iodev_sqe)
{
	const struct sensor_read_config *cfg = iodev_sqe->sqe.iodev->data;
	const struct sths34pf80_config *dev_cfg = dev->config;
	stmdev_ctx_t *ctx = (stmdev_ctx_t *)&dev_cfg->ctx;
	struct sths34pf80_data *data = dev->data;
	int ret;

	if (dev_cfg->int_gpio.port == NULL) {
		rtio_iodev_sqe_err(iodev_sqe, -ENOTSUP);
		return;
	}

	/*
	 * Multishot resubmission of the stream that is already set up. This
	 * can run from the bus completion callback (interrupt context), so no
	 * bus access is allowed here: only re-attach the request and catch a
	 * sample that arrived while it was detached.
	 */
	if (data->armed_sqe == iodev_sqe) {
		data->streaming_sqe = iodev_sqe;
		atomic_clear(&data->busy);

		if (gpio_pin_get_dt(&dev_cfg->int_gpio) > 0) {
			sths34pf80_stream_irq_handler(data);
		}
		return;
	}

	if (cfg->count != 1 || cfg->triggers[0].trigger != SENSOR_TRIG_DATA_READY) {
		rtio_iodev_sqe_err(iodev_sqe, -ENOTSUP);
		return;
	}

	if (data->handler != NULL || data->streaming_sqe != NULL || data->armed_sqe != NULL) {
		rtio_iodev_sqe_err(iodev_sqe, -EBUSY);
		return;
	}

	/*
	 * First submission: one-time hardware setup (normal context).
	 * INCLUDE: frames carry data. NOP and DROP: frames carry only the
	 * trigger (the register read still clears DRDY).
	 */
	ret = gpio_pin_interrupt_configure_dt(&dev_cfg->int_gpio, GPIO_INT_DISABLE);
	if (ret != 0) {
		rtio_iodev_sqe_err(iodev_sqe, ret);
		return;
	}

	data->stream_opt = cfg->triggers[0].opt;
	atomic_clear(&data->busy);

	ret = sths34pf80_route_int_set(ctx, STHS34PF80_INT_DRDY);
	if (ret != 0) {
		LOG_ERR("Failed to route DRDY (%d)", ret);
		rtio_iodev_sqe_err(iodev_sqe, -EIO);
		return;
	}

	data->streaming_sqe = iodev_sqe;
	data->armed_sqe = iodev_sqe;

	ret = gpio_pin_interrupt_configure_dt(&dev_cfg->int_gpio, GPIO_INT_EDGE_TO_ACTIVE);
	if (ret != 0) {
		(void)sths34pf80_route_int_set(ctx, STHS34PF80_INT_HIZ);
		data->streaming_sqe = NULL;
		data->armed_sqe = NULL;
		rtio_iodev_sqe_err(iodev_sqe, ret);
		return;
	}

	/* Catch a sample that became ready while the interrupt was disarmed */
	if (gpio_pin_get_dt(&dev_cfg->int_gpio) > 0) {
		sths34pf80_stream_irq_handler(data);
	}
}

int sths34pf80_trigger_set(const struct device *dev, const struct sensor_trigger *trig,
			   sensor_trigger_handler_t handler)
{
	const struct sths34pf80_config *cfg = dev->config;
	stmdev_ctx_t *ctx = (stmdev_ctx_t *)&cfg->ctx;
	struct sths34pf80_data *data = dev->data;
	int ret;

	if (cfg->int_gpio.port == NULL) {
		return -ENOTSUP;
	}

	if (trig == NULL || trig->type != SENSOR_TRIG_DATA_READY) {
		return -ENOTSUP;
	}

	if (data->streaming_sqe != NULL || data->armed_sqe != NULL) {
		return -EBUSY;
	}

	/* Stop the interrupt while the handler is changed */
	ret = gpio_pin_interrupt_configure_dt(&cfg->int_gpio, GPIO_INT_DISABLE);
	if (ret != 0) {
		return ret;
	}

	data->handler = handler;
	data->trig = trig;

	/* Route DRDY (or nothing) to the INT pin */
	ret = sths34pf80_route_int_set(ctx,
				       handler != NULL ? STHS34PF80_INT_DRDY : STHS34PF80_INT_HIZ);
	if (ret != 0) {
		LOG_ERR("Failed to route DRDY (%d)", ret);
		return -EIO;
	}

	if (handler == NULL) {
		return 0;
	}

	ret = gpio_pin_interrupt_configure_dt(&cfg->int_gpio, GPIO_INT_EDGE_TO_ACTIVE);
	if (ret != 0) {
		return ret;
	}

	if (gpio_pin_get_dt(&cfg->int_gpio) > 0) {
		k_work_submit(&data->work);
	}

	return 0;
}

int sths34pf80_trigger_init(const struct device *dev)
{
	const struct sths34pf80_config *cfg = dev->config;
	struct sths34pf80_data *data = dev->data;
	int ret;

	data->dev = dev;
	k_work_init(&data->work, sths34pf80_work_handler);

	if (cfg->int_gpio.port == NULL) {
		return 0; /* "int-gpios" not in devicetree: polling only */
	}

	if (!gpio_is_ready_dt(&cfg->int_gpio)) {
		LOG_ERR("INT GPIO not ready");
		return -ENODEV;
	}

	ret = gpio_pin_configure_dt(&cfg->int_gpio, GPIO_INPUT);
	if (ret != 0) {
		return ret;
	}

	gpio_init_callback(&data->gpio_cb, sths34pf80_gpio_callback, BIT(cfg->int_gpio.pin));

	return gpio_add_callback(cfg->int_gpio.port, &data->gpio_cb);
}
