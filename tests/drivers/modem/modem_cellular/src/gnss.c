/*
 * Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/ztest.h>
#include <zephyr/drivers/modem/modem_cellular.h>

#define GNSS_TIMEOUT_MS   (CONFIG_MODEM_CELLULAR_GNSS_REQUEST_TIMEOUT_S * MSEC_PER_SEC)
/* Slack for scheduling on top of the request timeout */
#define GNSS_SLACK_MS     (GNSS_TIMEOUT_MS / 2)
#define CALLER_STACK_SIZE 1024

/* The request API only compares script pointers, it never runs them here */
static const struct modem_chat_script gnss_script;

static const struct modem_cellular_vendor_config_common gnss_vendor_common = {
	.scripts.gnss_power_on = &gnss_script,
	.scripts.gnss_power_off = &gnss_script,
};

static const struct modem_cellular_vendor_config_common no_gnss_vendor_common;

static const struct modem_cellular_vendor_config gnss_vendor = {
	.common = &gnss_vendor_common,
};

static const struct modem_cellular_vendor_config no_gnss_vendor = {
	.common = &no_gnss_vendor_common,
};

static const struct modem_cellular_config gnss_config = {
	.vendor = &gnss_vendor,
};

static const struct modem_cellular_config no_gnss_config = {
	.vendor = &no_gnss_vendor,
};

static struct modem_cellular_data gnss_data;

/* Devices backed by the driver's request API, without its state machine */
static const struct device gnss_dev = {
	.name = "gnss_modem",
	.config = &gnss_config,
	.data = &gnss_data,
};

static const struct device no_gnss_dev = {
	.name = "no_gnss_modem",
	.config = &no_gnss_config,
	.data = &gnss_data,
};

static atomic_t gnss_requested_events;

K_THREAD_STACK_ARRAY_DEFINE(caller_stacks, 2, CALLER_STACK_SIZE);
static struct k_thread caller_threads[2];

struct gnss_caller {
	int result;
	int64_t elapsed_ms;
};

static struct gnss_caller callers[2];

/* Stands in for the state machine: counts GNSS requests and completes a suspend */
static void gnss_dispatch_handler(struct k_work *item)
{
	struct modem_cellular_event_pkg pkg;

	ARG_UNUSED(item);

	while (k_msgq_get(&gnss_data.event_queue, &pkg, K_NO_WAIT) == 0) {
		if (pkg.event == MODEM_CELLULAR_EVENT_GNSS_REQUESTED) {
			atomic_inc(&gnss_requested_events);
		} else if (pkg.event == MODEM_CELLULAR_EVENT_SUSPEND) {
			k_sem_give(&gnss_data.suspended_sem);
		} else {
			/* Other events are not used by these tests */
		}
	}
}

static void caller_entry(void *p1, void *p2, void *p3)
{
	struct gnss_caller *caller = p1;
	int64_t start = k_uptime_get();

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	caller->result = modem_cellular_gnss_power_on(&gnss_dev);
	caller->elapsed_ms = k_uptime_get() - start;
}

static void caller_start(size_t i)
{
	k_thread_create(&caller_threads[i], caller_stacks[i], CALLER_STACK_SIZE, caller_entry,
			&callers[i], NULL, NULL, k_thread_priority_get(k_current_get()), 0,
			K_NO_WAIT);
}

static void caller_join(size_t i)
{
	zassert_ok(k_thread_join(&caller_threads[i], K_MSEC(GNSS_TIMEOUT_MS + GNSS_SLACK_MS)),
		   "GNSS caller %u did not return", (unsigned int)i);
}

static void *gnss_suite_setup(void)
{
	k_mutex_init(&gnss_data.gnss_request_lock);
	k_sem_init(&gnss_data.suspended_sem, 0, 1);
	k_work_init(&gnss_data.event_dispatch_work, gnss_dispatch_handler);
	k_msgq_init(&gnss_data.event_queue, (void *)gnss_data.event_buf,
		    sizeof(gnss_data.event_buf[0]), ARRAY_SIZE(gnss_data.event_buf));

	return NULL;
}

static void gnss_before(void *fixture)
{
	ARG_UNUSED(fixture);

	k_msgq_purge(&gnss_data.event_queue);
	k_sem_reset(&gnss_data.suspended_sem);
	atomic_set(&gnss_requested_events, 0);
	memset(callers, 0, sizeof(callers));
}

/* Without a vendor script the request is refused before reaching the modem */
ZTEST(modem_cellular_gnss, test_no_script_not_supported)
{
	zassert_equal(modem_cellular_gnss_power_on(&no_gnss_dev), -ENOTSUP);
	zassert_equal(modem_cellular_gnss_power_off(&no_gnss_dev), -ENOTSUP);
	zassert_equal(k_msgq_num_used_get(&gnss_data.event_queue), 0,
		      "Unsupported request reached the state machine");
}

static int sys_work_q_result;

static void sys_work_q_handler(struct k_work *item)
{
	ARG_UNUSED(item);

	sys_work_q_result = modem_cellular_gnss_power_on(&gnss_dev);
}

/* The system workqueue runs the state machine, so it cannot wait for a request */
ZTEST(modem_cellular_gnss, test_system_workqueue_refused)
{
	struct k_work_sync sync;
	struct k_work work;

	k_work_init(&work, sys_work_q_handler);
	sys_work_q_result = 0;
	zassert_true(k_work_submit(&work) >= 0);
	(void)k_work_flush(&work, &sync);

	zassert_equal(sys_work_q_result, -EDEADLK);
	zassert_equal(atomic_get(&gnss_requested_events), 0,
		      "Refused request reached the state machine");
}

/* A request the modem never services fails after the configured timeout */
ZTEST(modem_cellular_gnss, test_request_times_out)
{
	int64_t start = k_uptime_get();
	int64_t elapsed;

	zassert_equal(modem_cellular_gnss_power_off(&gnss_dev), -ETIMEDOUT);
	elapsed = k_uptime_get() - start;

	zassert_true(elapsed >= GNSS_TIMEOUT_MS, "Returned early after %lld ms", elapsed);
	zassert_true(elapsed < GNSS_TIMEOUT_MS + GNSS_SLACK_MS, "Returned late after %lld ms",
		     elapsed);
	zassert_equal(atomic_get(&gnss_requested_events), 1,
		      "Request was not handed to the state machine");
	zassert_is_null(gnss_data.gnss_request, "Timed out request left pending");
}

/* A caller waiting behind another request is bounded by its own timeout */
ZTEST(modem_cellular_gnss, test_concurrent_requests_bounded)
{
	caller_start(0);
	caller_start(1);
	caller_join(0);
	caller_join(1);

	for (size_t i = 0; i < ARRAY_SIZE(callers); i++) {
		zassert_equal(callers[i].result, -ETIMEDOUT, "Caller %u returned %d",
			      (unsigned int)i, callers[i].result);
		zassert_true(callers[i].elapsed_ms < GNSS_TIMEOUT_MS + GNSS_SLACK_MS,
			     "Caller %u blocked %lld ms", (unsigned int)i, callers[i].elapsed_ms);
	}

	zassert_is_null(gnss_data.gnss_request, "Timed out request left pending");
}

/* Suspending the modem cancels the request a caller is waiting on */
ZTEST(modem_cellular_gnss, test_suspend_cancels_request)
{
	int64_t start = k_uptime_get();

	caller_start(0);

	while (gnss_data.gnss_request == NULL) {
		zassert_true(k_uptime_get() - start < GNSS_TIMEOUT_MS, "Request never queued");
		k_sleep(K_MSEC(1));
	}

	zassert_ok(modem_cellular_pm_action(&gnss_dev, PM_DEVICE_ACTION_SUSPEND));
	caller_join(0);

	zassert_equal(callers[0].result, -ECANCELED);
	zassert_true(callers[0].elapsed_ms < GNSS_TIMEOUT_MS, "Cancel took %lld ms",
		     callers[0].elapsed_ms);
	zassert_is_null(gnss_data.gnss_request, "Cancelled request left pending");
}

ZTEST_SUITE(modem_cellular_gnss, NULL, gnss_suite_setup, gnss_before, NULL, NULL);
