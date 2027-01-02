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

static const struct device *pd_child(const struct device *domain, device_handle_t handle)
{
	const struct device *child = device_from_handle(handle);

	if (child == NULL || child->pm == NULL || child->pm_base->domain != domain) {
		return NULL;
	}
	return child;
}

static bool pd_resume_pending(const struct device *child)
{
	if (!atomic_test_bit(&child->pm_base->flags, PM_DEVICE_FLAG_PD_RESUME_PENDING)) {
		return false;
	}

	/* A runtime user may have restored the device or released its last reference. */
	if (child->pm_base->state == PM_DEVICE_STATE_ACTIVE ||
	    pm_device_runtime_usage(child) == 0) {
		atomic_clear_bit(&child->pm_base->flags, PM_DEVICE_FLAG_PD_RESUME_PENDING);
		return false;
	}

	return true;
}

static int pd_resume_children(const struct device *domain, const device_handle_t *handles,
			      size_t count, bool power_on)
{
	int error = 0;

	/* Rollback undoes this attempt's suspends in reverse order. */
	for (size_t i = 0; i < count; i++) {
		size_t index = power_on ? i : count - 1 - i;
		const struct device *child = pd_child(domain, handles[index]);
		bool resume_pending = false;
		int ret;

		if (child == NULL) {
			continue;
		}
		if (power_on) {
			(void)pm_device_action_run(child, PM_DEVICE_ACTION_TURN_ON);
		}

		/* Only the domain's resume action retries a failed rollback. */
		if (!atomic_test_and_clear_bit(&child->pm_base->flags,
					       PM_DEVICE_FLAG_PD_SUSPENDED)) {
			resume_pending = power_on && pd_resume_pending(child);
			if (!resume_pending) {
				continue;
			}
		}
		if (power_on &&
		    atomic_test_bit(&child->pm_base->flags, PM_DEVICE_FLAG_TURN_ON_FAILED)) {
			LOG_WRN("%s: not resuming, power up failed", child->name);
			continue;
		}

		ret = pm_device_action_run(child, PM_DEVICE_ACTION_RESUME);
		if (ret < 0) {
			if (!power_on) {
				atomic_set_bit(&child->pm_base->flags,
					       PM_DEVICE_FLAG_PD_RESUME_PENDING);
			}
			if (error == 0) {
				error = ret;
			}
		} else if (resume_pending) {
			atomic_clear_bit(&child->pm_base->flags, PM_DEVICE_FLAG_PD_RESUME_PENDING);
		}
	}
	return error;
}

static int pd_suspend_children(const struct device *domain)
{
	size_t count = 0;
	const device_handle_t *handles = device_supported_handles_get(domain, &count);

	/* Check every child before changing any child's state. */
	for (size_t i = 0; i < count; i++) {
		const struct device *child = pd_child(domain, handles[i]);

		if (child == NULL) {
			continue;
		}
		if (pm_device_is_busy(child) || pm_device_wakeup_is_enabled(child) ||
		    (IS_ENABLED(CONFIG_PM_DEVICE_RUNTIME_ASYNC) &&
		     child->pm_base->state == PM_DEVICE_STATE_SUSPENDING)) {
			return -EBUSY;
		}
	}

	/* Suspend only active children and track the ones suspended in this attempt. */
	for (size_t i = 0; i < count; i++) {
		const struct device *child = pd_child(domain, handles[i]);
		int ret;

		if (child == NULL || child->pm_base->state != PM_DEVICE_STATE_ACTIVE) {
			continue;
		}
		/* Runtime PM may have resumed this child after a failed rollback. */
		if (atomic_test_bit(&child->pm_base->flags, PM_DEVICE_FLAG_PD_RESUME_PENDING)) {
			atomic_clear_bit(&child->pm_base->flags, PM_DEVICE_FLAG_PD_RESUME_PENDING);
		}
		ret = pm_device_action_run(child, PM_DEVICE_ACTION_SUSPEND);
		if (ret < 0) {
			int rollback_error = pd_resume_children(domain, handles, i, false);

			if (rollback_error < 0) {
				LOG_ERR("%s: child suspend rollback failed (%d)", domain->name,
					rollback_error);
			}
			/* System PM skips these return codes instead of vetoing sleep. */
			if (ret == -ENOSYS || ret == -ENOTSUP || ret == -EALREADY) {
				return -EBUSY;
			}
			return ret;
		}
		atomic_set_bit(&child->pm_base->flags, PM_DEVICE_FLAG_PD_SUSPENDED);
	}

	/* Notify children of power loss only after all suspends succeeded. */
	for (size_t i = 0; i < count; i++) {
		const struct device *child = pd_child(domain, handles[i]);

		if (child != NULL) {
			(void)pm_device_action_run(child, PM_DEVICE_ACTION_TURN_OFF);
		}
	}
	return 0;
}

static int pd_pm_action(const struct device *dev, enum pm_device_action action)
{
	const struct pd_deviceonoff_config *config = dev->config;
	const struct pm_state_info *next;
	size_t count = 0;
	const device_handle_t *handles;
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
		handles = device_supported_handles_get(dev, &count);
		ret = pd_resume_children(dev, handles, count, true);
		if (ret < 0) {
			LOG_ERR("%s: child resume failed (%d)", dev->name, ret);
		}
		break;
	case PM_DEVICE_ACTION_SUSPEND:
		next = pm_state_next_get(_current_cpu->id);
		if (next == NULL || next->state == PM_STATE_ACTIVE) {
			/* Runtime PM has no SoC state transition to manage. */
			return -ENOTSUP;
		}
		LOG_DBG("%s: suspending", dev->name);

		for (size_t i = 0;
		     config->onoff_power_states[i] != POWER_DOMAIN_DEVICE_ONOFF_STATE_MARKER; i++) {
			if (next->state == config->onoff_power_states[i]) {
				return pd_suspend_children(dev);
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
