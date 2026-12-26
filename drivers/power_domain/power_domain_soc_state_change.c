/*
 * Copyright 2024-26 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <zephyr/kernel.h>
#include <zephyr/pm/device.h>
#include <zephyr/pm/device_runtime.h>
#include <zephyr/pm/pm.h>

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(power_domain_soc_state_change, CONFIG_POWER_DOMAIN_LOG_LEVEL);

/* Indicates the end of the onoff_power_states array */
#define POWER_DOMAIN_DEVICE_ONOFF_STATE_MARKER 0xFF

struct pd_deviceonoff_config {
	uint8_t *onoff_power_states;
};

struct pd_visitor_context {
	const struct device *domain;
	enum pm_device_action action;
};

static int pd_check_runtime_suspend(const struct device *dev, void *context)
{
	const struct pd_visitor_context *visitor_context = context;

	if (dev->pm != NULL && dev->pm_base->domain == visitor_context->domain &&
	    dev->pm_base->state == PM_DEVICE_STATE_SUSPENDING) {
		return -EBUSY;
	}

	return 0;
}

static int pd_domain_visitor(const struct device *dev, void *context)
{
	struct pd_visitor_context *visitor_context = context;
	int ret;

	/* Only run action if the device is on the specified domain */
	if (!dev->pm || (dev->pm_base->domain != visitor_context->domain)) {
		return 0;
	}

	if (visitor_context->action == PM_DEVICE_ACTION_SUSPEND) {
		if (dev->pm_base->state != PM_DEVICE_STATE_ACTIVE) {
			return 0;
		}

		ret = pm_device_action_run(dev, PM_DEVICE_ACTION_SUSPEND);
		if (ret < 0) {
			/*
			 * System PM ignores these values when returned by a device.
			 * This domain must still veto power loss when one of its
			 * children cannot suspend.
			 */
			if (ret == -ENOSYS || ret == -ENOTSUP || ret == -EALREADY) {
				return -EBUSY;
			}
			return ret;
		}

		atomic_set_bit(&dev->pm_base->flags, PM_DEVICE_FLAG_PD_SUSPENDED);
		return 0;
	}

	if (visitor_context->action == PM_DEVICE_ACTION_RESUME) {
		if (!atomic_test_bit(&dev->pm_base->flags, PM_DEVICE_FLAG_PD_SUSPENDED)) {
			return 0;
		}

		ret = pm_device_action_run(dev, PM_DEVICE_ACTION_RESUME);
		if (ret < 0) {
			LOG_ERR("%s: failed to roll back suspend (%d)", dev->name, ret);
		} else {
			atomic_clear_bit(&dev->pm_base->flags, PM_DEVICE_FLAG_PD_SUSPENDED);
		}
		return 0;
	}

	(void)pm_device_action_run(dev, visitor_context->action);

	/* Resume devices the domain suspended above; the system sweep that
	 * normally pairs SUSPEND with RESUME never tracked them. Leave the device
	 * suspended if powering it back up failed.
	 */
	if ((visitor_context->action == PM_DEVICE_ACTION_TURN_ON) &&
	    atomic_test_and_clear_bit(&dev->pm_base->flags, PM_DEVICE_FLAG_PD_SUSPENDED)) {
		if (atomic_test_bit(&dev->pm_base->flags, PM_DEVICE_FLAG_TURN_ON_FAILED)) {
			LOG_WRN("%s: not resuming, power up failed", dev->name);
		} else {
			(void)pm_device_action_run(dev, PM_DEVICE_ACTION_RESUME);
		}
	}
	return 0;
}

static int pd_pm_action(const struct device *dev, enum pm_device_action action)
{
	const struct pd_deviceonoff_config *config = dev->config;
	uint8_t i = 0;
	const struct pm_state_info *next;
	enum pm_state state;
	struct pd_visitor_context context = {.domain = dev};
	int ret;

	switch (action) {
	case PM_DEVICE_ACTION_RESUME:
		LOG_DBG("%s: resuming", dev->name);
		/*
		 * Anything on the domain may be waiting for its power-up: the
		 * devices the domain turned off on the way into a low-power
		 * state, and the ones that initialised while the domain itself
		 * was suspended -- those were told they had no power and skipped
		 * their own power-up. Hand it to all of them without looking at
		 * which state is coming next; a device that is already powered
		 * answers -EALREADY and nothing happens to it.
		 */
		context.action = PM_DEVICE_ACTION_TURN_ON;
		(void)device_supported_foreach(dev, pd_domain_visitor, &context);
		break;
	case PM_DEVICE_ACTION_SUSPEND:
		next = pm_state_next_get(_current_cpu->id);
		/* Runtime suspend cannot represent a SoC power-state transition. */
		if (next == NULL || next->state == PM_STATE_ACTIVE) {
			return -ENOTSUP;
		}
		LOG_DBG("%s: suspending", dev->name);
		state = next->state;

		while (config->onoff_power_states[i] != POWER_DOMAIN_DEVICE_ONOFF_STATE_MARKER) {
			/* Check if need to do the turn off action for this state */
			if (state == config->onoff_power_states[i]) {
				/* Do not remove power while an asynchronous suspend is pending. */
				if (IS_ENABLED(CONFIG_PM_DEVICE_RUNTIME_ASYNC)) {
					ret = device_supported_foreach(
						dev, pd_check_runtime_suspend, &context);
					if (ret < 0) {
						return ret;
					}
				}

				/*
				 * Suspend active children first so a rejection can be
				 * rolled back before power-down notifications start.
				 */
				context.action = PM_DEVICE_ACTION_SUSPEND;
				ret = device_supported_foreach(dev, pd_domain_visitor, &context);
				if (ret < 0) {
					context.action = PM_DEVICE_ACTION_RESUME;
					(void)device_supported_foreach(dev, pd_domain_visitor,
								       &context);
					return ret;
				}

				/* Notify devices on the domain that power is going down */
				context.action = PM_DEVICE_ACTION_TURN_OFF;
				(void)device_supported_foreach(dev, pd_domain_visitor, &context);
				/* No need to go through the rest of the array of states */
				break;
			}
			i++;
		}
		break;
	case PM_DEVICE_ACTION_TURN_ON:
		break;
	case PM_DEVICE_ACTION_TURN_OFF:
		break;
	default:
		return -ENOTSUP;
	}

	return 0;
}

#define DT_DRV_COMPAT power_domain_soc_state_change

#define PM_STATE_FROM_DT(i, node_id, prop_name)						\
	COND_CODE_1(DT_NODE_HAS_STATUS(DT_PHANDLE_BY_IDX(node_id, prop_name, i), okay),	\
		(PM_STATE_DT_INIT(DT_PHANDLE_BY_IDX(node_id, prop_name, i)),), ())

#define POWER_DOMAIN_DEVICE_ONOFF_STATES(id, node_id)					\
	uint8_t onoff_states_##id[] = {							\
		LISTIFY(DT_PROP_LEN_OR(node_id, onoff_power_states, 0),			\
			PM_STATE_FROM_DT, (), node_id, onoff_power_states)		\
		POWER_DOMAIN_DEVICE_ONOFF_STATE_MARKER					\
	};

#define POWER_DOMAIN_DEVICE(id)								\
	POWER_DOMAIN_DEVICE_ONOFF_STATES(id, DT_DRV_INST(id))				\
											\
	static const struct pd_deviceonoff_config pd_deviceonoff_##id##_cfg = {		\
		.onoff_power_states = onoff_states_##id,				\
	};										\
	PM_DEVICE_DT_INST_DEFINE(id, pd_pm_action);					\
	DEVICE_DT_INST_DEFINE(id, NULL, PM_DEVICE_DT_INST_GET(id),			\
			      NULL, &pd_deviceonoff_##id##_cfg, PRE_KERNEL_1,		\
			      CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, NULL);

DT_INST_FOREACH_STATUS_OKAY(POWER_DOMAIN_DEVICE)
