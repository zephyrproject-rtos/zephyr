/*
 * Copyright (c) 2016 Intel Corporation.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(net_test, CONFIG_NET_MGMT_EVENT_LOG_LEVEL);

#include <zephyr/kernel.h>
#include <zephyr/tc_util.h>
#include <errno.h>
#include <zephyr/toolchain.h>
#include <zephyr/linker/sections.h>

#include <zephyr/net/dummy.h>
#include <zephyr/net/net_event.h>
#include <zephyr/net/net_mgmt.h>
#include <zephyr/net/net_pkt.h>
#include <zephyr/ztest.h>

#include "net_private.h"

#define THREAD_SLEEP 50 /* ms */
#define TEST_INFO_STRING "mgmt event info"

#define TEST_MGMT_REQUEST		0x17AB1234
#define TEST_MGMT_EVENT			0x97AB1234
#define TEST_MGMT_EVENT_UNHANDLED	0x97AB4321
#define TEST_MGMT_EVENT_INFO_SIZE	\
	MAX(sizeof(TEST_INFO_STRING), sizeof(struct net_in6_addr))

/* Notifier infra */
static uint64_t event2throw;
static uint32_t throw_times;
static uint32_t throw_sleep;
static bool with_info;
static bool with_static;
static K_THREAD_STACK_DEFINE(thrower_stack, 1024 + CONFIG_TEST_EXTRA_STACK_SIZE);
static struct k_thread thrower_thread_data;
static struct k_sem thrower_lock;

/* Receiver infra */
static uint64_t rx_event;
static uint32_t rx_calls;
static size_t info_length_in_test;
static struct net_mgmt_event_callback rx_cb;
static char *info_string = TEST_INFO_STRING;

static struct net_in6_addr addr6 = { { { 0xfe, 0x80, 0, 0, 0, 0, 0, 0,
				     0, 0, 0, 0, 0, 0, 0, 0x1 } } };

static char info_data[TEST_MGMT_EVENT_INFO_SIZE];

NET_MGMT_DEFINE_REQUEST_HANDLER(TEST_MGMT_REQUEST);

static int test_mgmt_request(uint64_t mgmt_req,
			     struct net_if *iface, void *data, size_t len)
{
	uint32_t *test_data = data;

	ARG_UNUSED(iface);

	if (len == sizeof(uint32_t)) {
		*test_data = 1U;

		return 0;
	}

	return -EIO;
}

NET_MGMT_REGISTER_REQUEST_HANDLER(TEST_MGMT_REQUEST, test_mgmt_request);

static void test_mgmt_event_handler(uint64_t mgmt_event, struct net_if *iface, void *info,
				    size_t info_length, void *user_data)
{
	if (!with_static) {
		return;
	}

	TC_PRINT("\t\tReceived static event 0x%" PRIx64 "\n", mgmt_event);

	ARG_UNUSED(user_data);

	if (with_info && info) {
		if (info_length != info_length_in_test) {
			rx_calls = (uint32_t) -1;
			return;
		}

		if (memcmp(info_data, info, info_length_in_test)) {
			rx_calls = (uint32_t) -1;
			return;
		}
	}

	rx_event = mgmt_event;
	rx_calls++;
}

NET_MGMT_REGISTER_EVENT_HANDLER(my_test_handler, TEST_MGMT_EVENT, test_mgmt_event_handler, NULL);

int fake_dev_init(const struct device *dev)
{
	ARG_UNUSED(dev);

	return 0;
}

static void fake_iface_init(struct net_if *iface)
{
	static uint8_t mac[6] = { 0x00, 0x00, 0x0a, 0x0b, 0x0c, 0x0d};
	int ret;

	ret = net_if_set_link_addr(iface, mac, 6, NET_LINK_DUMMY);

	zassert_equal(ret, 0, "Setting link address failed (%d)", ret);
}

static int fake_iface_send(const struct device *dev, struct net_pkt *pkt)
{
	return 0;
}

static DEVICE_API(dummy, fake_iface_api) = {
	.iface_api.init = fake_iface_init,
	.send = fake_iface_send,
};

NET_DEVICE_INIT(net_event_test, "net_event_test",
		fake_dev_init, NULL,
		NULL, NULL, CONFIG_KERNEL_INIT_PRIORITY_DEFAULT,
		&fake_iface_api, DUMMY_L2, NET_L2_GET_CTX_TYPE(DUMMY_L2), 127);

NET_DEVICE_INIT(net_attachment_test, "net_attachment_test",
		fake_dev_init, NULL,
		NULL, NULL, CONFIG_KERNEL_INIT_PRIORITY_DEFAULT,
		&fake_iface_api, DUMMY_L2, NET_L2_GET_CTX_TYPE(DUMMY_L2), 127);

void test_requesting_nm(void)
{
	uint32_t data = 0U;

	TC_PRINT("- Request Net MGMT\n");

	zassert_false(net_mgmt(TEST_MGMT_REQUEST, NULL, &data, sizeof(data)),
		      "Requesting Net MGMT failed");
}

static void thrower_thread(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	while (1) {
		k_sem_take(&thrower_lock, K_FOREVER);

		TC_PRINT("\tThrowing event 0x%" PRIx64 " %u times\n",
			 event2throw, throw_times);

		for (; throw_times; throw_times--) {
			k_msleep(throw_sleep);

			if (with_info) {
				net_mgmt_event_notify_with_info(
					event2throw,
					net_if_get_first_by_type(
						      &NET_L2_GET_NAME(DUMMY)),
					info_data,
					TEST_MGMT_EVENT_INFO_SIZE);
			} else {
				net_mgmt_event_notify(event2throw,
					net_if_get_first_by_type(
						&NET_L2_GET_NAME(DUMMY)));
			}

		}
	}
}

static void receiver_cb(struct net_mgmt_event_callback *cb,
			uint64_t nm_event, struct net_if *iface)
{
	TC_PRINT("\t\tReceived event 0x%" PRIx64 "\n", nm_event);

	if (with_info && cb->info) {
		if (cb->info_length != info_length_in_test) {
			rx_calls = (uint32_t) -1;
			return;
		}

		if (memcmp(info_data, cb->info, info_length_in_test)) {
			rx_calls = (uint32_t) -1;
			return;
		}
	}

	rx_event = nm_event;
	rx_calls++;
}

/* Wait (bounded) for the async net_mgmt worker to deliver `target` events.
 * A single fixed sleep races on platforms where the worker drains its queue
 * slower than THREAD_SLEEP (e.g. mps2/an385 under QEMU deterministic icount),
 * so poll rx_calls and return as soon as delivery has completed.
 */
static void wait_for_rx_calls(uint32_t target)
{
	for (int i = 0; i < 200 && rx_calls < target; i++) {
		k_msleep(10);
	}
}

static int sending_event(uint32_t times, bool receiver, bool info)
{
	TC_PRINT("- Sending event %u times, %s a receiver, %s info\n",
		 times, receiver ? "with" : "without",
		 info ? "with" : "without");

	event2throw = TEST_MGMT_EVENT;
	throw_times = times;
	with_info = info;

	if (receiver) {
		net_mgmt_add_event_callback(&rx_cb);
	}

	k_sem_give(&thrower_lock);

	/* Let the network stack to proceed */
	wait_for_rx_calls(receiver ? times : 0);

	if (receiver) {
		TC_PRINT("\tReceived 0x%" PRIx64 " %u times\n",
			 rx_event, rx_calls);

		zassert_equal(rx_event, event2throw, "rx_event check failed");
		zassert_equal(rx_calls, times, "rx_calls check failed");

		net_mgmt_del_event_callback(&rx_cb);
		rx_event = 0ULL;
		rx_calls = 0U;
	}

	return TC_PASS;
}

static int test_sending_event(uint32_t times, bool receiver)
{
	return sending_event(times, receiver, false);
}

static int test_sending_event_info(uint32_t times, bool receiver)
{
	return sending_event(times, receiver, true);
}

static int test_synchronous_event_listener(uint32_t times, bool on_iface)
{
	uint64_t event_mask;
	int ret;

	TC_PRINT("- Synchronous event listener %s\n",
		 on_iface ? "on interface" : "");

	event2throw = TEST_MGMT_EVENT | (on_iface ? NET_MGMT_IFACE_BIT : 0);
	throw_times = times;
	throw_sleep = 200;

	event_mask = event2throw;

	k_sem_give(&thrower_lock);

	if (on_iface) {
		ret = net_mgmt_event_wait_on_iface(
			net_if_get_first_by_type(&NET_L2_GET_NAME(DUMMY)),
			event_mask, NULL, NULL,
			NULL, K_SECONDS(1));
	} else {
		ret = net_mgmt_event_wait(event_mask, NULL, NULL, NULL, NULL,
					  K_SECONDS(1));
	}

	if (ret < 0) {
		if (ret == -ETIMEDOUT) {
			TC_ERROR("Call timed out\n");
		}

		return TC_FAIL;
	}

	return TC_PASS;
}

static int test_static_event_listener(uint32_t times, bool info)
{
	TC_PRINT("- Static event listener %s\n", info ? "with info" : "");

	event2throw = TEST_MGMT_EVENT;
	throw_times = times;
	throw_sleep = 0;
	with_info = info;
	with_static = true;

	k_sem_give(&thrower_lock);

	/* Let the network stack to proceed */
	wait_for_rx_calls(times);

	TC_PRINT("\tReceived 0x%" PRIx64 " %u times\n",
			rx_event, rx_calls);

	zassert_equal(rx_event, event2throw, "rx_event check failed");
	zassert_equal(rx_calls, times, "rx_calls check failed");

	rx_event = 0ULL;
	rx_calls = 0U;
	with_static = false;

	return TC_PASS;
}

static void initialize_event_tests(void)
{
	event2throw = 0ULL;
	throw_times = 0U;
	throw_sleep = 0;
	with_info = false;

	rx_event = 0ULL;
	rx_calls = 0U;

	k_sem_init(&thrower_lock, 0, UINT_MAX);

	info_length_in_test = TEST_MGMT_EVENT_INFO_SIZE;
	memcpy(info_data, info_string, strlen(info_string) + 1);

	net_mgmt_init_event_callback(&rx_cb, receiver_cb, TEST_MGMT_EVENT);

	k_thread_create(&thrower_thread_data, thrower_stack,
			K_THREAD_STACK_SIZEOF(thrower_stack),
			thrower_thread,
			NULL, NULL, NULL, K_PRIO_COOP(7), 0, K_NO_WAIT);
}

static int test_core_event(uint64_t event, bool (*func)(void))
{
	TC_PRINT("- Triggering core event: 0x%" PRIx64 "\n", event);

	info_length_in_test = sizeof(struct net_in6_addr);
	memcpy(info_data, &addr6, sizeof(addr6));

	net_mgmt_init_event_callback(&rx_cb, receiver_cb, event);

	net_mgmt_add_event_callback(&rx_cb);

	zassert_true(func(), "func() check failed");

	/* Let the network stack to proceed */
	wait_for_rx_calls(1);

	zassert_true(rx_calls > 0 && rx_calls != -1, "rx_calls empty");
	zassert_equal(rx_event, event, "rx_event check failed, "
		      "0x%" PRIx64 " vs 0x%" PRIx64, rx_event, event);

	net_mgmt_del_event_callback(&rx_cb);
	rx_event = 0ULL;
	rx_calls = 0U;

	return TC_PASS;
}

static bool _iface_ip6_add(void)
{
	if (net_if_ipv6_addr_add(
		    net_if_get_first_by_type(&NET_L2_GET_NAME(DUMMY)),
		    &addr6, NET_ADDR_MANUAL, 0)) {
		return true;
	}

	return false;
}

static bool _iface_ip6_del(void)
{
	if (net_if_ipv6_addr_rm(
		    net_if_get_first_by_type(&NET_L2_GET_NAME(DUMMY)),
		    &addr6)) {
		return true;
	}

	return false;
}

ZTEST(mgmt_fn_test_suite, test_mgmt)
{
	TC_PRINT("Starting Network Management API test\n");

	test_requesting_nm();

	initialize_event_tests();

	zassert_false(test_sending_event(1, false),
		      "test_sending_event failed");

	zassert_false(test_sending_event(2, false),
		      "test_sending_event failed");

	zassert_false(test_sending_event(1, true),
		      "test_sending_event failed");

	zassert_false(test_sending_event(2, true),
		      "test_sending_event failed");

	zassert_false(test_sending_event_info(1, false),
		      "test_sending_event failed");

	zassert_false(test_sending_event_info(2, false),
		      "test_sending_event failed");

	zassert_false(test_sending_event_info(1, true),
		      "test_sending_event failed");

	zassert_false(test_sending_event_info(2, true),
		      "test_sending_event failed");

	zassert_false(test_static_event_listener(1, false),
		      "test_static_event_listener failed");

	zassert_false(test_static_event_listener(2, false),
		      "test_static_event_listener failed");

	zassert_false(test_static_event_listener(1, true),
		      "test_static_event_listener failed");

	zassert_false(test_static_event_listener(2, true),
		      "test_static_event_listener failed");

	zassert_false(test_core_event(NET_EVENT_IPV6_ADDR_ADD, _iface_ip6_add),
		      "test_core_event failed");

	zassert_false(test_core_event(NET_EVENT_IPV6_ADDR_DEL, _iface_ip6_del),
		      "test_core_event failed");

	zassert_false(test_synchronous_event_listener(2, false),
		      "test_synchronous_event_listener failed");

	zassert_false(test_synchronous_event_listener(2, true),
		      "test_synchronous_event_listener failed");
}

static K_SEM_DEFINE(wait_for_event_processing, 0, 1);

static void net_mgmt_event_handler(struct net_mgmt_event_callback *cb,
				   uint64_t mgmt_event, struct net_if *iface)
{
	static int cb_call_count;

	ARG_UNUSED(cb);
	ARG_UNUSED(iface);
	ARG_UNUSED(mgmt_event);

	k_sem_give(&wait_for_event_processing);
	cb_call_count++;
	zassert_equal(cb_call_count, 1, "Too many calls to event callback");
}

ZTEST(mgmt_fn_test_suite, test_mgmt_duplicate_handler)
{
	struct net_mgmt_event_callback cb;
	int ret;

	net_mgmt_init_event_callback(&cb, net_mgmt_event_handler, NET_EVENT_IPV6_ADDR_ADD);
	net_mgmt_add_event_callback(&cb);
	net_mgmt_add_event_callback(&cb);

	net_mgmt_event_notify(NET_EVENT_IPV6_ADDR_ADD, NULL);

	ret = k_sem_take(&wait_for_event_processing, K_MSEC(50));
	zassert_equal(ret, 0, "Event is not processed");

	net_mgmt_del_event_callback(&cb);
}

/* Each test waits on its own command bit, so an event left over from one test
 * cannot wake the waiter of the next.
 */
#define TEST_WAIT_EVENT(cmd)						\
	(NET_MGMT_EVENT_BIT | NET_MGMT_LAYER(NET_MGMT_LAYER_L3) |	\
	 NET_MGMT_LAYER_CODE(0x7d) | BIT64(cmd))
#define TEST_OTHER_EVENT						\
	(NET_MGMT_EVENT_BIT | NET_MGMT_LAYER(NET_MGMT_LAYER_L3) |	\
	 NET_MGMT_LAYER_CODE(0x7c) | BIT64(0))

static const char wait_info_first[] = "event A";
static const char wait_info_second[] = "event B";
static uint64_t wait_event;
static struct net_mgmt_event_callback other_cb;
static bool add_other_cb;
static K_SEM_DEFINE(other_cb_called, 0, 1);

static void other_event_handler(struct net_mgmt_event_callback *cb,
				uint64_t mgmt_event, struct net_if *iface)
{
	ARG_UNUSED(cb);
	ARG_UNUSED(iface);

	if (mgmt_event == TEST_OTHER_EVENT) {
		k_sem_give(&other_cb_called);
	}
}

static void wait_notify_work(struct k_work *work)
{
	ARG_UNUSED(work);

	if (add_other_cb) {
		net_mgmt_add_event_callback(&other_cb);
	}

	/* Both events are queued before the worker runs, so the worker reuses
	 * its copy of the first event while the waiter is still asleep.
	 */
	net_mgmt_event_notify_with_info(wait_event, NULL, wait_info_first,
					sizeof(wait_info_first));
	net_mgmt_event_notify_with_info(wait_event, NULL, wait_info_second,
					sizeof(wait_info_second));
}

static K_WORK_DELAYABLE_DEFINE(wait_notify, wait_notify_work);

static void schedule_wait_notify(uint64_t event, bool add_other)
{
	wait_event = event;
	add_other_cb = add_other;
	zassert_true(k_work_schedule(&wait_notify, K_MSEC(THREAD_SLEEP)) >= 0,
		     "Cannot schedule the notifier");
}

static void flush_wait_notify(void)
{
	struct k_work_sync sync;

	(void)k_work_flush_delayable(&wait_notify, &sync);
}

ZTEST(mgmt_fn_test_suite, test_mgmt_wait_info)
{
	int prio = k_thread_priority_get(k_current_get());
	char got[sizeof(wait_info_first)] = { 0 };
	const void *info = NULL;
	size_t length = 0U;
	uint64_t event = 0U;
	int ret;

	/* Run below the worker, so it handles the second event before the
	 * waiter reads the info of the first one.
	 */
	k_thread_priority_set(k_current_get(), K_LOWEST_APPLICATION_THREAD_PRIO);
	schedule_wait_notify(TEST_WAIT_EVENT(0), false);
	ret = net_mgmt_event_wait(TEST_WAIT_EVENT(0), &event, NULL, &info, &length,
				  K_SECONDS(1));
	if (info != NULL) {
		(void)memcpy(got, info, MIN(length, sizeof(got)));
	}

	k_thread_priority_set(k_current_get(), prio);
	flush_wait_notify();
	zassert_ok(ret, "Wait failed (%d)", ret);
	zexpect_equal(event, TEST_WAIT_EVENT(0));

	if (IS_ENABLED(CONFIG_NET_MGMT_EVENT_QUEUE)) {
		/* The worker's copy of the event is not kept for the waiter */
		zexpect_is_null(info);
		zexpect_equal(length, 0U);
	} else {
		zexpect_equal_ptr(info, wait_info_first);
		zexpect_equal(length, sizeof(wait_info_first));
	}

	if (info != NULL) {
		zexpect_mem_equal(got, wait_info_first, sizeof(wait_info_first),
				  "Waiter got the info of another event");
	}
}

static void wait_copy(uint64_t event, size_t buf_len)
{
	int prio = k_thread_priority_get(k_current_get());
	uint8_t buf[sizeof(wait_info_first) + 4];
	uint64_t raised_event = 0U;
	size_t length = buf_len;
	int ret;

	memset(buf, 0x5a, sizeof(buf));

	/* Run below the worker, so it handles the second event before the
	 * waiter looks at the info of the first one.
	 */
	k_thread_priority_set(k_current_get(), K_LOWEST_APPLICATION_THREAD_PRIO);
	schedule_wait_notify(event, false);
	ret = net_mgmt_event_wait_copy(NULL, event, &raised_event, NULL, buf, &length,
				       K_SECONDS(1));
	k_thread_priority_set(k_current_get(), prio);
	flush_wait_notify();

	zassert_ok(ret, "Wait failed (%d)", ret);
	zexpect_equal(raised_event, event);
	zexpect_equal(length, sizeof(wait_info_first), "Length %zu", length);
	zexpect_mem_equal(buf, wait_info_first, MIN(buf_len, sizeof(wait_info_first)),
			  "Waiter got the info of another event");

	for (size_t i = MIN(buf_len, sizeof(wait_info_first)); i < sizeof(buf); i++) {
		zexpect_equal(buf[i], 0x5a, "Byte %zu past the copy was written", i);
	}
}

ZTEST(mgmt_fn_test_suite, test_mgmt_wait_copy_info)
{
	wait_copy(TEST_WAIT_EVENT(1), sizeof(wait_info_first) + 4);

	/* A short buffer gets what fits and the full length */
	wait_copy(TEST_WAIT_EVENT(2), 3);
}

ZTEST(mgmt_fn_test_suite, test_mgmt_wait_keeps_other_callbacks)
{
	int ret;

	net_mgmt_init_event_callback(&other_cb, other_event_handler, TEST_OTHER_EVENT);
	k_sem_reset(&other_cb_called);

	/* other_cb is added after the waiter, so it is before the waiter in
	 * the callback list and is skipped when the waited event is delivered.
	 */
	schedule_wait_notify(TEST_WAIT_EVENT(3), true);
	ret = net_mgmt_event_wait(TEST_WAIT_EVENT(3), NULL, NULL, NULL, NULL, K_SECONDS(1));
	flush_wait_notify();
	zassert_ok(ret, "Wait failed (%d)", ret);

	net_mgmt_event_notify(TEST_OTHER_EVENT, NULL);
	zexpect_ok(k_sem_take(&other_cb_called, K_SECONDS(1)),
		   "Callback was dropped when the waiter was woken");

	net_mgmt_del_event_callback(&other_cb);
}

#if defined(CONFIG_NET_MGMT_EVENT_QUEUE)
/* More events than the queue holds, so that some find it full */
#define NOTIFY_BURST (CONFIG_NET_MGMT_EVENT_QUEUE_SIZE + 2)

static K_SEM_DEFINE(burst_done, 0, 1);
static int64_t burst_elapsed;

static void burst_handler(struct net_mgmt_event_callback *cb,
			  uint64_t mgmt_event, struct net_if *iface)
{
	int64_t start;

	ARG_UNUSED(cb);
	ARG_UNUSED(iface);

	if (mgmt_event != NET_EVENT_IPV6_ADDR_ADD) {
		return;
	}

	start = k_uptime_get();

	for (int i = 0; i < NOTIFY_BURST; i++) {
		net_mgmt_event_notify(NET_EVENT_IPV6_ADDR_DEL, NULL);
	}

	burst_elapsed = k_uptime_get() - start;
	k_sem_give(&burst_done);
}

/* Only the thread that delivers the events empties the queue, so an event
 * notified from a callback must not wait for room in a full queue.
 */
ZTEST(mgmt_fn_test_suite, test_mgmt_notify_from_callback_does_not_wait)
{
	struct net_mgmt_event_callback cb;
	int ret;

	net_mgmt_init_event_callback(&cb, burst_handler,
				     NET_EVENT_IPV6_ADDR_ADD | NET_EVENT_IPV6_ADDR_DEL);
	net_mgmt_add_event_callback(&cb);

	net_mgmt_event_notify(NET_EVENT_IPV6_ADDR_ADD, NULL);

	ret = k_sem_take(&burst_done, K_SECONDS(1));
	zassert_equal(ret, 0, "Event is not processed");

	/* Let the queued events go before the callback goes away */
	k_msleep(THREAD_SLEEP);
	net_mgmt_del_event_callback(&cb);

	zexpect_true(burst_elapsed < CONFIG_NET_MGMT_EVENT_QUEUE_TIMEOUT,
		     "Notifying %d events from a callback took %lld ms",
		     NOTIFY_BURST, (long long)burst_elapsed);
}
#endif /* CONFIG_NET_MGMT_EVENT_QUEUE */

#ifdef TEST_NET_MGMT_QUEUE_PROGRESS
static atomic_ptr_t waiting_worker;
static K_SEM_DEFINE(queue_empty, 0, 1);
static K_SEM_DEFINE(burst_delivered, 0, UINT_MAX);

int __real_z_impl_k_msgq_get(struct k_msgq *msgq, void *data, k_timeout_t timeout);

int __wrap_z_impl_k_msgq_get(struct k_msgq *msgq, void *data, k_timeout_t timeout)
{
	int ret = __real_z_impl_k_msgq_get(msgq, data, timeout);

	/* Let the higher-priority producer preempt the worker when it finds the queue empty. */
	if (ret == -ENOMSG && !k_is_in_isr() &&
	    atomic_ptr_cas(&waiting_worker, k_current_get(), NULL)) {
		k_sem_give(&queue_empty);
	}

	return ret;
}

static void burst_callback(struct net_mgmt_event_callback *cb, uint64_t event, struct net_if *iface)
{
	ARG_UNUSED(iface);

	if (event != TEST_MGMT_EVENT) {
		return;
	}

	if (cb->info_length > 0U) {
		atomic_ptr_set(&waiting_worker, k_current_get());
	} else {
		k_sem_give(&burst_delivered);
	}
}

ZTEST(mgmt_fn_test_suite, test_queue_full_worker_progress)
{
	struct net_mgmt_event_callback cb;
	uint32_t count = 0U;
	uint8_t seed = 1U;

	net_mgmt_init_event_callback(&cb, burst_callback, TEST_MGMT_EVENT);
	net_mgmt_add_event_callback(&cb);
	net_mgmt_event_notify_with_info(TEST_MGMT_EVENT, NULL, &seed, sizeof(seed));
	zexpect_ok(k_sem_take(&queue_empty, K_SECONDS(1)));

	/* The final notification needs the worker to make room in the full queue. */
	for (uint32_t i = 0U; i <= CONFIG_NET_MGMT_EVENT_QUEUE_SIZE; i++) {
		net_mgmt_event_notify(TEST_MGMT_EVENT, NULL);
	}

	while (count <= CONFIG_NET_MGMT_EVENT_QUEUE_SIZE &&
	       k_sem_take(&burst_delivered, K_SECONDS(1)) == 0) {
		count++;
	}

	net_mgmt_del_event_callback(&cb);
	zassert_equal(count, CONFIG_NET_MGMT_EVENT_QUEUE_SIZE + 1U, "Delivered %u events", count);
}
#endif

#ifdef CONFIG_NET_MGMT_EVENT_SYSTEM_WORKQUEUE
static atomic_t queued_deliveries;

static void count_queued_events(struct net_mgmt_event_callback *cb, uint64_t event,
				struct net_if *iface)
{
	ARG_UNUSED(cb);
	ARG_UNUSED(iface);

	if (event == TEST_OTHER_EVENT) {
		atomic_inc(&queued_deliveries);
	}
}

static void notify_from_workqueue(struct k_work *work)
{
	ARG_UNUSED(work);
	net_mgmt_event_notify(TEST_OTHER_EVENT, NULL);
}

ZTEST(mgmt_fn_test_suite, test_workqueue_full_after_unplug)
{
	static K_WORK_DEFINE(notify, notify_from_workqueue);
	struct net_mgmt_event_callback cb;

	net_mgmt_init_event_callback(&cb, count_queued_events, TEST_OTHER_EVENT);
	net_mgmt_add_event_callback(&cb);
	atomic_clear(&queued_deliveries);

	/* Fill the event queue while the worker cannot be scheduled. */
	zassert_true(k_work_queue_drain(&k_sys_work_q, true) >= 0);
	for (uint32_t i = 0U; i < CONFIG_NET_MGMT_EVENT_QUEUE_SIZE; i++) {
		net_mgmt_event_notify(TEST_OTHER_EVENT, NULL);
	}
	zassert_ok(k_work_queue_unplug(&k_sys_work_q));

	/* The next notification cannot fit, but must restart delivery. */
	zassert_true(k_work_submit(&notify) > 0);
	zassert_true(k_work_queue_drain(&k_sys_work_q, false) >= 0);
	net_mgmt_del_event_callback(&cb);
	zassert_equal(atomic_get(&queued_deliveries), CONFIG_NET_MGMT_EVENT_QUEUE_SIZE,
		      "Delivered %ld events", (long)atomic_get(&queued_deliveries));
}
#endif

static K_SEM_DEFINE(attachment_event_sem, 0, 2);
static struct net_if *attachment_event_iface;

static void attachment_event_handler(uint64_t event, struct net_if *iface, void *info,
				     size_t info_length, void *user_data)
{
	ARG_UNUSED(event);
	ARG_UNUSED(info);
	ARG_UNUSED(info_length);
	ARG_UNUSED(user_data);

	attachment_event_iface = iface;
	k_sem_give(&attachment_event_sem);
}

NET_MGMT_REGISTER_EVENT_HANDLER(attachment_event, NET_EVENT_IF_ATTACHMENT_CHANGED,
				attachment_event_handler, NULL);

static K_SEM_DEFINE(attachment_barrier_sem, 0, 1);

static void attachment_barrier_handler(uint64_t event, struct net_if *iface, void *info,
				       size_t info_length, void *user_data)
{
	ARG_UNUSED(event);
	ARG_UNUSED(iface);
	ARG_UNUSED(info);
	ARG_UNUSED(info_length);
	ARG_UNUSED(user_data);

	k_sem_give(&attachment_barrier_sem);
}

NET_MGMT_REGISTER_EVENT_HANDLER(attachment_barrier, TEST_MGMT_EVENT_UNHANDLED,
				attachment_barrier_handler, NULL);

static void attachment_event_barrier(void)
{
	net_mgmt_event_notify(TEST_MGMT_EVENT_UNHANDLED, NULL);
	zassert_ok(k_sem_take(&attachment_barrier_sem, K_SECONDS(1)));
}

ZTEST(mgmt_fn_test_suite, test_attachment_changed)
{
	struct net_if *iface = net_if_get_first_by_type(&NET_L2_GET_NAME(DUMMY));

	zassert_not_null(iface);
	zassert_true(net_if_is_up(iface));
	attachment_event_barrier();
	k_sem_reset(&attachment_event_sem);
	net_if_lock(iface);
	iface->attachment_notified = false;
	net_if_unlock(iface);

	net_if_dormant_on(iface);
	net_if_attachment_changed(iface);
	net_if_dormant_off(iface);
	zassert_equal(k_sem_take(&attachment_event_sem, K_MSEC(50)), -EAGAIN);

	net_if_attachment_changed(iface);
	zassert_ok(k_sem_take(&attachment_event_sem, K_MSEC(100)));
	net_if_attachment_changed(iface);
	net_if_attachment_changed(iface);
	zassert_equal_ptr(attachment_event_iface, iface);
	zassert_true(net_if_is_up(iface));
	zassert_equal(k_sem_take(&attachment_event_sem, K_MSEC(50)), -EAGAIN);

	zassert_ok(k_sem_take(&attachment_event_sem, K_MSEC(1100)),
		   "The latest report must be delivered after the rate limit");
	zassert_equal_ptr(attachment_event_iface, iface);

	net_if_attachment_changed(iface);
	net_if_dormant_on(iface);
	net_if_dormant_off(iface);
	zassert_equal(k_sem_take(&attachment_event_sem, K_MSEC(1100)), -EAGAIN,
		      "A report from before link loss must not be delivered");
}

static K_SEM_DEFINE(shared_attachment_sem, 0, 8);
static struct net_if *shared_attachment_ifaces[2];
static atomic_t shared_attachment_counts[2];
static atomic_t requeue_attachment;
static atomic_t attachment_callback_down;
static atomic_t callback_order;
static atomic_t down_order;
static atomic_t attachment_order;

static void shared_attachment_handler(uint64_t event, struct net_if *iface, void *info,
				      size_t info_length, void *user_data)
{
	ARG_UNUSED(info);
	ARG_UNUSED(info_length);
	ARG_UNUSED(user_data);

	if (event == NET_EVENT_IF_DOWN && iface == shared_attachment_ifaces[0]) {
		atomic_set(&down_order, atomic_inc(&callback_order) + 1);
		return;
	}

	if (event != NET_EVENT_IF_ATTACHMENT_CHANGED) {
		return;
	}

	for (size_t i = 0; i < ARRAY_SIZE(shared_attachment_ifaces); i++) {
		if (iface != shared_attachment_ifaces[i]) {
			continue;
		}

		atomic_inc(&shared_attachment_counts[i]);
		atomic_set(&attachment_order, atomic_inc(&callback_order) + 1);
		if (i == 0U && atomic_cas(&requeue_attachment, 1, 0)) {
			net_if_attachment_changed(iface);
		}
		if (i == 0U && atomic_cas(&attachment_callback_down, 1, 0)) {
			net_if_dormant_on(iface);
		}
		k_sem_give(&shared_attachment_sem);
	}
}

NET_MGMT_REGISTER_EVENT_HANDLER(shared_attachment_events,
				NET_EVENT_IF_ATTACHMENT_CHANGED | NET_EVENT_IF_DOWN,
				shared_attachment_handler, NULL);

static void reset_shared_attachment(void)
{
	atomic_clear(&requeue_attachment);
	atomic_clear(&attachment_callback_down);
	shared_attachment_ifaces[0] = net_if_get_by_index(1);
	shared_attachment_ifaces[1] = net_if_get_by_index(2);

	for (size_t i = 0; i < ARRAY_SIZE(shared_attachment_ifaces); i++) {
		struct net_if *iface = shared_attachment_ifaces[i];

		zassert_not_null(iface);
		net_if_dormant_on(iface);
		(void)net_if_up(iface);
		net_if_dormant_off(iface);
		net_if_lock(iface);
		iface->attachment_notified = false;
		iface->attachment_pending = false;
		net_if_unlock(iface);
		atomic_clear(&shared_attachment_counts[i]);
	}
	attachment_event_barrier();
	atomic_clear(&callback_order);
	atomic_clear(&down_order);
	atomic_clear(&attachment_order);
	k_sem_reset(&shared_attachment_sem);
}

ZTEST(mgmt_fn_test_suite, test_attachment_multiple_interfaces)
{
	reset_shared_attachment();
	net_if_attachment_changed(shared_attachment_ifaces[0]);
	net_if_attachment_changed(shared_attachment_ifaces[1]);
	zassert_ok(k_sem_take(&shared_attachment_sem, K_SECONDS(1)));
	zassert_ok(k_sem_take(&shared_attachment_sem, K_SECONDS(1)));
	zassert_equal(atomic_get(&shared_attachment_counts[0]), 1);
	zassert_equal(atomic_get(&shared_attachment_counts[1]), 1);

	/* Cancel only the first interface's deferred report. */
	net_if_attachment_changed(shared_attachment_ifaces[0]);
	net_if_attachment_changed(shared_attachment_ifaces[1]);
	net_if_dormant_on(shared_attachment_ifaces[0]);
	net_if_dormant_off(shared_attachment_ifaces[0]);
	zassert_ok(k_sem_take(&shared_attachment_sem, K_MSEC(1100)));
	zassert_equal(atomic_get(&shared_attachment_counts[0]), 1);
	zassert_equal(atomic_get(&shared_attachment_counts[1]), 2);
	zassert_equal(k_sem_take(&shared_attachment_sem, K_MSEC(100)), -EAGAIN);
}

ZTEST(mgmt_fn_test_suite, test_attachment_reentrant_report)
{
	reset_shared_attachment();
	atomic_set(&requeue_attachment, 1);
	net_if_attachment_changed(shared_attachment_ifaces[0]);
	zassert_ok(k_sem_take(&shared_attachment_sem, K_SECONDS(1)));
	zassert_ok(k_sem_take(&shared_attachment_sem, K_MSEC(1100)));
	zassert_equal(atomic_get(&shared_attachment_counts[0]), 2);
	zassert_equal(k_sem_take(&shared_attachment_sem, K_MSEC(100)), -EAGAIN);
}

ZTEST(mgmt_fn_test_suite, test_attachment_callback_link_down)
{
	reset_shared_attachment();
	atomic_set(&attachment_callback_down, 1);
	net_if_attachment_changed(shared_attachment_ifaces[0]);
	zassert_ok(k_sem_take(&shared_attachment_sem, K_SECONDS(1)));
	zassert_true(WAIT_FOR(atomic_get(&down_order) > 0, 100000, k_msleep(1)));
	zassert_true(atomic_get(&down_order) > atomic_get(&attachment_order));
	zassert_false(net_if_is_up(shared_attachment_ifaces[0]));
	net_if_dormant_off(shared_attachment_ifaces[0]);
}

ZTEST(mgmt_fn_test_suite, test_attachment_earlier_deadline_kept)
{
	struct net_if *first;
	struct net_if *second;
	int64_t start;
	int64_t elapsed;

	reset_shared_attachment();
	first = shared_attachment_ifaces[0];
	second = shared_attachment_ifaces[1];

	net_if_attachment_changed(first);
	zassert_ok(k_sem_take(&shared_attachment_sem, K_SECONDS(1)));
	start = k_uptime_get();
	zassert_equal(atomic_get(&shared_attachment_counts[0]), 1);

	k_msleep(500);
	net_if_attachment_changed(second);
	zassert_ok(k_sem_take(&shared_attachment_sem, K_SECONDS(1)));
	zassert_equal(atomic_get(&shared_attachment_counts[1]), 1);
	k_msleep(100);

	/* The first deadline is about 500 ms earlier than the second. */
	net_if_attachment_changed(first);
	net_if_attachment_changed(second);
	zassert_ok(k_sem_take(&shared_attachment_sem, K_SECONDS(1)));
	elapsed = k_uptime_get() - start;
	zassert_equal(atomic_get(&shared_attachment_counts[0]), 2);
	zassert_true(elapsed < 1200, "First deferred report arrived after %lld ms",
		     (long long)elapsed);

	zassert_ok(k_sem_take(&shared_attachment_sem, K_SECONDS(1)));
	zassert_equal(atomic_get(&shared_attachment_counts[1]), 2);
}

ZTEST_SUITE(mgmt_fn_test_suite, NULL, NULL, NULL, NULL, NULL);
