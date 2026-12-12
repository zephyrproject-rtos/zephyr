/*
 * Copyright 2024-2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <zephyr/kernel.h>
#include <zephyr/pm/device.h>
#include <zephyr/pm/device_runtime.h>
#include <zephyr/pm/pm.h>
#include <zephyr/pm/policy.h>

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(power_domain_soc_state_change, CONFIG_POWER_DOMAIN_LOG_LEVEL);

struct pd_deviceonoff_config {
	struct pm_state_constraints *onoff_power_states;
};

static bool pd_has_member(const struct device *domain, const struct device *dev)
{
	return dev != NULL && dev->pm_base != NULL && dev->pm_base->domain == domain;
}

#ifdef CONFIG_POWER_DOMAIN_SOC_PM_STATE_RUNTIME
struct pd_runtime_data {
	bool constrained;
};

static bool pd_has_dt_member(const struct device *domain, const struct device *dev)
{
	return dev != NULL && dev->dt_soc_power_domain == domain;
}

static void pd_set_constraints(const struct device *dev, bool hold)
{
	const struct pd_deviceonoff_config *config = dev->config;
	struct pd_runtime_data *data = dev->data;

	if (hold != data->constrained) {
		if (hold) {
			pm_policy_state_constraints_get(config->onoff_power_states);
		} else {
			pm_policy_state_constraints_put(config->onoff_power_states);
		}
		data->constrained = hold;
	}
}

static int pd_check_nested(const struct device *dev, void *context)
{
	return (pd_has_member(context, dev) || pd_has_dt_member(context, dev)) ? -ENOTSUP : 0;
}

static int pd_check_member(const struct device *dev, void *context)
{
	if (!pd_has_member(context, dev)) {
		if (pd_has_dt_member(context, dev)) {
			LOG_ERR("%s: missing power domain PM support", dev->name);
		}
		return 0;
	}
	if (atomic_test_bit(&dev->pm_base->flags, PM_DEVICE_FLAG_PD) ||
	    device_supported_foreach(dev, pd_check_nested, (void *)dev) < 0) {
		LOG_ERR("%s: nested domains are not supported", dev->name);
		return -ENOTSUP;
	}
	return 0;
}

static int pd_prepare_member(const struct device *dev, void *context)
{
	struct pm_device_base *pm;
	int ret;

	if (!pd_has_member(context, dev)) {
		return pd_has_dt_member(context, dev) ? -ENOTSUP : 0;
	}
	pm = dev->pm_base;
	if (!device_is_ready(dev) || !pm_device_runtime_is_enabled(dev) || pm_device_is_busy(dev) ||
	    pm_device_wakeup_is_enabled(dev) ||
	    (pm->state != PM_DEVICE_STATE_SUSPENDED && pm->state != PM_DEVICE_STATE_OFF)) {
		return -EBUSY;
	}
	if (pm->state == PM_DEVICE_STATE_OFF ||
	    atomic_test_bit(&pm->flags, PM_DEVICE_FLAG_PD_PREPARED)) {
		return 0;
	}

	ret = device_supported_foreach(dev, pd_prepare_member, context);
	if (ret < 0) {
		return ret;
	}
	/* Prepare the hardware without recording a power-off that may never occur. */
	ret = pm->action_cb(dev, PM_DEVICE_ACTION_TURN_OFF);
	if (ret < 0) {
		return ret;
	}
	atomic_set_bit(&pm->flags, PM_DEVICE_FLAG_PD_PREPARED);
	return 0;
}

static int pd_clear_prepared(const struct device *dev, void *context)
{
	if (pd_has_member(context, dev)) {
		atomic_clear_bit(&dev->pm_base->flags, PM_DEVICE_FLAG_PD_PREPARED);
	}
	return 0;
}

static int pd_record_loss(const struct device *dev, void *context)
{
	if (pd_has_member(context, dev)) {
		dev->pm_base->state = PM_DEVICE_STATE_OFF;
		atomic_clear_bit(&dev->pm_base->flags, PM_DEVICE_FLAG_TURN_ON_FAILED);
	}
	return 0;
}

static int pd_restore_member(const struct device *dev, void *context)
{
	int ret;

	if (!pd_has_member(context, dev) || dev->pm_base->state != PM_DEVICE_STATE_OFF) {
		return 0;
	}
	if (!device_is_ready(dev)) {
		return -ENODEV;
	}
	ret = device_required_foreach(dev, pd_restore_member, context);
	if (ret < 0) {
		return ret;
	}

	/* Keep a failed member OFF so a later domain get can retry it. */
	ret = dev->pm_base->action_cb(dev, PM_DEVICE_ACTION_TURN_ON);
	if (ret < 0) {
		return ret;
	}
	dev->pm_base->state = PM_DEVICE_STATE_SUSPENDED;
	return 0;
}

static int pd_pm_action(const struct device *dev, enum pm_device_action action)
{
	const struct pd_deviceonoff_config *config = dev->config;
	const struct pd_runtime_data *data = dev->data;
	int ret;

	switch (action) {
	case PM_DEVICE_ACTION_SUSPEND:
		/* Initial runtime enable is not a last put; members may not be initialized. */
		if (!pm_device_runtime_is_enabled(dev) || config->onoff_power_states->count == 0) {
			return 0;
		}
		if (!device_is_ready(dev)) {
			return -ENODEV;
		}
		ret = device_supported_foreach(dev, pd_prepare_member, (void *)dev);
		(void)device_supported_foreach(dev, pd_clear_prepared, (void *)dev);
		if (ret < 0) {
			return ret;
		}
		pd_set_constraints(dev, false);
		return 0;
	case PM_DEVICE_ACTION_RESUME:
		pd_set_constraints(dev, true);
		ret = device_supported_foreach(dev, pd_restore_member, (void *)dev);
		return MIN(ret, 0);
	case PM_DEVICE_ACTION_TURN_OFF:
		(void)device_supported_foreach(dev, pd_record_loss, (void *)dev);
		return data->constrained ? -EPERM : 0;
	case PM_DEVICE_ACTION_TURN_ON:
		return 0;
	default:
		return -ENOTSUP;
	}
}

static int pd_init(const struct device *dev)
{
	const struct pd_deviceonoff_config *config = dev->config;
	int ret;

	if (config->onoff_power_states->count == 0) {
		return 0;
	}
	pd_set_constraints(dev, true);
	atomic_set_bit(&dev->pm_base->flags, PM_DEVICE_FLAG_PD_RUNTIME_REQUIRED);
	if (dev->pm_base->domain != NULL) {
		LOG_ERR("%s: nested domains are not supported", dev->name);
		return -ENOTSUP;
	}
	ret = device_supported_foreach(dev, pd_check_member, (void *)dev);
	return MIN(ret, 0);
}

#define PD_RUNTIME_DATA(id) static struct pd_runtime_data pd_data_##id
#define PD_RUNTIME_DATA_GET(id) (&pd_data_##id)
#else
#define pd_init NULL
#define PD_RUNTIME_DATA(id)
#define PD_RUNTIME_DATA_GET(id) NULL

struct pd_visitor_context {
	const struct device *domain;
	enum pm_device_action action;
};

static int pd_domain_visitor(const struct device *dev, void *context)
{
	struct pd_visitor_context *visitor_context = context;

	/* Only run action if the device is on the specified domain */
	if (!pd_has_member(visitor_context->domain, dev)) {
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
	enum pm_state state;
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
		state = next->state;

		for (size_t i = 0; i < config->onoff_power_states->count; i++) {
			/* Check if need to do the turn off action for this state */
			if (state == config->onoff_power_states->list[i].state) {
				/* Notify devices on the domain that power is going down */
				context.action = PM_DEVICE_ACTION_TURN_OFF;
				(void)device_supported_foreach(dev, pd_domain_visitor, &context);
				/* No need to go through the rest of the array of states */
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
#endif

#define DT_DRV_COMPAT power_domain_soc_state_change

#define PM_STATE_FROM_DT(i, node_id, prop_name)						\
	COND_CODE_1(DT_NODE_HAS_STATUS(DT_PHANDLE_BY_IDX(node_id, prop_name, i), okay),	\
		(PM_STATE_CONSTRAINT_INIT(DT_PHANDLE_BY_IDX(node_id, prop_name, i)),), ())

#define POWER_DOMAIN_DEVICE_ONOFF_STATES(id, node_id)					\
	static struct pm_state_constraint onoff_states_##id[] = {			\
		LISTIFY(DT_PROP_LEN_OR(node_id, onoff_power_states, 0),			\
			PM_STATE_FROM_DT, (), node_id, onoff_power_states)		\
	};										\
	static struct pm_state_constraints constraints_##id = {				\
		.list = onoff_states_##id,						\
		.count = ARRAY_SIZE(onoff_states_##id),					\
	};

#define POWER_DOMAIN_DEVICE(id)								\
	POWER_DOMAIN_DEVICE_ONOFF_STATES(id, DT_DRV_INST(id))				\
	BUILD_ASSERT(!IS_ENABLED(CONFIG_POWER_DOMAIN_SOC_PM_STATE_RUNTIME) ||		\
		     ARRAY_SIZE(onoff_states_##id) == 0 ||				\
		     !DT_PROP_OR(DT_DRV_INST(id), zephyr_deferred_init, 0),		\
		     "A power-losing SoC domain must initialize at boot");		\
	PD_RUNTIME_DATA(id);								\
	static const struct pd_deviceonoff_config pd_deviceonoff_##id##_cfg = {		\
		.onoff_power_states = &constraints_##id,					\
	};										\
	PM_DEVICE_DT_INST_DEFINE(id, pd_pm_action);					\
	DEVICE_DT_INST_DEFINE(id, pd_init, PM_DEVICE_DT_INST_GET(id),			\
			      PD_RUNTIME_DATA_GET(id), &pd_deviceonoff_##id##_cfg,		\
			      PRE_KERNEL_1, CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, NULL);

DT_INST_FOREACH_STATUS_OKAY(POWER_DOMAIN_DEVICE)
