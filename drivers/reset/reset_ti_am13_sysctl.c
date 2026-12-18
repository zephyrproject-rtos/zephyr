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

/* RSTCTL_ASSERT_MCPERIPH and RSTCTL_ASSERT_SYSPERIPH */
#define AM13_SYSCTL_NUM_BANKS 2U

/* The RSTCTL_* registers are write only and need this key in bits 31:24 */
#define AM13_SYSCTL_RSTCTL_KEY FIELD_PREP(GENMASK(31, 24), 0xB1U)

/* Bits below the key that can hold a RESETASSERT bit */
#define AM13_SYSCTL_RSTCTL_BITS 24U

struct reset_am13_config {
	const struct device *sysctl;
};

static int reset_am13_line_toggle(const struct device *dev, uint32_t id)
{
	const struct reset_am13_config *config = dev->config;
	uint32_t bank = id / AM13_RESET_BANK_SIZE;
	uint32_t bit = id % AM13_RESET_BANK_SIZE;

	if ((bank >= AM13_SYSCTL_NUM_BANKS) || (bit >= AM13_SYSCTL_RSTCTL_BITS)) {
		return -EINVAL;
	}

	return syscon_write_reg(config->sysctl,
				AM13_SYSCTL_RSTCTL_ASSERT + (bank * AM13_SYSCTL_BANK_STRIDE),
				AM13_SYSCTL_RSTCTL_KEY | BIT(bit));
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
