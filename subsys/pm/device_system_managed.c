/*
 * Copyright (c) 2024 Intel Corporation.
 * Copyright (c) 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/pm/device.h>
#include <zephyr/pm/device_runtime.h>
#include <zephyr/pm/device_system.h>
#include <zephyr/pm/state.h>

#include "device_system_managed.h"

#include <zephyr/logging/log.h>
LOG_MODULE_DECLARE(pm_device, CONFIG_PM_DEVICE_LOG_LEVEL);

#define DT_PM_DEVICE_ENABLED(node_id)					\
	COND_CODE_1(DT_PROP(node_id, zephyr_pm_device_disabled),	\
		(), (1 +))

#define DT_PM_DEVICE_NEEDED			\
	(DT_FOREACH_STATUS_OKAY(zephyr_power_state, DT_PM_DEVICE_ENABLED) 0)

#if DT_PM_DEVICE_NEEDED || defined(CONFIG_PM_DEVICE_SYSTEM_MANAGED_POWER_LOSS)
TYPE_SECTION_START_EXTERN(const struct device *, pm_device_slots);

/* Number of devices successfully suspended. */
static size_t num_susp;

static void log_action_failure(const struct device *dev, enum pm_device_action action, int error)
{
	switch (action) {
	case PM_DEVICE_ACTION_SUSPEND:
		LOG_ERR("Device %s did not enter %s state (%d)", dev->name,
			pm_device_state_str(PM_DEVICE_STATE_SUSPENDED), error);
		break;
	case PM_DEVICE_ACTION_TURN_ON:
		LOG_ERR("Device %s could not restore context (%d)", dev->name, error);
		break;
	case PM_DEVICE_ACTION_RESUME:
		LOG_WRN("Failed to resume device %s (%d)", dev->name, error);
		break;
	default:
		break;
	}
}

#ifdef CONFIG_PM_DEVICE_SYSTEM_MANAGED_POWER_LOSS
TYPE_SECTION_START_EXTERN(const device_handle_t, pm_device_dependency_order);

static bool system_power_loss;
static bool notification_suppliers_held;

struct pm_action_failure {
	const struct device *dev;
	int error;
	unsigned int additional;
};

static struct pm_device_transition_report {
	struct pm_action_failure suspend;
	struct pm_action_failure restore;
	struct pm_action_failure resume;
	const struct device *unprepared;
	const struct device *unsupported;
	const struct device *unsupported_topology;
	const struct device *notifying_domain;
	enum pm_state device_pm_disabled_state;
	uint8_t device_pm_disabled_substate;
	bool device_pm_disabled;
} device_report;

bool pm_device_transition_report_pending(void)
{
	return (Z_LOG_CONST_LEVEL_CHECK(LOG_LEVEL_DBG) && device_report.unprepared != NULL) ||
	       (Z_LOG_CONST_LEVEL_CHECK(LOG_LEVEL_WRN) && device_report.resume.dev != NULL) ||
	       (Z_LOG_CONST_LEVEL_CHECK(LOG_LEVEL_ERR) &&
		(device_report.suspend.dev != NULL || device_report.restore.dev != NULL ||
		 device_report.unsupported != NULL || device_report.unsupported_topology != NULL ||
		 device_report.notifying_domain != NULL || device_report.device_pm_disabled));
}

void pm_report_device_transition(void)
{
	unsigned int key = irq_lock();
	struct pm_device_transition_report report = device_report;

	device_report = (struct pm_device_transition_report){0};
	irq_unlock(key);

	if (report.unprepared != NULL) {
		LOG_DBG("%s is not prepared for checked system PM", report.unprepared->name);
	}
	if (report.unsupported != NULL) {
		LOG_ERR("Device %s does not support checked system power loss",
			report.unsupported->name);
	}
	if (report.unsupported_topology != NULL) {
		LOG_ERR("%s: nested or multiple power domains not supported",
			report.unsupported_topology->name);
	}
	if (report.notifying_domain != NULL) {
		LOG_ERR("%s: child notifications conflict with checked system power loss",
			report.notifying_domain->name);
	}
	if (report.device_pm_disabled) {
		LOG_ERR("State %u/%u loses power without device PM",
			report.device_pm_disabled_state, report.device_pm_disabled_substate);
	}
	if (report.suspend.dev != NULL) {
		log_action_failure(report.suspend.dev, PM_DEVICE_ACTION_SUSPEND,
				   report.suspend.error);
	}
	if (report.restore.dev != NULL) {
		log_action_failure(report.restore.dev, PM_DEVICE_ACTION_TURN_ON,
				   report.restore.error);
	}
	if (report.restore.additional != 0U) {
		LOG_ERR("%u additional device context restore failures", report.restore.additional);
	}
	if (report.resume.dev != NULL) {
		log_action_failure(report.resume.dev, PM_DEVICE_ACTION_RESUME,
				   report.resume.error);
	}
	if (report.resume.additional != 0U) {
		LOG_WRN("%u additional device resume failures", report.resume.additional);
	}
}
#endif /* CONFIG_PM_DEVICE_SYSTEM_MANAGED_POWER_LOSS */

static void report_action_failure(const struct device *dev, enum pm_device_action action, int error)
{
#ifdef CONFIG_PM_DEVICE_SYSTEM_MANAGED_POWER_LOSS
	const unsigned int level =
		action == PM_DEVICE_ACTION_RESUME ? LOG_LEVEL_WRN : LOG_LEVEL_ERR;
	struct pm_action_failure *failure;

	if (!Z_LOG_CONST_LEVEL_CHECK(level)) {
		return;
	}
	switch (action) {
	case PM_DEVICE_ACTION_SUSPEND:
		failure = &device_report.suspend;
		break;
	case PM_DEVICE_ACTION_TURN_ON:
		failure = &device_report.restore;
		break;
	case PM_DEVICE_ACTION_RESUME:
		failure = &device_report.resume;
		break;
	default:
		CODE_UNREACHABLE;
	}
	if (failure->dev == NULL) {
		failure->dev = dev;
		failure->error = error;
	} else if (action != PM_DEVICE_ACTION_SUSPEND) {
		failure->additional++;
	}
#else
	log_action_failure(dev, action, error);
#endif
}

static bool device_can_suspend(const struct device *dev)
{
	return device_is_ready(dev) && !pm_device_is_busy(dev) &&
	       !pm_device_wakeup_is_enabled(dev) && !pm_device_runtime_is_enabled(dev);
}

#ifdef CONFIG_PM_DEVICE_SYSTEM_MANAGED_POWER_LOSS
static bool visit_power_loss_members(const struct pm_state_info *state,
				     device_visitor_callback_t visitor)
{
	const struct device *unsupported_topology = NULL;
	int ret = pm_device_power_loss_foreach(state, visitor, NULL, &unsupported_topology);

	if (ret < 0 && device_report.unsupported_topology == NULL) {
		device_report.unsupported_topology = unsupported_topology;
	}
	return ret >= 0;
}

static int mark_power_loss(const struct device *dev, void *context)
{
	ARG_UNUSED(context);

	if (dev->pm_base == NULL ||
	    !atomic_test_bit(&dev->pm_base->flags, PM_DEVICE_FLAG_POWER_LOSS_SAFE)) {
		if (device_report.unsupported == NULL) {
			device_report.unsupported = dev;
		}
		return -ENOTSUP;
	}

	dev->state->pm_power_loss = true;
	system_power_loss = true;
	return 0;
}

static bool device_affected_by_power_loss(const struct device *dev)
{
	return dev->state->pm_power_loss || dev->state->pm_supplier_power_loss;
}

static int supplier_check(const struct device *supplier, void *context)
{
	const bool check_power_loss = *(const bool *)context;

	if (check_power_loss) {
		return device_affected_by_power_loss(supplier) ? -EBUSY : 0;
	}

	return supplier->state->pm_recovery_failed ? -EIO : 0;
}

static int visit_suppliers(const struct device *dev, device_visitor_callback_t visitor,
			   void *context)
{
	size_t count = 0;
	const device_handle_t *handles;
	int ret = device_required_foreach(dev, visitor, context);

	if (ret < 0) {
		return ret;
	}

	handles = device_injected_handles_get(dev, &count);
	for (size_t i = 0; i < count; i++) {
		ret = visitor(device_from_handle(handles[i]), context);
		if (ret < 0) {
			return ret;
		}
	}

	return 0;
}

static bool has_affected_supplier(const struct device *dev, bool check_power_loss)
{
	return visit_suppliers(dev, supplier_check, &check_power_loss) < 0;
}

static int require_active_supplier(const struct device *supplier, void *context)
{
	ARG_UNUSED(context);

	supplier->state->pm_required_active = true;
	return 0;
}

static void mark_power_loss_consumers(void)
{
	TYPE_SECTION_FOREACH(const device_handle_t, pm_device_dependency_order, handle) {
		const struct device *dev = device_from_handle(*handle);

		dev->state->pm_supplier_power_loss = has_affected_supplier(dev, true);
	}
}

static bool reject_unprepared_device(const struct device *dev)
{
	if (device_report.unprepared == NULL) {
		device_report.unprepared = dev;
	}
	return false;
}

struct domain_notification_context {
	const struct device *domain;
	bool hold_suppliers;
};

static int require_notification_supplier(const struct device *dev, void *context)
{
	const struct domain_notification_context *notification = context;

	if (dev != notification->domain) {
		notification_suppliers_held = true;
		return require_active_supplier(dev, NULL);
	}

	return 0;
}

static int prepare_domain_consumer(const struct device *dev, void *context)
{
	const struct domain_notification_context *notification = context;

	if (dev->pm_base == NULL) {
		return 0;
	}
	if (device_affected_by_power_loss(dev)) {
		return -ENOTSUP;
	}

	return notification->hold_suppliers
		       ? visit_suppliers(dev, require_notification_supplier, context) : 0;
}

static bool prepare_domain_notifications(void)
{
	TYPE_SECTION_FOREACH(const device_handle_t, pm_device_notifying_domain, handle) {
		const struct device *domain = device_from_handle(*handle);
		const bool ready = domain->pm_base != NULL && device_is_ready(domain);
		struct domain_notification_context notification = {
			.domain = domain,
			.hold_suppliers =
				ready && domain->pm_base->state == PM_DEVICE_STATE_ACTIVE &&
				device_can_suspend(domain),
		};

		domain->state->pm_skip_system_suspend = !notification.hold_suppliers;
		if (!ready) {
			continue;
		}

		if (device_supported_foreach(domain, prepare_domain_consumer, &notification) < 0) {
			if (device_report.notifying_domain == NULL) {
				device_report.notifying_domain = domain;
			}
			return false;
		}
	}

	if (notification_suppliers_held) {
		/* Domain callbacks may notify children before their other suppliers resume. */
		TYPE_SECTION_FOREACH_REVERSE(const device_handle_t, pm_device_dependency_order,
					     handle) {
			const struct device *dev = device_from_handle(*handle);

			if (dev->state->pm_required_active) {
				if (pm_device_runtime_is_enabled(dev) ||
				    !z_pm_device_system_io_ready(dev)) {
					return reject_unprepared_device(dev);
				}
				dev->state->pm_notification_hold = true;
				(void)visit_suppliers(dev, require_active_supplier, NULL);
			}
		}
	}

	return true;
}

static bool device_in_use(const struct device *dev)
{
	const struct pm_device_base *pm = dev->pm_base;

	if (!device_is_ready(dev)) {
		return false;
	}

	/* A ready device without PM cannot confirm quiescence. */
	return pm == NULL || pm_device_is_busy(dev) || pm_device_wakeup_is_enabled(dev) ||
	       (pm->state != PM_DEVICE_STATE_OFF && pm->state != PM_DEVICE_STATE_SUSPENDED);
}

static int check_power_loss_prepared(const struct device *dev, void *context)
{
	ARG_UNUSED(context);

	if (!dev->state->pm_power_loss) {
		(void)reject_unprepared_device(dev);
		return -EBUSY;
	}

	return 0;
}

bool pm_devices_ready_for_power_loss(const struct pm_state_info *state)
{
	/* The initial sweep skipped uninitialized members. Recheck current membership. */
	if (!visit_power_loss_members(state, check_power_loss_prepared)) {
		return false;
	}
	if (!system_power_loss) {
		return true;
	}

	TYPE_SECTION_FOREACH(const device_handle_t, pm_device_dependency_order, handle) {
		const struct device *dev = device_from_handle(*handle);

		if (device_affected_by_power_loss(dev) && device_in_use(dev)) {
			return reject_unprepared_device(dev);
		}
	}

	return true;
}

static bool recovery_blocked(const struct device *dev)
{
	if (!dev->state->pm_recovery_failed && has_affected_supplier(dev, false)) {
		dev->state->pm_recovery_failed = true;
	}

	return dev->state->pm_recovery_failed;
}

static void restore_power_loss(const struct device *dev)
{
	struct pm_device_base *pm = dev->pm_base;
	int ret;

	if (pm->state != PM_DEVICE_STATE_SUSPENDED) {
		return;
	}

	/* Power is back, but the driver must reconstruct its suspended state. */
	pm->state = PM_DEVICE_STATE_OFF;
	ret = pm_device_action_run(dev, PM_DEVICE_ACTION_TURN_ON);
	if (ret < 0) {
		dev->state->pm_recovery_failed = true;
		report_action_failure(dev, PM_DEVICE_ACTION_TURN_ON, ret);
	}
}
#endif /* CONFIG_PM_DEVICE_SYSTEM_MANAGED_POWER_LOSS */

static bool suspend_device(const struct device *dev)
{
	int ret;

	if (!device_can_suspend(dev)) {
		return true;
	}

	ret = pm_device_action_run(dev, PM_DEVICE_ACTION_SUSPEND);
	if (ret == -ENOSYS || ret == -ENOTSUP || ret == -EALREADY) {
		return true;
	}
	if (ret < 0) {
		if (ret != -EBUSY) {
			report_action_failure(dev, PM_DEVICE_ACTION_SUSPEND, ret);
		}
		return false;
	}

	TYPE_SECTION_START(pm_device_slots)[num_susp++] = dev;
#ifdef CONFIG_PM_DEVICE_SYSTEM_MANAGED_POWER_LOSS
	dev->state->pm_system_suspended = true;
#endif
	return true;
}

bool pm_suspend_devices(const struct pm_state_info *state)
{
	const bool skip_device_pm =
		state->pm_device_disabled || state->state == PM_STATE_RUNTIME_IDLE;

	num_susp = 0;

#ifdef CONFIG_PM_DEVICE_SYSTEM_MANAGED_POWER_LOSS
	if (!visit_power_loss_members(state, mark_power_loss)) {
		return false;
	}
	if (system_power_loss && skip_device_pm) {
		if (!device_report.device_pm_disabled) {
			device_report.device_pm_disabled = true;
			device_report.device_pm_disabled_state = state->state;
			device_report.device_pm_disabled_substate = state->substate_id;
		}
		return false;
	}
	if (system_power_loss) {
		mark_power_loss_consumers();
	}
#endif
	if (skip_device_pm) {
		return true;
	}

#ifdef CONFIG_PM_DEVICE_SYSTEM_MANAGED_POWER_LOSS
	if (!prepare_domain_notifications()) {
		return false;
	}

	TYPE_SECTION_FOREACH_REVERSE(const device_handle_t, pm_device_dependency_order, handle) {
		const struct device *dev = device_from_handle(*handle);
		bool required = dev->state->pm_required_active;

		if (!required && !dev->state->pm_skip_system_suspend && !suspend_device(dev)) {
			return false;
		}
		if (!system_power_loss || (!required && !device_in_use(dev))) {
			continue;
		}
		if (device_affected_by_power_loss(dev)) {
			return reject_unprepared_device(dev);
		}
		(void)visit_suppliers(dev, require_active_supplier, NULL);
	}
#else
	const struct device *devs;
	size_t devc = z_device_get_all_static(&devs);

	while (devc > 0U) {
		if (!suspend_device(&devs[--devc])) {
			return false;
		}
	}
#endif
	return true;
}

static int resume_device(const struct device *dev)
{
	int ret = pm_device_action_run(dev, PM_DEVICE_ACTION_RESUME);

	if (ret < 0) {
		report_action_failure(dev, PM_DEVICE_ACTION_RESUME, ret);
	}
	return ret;
}

void pm_resume_devices(bool state_entered)
{
#ifdef CONFIG_PM_DEVICE_SYSTEM_MANAGED_POWER_LOSS
	TYPE_SECTION_FOREACH(const device_handle_t, pm_device_notifying_domain, handle) {
		device_from_handle(*handle)->state->pm_skip_system_suspend = false;
	}
	if (!system_power_loss && !notification_suppliers_held && num_susp == 0U) {
		return;
	}

	TYPE_SECTION_FOREACH(const device_handle_t, pm_device_dependency_order, handle) {
		const struct device *dev = device_from_handle(*handle);
		const bool power_lost =
			state_entered && dev->state->pm_power_loss && dev->state->initialized;

		if (!recovery_blocked(dev) && power_lost) {
			restore_power_loss(dev);
		}
		dev->state->pm_power_loss = false;
		dev->state->pm_supplier_power_loss = false;
		dev->state->pm_required_active = false;
		if (num_susp > 0U && TYPE_SECTION_START(pm_device_slots)[num_susp - 1] == dev) {
			const bool suspended = dev->state->pm_system_suspended;

			num_susp--;
			dev->state->pm_system_suspended = false;
			if (!suspended || !dev->state->initialized ||
			    (!power_lost && dev->pm_base->state == PM_DEVICE_STATE_ACTIVE)) {
				continue;
			}
			if (!dev->state->pm_recovery_failed && resume_device(dev) < 0) {
				dev->state->pm_recovery_failed = true;
			}
		}
	}
	if (notification_suppliers_held) {
		/* Even an earlier supplier must stay held until the last domain callback. */
		TYPE_SECTION_FOREACH(const device_handle_t, pm_device_dependency_order, handle) {
			device_from_handle(*handle)->state->pm_notification_hold = false;
		}
	}
	system_power_loss = false;
	notification_suppliers_held = false;
#else
	ARG_UNUSED(state_entered);

	while (num_susp > 0U) {
		(void)resume_device(TYPE_SECTION_START(pm_device_slots)[--num_susp]);
	}
#endif
}

#else /* !DT_PM_DEVICE_NEEDED */

void pm_resume_devices(bool state_entered)
{
	ARG_UNUSED(state_entered);
}

bool pm_suspend_devices(const struct pm_state_info *state)
{
	ARG_UNUSED(state);
	return true;
}

#endif
