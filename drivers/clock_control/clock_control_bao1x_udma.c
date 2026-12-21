/*
 * Copyright (c) 2026 Baochip contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT baochip_bao1x_udma_clock

#include <zephyr/device.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/device_mmio.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

/* One bit for each peripheral of the uDMA, which gates its clock: set for running */
#define UDMA_CTRL_CG 0x00

/* Bits of the register that gate a clock */
#define UDMA_CG_MASK 0x000fffffU

struct bao1x_udma_clock_config {
	DEVICE_MMIO_ROM;
	uint32_t rate;
};

struct bao1x_udma_clock_data {
	DEVICE_MMIO_RAM;
	struct k_spinlock lock;
};

static int bao1x_udma_clock_gate(const struct device *dev, clock_control_subsys_t sys, bool on)
{
	struct bao1x_udma_clock_data *data = dev->data;
	uint32_t bit = (uint32_t)(uintptr_t)sys;
	mm_reg_t reg = DEVICE_MMIO_GET(dev) + UDMA_CTRL_CG;
	k_spinlock_key_t key;
	uint32_t val;

	if ((bit >= 32U) || ((BIT(bit) & UDMA_CG_MASK) == 0U)) {
		return -EINVAL;
	}

	key = k_spin_lock(&data->lock);
	val = sys_read32(reg);
	val = on ? (val | BIT(bit)) : (val & ~BIT(bit));
	sys_write32(val, reg);
	k_spin_unlock(&data->lock, key);

	return 0;
}

static int bao1x_udma_clock_on(const struct device *dev, clock_control_subsys_t sys)
{
	return bao1x_udma_clock_gate(dev, sys, true);
}

static int bao1x_udma_clock_off(const struct device *dev, clock_control_subsys_t sys)
{
	return bao1x_udma_clock_gate(dev, sys, false);
}

static enum clock_control_status bao1x_udma_clock_get_status(const struct device *dev,
							     clock_control_subsys_t sys)
{
	uint32_t bit = (uint32_t)(uintptr_t)sys;

	if ((bit >= 32U) || ((BIT(bit) & UDMA_CG_MASK) == 0U)) {
		return CLOCK_CONTROL_STATUS_UNKNOWN;
	}

	return ((sys_read32(DEVICE_MMIO_GET(dev) + UDMA_CTRL_CG) & BIT(bit)) != 0U)
		       ? CLOCK_CONTROL_STATUS_ON
		       : CLOCK_CONTROL_STATUS_OFF;
}

static int bao1x_udma_clock_get_rate(const struct device *dev, clock_control_subsys_t sys,
				     uint32_t *rate)
{
	const struct bao1x_udma_clock_config *cfg = dev->config;

	ARG_UNUSED(sys);

	*rate = cfg->rate;

	return 0;
}

static DEVICE_API(clock_control, bao1x_udma_clock_api) = {
	.on = bao1x_udma_clock_on,
	.off = bao1x_udma_clock_off,
	.get_status = bao1x_udma_clock_get_status,
	.get_rate = bao1x_udma_clock_get_rate,
};

static int bao1x_udma_clock_init(const struct device *dev)
{
	DEVICE_MMIO_MAP(dev, K_MEM_CACHE_NONE);

	return 0;
}

#define BAO1X_UDMA_CLOCK_INIT(n)                                                                   \
	static const struct bao1x_udma_clock_config bao1x_udma_clock_config_##n = {               \
		DEVICE_MMIO_ROM_INIT(DT_DRV_INST(n)),                                              \
		.rate = DT_INST_PROP(n, clock_frequency),                                          \
	};                                                                                         \
	static struct bao1x_udma_clock_data bao1x_udma_clock_data_##n;                             \
	DEVICE_DT_INST_DEFINE(n, bao1x_udma_clock_init, NULL, &bao1x_udma_clock_data_##n,          \
			      &bao1x_udma_clock_config_##n, PRE_KERNEL_1,                          \
			      CONFIG_CLOCK_CONTROL_INIT_PRIORITY, &bao1x_udma_clock_api);

DT_INST_FOREACH_STATUS_OKAY(BAO1X_UDMA_CLOCK_INIT)
