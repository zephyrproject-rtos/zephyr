/*
 * SPDX-FileCopyrightText: Copyright 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>

#include <zephyr/drivers/uart.h>
#include <zephyr/logging/log.h>
#include <zephyr/logging/log_backend.h>
#include <zephyr/logging/log_ctrl.h>
#include <zephyr/logging/log_msg.h>
#include <zephyr/pm/device.h>
#include <zephyr/pm/device_runtime.h>
#include <zephyr/pm/device_system.h>
#include <zephyr/pm/pm.h>
#include <zephyr/pm/policy.h>
#include <zephyr/sys/cbprintf.h>
#include <zephyr/sys/printk-hooks.h>
#include <zephyr/ztest.h>

#include <kernel_internal.h>

#define RESOURCE_NODE DT_NODELABEL(test_dev_soc_state_change)
#define CONSUMER_NODE DT_NODELABEL(consumer)
#define EXTERNAL_CONSUMER_NODE DT_NODELABEL(external_consumer)
#define UNRELATED_NODE DT_NODELABEL(unrelated)
#define LEGACY_NODE DT_NODELABEL(legacy)
#define LOG_UART_NODE DT_NODELABEL(fault_resource)

LOG_MODULE_REGISTER(test_pm_power_loss);

BUILD_ASSERT(IS_ENABLED(CONFIG_PM_DEVICE_SYSTEM_MANAGED_POWER_LOSS),
	     "Test requires checked system power loss");

static const struct device *const resource = DEVICE_DT_GET(RESOURCE_NODE);
static const struct device *const consumer = DEVICE_DT_GET(CONSUMER_NODE);
static const struct device *const external_consumer = DEVICE_DT_GET(EXTERNAL_CONSUMER_NODE);
static const struct device *const unrelated = DEVICE_DT_GET(UNRELATED_NODE);
static const struct device *const fault_resource = DEVICE_DT_GET(LOG_UART_NODE);
static const struct device *const fault_consumer = DEVICE_DT_GET(DT_NODELABEL(fault_consumer));
static const struct device *const fault_external = DEVICE_DT_GET(DT_NODELABEL(fault_external));
static const struct device *const fault_bridge = DEVICE_DT_GET(DT_NODELABEL(fault_bridge));
static const struct device *const fault_independent =
	DEVICE_DT_GET(DT_NODELABEL(fault_independent));
static const struct device *const fault_resume_supplier =
	DEVICE_DT_GET(DT_NODELABEL(fault_resume_supplier));
static const struct device *const fault_resume_consumer =
	DEVICE_DT_GET(DT_NODELABEL(fault_resume_consumer));
static const struct device *const unmanaged = DEVICE_DT_GET(DT_NODELABEL(unmanaged));
static const struct device *const unmanaged_consumer =
	DEVICE_DT_GET(DT_NODELABEL(unmanaged_consumer));
static const struct device *const unmanaged_supplier =
	DEVICE_DT_GET(DT_NODELABEL(unmanaged_supplier));
static const struct device *const legacy = DEVICE_DT_GET(LEGACY_NODE);
static const struct device *const mixed_helper = DEVICE_DT_GET(DT_NODELABEL(mixed_helper));
static const struct device *const mixed_supplier = DEVICE_DT_GET(DT_NODELABEL(mixed_supplier));
static const struct device *const mixed_consumer = DEVICE_DT_GET(DT_NODELABEL(mixed_consumer));
static const struct device *const notifying_domain = DEVICE_DT_GET(DT_NODELABEL(notifying_domain));
static const struct device *const followup_supplier =
	DEVICE_DT_GET(DT_NODELABEL(followup_supplier));
static const struct device *const followup_consumer =
	DEVICE_DT_GET(DT_NODELABEL(followup_consumer));
static const struct device *const nested_domain = DEVICE_DT_GET(DT_NODELABEL(nested_domain));
static const struct device *const deferred_member = DEVICE_DT_GET(DT_NODELABEL(deferred_member));
static const struct pm_state_info *states;

static struct {
	const struct device *dev;
	enum pm_device_action action;
} events[48];
static size_t event_count;
static int entries;
static int entry_index;
static int entry_error;
static enum pm_device_state unmanaged_supplier_entry_state;
static bool exit_done;
static const char *watched_log_source;
static const struct device *watched_log_device;
static K_SEM_DEFINE(transition_reported, 0, 1);
static bool logged_before_resume;
static bool logged_in_atomic_context;
static int log_completion_result;
static bool uart_accessed_while_unavailable;
static size_t uart_bytes;
static const struct device *fail_dev;
static enum pm_device_action fail_action;
static const struct device *fail_resume_dev;
static bool clear_domain_busy_on_suspend;
static bool try_suspend_held_supplier;
static int held_supplier_suspend_result;

int pm_state_set_with_result(enum pm_state state, uint8_t substate_id)
{
	ARG_UNUSED(state);
	ARG_UNUSED(substate_id);

	entry_index = event_count;
	if (entry_error) {
		return entry_error;
	}
	zassert_ok(pm_device_state_get(unmanaged_supplier, &unmanaged_supplier_entry_state));
	entries++;
	return 0;
}

void pm_state_exit_post_ops(enum pm_state state, uint8_t substate_id)
{
	ARG_UNUSED(state);
	ARG_UNUSED(substate_id);

	zassert_equal(entry_error, 0, "SoC exit operations require successful entry");
	exit_done = true;
}

static int dev_pm_action(const struct device *dev, enum pm_device_action action)
{
	zassert_true(event_count < ARRAY_SIZE(events));
	events[event_count].dev = dev;
	events[event_count++].action = action;

	if (dev == mixed_consumer && action == PM_DEVICE_ACTION_SUSPEND &&
	    clear_domain_busy_on_suspend) {
		pm_device_busy_clear(notifying_domain);
	}
	if (dev == mixed_consumer && action == PM_DEVICE_ACTION_TURN_ON &&
	    try_suspend_held_supplier) {
		held_supplier_suspend_result =
			pm_device_action_run(mixed_helper, PM_DEVICE_ACTION_SUSPEND);
	}

	if ((dev == fail_dev && action == fail_action) ||
	    (dev == fail_resume_dev && action == PM_DEVICE_ACTION_RESUME)) {
		return -EIO;
	}

	switch (action) {
	case PM_DEVICE_ACTION_SUSPEND:
	case PM_DEVICE_ACTION_RESUME:
	case PM_DEVICE_ACTION_TURN_ON:
	case PM_DEVICE_ACTION_TURN_OFF:
		return 0;
	default:
		return -ENOSYS;
	}
}

static int power_loss_device_init(const struct device *dev)
{
	pm_device_init_power_loss_safe(dev);
	return 0;
}

static void log_uart_poll_out(const struct device *dev, unsigned char c)
{
	enum pm_device_state state;

	ARG_UNUSED(c);

	uart_bytes++;
	uart_accessed_while_unavailable |= !device_is_ready(dev) ||
					 pm_device_state_get(dev, &state) != 0 ||
					 state != PM_DEVICE_STATE_ACTIVE;
}

static DEVICE_API(uart, log_uart_api) = {
	.poll_out = log_uart_poll_out,
};

PM_DEVICE_DT_DEFINE(LOG_UART_NODE, dev_pm_action);
DEVICE_DT_DEFINE(LOG_UART_NODE, power_loss_device_init, PM_DEVICE_DT_GET(LOG_UART_NODE),
		 NULL, NULL, PRE_KERNEL_1, CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, &log_uart_api);

#define TEST_DEVICE(node, init, priority)					\
	PM_DEVICE_DT_DEFINE(node, dev_pm_action);				\
	DEVICE_DT_DEFINE(node, init, PM_DEVICE_DT_GET(node), NULL, NULL,	\
			 PRE_KERNEL_1, priority, NULL)

TEST_DEVICE(CONSUMER_NODE, power_loss_device_init, CONFIG_KERNEL_INIT_PRIORITY_DEFAULT);
TEST_DEVICE(RESOURCE_NODE, power_loss_device_init, CONFIG_KERNEL_INIT_PRIORITY_DEFAULT);
TEST_DEVICE(EXTERNAL_CONSUMER_NODE, NULL, 90);
TEST_DEVICE(UNRELATED_NODE, NULL, 10);
TEST_DEVICE(DT_NODELABEL(fault_consumer), power_loss_device_init,
	    CONFIG_KERNEL_INIT_PRIORITY_DEFAULT);
TEST_DEVICE(DT_NODELABEL(fault_independent), power_loss_device_init,
	    CONFIG_KERNEL_INIT_PRIORITY_DEFAULT);
TEST_DEVICE(DT_NODELABEL(fault_bridge), NULL, CONFIG_KERNEL_INIT_PRIORITY_DEFAULT);
TEST_DEVICE(DT_NODELABEL(fault_external), NULL, 90);
TEST_DEVICE(DT_NODELABEL(fault_resume_supplier), NULL, 10);
TEST_DEVICE(DT_NODELABEL(fault_resume_consumer), power_loss_device_init,
	    CONFIG_KERNEL_INIT_PRIORITY_DEFAULT);
TEST_DEVICE(LEGACY_NODE, NULL, CONFIG_KERNEL_INIT_PRIORITY_DEFAULT);
TEST_DEVICE(DT_NODELABEL(mixed_helper), NULL, 50);
TEST_DEVICE(DT_NODELABEL(mixed_supplier), power_loss_device_init, 60);
TEST_DEVICE(DT_NODELABEL(mixed_consumer), NULL, 70);
TEST_DEVICE(DT_NODELABEL(followup_supplier), NULL, 60);
TEST_DEVICE(DT_NODELABEL(followup_consumer), power_loss_device_init, 70);
TEST_DEVICE(DT_NODELABEL(nested_domain), power_loss_device_init, 60);
TEST_DEVICE(DT_NODELABEL(deferred_member), power_loss_device_init, 60);

#ifdef CONFIG_DEVICE_DEINIT_SUPPORT
static int deinit_member_init(const struct device *dev)
{
	pm_device_init_power_loss_safe(dev);
	return pm_device_driver_init(dev, dev_pm_action);
}

static int deinit_member_deinit(const struct device *dev)
{
	return pm_device_driver_deinit(dev, dev_pm_action);
}

PM_DEVICE_DT_DEFINE(DT_NODELABEL(deinit_member), dev_pm_action);
DEVICE_DT_DEINIT_DEFINE(DT_NODELABEL(deinit_member), deinit_member_init, deinit_member_deinit,
			PM_DEVICE_DT_GET(DT_NODELABEL(deinit_member)), NULL, NULL, PRE_KERNEL_1,
			60, NULL);
#endif

DEVICE_DT_DEFINE(DT_NODELABEL(unmanaged), NULL, NULL, NULL, NULL, PRE_KERNEL_1,
		 CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, NULL);
TEST_DEVICE(DT_NODELABEL(unmanaged_supplier), power_loss_device_init,
	    CONFIG_KERNEL_INIT_PRIORITY_DEFAULT);
DEVICE_DT_DEFINE(DT_NODELABEL(unmanaged_consumer), NULL, NULL, NULL, NULL, PRE_KERNEL_1,
		 CONFIG_KERNEL_INIT_PRIORITY_DEFAULT, NULL);

#ifdef CONFIG_LOG_MODE_MINIMAL
static printk_hook_fn_t console_hook;

static int verdict_putchar(int c)
{
	/* Keep ztest output visible even after the UART console under test fails. */
	uart_poll_out(DEVICE_DT_GET(DT_CHOSEN(zephyr_shell_uart)), c);
	return c;
}
#endif

static void *lock_policy(void)
{
	uint8_t state_count = pm_state_cpu_get_all(0, &states);

#ifdef CONFIG_LOG_MODE_MINIMAL
	console_hook = __printk_get_hook();
	__printk_hook_install(verdict_putchar);
#endif
	for (uint8_t i = 0; i < state_count; i++) {
		pm_policy_state_lock_get(states[i].state, states[i].substate_id);
	}

	return NULL;
}

static void transition(size_t state_idx, const struct device *fail,
		       enum pm_device_action action)
{
	event_count = 0;
	entries = 0;
	entry_index = -1;
	exit_done = false;
	fail_dev = fail;
	fail_action = action;

	zassert_true(pm_state_force(0, &states[state_idx]));
	k_sleep(K_MSEC(10));
	fail_dev = NULL;
}

static int action_index(const struct device *dev, enum pm_device_action action)
{
	for (size_t i = 0; i < event_count; i++) {
		if (events[i].dev == dev && events[i].action == action) {
			return i;
		}
	}

	return -1;
}

static void check_before(const struct device *first, enum pm_device_action first_action,
			 const struct device *second, enum pm_device_action second_action)
{
	int first_idx = action_index(first, first_action);
	int second_idx = action_index(second, second_action);

	zassert_true(first_idx >= 0 && first_idx < second_idx,
		     "%s action %d (%d) must precede %s action %d (%d)", first->name, first_action,
		     first_idx, second->name, second_action, second_idx);
}

static void check_state(const struct device *dev, enum pm_device_state expected)
{
	enum pm_device_state state;

	zassert_ok(pm_device_state_get(dev, &state));
	zassert_equal(state, expected, "%s state", dev->name);
}

static const struct device *reactivated_dev;
static bool reactivate_with_runtime_pm;
static int reactivation_result;
static unsigned int exit_notifications;

static void reactivate_on_entry(enum pm_state state)
{
	ARG_UNUSED(state);

	reactivation_result =
		reactivate_with_runtime_pm
			? pm_device_runtime_get(reactivated_dev)
			: pm_device_action_run(reactivated_dev, PM_DEVICE_ACTION_RESUME);
}

static void count_exit_notification(enum pm_state state)
{
	ARG_UNUSED(state);

	exit_notifications++;
}

static struct pm_notifier reactivate_notifier = {
	.state_entry = reactivate_on_entry,
	.state_exit = count_exit_notification,
};

static void transition_with_reactivation(size_t state_idx, const struct device *dev,
					 bool runtime_pm)
{
	reactivated_dev = dev;
	reactivate_with_runtime_pm = runtime_pm;
	reactivation_result = -EINPROGRESS;
	exit_notifications = 0U;
	pm_notifier_register(&reactivate_notifier);
	transition(state_idx, NULL, PM_DEVICE_ACTION_SUSPEND);
	zassert_ok(pm_notifier_unregister(&reactivate_notifier));
	zexpect_ok(reactivation_result, "Activation after preparation must be accounted for");
	zexpect_equal(exit_notifications, 1, "Balance the entry notification");
}

static void check_late_reactivation(size_t state_idx, const struct device *dev, bool runtime_pm)
{
	transition_with_reactivation(state_idx, dev, runtime_pm);

	zexpect_equal(entry_index, -1, "Do not call the SoC hook with an active affected device");
	zexpect_equal(action_index(dev, PM_DEVICE_ACTION_TURN_ON), -1,
		      "Do not reconstruct context after cancellation");
	zexpect_true(device_is_ready(dev), "An already-resumed device is not a recovery failure");
	check_state(dev, PM_DEVICE_STATE_ACTIVE);
}

#ifdef CONFIG_LOG_MODE_IMMEDIATE
static uint32_t watched_log_level = LOG_LEVEL_ERR;
static K_SEM_DEFINE(log_completion, 0, 1);

static void complete_log(struct k_work *work)
{
	ARG_UNUSED(work);
	k_sem_give(&log_completion);
}

static K_WORK_DEFINE(log_completion_work, complete_log);

struct log_text {
	char buf[128];
	size_t len;
};

static int capture_log_char(int c, void *ctx)
{
	struct log_text *text = ctx;

	if (text->len == sizeof(text->buf) - 1) {
		return -ENOSPC;
	}
	text->buf[text->len++] = c;
	return c;
}

static void observe_log(const struct log_backend *const backend, union log_msg_generic *msg)
{
	const char *source;

	ARG_UNUSED(backend);

	if (watched_log_source == NULL || log_msg_get_level(&msg->log) != watched_log_level) {
		return;
	}

	source = log_source_name_get(log_msg_get_domain(&msg->log),
				     log_msg_get_source_id(&msg->log));
	if (source == NULL || strcmp(source, watched_log_source) != 0) {
		return;
	}
	if (watched_log_device != NULL) {
		struct log_text text = {0};
		size_t len;
		uint8_t *package = log_msg_get_package(&msg->log, &len);

		if (len == 0 || cbpprintf(capture_log_char, &text, package) < 0 ||
		    strstr(text.buf, watched_log_device->name) == NULL) {
			return;
		}
	}

	logged_before_resume |= entry_error ? action_index(resource, PM_DEVICE_ACTION_RESUME) < 0
					   : !exit_done;
	logged_in_atomic_context |= !k_can_yield();
	if (entry_error && k_can_yield()) {
		/* Model a synchronous backend whose transport completes on the system workqueue. */
		k_sem_reset(&log_completion);
		log_completion_result = k_work_submit(&log_completion_work);
		if (log_completion_result >= 0) {
			log_completion_result = k_sem_take(&log_completion, K_MSEC(200));
		}
	}
	k_sem_give(&transition_reported);
}

static void observer_panic(const struct log_backend *const backend)
{
	ARG_UNUSED(backend);
}

static const struct log_backend_api observer_api = {
	.process = observe_log,
	.panic = observer_panic,
};

LOG_BACKEND_DEFINE(pm_log_observer, observer_api, true);

static void log_pm_entry(enum pm_state state)
{
	LOG_INF("Entering power state %u", state);
}

static struct pm_notifier log_notifier = {
	.state_entry = log_pm_entry,
};
#endif

ZTEST(power_domain_power_loss, test_order)
{
	transition(2, NULL, PM_DEVICE_ACTION_SUSPEND);

	zassert_equal(entries, 1);
	check_before(consumer, PM_DEVICE_ACTION_SUSPEND, resource, PM_DEVICE_ACTION_SUSPEND);
	check_before(external_consumer, PM_DEVICE_ACTION_SUSPEND, resource,
		     PM_DEVICE_ACTION_SUSPEND);
	zassert_true(action_index(resource, PM_DEVICE_ACTION_SUSPEND) < entry_index);
	zassert_true(entry_index <= action_index(resource, PM_DEVICE_ACTION_TURN_ON));
	check_before(resource, PM_DEVICE_ACTION_TURN_ON, resource, PM_DEVICE_ACTION_RESUME);
	check_before(resource, PM_DEVICE_ACTION_RESUME, consumer, PM_DEVICE_ACTION_TURN_ON);
	check_before(consumer, PM_DEVICE_ACTION_TURN_ON, consumer, PM_DEVICE_ACTION_RESUME);
	check_before(resource, PM_DEVICE_ACTION_RESUME, external_consumer, PM_DEVICE_ACTION_RESUME);
	zassert_equal(action_index(external_consumer, PM_DEVICE_ACTION_TURN_ON), -1,
		      "A dependency alone does not make a device lose power");
	check_before(mixed_consumer, PM_DEVICE_ACTION_TURN_OFF,
		     mixed_consumer, PM_DEVICE_ACTION_TURN_ON);
}

ZTEST(power_domain_power_loss, test_busy_member_blocks_loss)
{
	pm_device_busy_set(consumer);
	transition(2, NULL, PM_DEVICE_ACTION_SUSPEND);
	pm_device_busy_clear(consumer);

	zassert_equal(entries, 0, "A busy domain member must prevent power loss");
	zassert_equal(action_index(consumer, PM_DEVICE_ACTION_SUSPEND), -1);
	zassert_equal(action_index(resource, PM_DEVICE_ACTION_SUSPEND), -1,
		      "A supplier must keep serving its busy consumer");
	check_state(resource, PM_DEVICE_STATE_ACTIVE);
	check_state(consumer, PM_DEVICE_STATE_ACTIVE);
}

ZTEST(power_domain_power_loss, test_active_consumer_keeps_retained_supplier_active)
{
	pm_device_busy_set(legacy);
	transition(2, NULL, PM_DEVICE_ACTION_SUSPEND);
	pm_device_busy_clear(legacy);

	zassert_equal(entries, 1, "An unrelated busy device must not veto this power state");
	zassert_equal(action_index(unrelated, PM_DEVICE_ACTION_SUSPEND), -1,
		      "A retained supplier must keep serving its busy consumer");
}

ZTEST(power_domain_power_loss, test_unmanaged_member_blocks_loss)
{
	zassert_true(device_is_ready(unmanaged));
	transition(1, NULL, PM_DEVICE_ACTION_SUSPEND);

	zassert_equal(entry_index, -1, "The SoC must not enter with an unmanaged domain member");
	zassert_true(device_is_ready(unmanaged), "No hardware context was lost");
}

ZTEST(power_domain_power_loss, test_unmanaged_consumer_blocks_supplier_loss)
{
	zassert_true(device_is_ready(unmanaged_consumer));
	transition(6, NULL, PM_DEVICE_ACTION_SUSPEND);

	zassert_equal(entry_index, -1, "The supplier's consumer has not been quiesced");
	zassert_equal(action_index(unmanaged_supplier, PM_DEVICE_ACTION_SUSPEND), -1);
	check_state(unmanaged_supplier, PM_DEVICE_STATE_ACTIVE);
}

ZTEST(power_domain_power_loss, test_unmanaged_consumer_keeps_retained_supplier_active)
{
	zassert_true(device_is_ready(unmanaged_consumer));
	check_state(unmanaged_supplier, PM_DEVICE_STATE_ACTIVE);
	transition(2, NULL, PM_DEVICE_ACTION_SUSPEND);

	zassert_equal(entries, 1, "An unmanaged consumer must not veto unrelated power loss");
	zassert_equal(unmanaged_supplier_entry_state, PM_DEVICE_STATE_ACTIVE,
		      "A retained supplier must keep serving its unmanaged consumer");
}

ZTEST(power_domain_power_loss, test_legacy_member_blocks_loss)
{
	transition(5, NULL, PM_DEVICE_ACTION_SUSPEND);

	zassert_equal(entry_index, -1);
	zassert_equal(action_index(legacy, PM_DEVICE_ACTION_SUSPEND), -1,
		      "Do not start a loss sequence that the driver does not support");
}

ZTEST(power_domain_power_loss, test_mixed_domain_blocks_loss)
{
	transition(7, NULL, PM_DEVICE_ACTION_SUSPEND);

	zexpect_equal(entry_index, -1,
		      "A domain may notify its child before its supplier is ready");
	zexpect_equal(action_index(mixed_consumer, PM_DEVICE_ACTION_TURN_OFF), -1,
		      "Reject the topology before switching off the notifying domain");
	zexpect_equal(action_index(mixed_supplier, PM_DEVICE_ACTION_SUSPEND), -1);
	check_state(mixed_consumer, PM_DEVICE_STATE_ACTIVE);
	check_state(mixed_supplier, PM_DEVICE_STATE_ACTIVE);
}

ZTEST(power_domain_power_loss, test_nested_domain_blocks_loss)
{
	transition(9, NULL, PM_DEVICE_ACTION_SUSPEND);

	zexpect_equal(entry_index, -1, "Driver opt-in does not make a nested domain safe");
	zexpect_equal(action_index(nested_domain, PM_DEVICE_ACTION_SUSPEND), -1);
}

ZTEST(power_domain_power_loss, test_suspend_failure_rolls_back)
{
	transition(2, resource, PM_DEVICE_ACTION_SUSPEND);

	zassert_equal(entry_index, -1, "Failed suspend must prevent SoC entry");
	check_before(resource, PM_DEVICE_ACTION_SUSPEND, consumer, PM_DEVICE_ACTION_RESUME);
	check_state(resource, PM_DEVICE_STATE_ACTIVE);
	check_state(consumer, PM_DEVICE_STATE_ACTIVE);
	check_state(unrelated, PM_DEVICE_STATE_ACTIVE);
	zassert_equal(action_index(resource, PM_DEVICE_ACTION_TURN_ON), -1,
		      "Must not reconstruct the supplier if the SoC never lost power");
	zassert_equal(action_index(consumer, PM_DEVICE_ACTION_TURN_ON), -1,
		      "Must not reconstruct the consumer if the SoC never lost power");
}

ZTEST(power_domain_power_loss, test_soc_rejects_entry)
{
	entry_error = -EIO;
	k_sem_reset(&transition_reported);
	logged_before_resume = false;
	logged_in_atomic_context = false;
	log_completion_result = -EINPROGRESS;
	watched_log_source = "pm";
	transition(2, NULL, PM_DEVICE_ACTION_SUSPEND);

	if (IS_ENABLED(CONFIG_LOG_MODE_IMMEDIATE)) {
		zassert_ok(k_sem_take(&transition_reported, K_SECONDS(2)),
			   "Report the entry error");
		zassert_false(logged_before_resume, "Report entry errors after rollback");
		zexpect_false(logged_in_atomic_context,
			      "The reporting backend must be able to wait");
		zexpect_ok(log_completion_result, "The backend's system work must complete");
	}
	watched_log_source = NULL;
	entry_error = 0;
	zassert_equal(entries, 0);
	zassert_true(entry_index > 0, "Preparation must reach the SoC hook");
	check_state(resource, PM_DEVICE_STATE_ACTIVE);
	check_state(consumer, PM_DEVICE_STATE_ACTIVE);
	zassert_equal(action_index(resource, PM_DEVICE_ACTION_TURN_ON), -1,
		      "The SoC rejected entry without losing device context");
}

ZTEST(power_domain_power_loss, test_restore_failure_blocks_consumers)
{
	size_t previous_bytes = uart_bytes;

	event_count = 0;
	if (IS_ENABLED(CONFIG_PM_DEVICE_RUNTIME)) {
		zassert_ok(pm_device_runtime_enable(fault_consumer));
		zassert_ok(pm_device_runtime_enable(fault_resource));
		check_state(fault_resource, PM_DEVICE_STATE_SUSPENDED);
	}
#ifdef CONFIG_LOG_MODE_MINIMAL
	__printk_hook_install(console_hook);
#endif
	LOG_ERR("Testing UART diagnostics outside the transition");
#ifdef CONFIG_LOG_MODE_MINIMAL
	__printk_hook_install(verdict_putchar);
#endif
	zassert_true(uart_bytes > previous_bytes, "UART diagnostics must work before entry");
	uart_accessed_while_unavailable = false;
	if (IS_ENABLED(CONFIG_PM_DEVICE_RUNTIME)) {
		/* Let the logging backend's delayed put complete before forcing entry. */
		k_sleep(K_MSEC(10));
		check_state(fault_resource, PM_DEVICE_STATE_SUSPENDED);
	}
	fail_resume_dev = fault_resume_supplier;
	k_sem_reset(&transition_reported);
	logged_before_resume = false;
	logged_in_atomic_context = false;
	watched_log_device = fault_resource;
	watched_log_source = "pm_device";
#ifdef CONFIG_LOG_MODE_IMMEDIATE
	pm_notifier_register(&log_notifier);
#elif defined(CONFIG_LOG_MODE_MINIMAL)
	__printk_hook_install(console_hook);
#endif
	transition(3, fault_resource, PM_DEVICE_ACTION_TURN_ON);
#ifdef CONFIG_LOG_MODE_IMMEDIATE
	zassert_ok(pm_notifier_unregister(&log_notifier));
#elif defined(CONFIG_LOG_MODE_MINIMAL)
	__printk_hook_install(verdict_putchar);
#endif
	fail_resume_dev = NULL;

	zexpect_equal(action_index(fault_resource, PM_DEVICE_ACTION_RESUME), -1,
		      "Entry logging must not resume the suspended UART");
	if (IS_ENABLED(CONFIG_LOG_MODE_IMMEDIATE)) {
		zexpect_ok(k_sem_take(&transition_reported, K_SECONDS(2)),
			   "An earlier resume warning must not hide the context restore error");
		zexpect_false(logged_before_resume, "Report recovery errors after system resume");
		zexpect_false(logged_in_atomic_context,
			      "The reporting backend must be able to wait");
	}
	watched_log_source = NULL;
	watched_log_device = NULL;
	zexpect_false(uart_accessed_while_unavailable, "Do not write to the failed logging UART");
	zassert_equal(entries, 1);
	zassert_true(action_index(fault_resource, PM_DEVICE_ACTION_TURN_ON) >= 0);
	zassert_equal(action_index(fault_consumer, PM_DEVICE_ACTION_TURN_ON), -1);
	zassert_equal(action_index(resource, PM_DEVICE_ACTION_TURN_ON), -1,
		      "The other standby substate must not affect this domain");
	zassert_equal(action_index(fault_external, PM_DEVICE_ACTION_RESUME), -1);
	zassert_false(device_is_ready(fault_resource));
	zassert_false(device_is_ready(fault_bridge));
	zassert_false(device_is_ready(fault_external));
	if (IS_ENABLED(CONFIG_PM_DEVICE_RUNTIME)) {
		zassert_equal(pm_device_runtime_get(fault_consumer), -EIO);
		zassert_equal(pm_device_runtime_disable(fault_consumer), -EIO);
		zassert_equal(pm_device_runtime_get(fault_bridge), -EIO);
		zassert_equal(pm_device_runtime_usage(fault_consumer), 0);
	}
	zassert_equal(pm_device_action_run(fault_external, PM_DEVICE_ACTION_RESUME), -EIO);
	zassert_equal(action_index(fault_consumer, PM_DEVICE_ACTION_RESUME), -1);
	check_before(fault_independent, PM_DEVICE_ACTION_TURN_ON, fault_independent,
		     PM_DEVICE_ACTION_RESUME);
	check_state(fault_independent, PM_DEVICE_STATE_ACTIVE);
	check_state(unrelated, PM_DEVICE_STATE_ACTIVE);

	check_before(fault_resume_supplier, PM_DEVICE_ACTION_RESUME, fault_resource,
		     PM_DEVICE_ACTION_TURN_ON);
	zassert_equal(action_index(fault_resume_supplier, PM_DEVICE_ACTION_TURN_ON), -1);
	zassert_equal(action_index(fault_resume_consumer, PM_DEVICE_ACTION_TURN_ON), -1,
		      "Consumer must not reconstruct after its retained supplier failed resume");
	zassert_equal(action_index(fault_resume_consumer, PM_DEVICE_ACTION_RESUME), -1);
	zassert_false(device_is_ready(fault_resume_consumer));
}

ZTEST(power_domain_power_loss, test_no_loss_skips_power_actions)
{
	transition(4, NULL, PM_DEVICE_ACTION_SUSPEND);

	zassert_equal(entries, 1);
	zassert_equal(action_index(resource, PM_DEVICE_ACTION_TURN_ON), -1);
	zassert_equal(action_index(consumer, PM_DEVICE_ACTION_TURN_ON), -1);
	check_state(resource, PM_DEVICE_STATE_ACTIVE);
	check_state(consumer, PM_DEVICE_STATE_ACTIVE);
}

ZTEST(power_domain_power_loss, test_no_loss_keeps_notification_suppliers_active)
{
	transition(4, NULL, PM_DEVICE_ACTION_SUSPEND);

	zassert_equal(entries, 1);
	check_before(mixed_consumer, PM_DEVICE_ACTION_TURN_OFF,
		     mixed_consumer, PM_DEVICE_ACTION_TURN_ON);
	zexpect_equal(action_index(mixed_supplier, PM_DEVICE_ACTION_SUSPEND), -1,
		      "The ordinary domain can notify its child before the supplier resumes");
	zexpect_equal(action_index(mixed_helper, PM_DEVICE_ACTION_SUSPEND), -1,
		      "Indirect suppliers are also needed by the child");
}

ZTEST(power_domain_power_loss, test_no_loss_rejects_unavailable_notification_supplier)
{
	zassert_ok(pm_device_action_run(mixed_helper, PM_DEVICE_ACTION_SUSPEND));
	transition(4, NULL, PM_DEVICE_ACTION_SUSPEND);

	size_t actions = event_count;

	zassert_ok(pm_device_action_run(mixed_helper, PM_DEVICE_ACTION_RESUME));
	zexpect_equal(entry_index, -1, "The notifying child's indirect supplier is suspended");
	zexpect_equal(actions, 0, "Reject before any system PM callbacks");

	pm_device_busy_set(notifying_domain);
	transition(4, NULL, PM_DEVICE_ACTION_SUSPEND);
	pm_device_busy_clear(notifying_domain);

	zexpect_equal(entries, 1);
	zexpect_equal(action_index(mixed_consumer, PM_DEVICE_ACTION_TURN_ON), -1);
	check_before(mixed_helper, PM_DEVICE_ACTION_SUSPEND, mixed_helper, PM_DEVICE_ACTION_RESUME);
}

ZTEST(power_domain_power_loss, test_no_loss_skips_domain_not_prepared_at_start)
{
	pm_device_busy_set(notifying_domain);
	clear_domain_busy_on_suspend = true;
	transition(4, NULL, PM_DEVICE_ACTION_SUSPEND);
	clear_domain_busy_on_suspend = false;

	zexpect_false(pm_device_is_busy(notifying_domain));
	zexpect_equal(entries, 1);
	zexpect_equal(action_index(mixed_consumer, PM_DEVICE_ACTION_TURN_OFF), -1,
		      "Do not suspend a notifying domain skipped by preflight");
	zexpect_equal(action_index(mixed_consumer, PM_DEVICE_ACTION_TURN_ON), -1);

	transition(4, NULL, PM_DEVICE_ACTION_SUSPEND);

	zexpect_equal(entries, 1);
	check_before(mixed_consumer, PM_DEVICE_ACTION_TURN_OFF,
		     mixed_consumer, PM_DEVICE_ACTION_TURN_ON);
}

#ifdef CONFIG_PM_DEVICE_RUNTIME
ZTEST(power_domain_power_loss, test_no_loss_rejects_runtime_notification_supplier)
{
	zassert_ok(pm_device_runtime_enable(mixed_helper));
	zassert_ok(pm_device_runtime_get(mixed_helper));
	transition(4, NULL, PM_DEVICE_ACTION_SUSPEND);

	zexpect_equal(entry_index, -1, "Cannot hold a runtime-managed notification supplier");
	zexpect_equal(event_count, 0, "Reject before system PM actions");
	zexpect_equal(pm_device_runtime_usage(mixed_helper), 1);

	zassert_ok(pm_device_runtime_put(mixed_helper));
	check_state(mixed_helper, PM_DEVICE_STATE_SUSPENDED);
	zassert_ok(pm_device_runtime_disable(mixed_helper));
}
#endif

ZTEST(power_domain_power_loss, test_notification_suppliers_held_through_recovery)
{
	for (int i = 0; i < 2; i++) {
		entry_error = i == 0 ? 0 : -EIO;
		held_supplier_suspend_result = -EINPROGRESS;
		try_suspend_held_supplier = true;
		transition(4, NULL, PM_DEVICE_ACTION_SUSPEND);
		try_suspend_held_supplier = false;
		entry_error = 0;

		zexpect_equal(entries, i == 0 ? 1 : 0);
		zexpect_equal(exit_done, i == 0);
		zexpect_true(entry_index >= 0);
		check_before(mixed_consumer, PM_DEVICE_ACTION_TURN_OFF,
			     mixed_consumer, PM_DEVICE_ACTION_TURN_ON);
		zexpect_equal(held_supplier_suspend_result, -EBUSY,
			      "The child's indirect supplier is still held during TURN_ON");
		zexpect_equal(action_index(mixed_helper, PM_DEVICE_ACTION_SUSPEND), -1);

		if (held_supplier_suspend_result != 0) {
			zassert_ok(pm_device_action_run(mixed_helper, PM_DEVICE_ACTION_SUSPEND));
		}
		zassert_ok(pm_device_action_run(mixed_helper, PM_DEVICE_ACTION_RESUME));
	}
}

ZTEST(power_domain_power_loss, test_no_loss_resume_failure_persists)
{
	transition(4, followup_supplier, PM_DEVICE_ACTION_RESUME);

	zassert_equal(entries, 1, "Enter the state that does not lose power");
	zassert_true(action_index(followup_supplier, PM_DEVICE_ACTION_RESUME) >= 0);
	check_state(followup_supplier, PM_DEVICE_STATE_SUSPENDED);
	zexpect_false(device_is_ready(followup_supplier));
	zexpect_false(device_is_ready(followup_consumer));
	zexpect_equal(action_index(followup_consumer, PM_DEVICE_ACTION_RESUME), -1);

	transition(8, NULL, PM_DEVICE_ACTION_SUSPEND);

	zexpect_equal(entries, 1, "The failed device must not block unrelated recovery");
	zexpect_equal(action_index(followup_consumer, PM_DEVICE_ACTION_TURN_ON), -1,
		      "Do not restore against a supplier that failed during the earlier wake");
	zexpect_false(device_is_ready(followup_consumer));
}

#if defined(CONFIG_LOG_MODE_IMMEDIATE) && defined(CONFIG_PM_LOG_LEVEL_DBG)
ZTEST(power_domain_power_loss, test_short_idle_deadline_does_not_log_synchronously)
{
	/* Console transmission can keep standby locked on hardware. */
	const struct pm_state_info *state = &states[0];
	unsigned int key = irq_lock();

	pm_policy_state_lock_put(state->state, state->substate_id);
	bool state_available = pm_policy_state_is_available(state->state, state->substate_id);

	logged_in_atomic_context = false;
	watched_log_source = "pm";
	watched_log_level = LOG_LEVEL_DBG;
	bool entered = pm_system_suspend(0);

	watched_log_source = NULL;
	watched_log_level = LOG_LEVEL_ERR;
	pm_policy_state_lock_get(state->state, state->substate_id);
	irq_unlock(key);

	zassert_true(state_available, "Exercise policy rejection, not the all-states-locked path");
	zassert_false(entered, "An imminent deadline is too short to enter runtime idle");
	zassert_false(logged_in_atomic_context, "Idle must not log synchronously without a state");
}
#endif

ZTEST(power_domain_power_loss, test_runtime_get_in_entry_notifier)
{
	if (!IS_ENABLED(CONFIG_PM_DEVICE_RUNTIME)) {
		ztest_test_skip();
	}
	zassert_ok(pm_device_runtime_enable(resource));
	check_state(resource, PM_DEVICE_STATE_SUSPENDED);

	check_late_reactivation(2, resource, true);

	zexpect_equal(pm_device_runtime_usage(resource), 1);
	if (reactivation_result == 0) {
		zassert_ok(pm_device_runtime_put(resource));
	}
	zassert_ok(pm_device_runtime_disable(resource));
}

ZTEST(power_domain_power_loss, test_system_resume_in_entry_notifier)
{
	check_late_reactivation(2, resource, false);
}

static int late_init_result;

static void init_member_on_entry(enum pm_state state)
{
	ARG_UNUSED(state);
	late_init_result = device_init(deferred_member);
}

ZTEST(power_domain_power_loss, test_new_member_in_entry_notifier_blocks_loss)
{
	struct pm_notifier notifier = {
		.state_entry = init_member_on_entry,
		.state_exit = count_exit_notification,
	};

	zassert_false(device_is_ready(deferred_member));
	late_init_result = -EINPROGRESS;
	exit_notifications = 0U;
	pm_notifier_register(&notifier);
	transition(10, NULL, PM_DEVICE_ACTION_SUSPEND);
	zassert_ok(pm_notifier_unregister(&notifier));

	zassert_ok(late_init_result);
	zexpect_equal(exit_notifications, 1);
	zexpect_equal(entry_index, -1, "A newly initialized domain member was not prepared");
	zexpect_false(exit_done);
	zexpect_equal(action_index(deferred_member, PM_DEVICE_ACTION_TURN_ON), -1);
	check_state(deferred_member, PM_DEVICE_STATE_ACTIVE);

	transition(10, NULL, PM_DEVICE_ACTION_SUSPEND);

	zexpect_equal(entries, 1, "The member can be prepared on the next attempt");
	check_before(deferred_member, PM_DEVICE_ACTION_SUSPEND,
		     deferred_member, PM_DEVICE_ACTION_TURN_ON);
}

#ifdef CONFIG_DEVICE_DEINIT_SUPPORT
static const struct device *const deinit_member = DEVICE_DT_GET(DT_NODELABEL(deinit_member));
static int late_deinit_result;

static void deinit_member_on_entry(enum pm_state state)
{
	ARG_UNUSED(state);
	late_deinit_result = device_deinit(deinit_member);
}

ZTEST(power_domain_power_loss, test_removed_member_is_not_recovered)
{
	struct pm_notifier notifier = {.state_entry = deinit_member_on_entry};

	event_count = 0;
	zassert_ok(device_init(deinit_member));
	late_deinit_result = -EINPROGRESS;
	pm_notifier_register(&notifier);
	transition(10, NULL, PM_DEVICE_ACTION_SUSPEND);
	zassert_ok(pm_notifier_unregister(&notifier));

	zassert_ok(late_deinit_result);
	zexpect_equal(entries, 1);
	zexpect_false(device_is_ready(deinit_member));
	zexpect_true(action_index(deinit_member, PM_DEVICE_ACTION_SUSPEND) >= 0);
	zexpect_equal(action_index(deinit_member, PM_DEVICE_ACTION_TURN_ON), -1,
		      "Do not restore a removed member");
	zexpect_equal(action_index(deinit_member, PM_DEVICE_ACTION_RESUME), -1);
}
#endif

ZTEST(power_domain_power_loss, test_retained_supplier_resumed_in_entry_notifier)
{
	transition_with_reactivation(2, unrelated, false);

	zassert_equal(entries, 1, "A reactivated retained supplier must not veto entry");
	zassert_true(exit_done);
	check_before(unrelated, PM_DEVICE_ACTION_SUSPEND, unrelated, PM_DEVICE_ACTION_RESUME);
	zexpect_true(action_index(unrelated, PM_DEVICE_ACTION_RESUME) < entry_index);
	zexpect_equal(action_index(unrelated, PM_DEVICE_ACTION_TURN_ON), -1);
	check_before(resource, PM_DEVICE_ACTION_TURN_ON, resource, PM_DEVICE_ACTION_RESUME);
	zexpect_true(device_is_ready(unrelated), "The supplier is already active");
	zexpect_true(device_is_ready(legacy), "The consumer can still use its supplier");
	zexpect_true(action_index(legacy, PM_DEVICE_ACTION_RESUME) >= 0);
}

ZTEST_SUITE(power_domain_power_loss, NULL, lock_policy, ztest_simple_1cpu_before,
	    ztest_simple_1cpu_after, NULL);
