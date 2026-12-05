/*
 * SPDX-FileCopyrightText: Copyright 2026 NXP
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/otp.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>
#include <fsl_device_registers.h>

#define DT_DRV_COMPAT nxp_rt5xx_ocotp

LOG_MODULE_REGISTER(nxp_rt5xx_ocotp, CONFIG_OTP_LOG_LEVEL);

#define RT5XX_OCOTP_SIZE (OCOTP_OTP_SHADOW_COUNT * sizeof(uint32_t))

struct rt5xx_ocotp_config {
	DEVICE_MMIO_ROM;
};

struct rt5xx_ocotp_data {
	DEVICE_MMIO_RAM;
	size_t size;
};

static K_MUTEX_DEFINE(rt5xx_ocotp_mutex);

static inline OCOTP_Type *rt5xx_ocotp_get_base(const struct device *dev)
{
	return (OCOTP_Type *)DEVICE_MMIO_GET(dev);
}

static inline void rt5xx_ocotp_lock(void)
{
	if (!k_is_pre_kernel()) {
		(void)k_mutex_lock(&rt5xx_ocotp_mutex, K_FOREVER);
	}
}

static inline void rt5xx_ocotp_unlock(void)
{
	if (!k_is_pre_kernel()) {
		(void)k_mutex_unlock(&rt5xx_ocotp_mutex);
	}
}

static bool rt5xx_ocotp_range_is_valid(const struct device *dev, off_t offset, size_t len)
{
	const struct rt5xx_ocotp_data *data = dev->data;
	size_t start;

	if (offset < 0) {
		return false;
	}

	start = (size_t)offset;

	return start <= data->size && len <= data->size - start;
}

static int rt5xx_ocotp_read(const struct device *dev, off_t offset, void *buf, size_t len)
{
	OCOTP_Type *base = rt5xx_ocotp_get_base(dev);
	uint8_t *buf_u8 = buf;
	uint32_t addr, skip;

	if (buf == NULL) {
		return -EINVAL;
	}

	if (len == 0U) {
		return 0;
	}

	if (!rt5xx_ocotp_range_is_valid(dev, offset, len)) {
		LOG_ERR("Read out of range (offset=0x%lx len=0x%zx)", offset, len);
		return -EINVAL;
	}

	addr = (uint32_t)offset / sizeof(uint32_t);
	skip = (uint32_t)offset % sizeof(uint32_t);

	rt5xx_ocotp_lock();

	while (len > 0U) {
		uint32_t raw = base->OTP_SHADOW[addr];
		size_t part = MIN(len + skip, sizeof(uint32_t)) - skip;

		memcpy(buf_u8, (uint8_t *)&raw + skip, part);
		buf_u8 += part;
		len -= part;
		addr++;
		skip = 0U;
	}

	rt5xx_ocotp_unlock();

	return 0;
}

static DEVICE_API(otp, rt5xx_ocotp_api) = {
	.read = rt5xx_ocotp_read,
};

static int rt5xx_ocotp_init(const struct device *dev)
{
	struct rt5xx_ocotp_data *data = dev->data;
	OCOTP_Type *base;

	DEVICE_MMIO_MAP(dev, K_MEM_CACHE_NONE);

	base = rt5xx_ocotp_get_base(dev);
	if ((base->OTP_STATUS & OCOTP_OTP_STATUS_FUSE_LATCHED_MASK) == 0U) {
		LOG_ERR("OCOTP fuse shadows are not latched");
		return -EIO;
	}
	if ((base->OTP_STATUS & OCOTP_OTP_STATUS_DED_RELOAD_MASK) != 0U) {
		LOG_ERR("OCOTP shadow reload detected an uncorrectable ECC error");
		return -EIO;
	}

	data->size = RT5XX_OCOTP_SIZE;

	return 0;
}

BUILD_ASSERT(DT_NUM_INST_STATUS_OKAY(DT_DRV_COMPAT) <= 1,
	     "Only a single RT5xx OCOTP instance is supported");

static struct rt5xx_ocotp_data rt5xx_ocotp_dev_data;

static const struct rt5xx_ocotp_config rt5xx_ocotp_dev_config = {
	DEVICE_MMIO_ROM_INIT(DT_DRV_INST(0)),
};

DEVICE_DT_INST_DEFINE(0, rt5xx_ocotp_init, NULL, &rt5xx_ocotp_dev_data,
		      &rt5xx_ocotp_dev_config, PRE_KERNEL_1,
		      CONFIG_OTP_INIT_PRIORITY, &rt5xx_ocotp_api);
