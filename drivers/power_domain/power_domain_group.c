/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Polar Electro Oy
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#define DT_DRV_COMPAT zephyr_power_domain_group

#include <zephyr/kernel.h>
#include <zephyr/pm/device.h>
#include <zephyr/pm/device_runtime.h>
#include <zephyr/sys/util.h>

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(power_domain_group, CONFIG_POWER_DOMAIN_LOG_LEVEL);

struct pd_group_config {
	const struct device *const *domains;
	uint8_t num_domains;
};

struct pd_group_data {
	/* Bit n is set while this domain holds domains[n] on */
	uint32_t held;
	/* Bit n is set if domains[n] is held with a device runtime PM reference */
	uint32_t held_by_runtime;
};

#ifdef CONFIG_PM_DEVICE_POWER_DOMAIN
struct pd_group_visitor_context {
	const struct device *domain;
	enum pm_device_action action;
};

static int pd_group_on_domain_visitor(const struct device *dev, void *context)
{
	struct pd_group_visitor_context *visitor_context = context;

	/* Only run the action if the device is on this domain */
	if (!dev->pm || (dev->pm_base->domain != visitor_context->domain)) {
		return 0;
	}

	(void)pm_device_action_run(dev, visitor_context->action);
	return 0;
}

static void pd_group_notify(const struct device *dev, enum pm_device_action action)
{
	struct pd_group_visitor_context context = {
		.domain = dev,
		.action = action,
	};

	(void)device_supported_foreach(dev, pd_group_on_domain_visitor, &context);
}
#endif /* CONFIG_PM_DEVICE_POWER_DOMAIN */

/*
 * A member with device runtime PM is reference counted, so other users of the
 * member keep it on. A member without device runtime PM is switched directly,
 * the same as a domain that controls its own supply.
 */
static int pd_group_member_on(const struct device *member, bool *by_runtime)
{
	int rc;

	*by_runtime = pm_device_runtime_is_enabled(member);
	if (*by_runtime) {
		return pm_device_runtime_get(member);
	}

	if (!IS_ENABLED(CONFIG_PM_DEVICE)) {
		/* Without device PM, each domain turns on when it initializes */
		return 0;
	}

	rc = pm_device_action_run(member, PM_DEVICE_ACTION_RESUME);
	if ((rc == -EALREADY) || (rc == -ENOSYS)) {
		rc = 0;
	}

	return rc;
}

static int pd_group_member_off(const struct device *member, bool by_runtime)
{
	int rc;

	if (by_runtime) {
		return pm_device_runtime_put(member);
	}

	if (!IS_ENABLED(CONFIG_PM_DEVICE)) {
		return 0;
	}

	rc = pm_device_action_run(member, PM_DEVICE_ACTION_SUSPEND);
	if ((rc == -EALREADY) || (rc == -ENOSYS)) {
		rc = 0;
	}

	return rc;
}

static void pd_group_release(const struct device *dev)
{
	const struct pd_group_config *cfg = dev->config;
	struct pd_group_data *data = dev->data;

	for (int i = cfg->num_domains - 1; i >= 0; i--) {
		if ((data->held & BIT(i)) == 0U) {
			continue;
		}

		int rc = pd_group_member_off(cfg->domains[i],
					     (data->held_by_runtime & BIT(i)) != 0U);

		if (rc < 0) {
			/* The domain stays held, the next suspend tries again */
			LOG_ERR("%s: failed to release %s (%d)", dev->name, cfg->domains[i]->name,
				rc);
			continue;
		}
		data->held &= ~BIT(i);
		data->held_by_runtime &= ~BIT(i);
	}
}

static int pd_group_acquire(const struct device *dev)
{
	const struct pd_group_config *cfg = dev->config;
	struct pd_group_data *data = dev->data;

	for (uint8_t i = 0; i < cfg->num_domains; i++) {
		bool by_runtime;

		if ((data->held & BIT(i)) != 0U) {
			continue;
		}

		int rc = pd_group_member_on(cfg->domains[i], &by_runtime);

		if (rc < 0) {
			LOG_ERR("%s: failed to request %s (%d)", dev->name, cfg->domains[i]->name,
				rc);
			pd_group_release(dev);
			return rc;
		}
		data->held |= BIT(i);
		if (by_runtime) {
			data->held_by_runtime |= BIT(i);
		}
	}

	return 0;
}

static int pd_group_pm_action(const struct device *dev, enum pm_device_action action)
{
	int rc;

	switch (action) {
	case PM_DEVICE_ACTION_RESUME:
		rc = pd_group_acquire(dev);
		if (rc < 0) {
			return rc;
		}
#ifdef CONFIG_PM_DEVICE_POWER_DOMAIN
		/* All domains are on, so the devices on this domain are powered */
		pd_group_notify(dev, PM_DEVICE_ACTION_TURN_ON);
#endif
		return 0;
	case PM_DEVICE_ACTION_SUSPEND:
#ifdef CONFIG_PM_DEVICE_POWER_DOMAIN
		/* Notify the devices on this domain before any domain turns off */
		pd_group_notify(dev, PM_DEVICE_ACTION_TURN_OFF);
#endif
		pd_group_release(dev);
		return 0;
	case PM_DEVICE_ACTION_TURN_ON:
	case PM_DEVICE_ACTION_TURN_OFF:
		return 0;
	default:
		return -ENOTSUP;
	}
}

static int pd_group_init(const struct device *dev)
{
	const struct pd_group_config *cfg = dev->config;

	for (uint8_t i = 0; i < cfg->num_domains; i++) {
		if (!device_is_ready(cfg->domains[i])) {
			LOG_ERR("%s: domain %s is not ready", dev->name, cfg->domains[i]->name);
			return -ENODEV;
		}
	}

	return pm_device_driver_init(dev, pd_group_pm_action);
}

#define PD_GROUP_DOMAIN_GET(node_id, prop, idx) DEVICE_DT_GET(DT_PHANDLE_BY_IDX(node_id, prop, idx))

#define PD_GROUP_DEFINE(inst)                                                                      \
	BUILD_ASSERT(DT_INST_PROP_LEN(inst, power_domain_group) <= 32,                             \
		     "A power domain group supports at most 32 domains");                          \
	static const struct device *const pd_group_domains_##inst[] = {                            \
		DT_INST_FOREACH_PROP_ELEM_SEP(inst, power_domain_group, PD_GROUP_DOMAIN_GET,       \
					      (,))};                                               \
	static const struct pd_group_config pd_group_config_##inst = {                             \
		.domains = pd_group_domains_##inst,                                                \
		.num_domains = ARRAY_SIZE(pd_group_domains_##inst),                                \
	};                                                                                         \
	static struct pd_group_data pd_group_data_##inst;                                          \
	PM_DEVICE_DT_INST_DEFINE(inst, pd_group_pm_action);                                        \
	DEVICE_DT_INST_DEFINE(inst, pd_group_init, PM_DEVICE_DT_INST_GET(inst),                    \
			      &pd_group_data_##inst, &pd_group_config_##inst, POST_KERNEL,         \
			      CONFIG_POWER_DOMAIN_GROUP_INIT_PRIORITY, NULL);

DT_INST_FOREACH_STATUS_OKAY(PD_GROUP_DEFINE)
