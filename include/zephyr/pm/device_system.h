/*
 * SPDX-FileCopyrightText: Copyright 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Internal interfaces for system-managed device power management.
 * @ingroup subsys_pm_device
 */

#ifndef ZEPHYR_INCLUDE_PM_DEVICE_SYSTEM_H_
#define ZEPHYR_INCLUDE_PM_DEVICE_SYSTEM_H_

/** @cond INTERNAL_HIDDEN */

#include <zephyr/pm/device.h>

#ifdef CONFIG_PM_DEVICE_SYSTEM_MANAGED_POWER_LOSS
#include <zephyr/pm/pm.h>
#endif

struct pm_state_info;

struct pm_device_domain_member {
	device_handle_t device;
	device_handle_t domain;
	bool unsupported_topology;
};

/* The driver has a PM object and can restore context without a preceding TURN_OFF. */
static inline void pm_device_init_power_loss_safe(const struct device *dev)
{
#ifdef CONFIG_PM_DEVICE_SYSTEM_MANAGED_POWER_LOSS
	atomic_set_bit(&dev->pm_base->flags, PM_DEVICE_FLAG_POWER_LOSS_SAFE);
#else
	ARG_UNUSED(dev);
#endif
}

static inline bool z_pm_device_system_in_transition(void)
{
#ifdef CONFIG_PM_DEVICE_SYSTEM_MANAGED_POWER_LOSS
	/* Checked system PM is single-CPU and holds the next state until recovery. */
	return pm_state_next_get(0)->state != PM_STATE_ACTIVE;
#else
	return false;
#endif
}

static inline bool z_pm_device_system_io_ready(const struct device *dev)
{
#ifdef CONFIG_PM_DEVICE_SYSTEM_MANAGED_POWER_LOSS
	enum pm_device_state state;
	int ret;

	if (!device_is_ready(dev)) {
		return false;
	}
	ret = pm_device_state_get(dev, &state);
	return ret == -ENOSYS || (ret == 0 && state == PM_DEVICE_STATE_ACTIVE);
#else
	ARG_UNUSED(dev);
	return true;
#endif
}

#ifdef CONFIG_PM_DEVICE_SYSTEM_MANAGED_POWER_LOSS
/* The state-change backend supplies the topology, not the suspend/restore policy. */
int pm_device_power_loss_foreach(const struct pm_state_info *state,
				 device_visitor_callback_t visitor, void *context,
				 const struct device **unsupported_topology);
#endif

/** @endcond */

#endif /* ZEPHYR_INCLUDE_PM_DEVICE_SYSTEM_H_ */
