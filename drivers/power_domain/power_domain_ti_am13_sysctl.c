/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Texas Instruments Incorporated
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT ti_am13_sysctl_power_domain

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/syscon.h>
#include <zephyr/pm/device.h>
#include <zephyr/sys/util.h>

#include <soc.h>

/* PWREN_SYSPERIPH is at AM13_SYSCTL_PWREN_BANK_STRIDE above PWREN_MCPERIPH */
#define AM13_SYSCTL_PWREN_MCPERIPH      0x1424U
#define AM13_SYSCTL_PWREN_BANK_STRIDE   0x10U
#define AM13_SYSCTL_PWREN_KEY_MASK      GENMASK(31, 24)
#define AM13_SYSCTL_PWREN_KEY           FIELD_PREP(AM13_SYSCTL_PWREN_KEY_MASK, 0x26U)
#define AM13_SYSCTL_PWREN_MCPERIPH_IDS  GENMASK(14, 0)
#define AM13_SYSCTL_PWREN_SYSPERIPH_IDS GENMASK(4, 0)

struct am13_pd_config {
	const struct device *sysctl;
	uint32_t reg;
	uint32_t mask;
};

static int am13_pd_set(const struct am13_pd_config *config, bool on)
{
	return syscon_update_bits(config->sysctl, config->reg,
				  AM13_SYSCTL_PWREN_KEY_MASK | config->mask,
				  AM13_SYSCTL_PWREN_KEY | (on ? config->mask : 0U));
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

#define AM13_PD_ID(inst) DT_INST_REG_ADDR(inst)

#define AM13_PD_BANK(inst) (AM13_PD_ID(inst) / 32U)

#define AM13_PD_BANK_IDS(inst)                                                                     \
	(AM13_PD_BANK(inst) == 0U   ? AM13_SYSCTL_PWREN_MCPERIPH_IDS                               \
	 : AM13_PD_BANK(inst) == 1U ? AM13_SYSCTL_PWREN_SYSPERIPH_IDS                              \
				    : 0U)

#define AM13_PD_VALID(inst) ((AM13_PD_BANK_IDS(inst) & BIT(AM13_PD_ID(inst) % 32U)) != 0U)

#define AM13_PD_INIT(inst)                                                                         \
	BUILD_ASSERT(AM13_PD_VALID(inst), "invalid AM13 power domain ID");                         \
	static const struct am13_pd_config am13_pd_config_##inst = {                               \
		.sysctl = DEVICE_DT_GET(DT_INST_PARENT(inst)),                                     \
		.reg = AM13_SYSCTL_PWREN_MCPERIPH +                                                \
		       (AM13_PD_BANK(inst) * AM13_SYSCTL_PWREN_BANK_STRIDE),                       \
		.mask = BIT(AM13_PD_ID(inst) % 32U),                                               \
	};                                                                                         \
	PM_DEVICE_DT_INST_DEFINE(inst, am13_pd_pm_action);                                         \
	DEVICE_DT_INST_DEFINE(inst, am13_pd_init, PM_DEVICE_DT_INST_GET(inst), NULL,               \
			      &am13_pd_config_##inst, PRE_KERNEL_1,                                \
			      CONFIG_POWER_DOMAIN_INIT_PRIORITY, NULL);

DT_INST_FOREACH_STATUS_OKAY(AM13_PD_INIT)
