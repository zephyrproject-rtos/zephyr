/*
 * Copyright (c) 2026 Nokia
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * CRC driver on top of the architecture CRC functions. It only makes them
 * available through the CRC driver API. The functions in <zephyr/sys/crc.h>
 * call the architecture functions directly and do not use this driver.
 */

#include <errno.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/arch/cpu.h>
#include <zephyr/device.h>
#include <zephyr/drivers/crc.h>
#include <zephyr/sys/util.h>

static int crc_arch_begin(const struct device *dev, struct crc_ctx *ctx)
{
	uint32_t polynomial;

	ARG_UNUSED(dev);

	if (ctx == NULL) {
		return -EINVAL;
	}

	if (IS_ENABLED(CONFIG_ARCH_HAS_CRC32_IEEE) && (ctx->type == CRC32_IEEE)) {
		polynomial = CRC32_IEEE_POLY;
	} else if (IS_ENABLED(CONFIG_ARCH_HAS_CRC32_C) && (ctx->type == CRC32_C)) {
		polynomial = CRC32C_POLY;
	} else {
		return -ENOTSUP;
	}

	/* The architecture functions have a fixed polynomial and bit order. */
	if ((ctx->polynomial != polynomial) ||
	    (ctx->reversed != (CRC_FLAG_REVERSE_INPUT | CRC_FLAG_REVERSE_OUTPUT))) {
		return -ENOTSUP;
	}

	ctx->result = ctx->seed;
	ctx->state = CRC_STATE_IN_PROGRESS;

	return 0;
}

static int crc_arch_update(const struct device *dev, struct crc_ctx *ctx, const void *buffer,
			   size_t bufsize)
{
	ARG_UNUSED(dev);

	if ((ctx == NULL) || (ctx->state != CRC_STATE_IN_PROGRESS) ||
	    ((buffer == NULL) && (bufsize > 0U))) {
		return -EINVAL;
	}

	if (IS_ENABLED(CONFIG_ARCH_HAS_CRC32_IEEE) && (ctx->type == CRC32_IEEE)) {
		ctx->result = arch_crc32_ieee(ctx->result, buffer, bufsize);
	} else if (IS_ENABLED(CONFIG_ARCH_HAS_CRC32_C) && (ctx->type == CRC32_C)) {
		ctx->result = arch_crc32_c(ctx->result, buffer, bufsize);
	} else {
		return -ENOTSUP;
	}

	return 0;
}

static int crc_arch_finish(const struct device *dev, struct crc_ctx *ctx)
{
	ARG_UNUSED(dev);

	if ((ctx == NULL) || (ctx->state != CRC_STATE_IN_PROGRESS)) {
		return -EINVAL;
	}

	/* As for the other CRC drivers, the caller applies the final XOR of CRC32C. */
	if (ctx->type == CRC32_IEEE) {
		ctx->result ^= 0xFFFFFFFFU;
	}

	ctx->state = CRC_STATE_IDLE;

	return 0;
}

static DEVICE_API(crc, crc_arch_api) = {
	.begin = crc_arch_begin,
	.update = crc_arch_update,
	.finish = crc_arch_finish,
};

/* The CRC state is in the caller's context, so the driver has no data and no lock. */
DEVICE_DEFINE(crc_arch_device, "CRC_ARCH", NULL, NULL, NULL, NULL, PRE_KERNEL_1,
	      CONFIG_CRC_DRIVER_INIT_PRIORITY, &crc_arch_api);

const struct device *const z_arch_crc_dev = DEVICE_GET(crc_arch_device);
