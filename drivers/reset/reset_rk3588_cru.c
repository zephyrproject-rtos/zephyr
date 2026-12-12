/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 KylinSoft Corporation
 * SPDX-License-Identifier: Apache-2.0
 *
 * Rockchip RK3588 CRU reset controller.
 */

#define DT_DRV_COMPAT rockchip_rk3588_cru_rst

#include <zephyr/arch/cpu.h>
#include <zephyr/device.h>
#include <zephyr/drivers/reset.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/device_mmio.h>

#define RK3588_CRU_SOFTRST_CON(n) ((n) * 4U + 0xA00U)
#define RK3588_CRU_RESETS_PER_REG 16U

struct reset_rk3588_config {
	DEVICE_MMIO_ROM;
};

struct reset_rk3588_data {
	DEVICE_MMIO_RAM;
	struct k_spinlock lock;
};

static void rk3588_cru_reset_write(mm_reg_t base, uint32_t reg_off, uint8_t bit, bool set)
{
	uint32_t reg = sys_read32(base + reg_off);
	uint32_t val;

	if (set) {
		val = (BIT(bit) << 16) | (reg | BIT(bit));
	} else {
		val = (BIT(bit) << 16) | (reg & ~BIT(bit));
	}

	sys_write32(val, base + reg_off);
}

static void rk3588_cru_reset_set(mm_reg_t base, uint32_t id, bool set)
{
	rk3588_cru_reset_write(base, RK3588_CRU_SOFTRST_CON(id / RK3588_CRU_RESETS_PER_REG),
			       id % RK3588_CRU_RESETS_PER_REG, set);
}

static int reset_rk3588_status(const struct device *dev, uint32_t id, uint8_t *status)
{
	uint32_t reg_off = RK3588_CRU_SOFTRST_CON(id / RK3588_CRU_RESETS_PER_REG);
	uint8_t bit = id % RK3588_CRU_RESETS_PER_REG;

	*status = !!sys_test_bit(DEVICE_MMIO_GET(dev) + reg_off, bit);

	return 0;
}

static int reset_rk3588_line_assert(const struct device *dev, uint32_t id)
{
	struct reset_rk3588_data *data = dev->data;

	K_SPINLOCK(&data->lock) {
		rk3588_cru_reset_set(DEVICE_MMIO_GET(dev), id, true);
	}

	return 0;
}

static int reset_rk3588_line_deassert(const struct device *dev, uint32_t id)
{
	struct reset_rk3588_data *data = dev->data;

	K_SPINLOCK(&data->lock) {
		rk3588_cru_reset_set(DEVICE_MMIO_GET(dev), id, false);
	}

	return 0;
}

/*
 * The reset must stay asserted long enough for the peripheral to sample it,
 * otherwise a toggle between two back-to-back writes can be missed. Hold the
 * lock across the pulse so a concurrent deassert cannot shorten it.
 */
#define RK3588_CRU_RESET_PULSE_US 1U

static int reset_rk3588_line_toggle(const struct device *dev, uint32_t id)
{
	struct reset_rk3588_data *data = dev->data;

	K_SPINLOCK(&data->lock) {
		rk3588_cru_reset_set(DEVICE_MMIO_GET(dev), id, true);
		k_busy_wait(RK3588_CRU_RESET_PULSE_US);
		rk3588_cru_reset_set(DEVICE_MMIO_GET(dev), id, false);
	}

	return 0;
}

static DEVICE_API(reset, reset_rk3588_driver_api) = {
	.status = reset_rk3588_status,
	.line_assert = reset_rk3588_line_assert,
	.line_deassert = reset_rk3588_line_deassert,
	.line_toggle = reset_rk3588_line_toggle,
};

static int reset_rk3588_init(const struct device *dev)
{
	DEVICE_MMIO_MAP(dev, K_MEM_CACHE_NONE);

	return 0;
}

static struct reset_rk3588_data rk3588_cru_reset_data;

static const struct reset_rk3588_config reset_rk3588_config = {
	DEVICE_MMIO_ROM_INIT(DT_INST_PARENT(0)),
};

DEVICE_DT_INST_DEFINE(0, reset_rk3588_init, NULL, &rk3588_cru_reset_data, &reset_rk3588_config,
		      PRE_KERNEL_1, CONFIG_RESET_INIT_PRIORITY, &reset_rk3588_driver_api);
