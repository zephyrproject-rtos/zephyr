/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Alif Semiconductor
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT alif_crc

#include <zephyr/device.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/drivers/crc.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/bit_rev.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(crc_alif, CONFIG_CRC_LOG_LEVEL);

/* CRC accelerator registers */
#define CRC_ALIF_CONTROL   0x00
#define CRC_ALIF_SEED      0x10
#define CRC_ALIF_POLY      0x14
#define CRC_ALIF_OUT       0x18
#define CRC_ALIF_DATA8     0x20
#define CRC_ALIF_DATA32    0x60

#define CRC_ALIF_INIT_BIT  BIT(0)
#define CRC_ALIF_SIZE_8    (0U << 1)
#define CRC_ALIF_SIZE_16   (1U << 1)
#define CRC_ALIF_SIZE_32   (2U << 1)
#define CRC_ALIF_ALGO_8    (0U << 3)
#define CRC_ALIF_ALGO_16   (2U << 3)
#define CRC_ALIF_ALGO_CCITT (3U << 3)
#define CRC_ALIF_ALGO_32   (4U << 3)
#define CRC_ALIF_ALGO_32C  (5U << 3)
#define CRC_ALIF_BYTE_SWAP BIT(7)
#define CRC_ALIF_BIT_SWAP  BIT(8)
#define CRC_ALIF_CUSTOM    BIT(9)
#define CRC_ALIF_INVERT    BIT(10)
#define CRC_ALIF_REFLECT   BIT(11)

#define CRC_ALIF_ALGO_MASK GENMASK(6, 3)
#define CRC_ALIF_SIZE_MASK GENMASK(2, 1)
#define CRC_ALIF_MODE_MASK									\
	(CRC_ALIF_ALGO_MASK | CRC_ALIF_SIZE_MASK | CRC_ALIF_INIT_BIT | CRC_ALIF_BYTE_SWAP |	\
	 CRC_ALIF_BIT_SWAP | CRC_ALIF_CUSTOM | CRC_ALIF_INVERT | CRC_ALIF_REFLECT)

struct crc_alif_config {
	DEVICE_MMIO_ROM;
	const struct device *clock_dev;
	clock_control_subsys_t clock_subsys;
};

struct crc_alif_data {
	DEVICE_MMIO_RAM;
	struct k_sem lock;
	uint8_t width;
};

static void crc_alif_lock(const struct device *dev)
{
	struct crc_alif_data *data = dev->data;

	k_sem_take(&data->lock, K_FOREVER);
}

static void crc_alif_unlock(const struct device *dev)
{
	struct crc_alif_data *data = dev->data;

	k_sem_give(&data->lock);
}

static uint32_t crc_alif_mask(uint8_t width)
{
	if (width >= 32U) {
		return UINT32_MAX;
	}

	return BIT_MASK(width);
}

static int crc_alif_program(const struct device *dev, struct crc_ctx *ctx)
{
	struct crc_alif_data *data = dev->data;
	uintptr_t base = DEVICE_MMIO_GET(dev);
	uint32_t algo;
	uint32_t size;
	uint32_t ctrl;
	uint32_t builtin_poly;
	uint32_t seed = ctx->seed;
	bool custom = false;

	switch (ctx->type) {
	case CRC8:
	case CRC8_CCITT:
	case CRC8_ROHC:
		algo = CRC_ALIF_ALGO_8;
		size = CRC_ALIF_SIZE_8;
		data->width = 8U;
		builtin_poly = CRC8_POLY;
		break;
	case CRC16:
	case CRC16_ANSI:
		algo = CRC_ALIF_ALGO_16;
		size = CRC_ALIF_SIZE_16;
		data->width = 16U;
		builtin_poly = CRC16_POLY;
		break;
	case CRC16_CCITT:
	case CRC16_ITU_T:
		algo = CRC_ALIF_ALGO_CCITT;
		size = CRC_ALIF_SIZE_16;
		data->width = 16U;
		builtin_poly = CRC16_CCITT_POLY;
		break;
	case CRC32_IEEE:
		algo = CRC_ALIF_ALGO_32;
		size = CRC_ALIF_SIZE_32;
		data->width = 32U;
		builtin_poly = CRC32_IEEE_POLY;
		break;
	case CRC32_MPEG2:
		algo = CRC_ALIF_ALGO_32;
		size = CRC_ALIF_SIZE_32;
		data->width = 32U;
		builtin_poly = CRC32_IEEE_POLY;
		break;
	case CRC32_C:
		algo = CRC_ALIF_ALGO_32C;
		size = CRC_ALIF_SIZE_32;
		data->width = 32U;
		builtin_poly = CRC32C_POLY;
		break;
	default:
		return -ENOTSUP;
	}

	/*
	 * A polynomial other than the one built into the selected algorithm
	 * is a custom polynomial. That register is 32 bits wide, so the
	 * 8-bit and 16-bit sizes cannot be used with it.
	 */
	if (ctx->polynomial != builtin_poly) {
		if (data->width != 32U) {
			return -EINVAL;
		}

		custom = true;
		size = CRC_ALIF_SIZE_32;
	}

	ctrl = algo | size;

	/*
	 * Zephyr has one input-reverse flag and one output-reverse flag.
	 * The block has separate bit-swap, byte-swap, reflect and invert bits.
	 *
	 * A 32-bit store is a little-endian word, so byte swap is required
	 * for the bytes to be consumed in buffer order. An 8-bit or 16-bit
	 * store is already one byte, so byte swap is used only together with
	 * bit swap to reflect that byte.
	 *
	 * Reflect follows output reverse on every algorithm. Invert is the
	 * final XOR of CRC-32/IEEE, not of output reverse: CRC-32C and the
	 * 8-bit and 16-bit checks in tests/drivers/crc do not xor the result.
	 */
	if (data->width == 32U) {
		ctrl |= CRC_ALIF_BYTE_SWAP;
	}

	if ((ctx->reversed & CRC_FLAG_REVERSE_INPUT) != 0U) {
		ctrl |= CRC_ALIF_BIT_SWAP;

		if (data->width != 32U) {
			ctrl |= CRC_ALIF_BYTE_SWAP;
		}
	}

	if ((ctx->reversed & CRC_FLAG_REVERSE_OUTPUT) != 0U) {
		ctrl |= CRC_ALIF_REFLECT;
	}

	if (ctx->type == CRC32_IEEE) {
		ctrl |= CRC_ALIF_INVERT;
	}

	if (custom) {
		ctrl |= CRC_ALIF_CUSTOM;
		sys_write32(ctx->polynomial, base + CRC_ALIF_POLY);
	}

	/*
	 * With output reflection the value a caller passes back as the next
	 * seed is the bit-reversed register. Reverse it over the CRC width
	 * before loading. All-zero and all-ones seeds are unchanged.
	 */
	if ((ctx->reversed & CRC_FLAG_REVERSE_OUTPUT) != 0U) {
		seed = sys_bit_rev32(seed) >> (32U - data->width);
	}

	sys_write32(seed, base + CRC_ALIF_SEED);
	sys_write32((sys_read32(base + CRC_ALIF_CONTROL) & ~CRC_ALIF_MODE_MASK) | ctrl |
		    CRC_ALIF_INIT_BIT,
		    base + CRC_ALIF_CONTROL);

	return 0;
}

static void crc_alif_feed_bytes(const struct device *dev, const uint8_t *buf, size_t len)
{
	uintptr_t base = DEVICE_MMIO_GET(dev);

	for (size_t i = 0U; i < len; i++) {
		sys_write8(buf[i], base + CRC_ALIF_DATA8);
	}
}

/* Buffer and length are both a multiple of 4 bytes. Write the 32-bit port only. */
static void crc_alif_feed_aligned(const struct device *dev, const uint8_t *buf, size_t len)
{
	uintptr_t base = DEVICE_MMIO_GET(dev);

	for (size_t i = 0U; i < len; i += sizeof(uint32_t)) {
		sys_write32(sys_get_le32(&buf[i]), base + CRC_ALIF_DATA32);
	}
}

/*
 * Pointer is not 4-byte aligned, or the length is not a multiple of 4.
 * Bytes bring the pointer onto a word boundary, whole words use the 32-bit
 * port, and the leftover 1 to 3 bytes use the 8-bit port.
 */
static void crc_alif_feed_unaligned(const struct device *dev, const uint8_t *buf, size_t len)
{
	uintptr_t base = DEVICE_MMIO_GET(dev);
	size_t i = 0U;

	while ((i < len) && (((uintptr_t)&buf[i] & 0x3U) != 0U)) {
		sys_write8(buf[i], base + CRC_ALIF_DATA8);
		i++;
	}

	while ((len - i) >= sizeof(uint32_t)) {
		sys_write32(sys_get_le32(&buf[i]), base + CRC_ALIF_DATA32);
		i += sizeof(uint32_t);
	}

	while (i < len) {
		sys_write8(buf[i], base + CRC_ALIF_DATA8);
		i++;
	}
}

static int crc_alif_begin(const struct device *dev, struct crc_ctx *ctx)
{
	int ret;

	if ((ctx == NULL) || (ctx->state != CRC_STATE_IDLE)) {
		return -EINVAL;
	}

	crc_alif_lock(dev);

	ret = crc_alif_program(dev, ctx);
	if (ret != 0) {
		crc_alif_unlock(dev);
		return ret;
	}

	ctx->state = CRC_STATE_IN_PROGRESS;

	return 0;
}

static int crc_alif_update(const struct device *dev, struct crc_ctx *ctx, const void *buffer,
			   size_t bufsize)
{
	struct crc_alif_data *data = dev->data;
	const uint8_t *buf = buffer;

	if ((ctx == NULL) || (ctx->state != CRC_STATE_IN_PROGRESS)) {
		return -EINVAL;
	}

	if ((bufsize > 0U) && (buf == NULL)) {
		ctx->state = CRC_STATE_IDLE;
		crc_alif_unlock(dev);
		return -EINVAL;
	}

	if (bufsize == 0U) {
		return 0;
	}

	if (data->width != 32U) {
		crc_alif_feed_bytes(dev, buf, bufsize);
	} else if ((((uintptr_t)buf & 0x3U) == 0U) &&
		   ((bufsize % sizeof(uint32_t)) == 0U)) {
		crc_alif_feed_aligned(dev, buf, bufsize);
	} else {
		crc_alif_feed_unaligned(dev, buf, bufsize);
	}

	return 0;
}

static int crc_alif_finish(const struct device *dev, struct crc_ctx *ctx)
{
	struct crc_alif_data *data = dev->data;
	uintptr_t base = DEVICE_MMIO_GET(dev);
	uint32_t result;

	if ((ctx == NULL) || (ctx->state != CRC_STATE_IN_PROGRESS)) {
		return -EINVAL;
	}

	result = sys_read32(base + CRC_ALIF_OUT);
	ctx->result = result & crc_alif_mask(data->width);
	ctx->state = CRC_STATE_IDLE;
	crc_alif_unlock(dev);

	return 0;
}

static DEVICE_API(crc, crc_alif_api) = {
	.begin = crc_alif_begin,
	.update = crc_alif_update,
	.finish = crc_alif_finish,
};

static int crc_alif_init(const struct device *dev)
{
	const struct crc_alif_config *config = dev->config;
	struct crc_alif_data *data = dev->data;
	int ret;

	if (!device_is_ready(config->clock_dev)) {
		return -ENODEV;
	}

	ret = clock_control_on(config->clock_dev, config->clock_subsys);
	if (ret != 0) {
		return ret;
	}

	DEVICE_MMIO_MAP(dev, K_MEM_CACHE_NONE);
	k_sem_init(&data->lock, 1, 1);

	return 0;
}

#define CRC_ALIF_INIT(inst)									\
	static struct crc_alif_data crc_alif_data_##inst;					\
	static const struct crc_alif_config crc_alif_config_##inst = {				\
		DEVICE_MMIO_ROM_INIT(DT_DRV_INST(inst)),					\
		.clock_dev = DEVICE_DT_GET(DT_INST_CLOCKS_CTLR(inst)),				\
		.clock_subsys = (clock_control_subsys_t)DT_INST_CLOCKS_CELL(inst, clkid),	\
	};											\
	DEVICE_DT_INST_DEFINE(inst, crc_alif_init, NULL, &crc_alif_data_##inst,			\
			      &crc_alif_config_##inst, POST_KERNEL,				\
			      CONFIG_CRC_DRIVER_INIT_PRIORITY, &crc_alif_api);

DT_INST_FOREACH_STATUS_OKAY(CRC_ALIF_INIT)
