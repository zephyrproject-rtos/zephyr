/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Texas Instruments Incorporated
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT ti_am13_sysctl_power_domain

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/dt-bindings/power/ti_am13_power.h>
#include <zephyr/pm/device.h>
#include <zephyr/spinlock.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

#include <soc.h>

/* PWREN_SYSPERIPH is at AM13_SYSCTL_PWREN_BANK_STRIDE above PWREN_MCPERIPH */
#define AM13_SYSCTL_PWREN_MCPERIPH      0x1424U
#define AM13_SYSCTL_PWREN_BANK_STRIDE   0x10U
#define AM13_SYSCTL_PWREN_KEY_MASK      GENMASK(31, 24)
#define AM13_SYSCTL_PWREN_KEY           FIELD_PREP(AM13_SYSCTL_PWREN_KEY_MASK, 0x26U)
#define AM13_SYSCTL_PWREN_MCPERIPH_IDS  GENMASK(14, 0)
#define AM13_SYSCTL_PWREN_SYSPERIPH_IDS GENMASK(4, 0)

BUILD_ASSERT(AM13_PD_SYSPERIPH_BASE == 32, "power domain IDs assume 32 bits per bank");

struct am13_pd_config {
	mm_reg_t pwren;
	uint32_t mask;
};

/* All domains of a bank share one PWREN register */
static struct k_spinlock am13_pd_lock;

static void am13_pd_set(const struct am13_pd_config *config, bool on)
{
	k_spinlock_key_t key = k_spin_lock(&am13_pd_lock);
	uint32_t val = sys_read32(config->pwren) & ~AM13_SYSCTL_PWREN_KEY_MASK;

	if (on) {
		val |= config->mask;
	} else {
		val &= ~config->mask;
	}

	sys_write32(AM13_SYSCTL_PWREN_KEY | val, config->pwren);

	k_spin_unlock(&am13_pd_lock, key);
}

static int am13_pd_pm_action(const struct device *dev, enum pm_device_action action)
{
	const struct am13_pd_config *config = dev->config;

	switch (action) {
	case PM_DEVICE_ACTION_RESUME:
		am13_pd_set(config, true);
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
		am13_pd_set(config, false);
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
		.pwren = DT_REG_ADDR(DT_INST_PARENT(inst)) + AM13_SYSCTL_PWREN_MCPERIPH +          \
			 AM13_PD_BANK(inst) * AM13_SYSCTL_PWREN_BANK_STRIDE,                       \
		.mask = BIT(AM13_PD_ID(inst) % 32U),                                               \
	};                                                                                         \
	PM_DEVICE_DT_INST_DEFINE(inst, am13_pd_pm_action);                                         \
	DEVICE_DT_INST_DEFINE(inst, am13_pd_init, PM_DEVICE_DT_INST_GET(inst), NULL,               \
			      &am13_pd_config_##inst, PRE_KERNEL_1,                                \
			      CONFIG_POWER_DOMAIN_INIT_PRIORITY, NULL);

DT_INST_FOREACH_STATUS_OKAY(AM13_PD_INIT)
