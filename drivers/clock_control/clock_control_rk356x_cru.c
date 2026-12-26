/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 KylinSoft Corporation
 * SPDX-License-Identifier: Apache-2.0
 *
 * Rockchip RK356x CRU clock gate controller.
 */

#define DT_DRV_COMPAT rockchip_rk356x_cru_clk

#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/dt-bindings/clock/rk356x-cru.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/device_mmio.h>

LOG_MODULE_REGISTER(clock_control_rk356x_cru, CONFIG_CLOCK_CONTROL_LOG_LEVEL);

#define RK356X_CRU_CLKGATE_CON(n) ((n) * 4U + 0x800U)

struct clock_control_rk356x_config {
	DEVICE_MMIO_ROM;
};

struct clock_control_rk356x_data {
	DEVICE_MMIO_RAM;
};

static bool rk356x_cru_clk_gate_lookup(uint16_t clk_id, uint32_t *gate_off, uint8_t *gate_shift)
{
	switch (clk_id) {
	case CLK_USB3OTG_REF:
		*gate_off = RK356X_CRU_CLKGATE_CON(10);
		*gate_shift = 9;
		return true;
	default:
		return false;
	}
}

static void rk356x_cru_gate_write(mm_reg_t base, uint32_t gate_off, uint8_t gate_shift, bool enable)
{
	uint32_t reg = sys_read32(base + gate_off);
	uint32_t val;

	if (enable) {
		val = (BIT(gate_shift) << 16) | (reg & ~BIT(gate_shift));
	} else {
		val = (BIT(gate_shift) << 16) | (reg | BIT(gate_shift));
	}

	sys_write32(val, base + gate_off);
}

static int rk356x_cru_clk_on_off(const struct device *dev, clock_control_subsys_t sys, bool enable)
{
	uint16_t clk_id = (uint16_t)(uintptr_t)sys;
	uint32_t gate_off;
	uint8_t gate_shift;

	if (!rk356x_cru_clk_gate_lookup(clk_id, &gate_off, &gate_shift)) {
		LOG_ERR("unknown clock id %u", clk_id);
		return -EINVAL;
	}

	rk356x_cru_gate_write(DEVICE_MMIO_GET(dev), gate_off, gate_shift, enable);

	return 0;
}

static int clock_control_rk356x_init(const struct device *dev)
{
	DEVICE_MMIO_MAP(dev, K_MEM_CACHE_NONE);

	return 0;
}

static int clock_control_rk356x_on(const struct device *dev, clock_control_subsys_t sys)
{
	return rk356x_cru_clk_on_off(dev, sys, true);
}

static int clock_control_rk356x_off(const struct device *dev, clock_control_subsys_t sys)
{
	return rk356x_cru_clk_on_off(dev, sys, false);
}

static int clock_control_rk356x_get_rate(const struct device *dev, clock_control_subsys_t sys,
					 uint32_t *rate)
{
	uint16_t clk_id = (uint16_t)(uintptr_t)sys;

	ARG_UNUSED(dev);

	switch (clk_id) {
	case CLK_USB3OTG_REF:
		*rate = MHZ(24);
		return 0;
	default:
		return -ENOTSUP;
	}
}

static DEVICE_API(clock_control, clock_control_rk356x_api) = {
	.on = clock_control_rk356x_on,
	.off = clock_control_rk356x_off,
	.get_rate = clock_control_rk356x_get_rate,
};

static struct clock_control_rk356x_data rk356x_cru_data;

static const struct clock_control_rk356x_config clock_control_rk356x_config = {
	DEVICE_MMIO_ROM_INIT(DT_INST_PARENT(0)),
};

DEVICE_DT_INST_DEFINE(0, clock_control_rk356x_init, NULL, &rk356x_cru_data,
		      &clock_control_rk356x_config, PRE_KERNEL_1,
		      CONFIG_CLOCK_CONTROL_INIT_PRIORITY, &clock_control_rk356x_api);
