/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Polar Electro Oy
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/device.h>
#include <zephyr/pm/device.h>
#include <zephyr/pm/device_runtime.h>
#include <zephyr/ztest.h>

#define MAX_EVENTS 16

struct pm_event {
	const struct device *dev;
	enum pm_device_action action;
	bool members_on;
};

static struct pm_event events[MAX_EVENTS];
static size_t num_events;

static const struct device *const pd_a = DEVICE_DT_GET(DT_NODELABEL(test_pd_a));
static const struct device *const pd_b = DEVICE_DT_GET(DT_NODELABEL(test_pd_b));
static const struct device *const pd_c = DEVICE_DT_GET(DT_NODELABEL(test_pd_c));
static const struct device *const pd_group = DEVICE_DT_GET(DT_NODELABEL(test_pd_group));
static const struct device *const dev = DEVICE_DT_GET(DT_NODELABEL(test_dev));
static const struct device *const dev_a = DEVICE_DT_GET(DT_NODELABEL(test_dev_a));

static const struct device *member_resume_fail;

/* Not reset between tests, so that it also counts the resumes at boot */
static unsigned int member_resumes;

static bool is_active(const struct device *d)
{
	enum pm_device_state state;

	(void)pm_device_state_get(d, &state);
	return state == PM_DEVICE_STATE_ACTIVE;
}

static bool members_on(void)
{
	return is_active(pd_a) && is_active(pd_b) && is_active(pd_c);
}

static void record(const struct device *d, enum pm_device_action action)
{
	zassert_true(num_events < MAX_EVENTS, "event log full");
	events[num_events++] = (struct pm_event){
		.dev = d,
		.action = action,
		.members_on = members_on(),
	};
}

static __maybe_unused void expect_event(size_t idx, const struct device *d,
					enum pm_device_action action)
{
	zassert_true(idx < num_events, "event %zu missing", idx);
	zassert_equal_ptr(events[idx].dev, d, "event %zu: expected %s, got %s", idx, d->name,
			  events[idx].dev->name);
	zassert_equal(events[idx].action, action, "event %zu (%s): expected action %d, got %d", idx,
		      d->name, action, events[idx].action);
}

static int test_member_pm_action(const struct device *d, enum pm_device_action action)
{
	if ((action == PM_DEVICE_ACTION_RESUME) && (d == member_resume_fail)) {
		return -EIO;
	}
	if (action == PM_DEVICE_ACTION_RESUME) {
		member_resumes++;
	}
	if ((action == PM_DEVICE_ACTION_RESUME) || (action == PM_DEVICE_ACTION_SUSPEND)) {
		record(d, action);
	}
	return 0;
}

static int test_member_init(const struct device *d)
{
	return pm_device_driver_init(d, test_member_pm_action);
}

static int test_device_pm_action(const struct device *d, enum pm_device_action action)
{
	record(d, action);
	return 0;
}

static int test_device_init(const struct device *d)
{
	return pm_device_driver_init(d, test_device_pm_action);
}

#define MEMBER_DEFINE(node_id)                                                                     \
	PM_DEVICE_DT_DEFINE(node_id, test_member_pm_action);                                       \
	DEVICE_DT_DEFINE(node_id, test_member_init, PM_DEVICE_DT_GET(node_id), NULL, NULL,         \
			 POST_KERNEL, CONFIG_POWER_DOMAIN_INIT_PRIORITY, NULL);

#define DEVICE_DEFINE_TEST(node_id)                                                                \
	PM_DEVICE_DT_DEFINE(node_id, test_device_pm_action);                                       \
	DEVICE_DT_DEFINE(node_id, test_device_init, PM_DEVICE_DT_GET(node_id), NULL, NULL,         \
			 POST_KERNEL, 99, NULL);

DT_FOREACH_STATUS_OKAY(test_power_domain_member, MEMBER_DEFINE)
DT_FOREACH_STATUS_OKAY(test_power_domain_group_device, DEVICE_DEFINE_TEST)

static void before(void *fixture)
{
	ARG_UNUSED(fixture);

	member_resume_fail = NULL;
	num_events = 0;
}

#ifdef CONFIG_PM_DEVICE_RUNTIME
ZTEST(power_domain_group, test_initial_state)
{
	enum pm_device_state state;

	zassert_false(is_active(pd_a));
	zassert_false(is_active(pd_b));
	zassert_false(is_active(pd_c));
	zassert_false(is_active(pd_group));
	zassert_false(pm_device_is_powered(dev));
	zassert_ok(pm_device_state_get(dev, &state));
	zassert_equal(state, PM_DEVICE_STATE_OFF);
}

ZTEST(power_domain_group, test_order)
{
	zassert_ok(pm_device_runtime_get(dev));

	zassert_true(members_on());
	zassert_true(is_active(pd_group));
	zassert_true(is_active(dev));
	zassert_equal(num_events, 5);
	expect_event(0, pd_a, PM_DEVICE_ACTION_RESUME);
	expect_event(1, pd_b, PM_DEVICE_ACTION_RESUME);
	expect_event(2, pd_c, PM_DEVICE_ACTION_RESUME);
	expect_event(3, dev, PM_DEVICE_ACTION_TURN_ON);
	zassert_true(events[3].members_on, "TURN_ON before all domains were on");
	expect_event(4, dev, PM_DEVICE_ACTION_RESUME);

	num_events = 0;
	zassert_ok(pm_device_runtime_put(dev));

	zassert_false(is_active(pd_a));
	zassert_false(is_active(pd_b));
	zassert_false(is_active(pd_c));
	zassert_false(is_active(pd_group));
	zassert_false(pm_device_is_powered(dev));
	zassert_equal(num_events, 5);
	expect_event(0, dev, PM_DEVICE_ACTION_SUSPEND);
	expect_event(1, dev, PM_DEVICE_ACTION_TURN_OFF);
	zassert_true(events[1].members_on, "TURN_OFF after a domain was off");
	expect_event(2, pd_c, PM_DEVICE_ACTION_SUSPEND);
	expect_event(3, pd_b, PM_DEVICE_ACTION_SUSPEND);
	expect_event(4, pd_a, PM_DEVICE_ACTION_SUSPEND);
}

ZTEST(power_domain_group, test_shared_member)
{
	/* A device directly on member A keeps A on when the group turns off */
	zassert_ok(pm_device_runtime_get(dev_a));
	zassert_ok(pm_device_runtime_get(dev));
	zassert_ok(pm_device_runtime_put(dev));

	zassert_true(is_active(pd_a));
	zassert_false(is_active(pd_b));
	zassert_false(is_active(pd_c));
	zassert_false(is_active(pd_group));
	zassert_true(is_active(dev_a));

	zassert_ok(pm_device_runtime_put(dev_a));
	zassert_false(is_active(pd_a));
}

ZTEST(power_domain_group, test_member_failure_rolls_back)
{
	enum pm_device_state state;

	member_resume_fail = pd_b;
	zassert_true(pm_device_runtime_get(dev) < 0);

	zassert_false(is_active(pd_a));
	zassert_false(is_active(pd_b));
	zassert_false(is_active(pd_c));
	zassert_false(is_active(pd_group));
	zassert_ok(pm_device_state_get(dev, &state));
	zassert_equal(state, PM_DEVICE_STATE_OFF);
	zassert_equal(num_events, 2);
	expect_event(0, pd_a, PM_DEVICE_ACTION_RESUME);
	expect_event(1, pd_a, PM_DEVICE_ACTION_SUSPEND);

	/* The group works again when the member recovers */
	member_resume_fail = NULL;
	num_events = 0;
	zassert_ok(pm_device_runtime_get(dev));
	zassert_true(members_on());
	zassert_true(is_active(dev));
	zassert_ok(pm_device_runtime_put(dev));
	zassert_false(is_active(pd_a));
}

#elif defined(CONFIG_PM_DEVICE)
ZTEST(power_domain_group, test_initial_state)
{
	/* Without device runtime PM, all devices start active */
	zassert_true(members_on());
	zassert_true(is_active(pd_group));
	zassert_true(is_active(dev));
	zassert_true(is_active(dev_a));
}

ZTEST(power_domain_group, test_suspend_resume)
{
	/* The group switches its members directly, like a domain switches its own supply */
	zassert_ok(pm_device_action_run(dev, PM_DEVICE_ACTION_SUSPEND));
	zassert_ok(pm_device_action_run(pd_group, PM_DEVICE_ACTION_SUSPEND));

	zassert_false(is_active(pd_a));
	zassert_false(is_active(pd_b));
	zassert_false(is_active(pd_c));
	zassert_equal(num_events, 5);
	expect_event(0, dev, PM_DEVICE_ACTION_SUSPEND);
	expect_event(1, dev, PM_DEVICE_ACTION_TURN_OFF);
	zassert_true(events[1].members_on, "TURN_OFF after a domain was off");
	expect_event(2, pd_c, PM_DEVICE_ACTION_SUSPEND);
	expect_event(3, pd_b, PM_DEVICE_ACTION_SUSPEND);
	expect_event(4, pd_a, PM_DEVICE_ACTION_SUSPEND);

	num_events = 0;
	zassert_ok(pm_device_action_run(pd_group, PM_DEVICE_ACTION_RESUME));
	zassert_ok(pm_device_action_run(dev, PM_DEVICE_ACTION_RESUME));

	zassert_true(members_on());
	zassert_true(is_active(dev));
	zassert_equal(num_events, 5);
	expect_event(0, pd_a, PM_DEVICE_ACTION_RESUME);
	expect_event(1, pd_b, PM_DEVICE_ACTION_RESUME);
	expect_event(2, pd_c, PM_DEVICE_ACTION_RESUME);
	expect_event(3, dev, PM_DEVICE_ACTION_TURN_ON);
	zassert_true(events[3].members_on, "TURN_ON before all domains were on");
	expect_event(4, dev, PM_DEVICE_ACTION_RESUME);
}

ZTEST(power_domain_group, test_member_already_on)
{
	/* A member that is already on does not stop the group from turning on */
	zassert_ok(pm_device_action_run(dev, PM_DEVICE_ACTION_SUSPEND));
	zassert_ok(pm_device_action_run(pd_group, PM_DEVICE_ACTION_SUSPEND));
	zassert_ok(pm_device_action_run(pd_b, PM_DEVICE_ACTION_RESUME));

	zassert_ok(pm_device_action_run(pd_group, PM_DEVICE_ACTION_RESUME));
	zassert_ok(pm_device_action_run(dev, PM_DEVICE_ACTION_RESUME));
	zassert_true(members_on());
	zassert_true(is_active(dev));
}

#else  /* CONFIG_PM_DEVICE */
ZTEST(power_domain_group, test_no_device_pm)
{
	zassert_true(device_is_ready(pd_group));
	zassert_true(device_is_ready(dev));
	zassert_true(device_is_ready(dev_a));

	/* Each member turns on when it initializes. The group does not switch it again. */
	zassert_equal(member_resumes, 3);
}
#endif /* CONFIG_PM_DEVICE_RUNTIME */

ZTEST_SUITE(power_domain_group, NULL, NULL, before, NULL, NULL);
