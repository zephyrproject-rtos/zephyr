/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Texas Instruments Incorporated
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT ti_am13_sysctl_reset

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/reset.h>
#include <zephyr/drivers/syscon.h>
#include <zephyr/dt-bindings/reset/ti_am13_reset.h>
#include <zephyr/sys/util.h>

/* RSTCTL_ASSERT_MCPERIPH register offset. */
#define AM13_SYSCTL_RSTCTL_ASSERT 0x1428U
#define AM13_SYSCTL_BANK_STRIDE   0x10U

/* The RSTCTL_* registers are write only and need this key in bits 31:24 */
#define AM13_SYSCTL_RSTCTL_KEY FIELD_PREP(GENMASK(31, 24), 0xB1U)

struct reset_am13_config {
	const struct device *sysctl;
};

/* Implemented reset bits of each bank */
static const uint32_t reset_am13_bank_mask[] = {
	GENMASK(14, 0), /* MCPERIPH */
	GENMASK(4, 0),  /* SYSPERIPH */
};

BUILD_ASSERT(AM13_RESET_SYSPERIPH_BASE == 32, "reset IDs assume 32 bits per bank");

static int reset_am13_line_toggle(const struct device *dev, uint32_t id)
{
	const struct reset_am13_config *config = dev->config;
	uint32_t bank = id / 32U;
	uint32_t mask = BIT(id % 32U);

	if ((bank >= ARRAY_SIZE(reset_am13_bank_mask)) ||
	    ((reset_am13_bank_mask[bank] & mask) == 0U)) {
		return -EINVAL;
	}

	return syscon_write_reg(config->sysctl,
				AM13_SYSCTL_RSTCTL_ASSERT + (bank * AM13_SYSCTL_BANK_STRIDE),
				AM13_SYSCTL_RSTCTL_KEY | mask);
}

static int reset_am13_init(const struct device *dev)
{
	const struct reset_am13_config *config = dev->config;

	return device_is_ready(config->sysctl) ? 0 : -ENODEV;
}

static DEVICE_API(reset, reset_am13_api) = {
	.line_toggle = reset_am13_line_toggle,
};

#define RESET_AM13_INIT(inst)                                                                      \
	static const struct reset_am13_config reset_am13_config_##inst = {                         \
		.sysctl = DEVICE_DT_GET(DT_INST_PARENT(inst)),                                     \
	};                                                                                         \
	DEVICE_DT_INST_DEFINE(inst, reset_am13_init, NULL, NULL, &reset_am13_config_##inst,        \
			      PRE_KERNEL_1, CONFIG_RESET_INIT_PRIORITY, &reset_am13_api);

DT_INST_FOREACH_STATUS_OKAY(RESET_AM13_INIT)
