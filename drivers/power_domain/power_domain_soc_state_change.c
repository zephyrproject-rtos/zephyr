/*
 * Copyright 2024-26 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <zephyr/kernel.h>
#include <zephyr/pm/device.h>
#include <zephyr/pm/device_system.h>
#include <zephyr/pm/pm.h>

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(power_domain_soc_state_change, CONFIG_POWER_DOMAIN_LOG_LEVEL);

#ifdef CONFIG_PM_DEVICE_SYSTEM_MANAGED_POWER_LOSS
typedef uint16_t pd_state_t;
#define PD_STATE(state, substate) (((state) << 8) | (substate))
#define PD_STATE_END UINT16_MAX
#else
typedef uint8_t pd_state_t;
#define PD_STATE(state, substate) (state)
#define PD_STATE_END UINT8_MAX
#endif

struct pd_deviceonoff_config {
	const pd_state_t *onoff_power_states;
};

static bool pd_loses_power(const struct device *domain, const struct pm_state_info *next)
{
	const struct pd_deviceonoff_config *config = domain->config;

	if (next == NULL) {
		return false;
	}

	for (const pd_state_t *state = config->onoff_power_states;
	     *state != PD_STATE_END; state++) {
		if (*state == PD_STATE(next->state, next->substate_id)) {
			return true;
		}
	}

	return false;
}

#ifdef CONFIG_PM_DEVICE_SYSTEM_MANAGED_POWER_LOSS
static int pd_pm_action(const struct device *dev, enum pm_device_action action)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(action);

	/* System PM owns sequencing; this domain has no runtime power switch. */
	return -ENOTSUP;
}
#else
struct pd_visitor_context {
	const struct device *domain;
	enum pm_device_action action;
};

static bool pd_is_member(const struct device *domain, const struct device *dev)
{
	return dev != NULL && dev->pm != NULL && dev->pm_base->domain == domain;
}

static int pd_domain_visitor(const struct device *dev, void *context)
{
	struct pd_visitor_context *visitor_context = context;

	if (!pd_is_member(visitor_context->domain, dev)) {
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
		if (pd_loses_power(dev, pm_state_next_get(_current_cpu->id))) {
			context.action = PM_DEVICE_ACTION_TURN_OFF;
			(void)device_supported_foreach(dev, pd_domain_visitor, &context);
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

#define PD_STATE_FROM_NODE(node_id) \
	PD_STATE(PM_STATE_DT_INIT(node_id), DT_PROP_OR(node_id, substate_id, 0))

#define PM_STATE_FROM_DT(i, node_id, prop_name)						\
	COND_CODE_1(DT_NODE_HAS_STATUS(DT_PHANDLE_BY_IDX(node_id, prop_name, i), okay),	\
		(PD_STATE_FROM_NODE(DT_PHANDLE_BY_IDX(node_id, prop_name, i)),), ())

#define POWER_DOMAIN_DEVICE_ONOFF_STATES(id, node_id)					\
	static const pd_state_t onoff_states_##id[] = {					\
		LISTIFY(DT_PROP_LEN_OR(node_id, onoff_power_states, 0),			\
			PM_STATE_FROM_DT, (), node_id, onoff_power_states)		\
		PD_STATE_END								\
	};

#define POWER_DOMAIN_DEVICE(id)								\
	POWER_DOMAIN_DEVICE_ONOFF_STATES(id, DT_DRV_INST(id))				\
											\
	static const struct pd_deviceonoff_config pd_deviceonoff_##id##_cfg = {		\
		.onoff_power_states = onoff_states_##id,				\
	};										\
	PM_DEVICE_DT_INST_DEFINE(id, pd_pm_action);					\
	DEVICE_DT_INST_DEFINE(id, NULL, PM_DEVICE_DT_INST_GET(id),			\
			      NULL, &pd_deviceonoff_##id##_cfg,				\
			      PRE_KERNEL_1,						\
			      CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, NULL);

DT_INST_FOREACH_STATUS_OKAY(POWER_DOMAIN_DEVICE)

#ifdef CONFIG_PM_DEVICE_SYSTEM_MANAGED_POWER_LOSS
#define DOMAIN_DEVICE(id) DEVICE_DT_INST_GET(id),

int pm_device_power_loss_foreach(const struct pm_state_info *state,
				 device_visitor_callback_t visitor, void *context,
				 const struct device **unsupported_topology)
{
	static const struct device *const domains[] = {
		DT_INST_FOREACH_STATUS_OKAY(DOMAIN_DEVICE)
	};

	for (size_t i = 0; i < ARRAY_SIZE(domains); i++) {
		if (!pd_loses_power(domains[i], state)) {
			continue;
		}

		device_handle_t domain = device_handle_get(domains[i]);

		TYPE_SECTION_FOREACH(const struct pm_device_domain_member, pm_device_domain_member,
				     member) {
			if (member->domain != domain) {
				continue;
			}

			const struct device *dev = device_from_handle(member->device);

			if (!dev->state->initialized) {
				continue;
			}
			if (member->unsupported_topology) {
				*unsupported_topology = dev;
				return -ENOTSUP;
			}

			int ret = visitor(dev, context);

			if (ret < 0) {
				return ret;
			}
		}
	}

	return 0;
}
#endif
