/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Process Mission
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT amlogic_meson_g12a_reset

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/reset.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/barrier.h>
#include <zephyr/sys/device_mmio.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>
#include <zephyr/toolchain.h>

#define MESON_RESET_BANK_BITS   32U
#define MESON_RESET_BANK_STRIDE 4U
#define MESON_RESET_MASK        0x3cU
#define MESON_RESET_LEVEL       0x7cU
#define MESON_RESET_REG_SIZE    0x9cU

struct meson_reset_config {
	DEVICE_MMIO_ROM;
};

struct meson_reset_data {
	DEVICE_MMIO_RAM;
	struct k_spinlock lock;
};

static uint32_t meson_reset_bit(uint32_t id)
{
	return 1U << (id % MESON_RESET_BANK_BITS);
}

static uint32_t meson_reset_offset(uint32_t id)
{
	return (id / MESON_RESET_BANK_BITS) * MESON_RESET_BANK_STRIDE;
}

static bool meson_reset_valid(uint32_t id)
{
	/* Implemented reset IDs in each bank. Bank 5 is reserved. */
	static const uint32_t valid_lines[] = {
		0x07bbfce5U, 0x20037d6eU, 0x0000d7f6U, 0x0000fe00U,
		0x0000f2e4U, 0x00000000U, 0x00007fffU, 0x00003fffU,
	};
	uint32_t bank = id / MESON_RESET_BANK_BITS;

	return (bank < (uint32_t)ARRAY_SIZE(valid_lines)) &&
	       ((valid_lines[bank] & meson_reset_bit(id)) != 0U);
}

static int meson_reset_status(const struct device *dev, uint32_t id, uint8_t *status)
{
	if (!meson_reset_valid(id) || (status == NULL)) {
		return -EINVAL;
	}

	mm_reg_t reg = DEVICE_MMIO_GET(dev) + meson_reset_offset(id);
	uint32_t released = sys_read32(reg + MESON_RESET_LEVEL);

	released |= sys_read32(reg + MESON_RESET_MASK);
	*status = ((released & meson_reset_bit(id)) == 0U) ? 1U : 0U;

	return 0;
}

static int meson_reset_hold(const struct device *dev, uint32_t id, bool asserted)
{
	if (!meson_reset_valid(id)) {
		return -EINVAL;
	}

	struct meson_reset_data *data = dev->data;
	mm_reg_t reg = DEVICE_MMIO_GET(dev) + meson_reset_offset(id);
	uint32_t bit = meson_reset_bit(id);
	k_spinlock_key_t key = k_spin_lock(&data->lock);
	uint32_t value;

	/* A masked line cannot be asserted. Preserve the existing mask policy. */
	if (asserted && ((sys_read32(reg + MESON_RESET_MASK) & bit) != 0U)) {
		k_spin_unlock(&data->lock, key);
		return -EACCES;
	}
	value = sys_read32(reg + MESON_RESET_LEVEL);

	if (asserted) {
		value &= ~bit;
	} else {
		value |= bit;
	}
	sys_write32(value, reg + MESON_RESET_LEVEL);
	(void)sys_read32(reg + MESON_RESET_LEVEL);
	barrier_dsync_fence_full();
	k_spin_unlock(&data->lock, key);

	return 0;
}

static int meson_reset_assert(const struct device *dev, uint32_t id)
{
	return meson_reset_hold(dev, id, true);
}

static int meson_reset_deassert(const struct device *dev, uint32_t id)
{
	return meson_reset_hold(dev, id, false);
}

static int meson_reset_toggle(const struct device *dev, uint32_t id)
{
	if (!meson_reset_valid(id)) {
		return -EINVAL;
	}

	struct meson_reset_data *data = dev->data;
	mm_reg_t reg = DEVICE_MMIO_GET(dev) + meson_reset_offset(id);
	uint32_t bit = meson_reset_bit(id);
	k_spinlock_key_t key = k_spin_lock(&data->lock);
	uint32_t level;

	if ((sys_read32(reg + MESON_RESET_MASK) & bit) != 0U) {
		k_spin_unlock(&data->lock, key);
		return -EACCES;
	}
	level = sys_read32(reg + MESON_RESET_LEVEL);
	if ((level & bit) == 0U) {
		/* Complete the reset cycle by releasing an already asserted line. */
		sys_write32(level | bit, reg + MESON_RESET_LEVEL);
	} else {
		sys_write32(bit, reg);
	}
	(void)sys_read32(reg + MESON_RESET_LEVEL);
	barrier_dsync_fence_full();
	k_spin_unlock(&data->lock, key);

	return 0;
}

static int meson_reset_init(const struct device *dev)
{
	DEVICE_MMIO_MAP(dev, K_MEM_CACHE_NONE);

	return 0;
}

static DEVICE_API(reset, meson_reset_api) = {
	.status = meson_reset_status,
	.line_assert = meson_reset_assert,
	.line_deassert = meson_reset_deassert,
	.line_toggle = meson_reset_toggle,
};

#define MESON_RESET_DEFINE(n)                                                                      \
	BUILD_ASSERT((size_t)DT_INST_REG_SIZE(n) >= (size_t)MESON_RESET_REG_SIZE,                  \
		     "reset register window too small");                                           \
	static const struct meson_reset_config meson_reset_config_##n = {                          \
		DEVICE_MMIO_ROM_INIT(DT_DRV_INST(n)),                                              \
	};                                                                                         \
	static struct meson_reset_data meson_reset_data_##n;                                       \
	DEVICE_DT_INST_DEFINE(n, meson_reset_init, NULL, &meson_reset_data_##n,                    \
			      &meson_reset_config_##n, PRE_KERNEL_1, CONFIG_RESET_INIT_PRIORITY,   \
			      &meson_reset_api);

DT_INST_FOREACH_STATUS_OKAY(MESON_RESET_DEFINE)
