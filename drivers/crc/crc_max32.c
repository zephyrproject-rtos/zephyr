/*
 * Copyright (c) 2026 Analog Devices, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT adi_max32_crc

#include <errno.h>
#include <string.h>

#include <zephyr/device.h>
#include <zephyr/drivers/clock_control/adi_max32_clock_control.h>
#include <zephyr/drivers/crc.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/bit_rev.h>
#include <zephyr/sys/util.h>

#include <ctb.h>

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(crc_max32, CONFIG_CRC_LOG_LEVEL);

/* Size of the bounce buffer used for data the CTB DMA can not read directly */
#define CRC_MAX32_BOUNCE_WORDS 16

struct crc_max32_config {
	const struct device *clock_dev;
	struct max32_perclk perclk;
};

struct crc_max32_data {
	/* The CTB is shared by the whole CPU, a calculation owns it from begin to finish */
	struct k_sem dev_lock;
	uint32_t bounce[CRC_MAX32_BOUNCE_WORDS];
};

static bool crc_max32_type_supported(enum crc_type type)
{
	switch (type) {
	case CRC32_C:
	case CRC32_IEEE:
	case CRC32_K_4_2:
	case CRC32_MPEG2:
		return true;
	default:
		return false;
	}
}

/* Bitwise update for the bytes that are not a whole number of words */
static uint32_t crc_max32_sw_update(uint32_t crc, uint32_t poly, bool reflected, const uint8_t *buf,
				    size_t len)
{
	for (size_t i = 0; i < len; i++) {
		if (reflected) {
			crc ^= buf[i];
			for (int bit = 0; bit < 8; bit++) {
				crc = (crc & 1U) ? ((crc >> 1) ^ poly) : (crc >> 1);
			}
		} else {
			crc ^= (uint32_t)buf[i] << 24;
			for (int bit = 0; bit < 8; bit++) {
				crc = (crc & BIT(31)) ? ((crc << 1) ^ poly) : (crc << 1);
			}
		}
	}

	return crc;
}

static int crc_max32_hw_update(uint32_t *crc, uint32_t poly, bool reflected, const void *buf,
			       size_t len)
{
	mxc_ctb_crc_req_t req = {
		/* The HAL takes a non-const pointer but only reads the data */
		.dataBuffer = (uint8_t *)buf,
		.dataLen = len,
		.callback = NULL,
	};
	int ret;

	/* The polynomial register is reinterpreted when the bit order changes, so the bit order
	 * must be selected before the polynomial is written.
	 */
	MXC_CTB_CRC_SetDirection(reflected ? MXC_CTB_CRC_LSB_FIRST : MXC_CTB_CRC_MSB_FIRST);
	MXC_CTB_CRC_SetPoly(poly);
	MXC_CTB_CRC_SetInitialValue(*crc);
	MXC_CTB_CRC_SetFinalXORValue(0);

	ret = MXC_CTB_CRC_Compute(&req);
	if (ret != 0) {
		return -EIO;
	}

	*crc = req.resultCRC;

	return 0;
}

static void crc_max32_release(const struct device *dev, struct crc_ctx *ctx)
{
	struct crc_max32_data *data = dev->data;

	ctx->state = CRC_STATE_IDLE;
	k_sem_give(&data->dev_lock);
}

static int crc_max32_begin(const struct device *dev, struct crc_ctx *ctx)
{
	struct crc_max32_data *data = dev->data;
	uint32_t flags;

	if ((ctx == NULL) || (ctx->state != CRC_STATE_IDLE)) {
		return -EINVAL;
	}

	if (!crc_max32_type_supported(ctx->type)) {
		return -ENOTSUP;
	}

	/* The engine reflects input and output together */
	flags = ctx->reversed & (CRC_FLAG_REVERSE_INPUT | CRC_FLAG_REVERSE_OUTPUT);
	if (flags != 0 && flags != (CRC_FLAG_REVERSE_INPUT | CRC_FLAG_REVERSE_OUTPUT)) {
		return -ENOTSUP;
	}

	k_sem_take(&data->dev_lock, K_FOREVER);

	ctx->result = ctx->seed;
	ctx->state = CRC_STATE_IN_PROGRESS;

	return 0;
}

static int crc_max32_update(const struct device *dev, struct crc_ctx *ctx, const void *buffer,
			    size_t bufsize)
{
	struct crc_max32_data *data = dev->data;
	const bool reflected = (ctx->reversed & CRC_FLAG_REVERSE_INPUT) != 0;
	/* In LSB-first mode the polynomial is provided bit reversed */
	const uint32_t hw_poly = reflected ? sys_bit_rev32(ctx->polynomial) : ctx->polynomial;
	const uint8_t *buf = buffer;
	uint32_t crc = ctx->result;
	int ret = 0;

	if (ctx->state != CRC_STATE_IN_PROGRESS) {
		return -EINVAL;
	}

	while (bufsize >= sizeof(uint32_t)) {
		size_t chunk = ROUND_DOWN(bufsize, sizeof(uint32_t));

		if (IS_ALIGNED(buf, sizeof(uint32_t))) {
			ret = crc_max32_hw_update(&crc, hw_poly, reflected, buf, chunk);
		} else {
			/* The DMA needs word aligned source data */
			chunk = MIN(chunk, sizeof(data->bounce));

			memcpy(data->bounce, buf, chunk);
			ret = crc_max32_hw_update(&crc, hw_poly, reflected, data->bounce, chunk);
		}

		if (ret != 0) {
			LOG_ERR("CRC calculation failed: %d", ret);
			crc_max32_release(dev, ctx);
			return ret;
		}

		buf += chunk;
		bufsize -= chunk;
	}

	if (bufsize > 0) {
		crc = crc_max32_sw_update(crc, hw_poly, reflected, buf, bufsize);
	}

	ctx->result = crc;

	return 0;
}

static int crc_max32_finish(const struct device *dev, struct crc_ctx *ctx)
{
	if (ctx->state != CRC_STATE_IN_PROGRESS) {
		return -EINVAL;
	}

	/* CRC32_IEEE seed is already inverted by the caller, the result is inverted back here */
	if (ctx->type == CRC32_IEEE) {
		ctx->result ^= 0xFFFFFFFFU;
	}

	crc_max32_release(dev, ctx);

	return 0;
}

static DEVICE_API(crc, crc_max32_driver_api) = {
	.begin = crc_max32_begin,
	.update = crc_max32_update,
	.finish = crc_max32_finish,
};

static int crc_max32_init(const struct device *dev)
{
	const struct crc_max32_config *cfg = dev->config;
	struct crc_max32_data *data = dev->data;
	int ret;

	ret = clock_control_on(cfg->clock_dev, (clock_control_subsys_t)&cfg->perclk);
	if (ret != 0) {
		LOG_ERR("Failed to enable CRC clock: %d", ret);
		return ret;
	}

	ret = MXC_CTB_Init(MXC_CTB_FEATURE_DMA | MXC_CTB_FEATURE_CRC);
	if (ret != 0) {
		LOG_ERR("Failed to initialize CTB: %d", ret);
		return -EIO;
	}

	k_sem_init(&data->dev_lock, 1, 1);

	return 0;
}

#define CRC_MAX32_INIT(inst)                                                                       \
	static const struct crc_max32_config crc_max32_config_##inst = {                           \
		.clock_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR(inst)),                             \
		.perclk.bus = DT_INST_CLOCKS_CELL(inst, offset),                                   \
		.perclk.bit = DT_INST_CLOCKS_CELL(inst, bit),                                      \
	};                                                                                         \
                                                                                                   \
	static struct crc_max32_data crc_max32_data_##inst;                                        \
                                                                                                   \
	DEVICE_DT_INST_DEFINE(inst, crc_max32_init, NULL, &crc_max32_data_##inst,                  \
			      &crc_max32_config_##inst, POST_KERNEL,                               \
			      CONFIG_CRC_DRIVER_INIT_PRIORITY, &crc_max32_driver_api);

DT_INST_FOREACH_STATUS_OKAY(CRC_MAX32_INIT)
