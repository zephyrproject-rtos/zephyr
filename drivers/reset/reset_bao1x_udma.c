/*
 * Copyright (c) 2026 Baochip contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT baochip_bao1x_udma_reset

#include <errno.h>

#include <zephyr/device.h>
#include <zephyr/drivers/reset.h>
#include <zephyr/kernel.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/device_mmio.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

/* One bit for each peripheral of the uDMA, which is in reset while its bit is set */
#define UDMA_RST_MASK 0x000fffffU

/* The reset passes from the clock of the bus to the clock of the peripheral */
#define UDMA_RST_PULSE_US 1U

struct bao1x_udma_reset_config {
	DEVICE_MMIO_ROM;
};

struct bao1x_udma_reset_data {
	DEVICE_MMIO_RAM;
	struct k_spinlock lock;
};

static bool bao1x_udma_reset_valid(uint32_t id)
{
	return (id < 32U) && ((BIT(id) & UDMA_RST_MASK) != 0U);
}

static int bao1x_udma_reset_status(const struct device *dev, uint32_t id, uint8_t *status)
{
	if (!bao1x_udma_reset_valid(id)) {
		return -EINVAL;
	}

	*status = ((sys_read32(DEVICE_MMIO_GET(dev)) & BIT(id)) != 0U) ? 1U : 0U;

	return 0;
}

static int bao1x_udma_reset_update(const struct device *dev, uint32_t id, bool asserted)
{
	struct bao1x_udma_reset_data *data = dev->data;
	mm_reg_t reg = DEVICE_MMIO_GET(dev);
	k_spinlock_key_t key;
	uint32_t val;

	if (!bao1x_udma_reset_valid(id)) {
		return -EINVAL;
	}

	key = k_spin_lock(&data->lock);
	val = sys_read32(reg);
	val = asserted ? (val | BIT(id)) : (val & ~BIT(id));
	sys_write32(val, reg);
	k_spin_unlock(&data->lock, key);

	return 0;
}

static int bao1x_udma_reset_line_assert(const struct device *dev, uint32_t id)
{
	return bao1x_udma_reset_update(dev, id, true);
}

static int bao1x_udma_reset_line_deassert(const struct device *dev, uint32_t id)
{
	return bao1x_udma_reset_update(dev, id, false);
}

static int bao1x_udma_reset_line_toggle(const struct device *dev, uint32_t id)
{
	int ret;

	ret = bao1x_udma_reset_update(dev, id, true);
	if (ret != 0) {
		return ret;
	}

	k_busy_wait(UDMA_RST_PULSE_US);

	return bao1x_udma_reset_update(dev, id, false);
}

static DEVICE_API(reset, bao1x_udma_reset_api) = {
	.status = bao1x_udma_reset_status,
	.line_assert = bao1x_udma_reset_line_assert,
	.line_deassert = bao1x_udma_reset_line_deassert,
	.line_toggle = bao1x_udma_reset_line_toggle,
};

static int bao1x_udma_reset_init(const struct device *dev)
{
	DEVICE_MMIO_MAP(dev, K_MEM_CACHE_NONE);

	return 0;
}

#define BAO1X_UDMA_RESET_INIT(n)                                                                   \
	static const struct bao1x_udma_reset_config bao1x_udma_reset_config_##n = {                \
		DEVICE_MMIO_ROM_INIT(DT_DRV_INST(n)),                                              \
	};                                                                                         \
	static struct bao1x_udma_reset_data bao1x_udma_reset_data_##n;                             \
	DEVICE_DT_INST_DEFINE(n, bao1x_udma_reset_init, NULL, &bao1x_udma_reset_data_##n,          \
			      &bao1x_udma_reset_config_##n, POST_KERNEL,                           \
			      CONFIG_RESET_INIT_PRIORITY, &bao1x_udma_reset_api);

DT_INST_FOREACH_STATUS_OKAY(BAO1X_UDMA_RESET_INIT)
