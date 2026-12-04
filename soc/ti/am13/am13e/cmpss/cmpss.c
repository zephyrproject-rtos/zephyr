/*
 * SPDX-FileCopyrightText: 2026 Texas Instruments Incorporated
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT ti_am13_cmpss

#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/reset.h>
#include <zephyr/irq.h>
#include <zephyr/pm/device.h>
#include <zephyr/pm/device_runtime.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>

#define CMPSS_COMPHYSCTL           0x02U
#define CMPSS_COMPDACHCTL          0x08U
#define CMPSS_COMPHYSCTL_COMPHYS   GENMASK(3, 0)
#define CMPSS_COMPDACCTL_SWLOADSEL BIT(7)

static void cmpss_update16(mm_reg_t reg, uint16_t mask, uint16_t val)
{
	unsigned int key = irq_lock();

	sys_write16((sys_read16(reg) & ~mask) | (val & mask), reg);
	irq_unlock(key);
}

struct cmpss_module_config {
	mm_reg_t base;
	struct reset_dt_spec reset;
	uint8_t hysteresis;
	bool dac_load_sync;
};

static int cmpss_module_pm_action(const struct device *dev, enum pm_device_action action)
{
	const struct cmpss_module_config *config = dev->config;
	int ret;

	switch (action) {
	case PM_DEVICE_ACTION_RESUME:
		sys_write16(FIELD_PREP(CMPSS_COMPHYSCTL_COMPHYS, config->hysteresis),
			    config->base + CMPSS_COMPHYSCTL);
		cmpss_update16(config->base + CMPSS_COMPDACHCTL, CMPSS_COMPDACCTL_SWLOADSEL,
			       config->dac_load_sync ? CMPSS_COMPDACCTL_SWLOADSEL : 0U);
		break;
	case PM_DEVICE_ACTION_TURN_OFF:
		/* reset clears the power register of the module, so do it when turning off PD */
		ret = reset_line_toggle_dt(&config->reset);
		if (ret != 0) {
			return ret;
		}
		break;
	case PM_DEVICE_ACTION_SUSPEND:
	case PM_DEVICE_ACTION_TURN_ON:
		break;
	default:
		return -ENOTSUP;
	}

	return 0;
}

static int cmpss_module_init(const struct device *dev)
{
	const struct cmpss_module_config *config = dev->config;
	int ret;

	if (!device_is_ready(config->reset.dev)) {
		return -ENODEV;
	}

	ret = pm_device_driver_init(dev, cmpss_module_pm_action);
	if (ret != 0) {
		return ret;
	}

	ret = pm_device_runtime_enable(dev);
	if (ret != 0) {
		return ret;
	}

	return pm_device_runtime_get(dev);
}

#define CMPSS_DAC_TERM(child) + DT_NODE_HAS_COMPAT(child, ti_am13_cmpss_dac)

#define CMPSS_LOW_INTERNAL_TERM(child)                                                             \
	+ COND_CODE_1(DT_NODE_HAS_COMPAT(child, ti_am13_cmpss_comparator),                         \
		      ((DT_REG_ADDR(child) == 1) && (DT_ENUM_IDX(child, ti_negative_input) != 1)), \
		      (0))

#define CMPSS_MODULE_DEFINE(node)                                                                  \
	BUILD_ASSERT((0 DT_FOREACH_CHILD_STATUS_OKAY(node, CMPSS_DAC_TERM)) == 0 ||                \
			     (0 DT_FOREACH_CHILD_STATUS_OKAY(node, CMPSS_LOW_INTERNAL_TERM)) == 0, \
		     "the low comparator needs ti,negative-input = \"pin\" if the CMPSS DAC is "   \
		     "enabled");                                                                   \
                                                                                                   \
	static const struct cmpss_module_config cmpss_module_config_##node = {                     \
		.base = DT_REG_ADDR(node),                                                         \
		.reset = RESET_DT_SPEC_GET(node),                                                  \
		.hysteresis = DT_PROP(node, ti_hysteresis),                                        \
		.dac_load_sync = DT_PROP(node, ti_dac_load_sync),                                  \
	};                                                                                         \
                                                                                                   \
	PM_DEVICE_DT_DEFINE(node, cmpss_module_pm_action);                                         \
	DEVICE_DT_DEFINE(node, cmpss_module_init, PM_DEVICE_DT_GET(node), NULL,                    \
			 &cmpss_module_config_##node, POST_KERNEL,                                 \
			 CONFIG_TI_AM13_CMPSS_INIT_PRIORITY, NULL);

DT_FOREACH_STATUS_OKAY(ti_am13_cmpss, CMPSS_MODULE_DEFINE)
