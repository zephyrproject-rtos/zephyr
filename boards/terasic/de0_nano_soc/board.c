/*
 * Copyright (c) 2026 Eric Girardeau
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/devicetree.h>
#include <zephyr/platform/hooks.h>
#include <zephyr/arch/cpu.h>
#include <zephyr/sys/util.h>

/* HPS Reset Manager, peripheral module reset register */
#define RSTMGR_PERMODRST 0xFFD05014U
#define PERMODRST_I2C0   BIT(12)
#define PERMODRST_GPIO1  BIT(26)

/* PL310 L2 cache controller */
#define L2C_BASE          0xFFFEF000U
#define L2C_CTRL          (L2C_BASE + 0x100U)
#define L2C_AUX_CTRL      (L2C_BASE + 0x104U)
#define L2C_CACHE_SYNC    (L2C_BASE + 0x730U)
#define L2C_CLEAN_INV_WAY (L2C_BASE + 0x7FCU)
#define L2C_CTRL_EN       BIT(0)
#define L2C_AUX_ASSOC_16  BIT(16)

/*
 * U-Boot leaves the L2 cache enabled. Zephyr has no PL310 driver for this
 * SoC yet, so cache maintenance would not reach the L2: clean, invalidate
 * and disable it.
 */
static void l2_cache_disable(void)
{
	uint32_t ways;

	if ((sys_read32(L2C_CTRL) & L2C_CTRL_EN) == 0U) {
		return;
	}

	/* One bit per way: the L2 has either 8 or 16 ways */
	ways = ((sys_read32(L2C_AUX_CTRL) & L2C_AUX_ASSOC_16) != 0U) ? 0xFFFFU : 0xFFU;

	/* Write dirty lines back to DDR and invalidate all ways */
	sys_write32(ways, L2C_CLEAN_INV_WAY);
	while ((sys_read32(L2C_CLEAN_INV_WAY) & ways) != 0U) {
	}

	/* Drain the L2 internal buffers before turning it off */
	sys_write32(0U, L2C_CACHE_SYNC);
	while ((sys_read32(L2C_CACHE_SYNC) & BIT(0)) != 0U) {
	}

	sys_write32(0U, L2C_CTRL);
	__DSB();
}

void board_early_init_hook(void)
{
	l2_cache_disable();

	/*
	 * U-Boot leaves I2C0 (ADXL345 G-sensor) and GPIO1 (user LED and push
	 * button) in reset, and the Cyclone V devicetree has no Reset Manager
	 * node the i2c_dw and gpio_dw drivers could use.
	 */
	if (DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(i2c0))) {
		sys_clear_bits(RSTMGR_PERMODRST, PERMODRST_I2C0);
	}

	if (DT_NODE_HAS_STATUS_OKAY(DT_NODELABEL(gpio1))) {
		sys_clear_bits(RSTMGR_PERMODRST, PERMODRST_GPIO1);
	}
}
