/*
 * Copyright 2026 NXP
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT nxp_mcxc4x_mrcc

#include <zephyr/device.h>
#include <zephyr/drivers/clock_control.h>
#include <zephyr/dt-bindings/clock/nxp_mrcc_clock.h>
#include <zephyr/logging/log.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

#include <fsl_clock.h>

LOG_MODULE_REGISTER(nxp_mrcc, CONFIG_CLOCK_CONTROL_LOG_LEVEL);

#define MRCC_CFG_NO_REG MRCC_REG_MASK

#define MRCC_OFFSET(reg) offsetof(MRCC_Type, MRCC_##reg)
#define MRCC_BASE        DT_INST_REG_ADDR(0)
#define MRCC_CLKUNLOCK   (SYSCON_BASE + offsetof(SYSCON_Type, CLKUNLOCK))

#define MRCC_GATE_SET_OFFSET (MRCC_OFFSET(GLB_CC0_SET) - MRCC_OFFSET(GLB_CC0))
#define MRCC_GATE_CLR_OFFSET (MRCC_OFFSET(GLB_CC0_CLR) - MRCC_OFFSET(GLB_CC0))

/* All MRCC peripheral dividers share the same register layout. */
#define MRCC_DIV_MASK  (0xFU)
#define MRCC_DIV_RESET (0x20000000U)
#define MRCC_DIV_HALT  (0x40000000U)

static struct k_spinlock mrcc_lock;

static int mrcc_gate_offset(uint32_t cell)
{
	uint32_t reg = cell >> MRCC_GATE_REG_SHIFT;

	switch (reg) {
	case MRCC_OFFSET(GLB_CC0):
	case MRCC_OFFSET(GLB_CC1):
	case MRCC_OFFSET(GLB_CC2):
		return reg;
	default:
		LOG_ERR("Invalid MRCC gate specifier 0x%08x", cell);
		return -EINVAL;
	}
}

static uint32_t mrcc_unlock_config(void)
{
	uint32_t saved = sys_read32(MRCC_CLKUNLOCK);

	sys_write32(saved & ~SYSCON_CLKUNLOCK_LOCK_MASK, MRCC_CLKUNLOCK);
	return saved;
}

static int mrcc_set_gate(uint32_t cell, uint32_t alias)
{
	int reg = mrcc_gate_offset(cell);

	if (reg < 0) {
		return reg;
	}

	k_spinlock_key_t key = k_spin_lock(&mrcc_lock);
	uint32_t saved = mrcc_unlock_config();

	sys_write32(BIT(cell & MRCC_GATE_BIT_MASK), MRCC_BASE + reg + alias);
	sys_write32(saved, MRCC_CLKUNLOCK);
	k_spin_unlock(&mrcc_lock, key);
	return 0;
}

static int mrcc_on(const struct device *dev, clock_control_subsys_t subsys)
{
	return mrcc_set_gate((uintptr_t)subsys, MRCC_GATE_SET_OFFSET);
}

static int mrcc_off(const struct device *dev, clock_control_subsys_t subsys)
{
	return mrcc_set_gate((uintptr_t)subsys, MRCC_GATE_CLR_OFFSET);
}

static int mrcc_get_rate(const struct device *dev,
			 clock_control_subsys_t subsys, uint32_t *rate)
{
	uint32_t cell = (uintptr_t)subsys;
	int reg = mrcc_gate_offset(cell);
	uint32_t bit = cell & MRCC_GATE_BIT_MASK;

	if (reg < 0) {
		return reg;
	}

	if (reg == MRCC_OFFSET(GLB_CC1) &&
	    bit >= MRCC_MRCC_GLB_CC1_LPUART0_SHIFT &&
	    bit <= MRCC_MRCC_GLB_CC1_LPUART4_SHIFT) {
		uint32_t instance = bit - MRCC_MRCC_GLB_CC1_LPUART0_SHIFT;

		*rate = CLOCK_GetLpuartClkFreq(instance);
		return 0;
	}
	return -ENOTSUP;
}

static void mrcc_set_divider(uintptr_t reg, uint32_t divisor)
{
	uint32_t fields = MRCC_DIV_HALT | MRCC_DIV_RESET | MRCC_DIV_MASK;
	uint32_t value = divisor - 1U;

	if ((sys_read32(reg) & fields) == value) {
		return;
	}

	sys_write32(MRCC_DIV_HALT | MRCC_DIV_RESET, reg);
	sys_write32(MRCC_DIV_HALT | value, reg);
	sys_write32(value, reg);
}

static int mrcc_configure(const struct device *dev,
			  clock_control_subsys_t subsys, void *data)
{
	uint32_t value = (uintptr_t)subsys;
	uint32_t sel = value & MRCC_REG_MASK;
	uint32_t mux = (value >> MRCC_CFG_MUX_SHIFT) & MRCC_CFG_MUX_MASK;
	uint32_t div_offset = (value >> MRCC_CFG_DIV_REG_SHIFT) & MRCC_REG_MASK;
	uint32_t divisor = (value >> MRCC_CFG_DIVISOR_SHIFT) &
			   MRCC_CFG_DIVISOR_MASK;
	bool has_selector = sel != MRCC_CFG_NO_REG;
	bool has_divider = div_offset != MRCC_CFG_NO_REG;

	if ((value & MRCC_CFG_TAG) == 0U) {
		return 0;
	}
	if (!has_selector && !has_divider) {
		return 0;
	}

	k_spinlock_key_t key = k_spin_lock(&mrcc_lock);
	uint32_t saved = mrcc_unlock_config();

	if (has_selector) {
		sys_write32(mux, MRCC_BASE + sel);
	}
	if (has_divider) {
		mrcc_set_divider(MRCC_BASE + div_offset, divisor);
	}
	sys_write32(saved, MRCC_CLKUNLOCK);
	k_spin_unlock(&mrcc_lock, key);
	return 0;
}

static DEVICE_API(clock_control, mrcc_api) = {
	.on = mrcc_on,
	.off = mrcc_off,
	.get_rate = mrcc_get_rate,
	.configure = mrcc_configure,
};

DEVICE_DT_INST_DEFINE(0, NULL, NULL, NULL, NULL, PRE_KERNEL_1,
		      CONFIG_CLOCK_CONTROL_INIT_PRIORITY, &mrcc_api);
