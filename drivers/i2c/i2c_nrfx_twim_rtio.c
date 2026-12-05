/*
 * Copyright (c) 2018, Nordic Semiconductor ASA
 * Copyright (c) 2024, Croxel Inc
 * Copyright (c) 2024, Embeint Inc
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/drivers/i2c.h>
#include <zephyr/drivers/i2c/rtio.h>
#include <zephyr/dt-bindings/i2c/i2c.h>
#include <zephyr/logging/log.h>
#include <zephyr/pm/device.h>
#include <zephyr/pm/device_runtime.h>
#include <zephyr/drivers/pinctrl.h>
#include <soc.h>
#include <nrfx_twim.h>
#include <zephyr/linker/devicetree_regions.h>
#include <zephyr/sys/atomic.h>

#include "i2c_nrfx_twim_common.h"

LOG_MODULE_REGISTER(i2c_nrfx_twim, CONFIG_I2C_LOG_LEVEL);

#define DT_DRV_COMPAT nordic_nrf_twim

struct i2c_nrfx_twim_rtio_config {
	struct i2c_nrfx_twim_common_config common;
	struct i2c_rtio *ctx;
};

struct i2c_nrfx_twim_rtio_data {
	nrfx_twim_t twim;
	uint8_t *user_rx_buf;
	uint16_t user_rx_buf_size;
	struct k_timer transfer_timer;
	atomic_t transfer_done_atom;
};

static void i2c_nrfx_twim_rtio_complete(const struct device *dev, int status);

static void i2c_nrfx_twim_rtio_sqe_signaled(struct rtio_iodev_sqe *iodev_sqe, void *userdata)
{
	const struct device *dev = userdata;

	(void)i2c_nrfx_twim_rtio_complete(dev, 0);
}

static void i2c_nrfx_twim_rtio_reset_transfer_done(const struct device *dev)
{
	struct i2c_nrfx_twim_rtio_data *data = dev->data;

	atomic_set(&data->transfer_done_atom, 0);
}

static bool i2c_nrfx_twim_rtio_take_transfer_done(const struct device *dev)
{
	struct i2c_nrfx_twim_rtio_data *data = dev->data;

	return atomic_cas(&data->transfer_done_atom, 0, 1);
}

static void i2c_nrfx_twim_rtio_start_transfer_timer(const struct device *dev)
{
	struct i2c_nrfx_twim_rtio_data *data = dev->data;

	k_timer_start(&data->transfer_timer, I2C_TRANSFER_TIMEOUT, K_FOREVER);
}

static void i2c_nrfx_twim_rtio_stop_transfer_timer(const struct device *dev)
{
	struct i2c_nrfx_twim_rtio_data *data = dev->data;

	k_timer_stop(&data->transfer_timer);
}

static bool i2c_nrfx_twim_rtio_start(const struct device *dev, int *status)
{
	const struct i2c_nrfx_twim_rtio_config *config = dev->config;
	struct i2c_nrfx_twim_rtio_data *data = dev->data;
	struct i2c_rtio *ctx = config->ctx;
	struct rtio_sqe *sqe = &ctx->txn_curr->sqe;
	struct i2c_dt_spec *dt_spec = sqe->iodev->data;
	struct rtio_iodev_sqe *iodev_sqe;
	int error;
	const uint8_t *buf;
	uint32_t buf_len;

	switch (sqe->op) {
	case RTIO_OP_RX:
	case RTIO_OP_TINY_TX:
	case RTIO_OP_TX:
		i2c_nrfx_twim_rtio_reset_transfer_done(dev);
		i2c_nrfx_twim_rtio_start_transfer_timer(dev);
	default:
		break;
	}

	switch (sqe->op) {
	case RTIO_OP_RX:
		if (!nrf_dma_accessible_check(&config->common.twim, sqe->rx.buf)) {
			if (sqe->rx.buf_len > config->common.msg_buf_size) {
				error = -ENOSPC;
				break;
			}

			/*
			 * We will copy the message buffer to the user RX buffer if RX operation
			 * completes successfully. The user_rx_buf != NULL indicates the current
			 * operation is an RX operation using the message buffer.
			 */
			data->user_rx_buf = sqe->rx.buf;
			data->user_rx_buf_size = sqe->rx.buf_len;

			error = i2c_nrfx_twim_msg_transfer(dev, I2C_MSG_READ | sqe->iodev_flags,
							   config->common.msg_buf,
							   data->user_rx_buf_size,
							   dt_spec->addr);
			if (error) {
				/* RX operation using the message buffer was not started */
				data->user_rx_buf = NULL;
			}
		} else {
			error = i2c_nrfx_twim_msg_transfer(dev, I2C_MSG_READ | sqe->iodev_flags,
							   sqe->rx.buf, sqe->rx.buf_len,
							   dt_spec->addr);
		}
		break;
	case RTIO_OP_TINY_TX:
	case RTIO_OP_TX:
		buf = sqe->op == RTIO_OP_TX ? sqe->tx.buf : sqe->tiny_tx.buf;
		buf_len = sqe->op == RTIO_OP_TX ? sqe->tx.buf_len : sqe->tiny_tx.buf_len;

		/* If buffer is not accessible by DMA, copy it into the internal driver buffer */
		if (!nrf_dma_accessible_check(&config->common.twim, buf)) {
			/* Validate buffer will fit */
			if (buf_len > config->common.msg_buf_size) {
				LOG_ERR("Need to use the internal driver "
					"buffer but its size is insufficient "
					"(%u > %u). "
					"Adjust the zephyr,concat-buf-size or "
					"zephyr,flash-buf-max-size property "
					"(the one with greater value) in the "
					"\"%s\"' node.",
					buf_len, config->common.msg_buf_size, dev->name);
				error = -ENOSPC;
				break;
			}

			memcpy(config->common.msg_buf, buf, buf_len);
			buf = config->common.msg_buf;
		}
		error = i2c_nrfx_twim_msg_transfer(dev, I2C_MSG_WRITE | sqe->iodev_flags,
						   (uint8_t *)buf, buf_len, dt_spec->addr);
		break;
	case RTIO_OP_I2C_CONFIGURE:
		*status = i2c_nrfx_twim_configure(dev, sqe->i2c_config);
		return false;
	case RTIO_OP_I2C_RECOVER:
		*status = i2c_nrfx_twim_recover_bus(dev);
		return false;
	case RTIO_OP_AWAIT:
		iodev_sqe = CONTAINER_OF(sqe, struct rtio_iodev_sqe, sqe);
		rtio_iodev_sqe_await_signal(iodev_sqe, i2c_nrfx_twim_rtio_sqe_signaled,
					    (void *)dev);
		*status = 0;
		return false;
	default:
		LOG_ERR("Invalid op code %d for submission %p\n", sqe->op, (void *)sqe);
		error = -EINVAL;
	}

	/* When reaching this point from the above switch case, an asynchronous operation
	 * is started only upon a successful status.
	 */
	if (error != 0) {
		switch (sqe->op) {
		case RTIO_OP_RX:
		case RTIO_OP_TINY_TX:
		case RTIO_OP_TX:
			i2c_nrfx_twim_rtio_stop_transfer_timer(dev);
		default:
			break;
		}

		*status = error;
		return false;
	}

	return true;
}

static void i2c_nrfx_twim_rtio_complete(const struct device *dev, int status)
{
	/** Finalize if there are no more pending xfers */
	const struct i2c_nrfx_twim_rtio_config *config = dev->config;
	bool async_started = false;

	if (i2c_rtio_complete(config->ctx, status)) {
		async_started = i2c_rtio_run_sync_start_async(dev, config->ctx,
							      i2c_nrfx_twim_rtio_start);
	}

	if (!async_started) {
		/* Release bus on completion */
		pm_device_runtime_put(dev);
	}
}

static int i2c_nrfx_twim_rtio_configure(const struct device *dev, uint32_t i2c_config)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct i2c_nrfx_twim_rtio_config *config = dev->config;
	struct i2c_rtio *ctx = config->ctx;

	return i2c_rtio_configure(ctx, i2c_config);
}

static int i2c_nrfx_twim_rtio_transfer(const struct device *dev, struct i2c_msg *msgs,
				       uint8_t num_msgs, uint16_t addr)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct i2c_nrfx_twim_rtio_config *config = dev->config;
	struct i2c_rtio *ctx = config->ctx;

	return i2c_rtio_transfer(ctx, msgs, num_msgs, addr);
}

static int i2c_nrfx_twim_rtio_recover_bus(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct i2c_nrfx_twim_rtio_config *config = dev->config;
	struct i2c_rtio *ctx = config->ctx;

	return i2c_rtio_recover(ctx);
}

static void i2c_nrfx_twim_rtio_submit(const struct device *dev, struct rtio_iodev_sqe *iodev_seq)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct i2c_nrfx_twim_rtio_config *config = dev->config;
	struct i2c_rtio *ctx = config->ctx;
	int ret;

	if (!i2c_rtio_submit(ctx, iodev_seq)) {
		return;
	}

	ret = pm_device_runtime_get(dev);
	if (ret < 0) {
		/* Flush pending transactions since we failed to get the device */
		while (i2c_rtio_complete(ctx, ret)) {
		}
		return;
	}

	if (!i2c_rtio_run_sync_start_async(dev, ctx, i2c_nrfx_twim_rtio_start)) {
		pm_device_runtime_put(dev);
	}
}

static void event_handler(nrfx_twim_event_t const *p_event, void *p_context)
{
	const struct device *dev = p_context;
	const struct i2c_nrfx_twim_rtio_config *config = dev->config;
	struct i2c_nrfx_twim_rtio_data *data = dev->data;
	int status = p_event->type == NRFX_TWIM_EVT_DONE ? 0 : -EIO;

	if (!i2c_nrfx_twim_rtio_take_transfer_done(dev)) {
		/* Timer timeout will end transfer */
		return;
	}

	i2c_nrfx_twim_rtio_stop_transfer_timer(dev);

	/* RX user buffer is only set if we are doing an RX operation using the message buffer */
	if (data->user_rx_buf != NULL) {
		/* Copy message buffer to user RX buffer if RX operation successful */
		if (status == 0) {
			memcpy(data->user_rx_buf, config->common.msg_buf, data->user_rx_buf_size);
		}

		data->user_rx_buf = NULL;
	}

	i2c_nrfx_twim_rtio_complete(dev, status);
}

static void transfer_timeout(struct k_timer *timer)
{
	const struct device *dev = k_timer_user_data_get(timer);
	struct i2c_nrfx_twim_rtio_data *data = dev->data;

	if (!i2c_nrfx_twim_rtio_take_transfer_done(dev)) {
		/* TWIM event handler will handle transfer done */
		return;
	}

	(void)i2c_nrfx_twim_recover_bus(dev);

	/* In case this is a failed RX operation using the message buffer */
	data->user_rx_buf = NULL;

	i2c_nrfx_twim_rtio_complete(dev, -ETIMEDOUT);
}

static DEVICE_API(i2c, i2c_nrfx_twim_driver_api) = {
	.configure = i2c_nrfx_twim_rtio_configure,
	.transfer = i2c_nrfx_twim_rtio_transfer,
	.recover_bus = i2c_nrfx_twim_rtio_recover_bus,
	.iodev_submit = i2c_nrfx_twim_rtio_submit,
};

static int i2c_nrfx_twim_rtio_init(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	const struct i2c_nrfx_twim_rtio_config *config = dev->config;
	struct i2c_nrfx_twim_rtio_data *data = dev->data;

	i2c_rtio_init(config->ctx, dev);
	k_timer_init(&data->transfer_timer, transfer_timeout, NULL);
	k_timer_user_data_set(&data->transfer_timer, (void *)dev);
	return i2c_nrfx_twim_common_init(dev);
}

#ifdef CONFIG_DEVICE_DEINIT_SUPPORT
static int i2c_nrfx_twim_rtio_deinit(const struct device *dev)
{
	DEVICE_DT_INST_ASSUME_ANY(dev);

	return i2c_nrfx_twim_common_deinit(dev);
}
#endif

#define MSG_BUF_HAS_MEMORY_REGIONS(inst) DT_INST_NODE_HAS_PROP(inst, memory_regions)

#define MSG_BUF_LINKER_REGION_NAME(inst) \
	LINKER_DT_NODE_REGION_NAME(DT_INST_PHANDLE(inst, memory_regions))

#define MSG_BUF_ATTR_SECTION(inst) \
	__attribute__((__section__(MSG_BUF_LINKER_REGION_NAME(inst))))

#define MSG_BUF_ATTR(inst)			  \
	COND_CODE_1(				  \
		MSG_BUF_HAS_MEMORY_REGIONS(inst), \
		(MSG_BUF_ATTR_SECTION(inst)),	  \
		()				  \
	)

#define MSG_BUF_SYM(inst) \
	CONCAT(twim_, inst, _msg_buf)

#define MSG_BUF_DEFINE(inst) \
	static uint8_t MSG_BUF_SYM(inst)[MSG_BUF_SIZE(inst)] MSG_BUF_ATTR(inst)

#define I2C_NRFX_TWIM_RTIO_DEVICE(inst)								\
	NRF_DT_CHECK_NODE_HAS_PINCTRL_SLEEP(DT_DRV_INST(inst));					\
	NRF_DT_CHECK_NODE_HAS_REQUIRED_MEMORY_REGIONS(DT_DRV_INST(inst));			\
	BUILD_ASSERT(I2C_FREQUENCY(inst) != I2C_NRFX_TWIM_INVALID_FREQUENCY,			\
		     "Wrong I2C " #inst " frequency setting in dts");				\
	static struct i2c_nrfx_twim_rtio_data twim_##inst##z_data = {				\
		.twim =										\
			{									\
				.p_twim = (NRF_TWIM_Type *)DT_INST_REG_ADDR(inst),		\
			},									\
	};											\
	NRF_DT_INST_IRQ_DIRECT_DEFINE(								\
		inst,										\
		nrfx_twim_irq_handler,								\
		&CONCAT(twim_, inst, z_data.twim)						\
	)											\
	static void pre_init##inst(void)							\
	{											\
		twim_##inst##z_data.twim.p_twim = (NRF_TWIM_Type *)DT_INST_REG_ADDR(inst);	\
		NRF_DT_INST_IRQ_CONNECT(							\
			inst,									\
			nrfx_twim_irq_handler,							\
			&CONCAT(twim_, inst, z_data.twim)					\
		)										\
	}											\
	IF_ENABLED(USES_MSG_BUF(inst), (MSG_BUF_DEFINE(inst);))					\
	I2C_RTIO_DEFINE(_i2c##inst##_twim_rtio,							\
			DT_INST_PROP_OR(inst, sq_size, CONFIG_I2C_RTIO_SQ_SIZE),		\
			DT_INST_PROP_OR(inst, cq_size, CONFIG_I2C_RTIO_CQ_SIZE));		\
	PINCTRL_DT_INST_DEFINE(inst);								\
	static const struct i2c_nrfx_twim_rtio_config twim_##inst##z_config = {			\
		.common =									\
			{									\
				.twim_config =							\
					{							\
						.skip_gpio_cfg = true,				\
						.skip_psel_cfg = true,				\
						.frequency = I2C_FREQUENCY(inst),		\
					},							\
				.event_handler = event_handler,					\
				.msg_buf_size = MSG_BUF_SIZE(inst),				\
				.pre_init = pre_init##inst,					\
				.pcfg = PINCTRL_DT_INST_DEV_CONFIG_GET(inst),			\
				IF_ENABLED(USES_MSG_BUF(inst), (.msg_buf = MSG_BUF_SYM(inst),))	\
				.max_transfer_size = MAX_TRANSFER_SIZE(inst),			\
				.twim = &twim_##inst##z_data.twim,				\
			},									\
		.ctx = &_i2c##inst##_twim_rtio,							\
	};											\
	PM_DEVICE_DT_INST_DEFINE(inst, twim_nrfx_pm_action, I2C_PM_ISR_SAFE(inst));		\
	I2C_DEVICE_DT_INST_DEINIT_DEFINE(inst, i2c_nrfx_twim_rtio_init,				\
					 i2c_nrfx_twim_rtio_deinit,				\
					 PM_DEVICE_DT_INST_GET(inst), &twim_##inst##z_data,	\
					 &twim_##inst##z_config, POST_KERNEL,			\
					 CONFIG_I2C_INIT_PRIORITY, &i2c_nrfx_twim_driver_api);	\

DT_INST_FOREACH_STATUS_OKAY(I2C_NRFX_TWIM_RTIO_DEVICE)
