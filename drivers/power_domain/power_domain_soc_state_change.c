/*
 * Copyright 2024-25 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <zephyr/kernel.h>
#include <zephyr/pm/device.h>
#include <zephyr/pm/device_runtime.h>
#include <zephyr/pm/pm.h>

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(power_domain_soc_state_change, CONFIG_POWER_DOMAIN_LOG_LEVEL);

struct pd_onoff_state {
	enum pm_state state;
	uint8_t substate_id;
};

struct pd_deviceonoff_config {
	const struct pd_onoff_state *onoff_power_states;
	size_t onoff_power_states_len;
};

struct pd_visitor_context {
	const struct device *domain;
	enum pm_device_action action;
};

static int pd_domain_visitor(const struct device *dev, void *context)
{
	struct pd_visitor_context *visitor_context = context;

	/* Only run action if the device is on the specified domain */
	if (!dev->pm || (dev->pm_base->domain != visitor_context->domain)) {
		return 0;
	}

	/* In case device is active, first suspend it before turning it off */
	if ((visitor_context->action == PM_DEVICE_ACTION_TURN_OFF) &&
	    (dev->pm_base->state == PM_DEVICE_STATE_ACTIVE)) {
		(void)pm_device_action_run(dev, PM_DEVICE_ACTION_SUSPEND);
		atomic_set_bit(&dev->pm_base->flags, PM_DEVICE_FLAG_PD_SUSPENDED);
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
	const struct pm_state_info *next;
	struct pd_visitor_context context = {.domain = dev};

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
		LOG_DBG("%s: suspending", dev->name);
		next = pm_state_next_get(_current_cpu->id);
		if (next == NULL) {
			break;
		}

		/*
		 * Match the substate as well: several states of one SoC can share
		 * the same pm_state and differ only in their substate-id, such as
		 * the Stop modes of STM32 which are all suspend-to-idle.
		 */
		for (size_t i = 0; i < config->onoff_power_states_len; i++) {
			if ((next->state == config->onoff_power_states[i].state) &&
			    (next->substate_id == config->onoff_power_states[i].substate_id)) {
				/* Notify devices on the domain that power is going down */
				context.action = PM_DEVICE_ACTION_TURN_OFF;
				(void)device_supported_foreach(dev, pd_domain_visitor, &context);
				break;
			}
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
		({									\
			.state = PM_STATE_DT_INIT(DT_PHANDLE_BY_IDX(node_id, prop_name, i)),	\
			.substate_id = DT_PROP_OR(DT_PHANDLE_BY_IDX(node_id, prop_name, i),	\
						  substate_id, 0),			\
		},), ())

#define POWER_DOMAIN_DEVICE_ONOFF_STATES(id, node_id)					\
	static const struct pd_onoff_state onoff_states_##id[] = {			\
		LISTIFY(DT_PROP_LEN_OR(node_id, onoff_power_states, 0),			\
			PM_STATE_FROM_DT, (), node_id, onoff_power_states)		\
	};

#define POWER_DOMAIN_DEVICE(id)								\
	POWER_DOMAIN_DEVICE_ONOFF_STATES(id, DT_DRV_INST(id))				\
											\
	static const struct pd_deviceonoff_config pd_deviceonoff_##id##_cfg = {		\
		.onoff_power_states = onoff_states_##id,				\
		.onoff_power_states_len = ARRAY_SIZE(onoff_states_##id),		\
	};										\
	PM_DEVICE_DT_INST_DEFINE(id, pd_pm_action);					\
	DEVICE_DT_INST_DEFINE(id, NULL, PM_DEVICE_DT_INST_GET(id),			\
			      NULL, &pd_deviceonoff_##id##_cfg, PRE_KERNEL_1,		\
			      CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, NULL);

DT_INST_FOREACH_STATUS_OKAY(POWER_DOMAIN_DEVICE)
