/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Texas Instruments Incorporated
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT ti_am13_sysctl_power_domain

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/syscon.h>
#include <zephyr/dt-bindings/power/ti_am13_power.h>
#include <zephyr/pm/device.h>
#include <zephyr/sys/util.h>

#include <soc.h>

/* PWREN_SYSPERIPH is at AM13_SYSCTL_PWREN_BANK_STRIDE above PWREN_MCPERIPH */
#define AM13_SYSCTL_PWREN_MCPERIPH      0x1424U
#define AM13_SYSCTL_PWREN_BANK_STRIDE   0x10U
#define AM13_SYSCTL_PWREN_KEY_MASK      GENMASK(31, 24)
#define AM13_SYSCTL_PWREN_KEY           FIELD_PREP(AM13_SYSCTL_PWREN_KEY_MASK, 0x26U)

/* PWREN_MCPERIPH and PWREN_SYSPERIPH */
#define AM13_SYSCTL_PWREN_NUM_BANKS 2U

/* Bits below the key that can hold a power enable bit */
#define AM13_SYSCTL_PWREN_BITS 24U

struct am13_pd_config {
	const struct device *sysctl;
	uint32_t id;
};

static int am13_pd_set(const struct am13_pd_config *config, bool on)
{
	uint32_t bank = config->id / AM13_PD_BANK_SIZE;
	uint32_t bit = config->id % AM13_PD_BANK_SIZE;
	uint32_t reg = AM13_SYSCTL_PWREN_MCPERIPH + (bank * AM13_SYSCTL_PWREN_BANK_STRIDE);

	if ((bank >= AM13_SYSCTL_PWREN_NUM_BANKS) || (bit >= AM13_SYSCTL_PWREN_BITS)) {
		return -EINVAL;
	}

	return syscon_update_bits(config->sysctl, reg, AM13_SYSCTL_PWREN_KEY_MASK | BIT(bit),
				  AM13_SYSCTL_PWREN_KEY | (on ? BIT(bit) : 0U));
}

static int am13_pd_pm_action(const struct device *dev, enum pm_device_action action)
{
	const struct am13_pd_config *config = dev->config;
	int ret;

	switch (action) {
	case PM_DEVICE_ACTION_RESUME:
		ret = am13_pd_set(config, true);
		if (ret != 0) {
			return ret;
		}
		/* Bus isolation needs a few ULPCLK cycles to release */
		msp_delay_peripheral_startup();
		if (IS_ENABLED(CONFIG_PM_DEVICE_POWER_DOMAIN)) {
			pm_device_children_action_run(dev, PM_DEVICE_ACTION_TURN_ON, NULL);
		}
		break;
	case PM_DEVICE_ACTION_SUSPEND:
		if (IS_ENABLED(CONFIG_PM_DEVICE_POWER_DOMAIN)) {
			pm_device_children_action_run(dev, PM_DEVICE_ACTION_TURN_OFF, NULL);
		}
		ret = am13_pd_set(config, false);
		if (ret != 0) {
			return ret;
		}
		break;
	case PM_DEVICE_ACTION_TURN_ON:
	case PM_DEVICE_ACTION_TURN_OFF:
		break;
	default:
		return -ENOTSUP;
	}

	return 0;
}

static int am13_pd_init(const struct device *dev)
{
	const struct am13_pd_config *config = dev->config;

	if (!device_is_ready(config->sysctl)) {
		return -ENODEV;
	}

	return pm_device_driver_init(dev, am13_pd_pm_action);
}

#define AM13_PD_INIT(inst)                                                                         \
	static const struct am13_pd_config am13_pd_config_##inst = {                               \
		.sysctl = DEVICE_DT_GET(DT_INST_PARENT(inst)),                                     \
		.id = DT_INST_REG_ADDR(inst),                                                      \
	};                                                                                         \
	PM_DEVICE_DT_INST_DEFINE(inst, am13_pd_pm_action);                                         \
	DEVICE_DT_INST_DEFINE(inst, am13_pd_init, PM_DEVICE_DT_INST_GET(inst), NULL,               \
			      &am13_pd_config_##inst, PRE_KERNEL_1,                                \
			      CONFIG_POWER_DOMAIN_INIT_PRIORITY, NULL);

DT_INST_FOREACH_STATUS_OKAY(AM13_PD_INIT)
