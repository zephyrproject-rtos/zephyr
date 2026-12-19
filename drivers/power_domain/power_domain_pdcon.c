/* SPDX-FileCopyrightText: Copyright 2026 NXP */
/* SPDX-License-Identifier: Apache-2.0 */

#define DT_DRV_COMPAT nxp_pdcon_power_domain

/*
 * PDRUNCFG keeps the physical domains powered in Run. Device PM gates
 * the domain's root clock on suspend and restores it on resume. SoC PM
 * separately calls pdcon_pd_is_off_ready() to choose the sleep event.
 *
 * System or runtime PM owns SUSPEND and RESUME. PDCON pairs TURN_OFF and
 * TURN_ON for its direct devices. A nested power domain handles its own
 * devices and stays SUSPENDED while its parent prepares for power loss.
 */

#include <errno.h>
#include <stdint.h>

#include <zephyr/device.h>
#include <zephyr/drivers/power_domain/pdcon_power_domain.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/pm/device.h>
#include <zephyr/pm/device_runtime.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/util.h>

#include <fsl_power.h>

LOG_MODULE_REGISTER(pdcon_power_domain, CONFIG_POWER_DOMAIN_LOG_LEVEL);

#define PDCON_NO_ROOT UINT8_MAX

struct pdcon_data {
	/* A completed TURN_OFF pass still needs TURN_ON even if the SoC skips sleep. */
	atomic_t prepared;
};

/*
 * A domain can be reached through both power-domains and
 * nxp,power-dependencies. Queue each enabled PDCON instance at most once
 * so the storage needed for a walk is independent of the nesting depth.
 */
struct pdcon_domain_list {
	const struct device *domains[DT_NUM_INST_STATUS_OKAY(DT_DRV_COMPAT)];
	size_t count;
};

static bool pdcon_is_power_domain(const struct device *next_dev);
static bool pdcon_is_physical(const struct device *pd_dev);
static void pdcon_add_dependent_domains(struct pdcon_domain_list *list,
					const struct device *pd_dev);

static FUNC_NORETURN void pdcon_fatal(const struct device *dev, int ret)
{
	LOG_ERR("%s: inconsistent power state (%d)", dev->name, ret);
	k_panic();
	CODE_UNREACHABLE;
}

/*
 * device_supported_handles_get(pd_dev, ...) returns every device that
 * references pd_dev. The NPU domain appears under both COMPUTE and MAIN
 * because it has two phandles with different meanings.
 *
 *     power-domains = <&pd_main_ss_cmpt>;
 *     nxp,power-dependencies = <&pd_main>;
 *
 * Only COMPUTE is NPU's PM parent. Check the parent of next_dev before
 * sending a PM action. MAIN checks whether NPU still needs its supply
 * separately in pdcon_check_dependent_domains().
 */
static bool pdcon_device_belongs_to_domain(const struct device *pd_dev,
					   const struct device *next_dev)
{
	return next_dev != NULL && next_dev->pm_base != NULL && next_dev->pm_base->domain == pd_dev;
}

/*
 * A device without PM cannot prepare for power loss.
 * CPU has no PM object either, but only represents a physical dependency.
 */
static bool pdcon_is_unmanaged(const struct device *next_dev)
{
	return next_dev == NULL || (next_dev->pm_base == NULL && !pdcon_is_physical(next_dev));
}

static bool pdcon_is_prepared(const struct device *pd_dev)
{
	const struct pdcon_data *data = pd_dev->data;

	return device_is_ready(pd_dev) && atomic_get(&data->prepared) != 0;
}

static void pdcon_add_domain(struct pdcon_domain_list *list, const struct device *pd_dev)
{
	for (size_t i = 0U; i < list->count; i++) {
		if (list->domains[i] == pd_dev) {
			return;
		}
	}

	list->domains[list->count] = pd_dev;
	list->count++;
}

static void pdcon_add_subdomains(struct pdcon_domain_list *list, const struct device *pd_dev)
{
	size_t count = 0U;
	const device_handle_t *supported_handles = device_supported_handles_get(pd_dev, &count);

	for (size_t i = 0U; i < count; i++) {
		const struct device *next_dev = device_from_handle(supported_handles[i]);

		if (pdcon_device_belongs_to_domain(pd_dev, next_dev) &&
		    pdcon_is_power_domain(next_dev)) {
			pdcon_add_domain(list, next_dev);
		}
	}
}

/*
 * A completed TURN_OFF still needs a matching TURN_ON if another domain
 * becomes active before the SoC enters sleep. Keep the local preparation
 * flag until resume, and check dependencies again on every SoC query.
 */
static bool pdcon_domains_prepared(struct pdcon_domain_list *list)
{
	/* Each iteration can append more domains to the same list. */
	for (size_t i = 0U; i < list->count; i++) {
		const struct device *pd_dev = list->domains[i];

		if (!pdcon_is_prepared(pd_dev)) {
			return false;
		}
		pdcon_add_subdomains(list, pd_dev);
		pdcon_add_dependent_domains(list, pd_dev);
	}
	return true;
}

static bool pdcon_can_power_off(const struct device *pd_dev)
{
	struct pdcon_domain_list list = {.domains = {pd_dev}, .count = 1U};

	return pdcon_domains_prepared(&list);
}

static bool pdcon_check_dependent_domains(const struct device *pd_dev)
{
	struct pdcon_domain_list list = {0};

	/* During suspend, pd_dev has yet to send its own TURN_OFF notifications. */
	pdcon_add_dependent_domains(&list, pd_dev);
	return pdcon_domains_prepared(&list);
}

bool pdcon_pd_is_off_ready(const struct device *pd_dev)
{
	return pd_dev != NULL && pdcon_is_physical(pd_dev) && pdcon_can_power_off(pd_dev);
}

/* A suspended device may still be in use or armed as a wakeup source. */
static bool pdcon_get_idle_state(const struct device *next_dev, enum pm_device_state *state)
{
	if (!device_is_ready(next_dev) || pm_device_is_busy(next_dev) ||
	    pm_device_wakeup_is_enabled(next_dev) ||
	    atomic_test_bit(&next_dev->pm_base->flags, PM_DEVICE_FLAG_TURN_ON_FAILED)) {
		return false;
	}
	if (IS_ENABLED(CONFIG_PM_DEVICE_SYSTEM_MANAGED) && pm_device_runtime_is_enabled(next_dev)) {
		return false;
	}
#if defined(CONFIG_PM_DEVICE_RUNTIME)
	if (next_dev->pm_base->usage != 0U) {
		return false;
	}
#endif
	return pm_device_state_get(next_dev, state) == 0;
}

/*
 * An earlier device may have changed state during a later TURN_OFF.
 * Direct devices must now be OFF. Subdomains stay SUSPENDED and are
 * responsible for the TURN_OFF actions on their own devices.
 */
static bool pdcon_verify_devices(const struct device *pd_dev, struct pdcon_domain_list *list)
{
	size_t count = 0U;
	const device_handle_t *supported_handles = device_supported_handles_get(pd_dev, &count);
	bool found = false;

	for (size_t i = 0U; i < count; i++) {
		const struct device *next_dev = device_from_handle(supported_handles[i]);
		enum pm_device_state state;

		if (!pdcon_device_belongs_to_domain(pd_dev, next_dev)) {
			continue;
		}
		found = true;
		if (!pdcon_get_idle_state(next_dev, &state)) {
			return false;
		}
		if (pdcon_is_power_domain(next_dev)) {
			if (state != PM_DEVICE_STATE_SUSPENDED || !pdcon_can_power_off(next_dev)) {
				return false;
			}
			pdcon_add_domain(list, next_dev);
		} else if (state != PM_DEVICE_STATE_OFF) {
			return false;
		}
	}

	/* An empty domain provides no evidence that the hardware is idle. */
	return found;
}

static bool pdcon_verify_power_off(const struct device *pd_dev)
{
	struct pdcon_domain_list list = {.domains = {pd_dev}, .count = 1U};

	/* Only PM subdomains own devices whose TURN_OFF state we must verify. */
	for (size_t i = 0U; i < list.count; i++) {
		if (!pdcon_verify_devices(list.domains[i], &list)) {
			return false;
		}
	}
	return true;
}

static void pdcon_set_root_clock(uint8_t root, bool enable)
{
	unsigned int key;

	if (root == PDCON_NO_ROOT) {
		return;
	}
	/* Protect the shared RCGCFG_ACTIVE read-modify-write on this single CPU. */
	key = irq_lock();
	if (enable) {
		POWER_EnableRunRootClock((power_root_clock_t)root);
	} else {
		POWER_DisableRunRootClock((power_root_clock_t)root);
	}
	irq_unlock(key);
}

static void pdcon_turn_on_device(const struct device *next_dev, bool unsupported)
{
	enum pm_device_state state;
	int ret;

	if (!device_is_ready(next_dev) || pm_device_state_get(next_dev, &state) != 0 ||
	    state != PM_DEVICE_STATE_OFF) {
		pdcon_fatal(next_dev, -EINVAL);
	}

	ret = pm_device_action_run(next_dev, PM_DEVICE_ACTION_TURN_ON);
	/* Accept -ENOTSUP only if the matching TURN_OFF returned -ENOTSUP. */
	if (ret != 0 && !(unsupported && ret == -ENOTSUP)) {
		pdcon_fatal(next_dev, ret);
	}
}

/*
 * Undo TURN_OFF in reverse order. On rollback, count covers only the entries
 * already visited. On resume it covers the entire list. Use the same filter
 * in both directions so we never turn on a device belonging to another domain.
 */
static void pdcon_turn_on_devices(const struct device *pd_dev,
				  const device_handle_t *supported_handles, size_t count,
				  const struct device *unsupported_dev)
{
	while (count > 0U) {
		const struct device *next_dev = device_from_handle(supported_handles[--count]);

		if (pdcon_device_belongs_to_domain(pd_dev, next_dev) &&
		    !pdcon_is_power_domain(next_dev)) {
			pdcon_turn_on_device(next_dev,
					     (next_dev == unsupported_dev) ? true : false);
		}
	}
}

/*
 * Check each device immediately before TURN_OFF. If a later device is
 * still active, undo only the earlier notifications in reverse order.
 * The position in supported_handles is enough to identify that prefix.
 */
static void pdcon_prepare_power_off(const struct device *pd_dev)
{
	struct pdcon_data *data = pd_dev->data;
	size_t count = 0U;
	const device_handle_t *supported_handles = device_supported_handles_get(pd_dev, &count);
	const struct device *unsupported_dev = NULL;
	size_t i;

	for (i = 0U; i < count; i++) {
		const struct device *next_dev = device_from_handle(supported_handles[i]);
		enum pm_device_state state;
		int ret;

		if (pdcon_is_unmanaged(next_dev)) {
			goto rollback;
		}
		if (!pdcon_device_belongs_to_domain(pd_dev, next_dev)) {
			continue;
		}
		if (!pdcon_get_idle_state(next_dev, &state) || state != PM_DEVICE_STATE_SUSPENDED) {
			goto rollback;
		}
		if (pdcon_is_power_domain(next_dev)) {
			if (!pdcon_can_power_off(next_dev)) {
				goto rollback;
			}
			continue;
		}

		/* A previous callback may have made a dependent domain active. */
		if (!pdcon_check_dependent_domains(pd_dev)) {
			goto rollback;
		}
		ret = pm_device_action_run(next_dev, PM_DEVICE_ACTION_TURN_OFF);
		if (ret < 0) {
			/* Common PM marks the device OFF even when its callback fails. */
			if (ret == -ENOTSUP) {
				unsupported_dev = next_dev;
			}
			i++;
			goto rollback;
		}
	}

	if (pdcon_check_dependent_domains(pd_dev) && pdcon_verify_power_off(pd_dev)) {
		atomic_set(&data->prepared, 1);
		return;
	}

rollback:
	pdcon_turn_on_devices(pd_dev, supported_handles, i, unsupported_dev);
}

static int pdcon_suspend(const struct device *pd_dev, uint8_t root)
{
	struct pdcon_data *data = pd_dev->data;
	/* Initial runtime enable and ISR puts cannot run device power callbacks. */
	bool can_notify = IS_ENABLED(CONFIG_PM_DEVICE_SYSTEM_MANAGED) ||
			  (pm_device_runtime_is_enabled(pd_dev) && !k_is_in_isr());

	if (atomic_get(&data->prepared) != 0) {
		pdcon_fatal(pd_dev, -EINVAL);
	}

	if (can_notify && device_is_ready(pd_dev) && pdcon_check_dependent_domains(pd_dev)) {
		pdcon_prepare_power_off(pd_dev);
	}

	/*
	 * Suspend always gates the managed root, even if the supply must stay on.
	 * Finish TURN_OFF or rollback first, while devices can access registers.
	 * Users of this root must stop accessing it before the domain suspends.
	 */
	pdcon_set_root_clock(root, false);
	return 0;
}

static int pdcon_resume(const struct device *pd_dev, uint8_t root)
{
	struct pdcon_data *data = pd_dev->data;
	bool restore;

	if (IS_ENABLED(CONFIG_PM_DEVICE_RUNTIME) && k_is_in_isr()) {
		return -EWOULDBLOCK;
	}

	/*
	 * Withdraw permission for power loss first. TURN_ON may access registers
	 * through the root clock, even if the SoC never entered sleep.
	 */
	restore = (atomic_set(&data->prepared, 0) != 0) ? true : false;
	pdcon_set_root_clock(root, true);
	if (restore) {
		size_t count = 0U;
		const device_handle_t *supported_handles =
			device_supported_handles_get(pd_dev, &count);

		/* Pair only the TURN_OFF notifications issued by this domain. */
		pdcon_turn_on_devices(pd_dev, supported_handles, count, NULL);
	}
	return 0;
}

static uint8_t pdcon_root_clock(const struct device *pd_dev)
{
	if (pd_dev == DEVICE_DT_GET_OR_NULL(DT_NODELABEL(pd_comm))) {
		return kPOWER_RootClock_COMM_SS;
	}
	if (pd_dev == DEVICE_DT_GET_OR_NULL(DT_NODELABEL(pd_media))) {
		return kPOWER_RootClock_MEDIA_SS;
	}
	if (pd_dev == DEVICE_DT_GET_OR_NULL(DT_NODELABEL(pd_main_ss_main))) {
		return kPOWER_RootClock_MAIN_SS;
	}
	if (pd_dev == DEVICE_DT_GET_OR_NULL(DT_NODELABEL(pd_main_ss_audio))) {
		return kPOWER_RootClock_AUDIO_SS;
	}

	/* COMPUTE must keep clocking the CPU. The remaining domains have no root to gate. */
	return PDCON_NO_ROOT;
}

/* The DT label identifies the hardware even when node names or aliases change. */
#define PDCON_NODE_IS(node, label)                                                                 \
	COND_CODE_1(DT_NODE_EXISTS(DT_NODELABEL(label)),                                           \
		    (DT_SAME_NODE(node, DT_NODELABEL(label))), (0))

#define PDCON_IS_MAIN_SS(node)                                                                     \
	UTIL_OR(PDCON_NODE_IS(node, pd_main_ss_main),                                              \
		UTIL_OR(PDCON_NODE_IS(node, pd_main_ss_audio),                                     \
			PDCON_NODE_IS(node, pd_main_ss_cmpt)))

#define PDCON_IDENTITY_ENTRY(node) DEVICE_DT_GET(node),

#define PDCON_PHYSICAL_ENTRY(node)                                                                 \
	COND_CODE_0(PDCON_IS_MAIN_SS(node), (PDCON_IDENTITY_ENTRY(node)), ())

/* Only MAIN subsystem gates share their PM parent's physical domain. */
#define PDCON_OWNER_ENTRY(node)                                                                    \
	COND_CODE_1(PDCON_IS_MAIN_SS(node),                                                        \
		    ({DEVICE_DT_GET(node), DEVICE_DT_GET(DT_PHANDLE(node, power_domains))},), ())

/* Each pair lists a dependent and the domain it needs to stay on. */
#define PDCON_EDGE_ENTRY(node, prop, idx)                                                          \
	{DEVICE_DT_GET(node), DEVICE_DT_GET_OR_NULL(DT_PHANDLE_BY_IDX(node, prop, idx))},

#define PDCON_PHYSICAL_EDGES(node)                                                                 \
	COND_CODE_1(DT_NODE_HAS_PROP(node, nxp_power_dependencies),                                \
		    (DT_FOREACH_PROP_ELEM(node, nxp_power_dependencies, PDCON_EDGE_ENTRY)), ())

static bool pdcon_is_power_domain(const struct device *next_dev)
{
	static const struct device *const domains[] = {
		DT_FOREACH_STATUS_OKAY(DT_DRV_COMPAT, PDCON_IDENTITY_ENTRY)};

	ARRAY_FOR_EACH(domains, i) {
		if (next_dev == domains[i]) {
			return true;
		}
	}
	return false;
}

static bool pdcon_is_physical(const struct device *pd_dev)
{
	static const struct device *const domains[] = {
		DT_FOREACH_STATUS_OKAY(DT_DRV_COMPAT, PDCON_PHYSICAL_ENTRY) NULL,
	};

	ARRAY_FOR_EACH(domains, i) {
		if ((domains[i] != NULL) && (pd_dev == domains[i])) {
			return true;
		}
	}
	return false;
}

static const struct device *pdcon_physical_domain(const struct device *pd_dev)
{
	static const struct device *const parents[][2] = {
		DT_FOREACH_STATUS_OKAY(DT_DRV_COMPAT, PDCON_OWNER_ENTRY)};

	ARRAY_FOR_EACH(parents, i) {
		if (pd_dev == parents[i][0]) {
			return parents[i][1];
		}
	}
	return pd_dev;
}

/*
 * For "A requires B", dependent_pd is A and pd_dev is B. The MAIN root clock
 * groups share MAIN's physical dependencies. Use the devicetree pairs
 * directly so unrelated devices never enter this check.
 */
static void pdcon_add_dependent_domains(struct pdcon_domain_list *list, const struct device *pd_dev)
{
	static const struct device *const dependencies[][2] = {
		DT_FOREACH_STATUS_OKAY(DT_DRV_COMPAT, PDCON_PHYSICAL_EDGES)};
	const struct device *physical_pd = pdcon_physical_domain(pd_dev);

	ARRAY_FOR_EACH(dependencies, i) {
		const struct device *dependent_pd = dependencies[i][0];

		if (dependencies[i][1] == physical_pd) {
			pdcon_add_domain(list, dependent_pd);
		}
	}
}

static int pdcon_pm_action(const struct device *pd_dev, enum pm_device_action action)
{
	uint8_t root = pdcon_root_clock(pd_dev);

	switch (action) {
	case PM_DEVICE_ACTION_SUSPEND:
		return pdcon_suspend(pd_dev, root);
	case PM_DEVICE_ACTION_RESUME:
		return pdcon_resume(pd_dev, root);
	case PM_DEVICE_ACTION_TURN_ON:
		pdcon_set_root_clock(root, true);
		return 0;
	default:
		return -ENOTSUP;
	}
}

#define PDCON_DATA_NAME(node) UTIL_CAT(node, _data)

#define PDCON_DATA(node)                                                                           \
	static struct pdcon_data PDCON_DATA_NAME(node) = {                                         \
		.prepared = ATOMIC_INIT(0),                                                        \
	}

/*
 * SoC startup owns domain power and root clock setup. Keep Zephyr's default
 * ACTIVE state so devices can power up during their own initialization.
 */
#define PDCON_PM_OTHER_PD(node)                                                                    \
	PDCON_DATA(node);                                                                          \
	PM_DEVICE_DT_DEFINE(node, pdcon_pm_action);                                                \
	DEVICE_DT_DEFINE(node, NULL, PM_DEVICE_DT_GET(node), &PDCON_DATA_NAME(node), NULL,         \
			 PRE_KERNEL_1, CONFIG_POWER_DOMAIN_NXP_PDCON_INIT_PRIORITY, NULL);

/* CPU participates in physical dependencies but has no Device PM object. */
#define PDCON_CPU_PD(node)                                                                         \
	PDCON_DATA(node);                                                                          \
	DEVICE_DT_DEFINE(node, NULL, NULL, &PDCON_DATA_NAME(node), NULL, PRE_KERNEL_1,             \
			 CONFIG_POWER_DOMAIN_NXP_PDCON_INIT_PRIORITY, NULL);

#define PDCON_DEFINE(node)                                                                         \
	COND_CODE_1(PDCON_NODE_IS(node, pd_cpu), (PDCON_CPU_PD(node)),                         \
		    (PDCON_PM_OTHER_PD(node)))

#define PDCON_DEFINE_INST(inst) PDCON_DEFINE(DT_DRV_INST(inst))

DT_INST_FOREACH_STATUS_OKAY(PDCON_DEFINE_INST)
