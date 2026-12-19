/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Zifeng Su
 * SPDX-License-Identifier: Apache-2.0
 *
 * Rockchip RK3568 PMUCRU and CRU reset controller.
 */

#include <zephyr/arch/cpu.h>
#include <zephyr/device.h>
#include <zephyr/kernel.h>
#include <zephyr/drivers/reset.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/device_mmio.h>
#include <zephyr/sys/util.h>

#define RK3568_CRU_RESETS_PER_REG 16U
#define RK3568_CRU_SOFTRST_BASE   0x0400U
#define RK3568_CRU_SOFTRST_MAX    480U /* SOFTRST_CON00..29 (30 * 16) */
#define RK3568_PMU_SOFTRST_BASE   0x0200U
#define RK3568_PMU_SOFTRST_MAX    16U /* PMU_SOFTRST_CON00 (1 * 16) */

/* Hold time between assert and deassert in line_toggle() */
#define RK3568_SOFTRST_TOGGLE_DELAY_US 1U

struct reset_rk3568_config {
	DEVICE_MMIO_ROM;
	uint32_t softrst_base;
	uint32_t max_id;
};

struct reset_rk3568_data {
	DEVICE_MMIO_RAM;
	struct k_spinlock lock;
};

static inline uint32_t rk3568_softrst_off(const struct reset_rk3568_config *cfg, uint32_t id)
{
	return cfg->softrst_base + ((id / RK3568_CRU_RESETS_PER_REG) * 4U);
}

static void rk3568_reset_write(mm_reg_t base, uint32_t reg_off, uint8_t bit, bool assert_rst)
{
	uint32_t val = BIT(bit) << 16;

	if (assert_rst) {
		val |= BIT(bit);
	}

	sys_write32(val, base + reg_off);
}

static int reset_rk3568_status(const struct device *dev, uint32_t id, uint8_t *status)
{
	const struct reset_rk3568_config *cfg = dev->config;

	if ((status == NULL) || (id >= cfg->max_id)) {
		return -EINVAL;
	}

	*status = !!(sys_read32(DEVICE_MMIO_GET(dev) + rk3568_softrst_off(cfg, id)) &
		     BIT(id % RK3568_CRU_RESETS_PER_REG));

	return 0;
}

static int reset_rk3568_line_assert(const struct device *dev, uint32_t id)
{
	const struct reset_rk3568_config *cfg = dev->config;
	struct reset_rk3568_data *data = dev->data;
	k_spinlock_key_t key;

	if (id >= cfg->max_id) {
		return -EINVAL;
	}

	key = k_spin_lock(&data->lock);
	rk3568_reset_write(DEVICE_MMIO_GET(dev), rk3568_softrst_off(cfg, id),
			   id % RK3568_CRU_RESETS_PER_REG, true);
	k_spin_unlock(&data->lock, key);

	return 0;
}

static int reset_rk3568_line_deassert(const struct device *dev, uint32_t id)
{
	const struct reset_rk3568_config *cfg = dev->config;
	struct reset_rk3568_data *data = dev->data;
	k_spinlock_key_t key;

	if (id >= cfg->max_id) {
		return -EINVAL;
	}

	key = k_spin_lock(&data->lock);
	rk3568_reset_write(DEVICE_MMIO_GET(dev), rk3568_softrst_off(cfg, id),
			   id % RK3568_CRU_RESETS_PER_REG, false);
	k_spin_unlock(&data->lock, key);

	return 0;
}

static int reset_rk3568_line_toggle(const struct device *dev, uint32_t id)
{
	const struct reset_rk3568_config *cfg = dev->config;
	struct reset_rk3568_data *data = dev->data;
	uint32_t reg_off;
	uint8_t bit;
	k_spinlock_key_t key;

	if (id >= cfg->max_id) {
		return -EINVAL;
	}

	reg_off = rk3568_softrst_off(cfg, id);
	bit = id % RK3568_CRU_RESETS_PER_REG;

	key = k_spin_lock(&data->lock);
	rk3568_reset_write(DEVICE_MMIO_GET(dev), reg_off, bit, true);
	k_busy_wait(RK3568_SOFTRST_TOGGLE_DELAY_US);
	rk3568_reset_write(DEVICE_MMIO_GET(dev), reg_off, bit, false);
	k_spin_unlock(&data->lock, key);

	return 0;
}

static DEVICE_API(reset, reset_rk3568_driver_api) = {
	.status = reset_rk3568_status,
	.line_assert = reset_rk3568_line_assert,
	.line_deassert = reset_rk3568_line_deassert,
	.line_toggle = reset_rk3568_line_toggle,
};

static int reset_rk3568_init(const struct device *dev)
{
	DEVICE_MMIO_MAP(dev, K_MEM_CACHE_NONE);

	return 0;
}

#define RK3568_CRU_RST_INIT(inst)                                                                  \
	static struct reset_rk3568_data rk3568_cru_rst_data_##inst;                                \
	static const struct reset_rk3568_config rk3568_cru_rst_cfg_##inst = {                      \
		DEVICE_MMIO_ROM_INIT(DT_INST_PARENT(inst)),                                        \
		.softrst_base = RK3568_CRU_SOFTRST_BASE,                                           \
		.max_id = RK3568_CRU_SOFTRST_MAX,                                                  \
	};                                                                                         \
	DEVICE_DT_INST_DEFINE(inst, reset_rk3568_init, NULL, &rk3568_cru_rst_data_##inst,          \
			      &rk3568_cru_rst_cfg_##inst, PRE_KERNEL_1,                            \
			      CONFIG_RESET_INIT_PRIORITY, &reset_rk3568_driver_api);

#define DT_DRV_COMPAT rockchip_rk3568_cru_rst
DT_INST_FOREACH_STATUS_OKAY(RK3568_CRU_RST_INIT)
#undef DT_DRV_COMPAT

#define RK3568_PMUCRU_RST_INIT(inst)                                                               \
	static struct reset_rk3568_data rk3568_pmucru_rst_data_##inst;                             \
	static const struct reset_rk3568_config rk3568_pmucru_rst_cfg_##inst = {                   \
		DEVICE_MMIO_ROM_INIT(DT_INST_PARENT(inst)),                                        \
		.softrst_base = RK3568_PMU_SOFTRST_BASE,                                           \
		.max_id = RK3568_PMU_SOFTRST_MAX,                                                  \
	};                                                                                         \
	DEVICE_DT_INST_DEFINE(inst, reset_rk3568_init, NULL, &rk3568_pmucru_rst_data_##inst,       \
			      &rk3568_pmucru_rst_cfg_##inst, PRE_KERNEL_1,                         \
			      CONFIG_RESET_INIT_PRIORITY, &reset_rk3568_driver_api);

#define DT_DRV_COMPAT rockchip_rk3568_pmucru_rst
DT_INST_FOREACH_STATUS_OKAY(RK3568_PMUCRU_RST_INIT)
#undef DT_DRV_COMPAT
