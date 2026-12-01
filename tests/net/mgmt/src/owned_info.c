/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifdef CONFIG_TEST_NET_MGMT_OWNED_INFO

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
LOG_MODULE_DECLARE(net_test, CONFIG_NET_MGMT_EVENT_LOG_LEVEL);

#include <zephyr/net/net_mgmt.h>
#include <zephyr/ztest.h>

#include "net_private.h"

#define OWNED_TEST_EVENT                                                                           \
	(NET_MGMT_EVENT_BIT | NET_MGMT_LAYER(NET_MGMT_LAYER_L3) | \
	 NET_MGMT_LAYER_CODE(0x7e) | BIT64(0))
#define UNHANDLED_EVENT (OWNED_TEST_EVENT | BIT64(47))

struct test_owned_event {
	struct net_mgmt_event_owned_info owner;
	atomic_t releases;
	uint8_t payload[NET_EVENT_INFO_MAX_SIZE + 1U];
};

static struct test_owned_event delivered;
static K_SEM_DEFINE(released, 0, 2);
static atomic_t static_calls;
static atomic_t dynamic_calls;
static atomic_t block_callback;
static K_SEM_DEFINE(callback_entered, 0, 1);
static K_SEM_DEFINE(unblock_callback, 0, 1);
static K_SEM_DEFINE(filler_delivered, 0, UINT_MAX);

static void release_info(struct net_mgmt_event_owned_info *owner)
{
	struct test_owned_event *test_event = CONTAINER_OF(owner, struct test_owned_event, owner);

	atomic_inc(&test_event->releases);
	k_sem_give(&released);
}

static void init_owned_event(struct test_owned_event *event)
{
	event->owner.data = event->payload;
	event->owner.release = release_info;
	event->payload[sizeof(event->payload) - 1U] = 0xabU;
	atomic_clear(&event->releases);
}

static void notify_owned_event(uint64_t event, struct test_owned_event *test_event)
{
	net_mgmt_event_notify_owned_info(event, NULL, &test_event->owner,
					 sizeof(test_event->payload));
}

static void expect_live_payload(const void *info, size_t length)
{
	zexpect_equal_ptr(info, delivered.payload);
	zexpect_equal(length, sizeof(delivered.payload));
	zexpect_equal(atomic_get(&delivered.releases), 0);
	if (info == delivered.payload) {
		zexpect_equal(((const uint8_t *)info)[sizeof(delivered.payload) - 1U], 0xabU);
	}
}

static void owned_static_cb(uint64_t event, struct net_if *iface, void *info, size_t length,
			    void *user_data)
{
	ARG_UNUSED(iface);
	ARG_UNUSED(user_data);

	if (event != OWNED_TEST_EVENT) {
		return;
	}

	if (length == 0U) {
		k_sem_give(&filler_delivered);
		return;
	}

	expect_live_payload(info, length);
	atomic_inc(&static_calls);
}

NET_MGMT_REGISTER_EVENT_HANDLER(owned_handler, OWNED_TEST_EVENT, owned_static_cb, NULL);

static void owned_dynamic_cb(struct net_mgmt_event_callback *cb, uint64_t event,
			     struct net_if *iface)
{
	ARG_UNUSED(iface);

	if (event != OWNED_TEST_EVENT || cb->info == NULL) {
		return;
	}

	expect_live_payload(cb->info, cb->info_length);
	atomic_inc(&dynamic_calls);

	if (atomic_cas(&block_callback, 1, 0)) {
		k_sem_give(&callback_entered);
		zexpect_ok(k_sem_take(&unblock_callback, K_SECONDS(5)));
		expect_live_payload(cb->info, cb->info_length);
	}
}

static void owned_notify_work(struct k_work *work)
{
	ARG_UNUSED(work);
	notify_owned_event(OWNED_TEST_EVENT, &delivered);
}

ZTEST(mgmt_fn_test_suite, test_owned_info_deliver)
{
	static K_WORK_DELAYABLE_DEFINE(notifier, owned_notify_work);
	static struct net_mgmt_event_callback callback;
	const void *info = delivered.payload;
	size_t length = sizeof(delivered.payload);
	uint64_t event = 0U;
	int ret;

	init_owned_event(&delivered);
	k_sem_reset(&released);
	atomic_clear(&static_calls);
	atomic_clear(&dynamic_calls);
	net_mgmt_init_event_callback(&callback, owned_dynamic_cb, OWNED_TEST_EVENT);
	net_mgmt_add_event_callback(&callback);

	zexpect_true(k_work_schedule(&notifier, K_MSEC(50)) >= 0);
	ret = net_mgmt_event_wait(OWNED_TEST_EVENT, &event, NULL, &info, &length, K_SECONDS(2));
	zexpect_ok(ret);
	zexpect_equal(event, OWNED_TEST_EVENT);
	zexpect_is_null(info);
	zexpect_equal(length, 0U);
	zexpect_ok(k_sem_take(&released, K_SECONDS(2)));
	net_mgmt_del_event_callback(&callback);

	zexpect_equal(atomic_get(&static_calls), 1);
	zexpect_equal(atomic_get(&dynamic_calls), 1);
	zexpect_equal(atomic_get(&delivered.releases), 1);
}

ZTEST(mgmt_fn_test_suite, test_owned_info_unhandled)
{
	static struct test_owned_event unhandled;

	init_owned_event(&unhandled);
	notify_owned_event(UNHANDLED_EVENT, &unhandled);
	zexpect_equal(atomic_get(&unhandled.releases), 1);
}

#ifdef CONFIG_NET_MGMT_EVENT_QUEUE
ZTEST(mgmt_fn_test_suite, test_owned_info_queue_full)
{
	static struct net_mgmt_event_callback callback;
	static struct test_owned_event dropped;

	init_owned_event(&delivered);
	init_owned_event(&dropped);
	k_sem_reset(&released);
	k_sem_reset(&filler_delivered);
	atomic_clear(&static_calls);
	atomic_clear(&dynamic_calls);
	atomic_set(&block_callback, 1);
	net_mgmt_init_event_callback(&callback, owned_dynamic_cb, OWNED_TEST_EVENT);
	net_mgmt_add_event_callback(&callback);

	notify_owned_event(OWNED_TEST_EVENT, &delivered);
	zexpect_ok(k_sem_take(&callback_entered, K_SECONDS(2)));

	for (uint32_t i = 0U; i < CONFIG_NET_MGMT_EVENT_QUEUE_SIZE; i++) {
		net_mgmt_event_notify(OWNED_TEST_EVENT, NULL);
	}

	notify_owned_event(OWNED_TEST_EVENT, &dropped);
	zexpect_equal(atomic_get(&dropped.releases), 1);
	zexpect_equal(atomic_get(&delivered.releases), 0);
	k_sem_give(&unblock_callback);

	zexpect_ok(k_sem_take(&released, K_SECONDS(2)));
	zexpect_ok(k_sem_take(&released, K_SECONDS(2)));
	for (uint32_t i = 0U; i < CONFIG_NET_MGMT_EVENT_QUEUE_SIZE; i++) {
		zexpect_ok(k_sem_take(&filler_delivered, K_SECONDS(2)));
	}
	net_mgmt_del_event_callback(&callback);
	zexpect_equal(atomic_get(&static_calls), 1);
	zexpect_equal(atomic_get(&dynamic_calls), 1);
	zexpect_equal(atomic_get(&delivered.releases), 1);
	zexpect_equal(atomic_get(&dropped.releases), 1);
}
#endif

#ifdef CONFIG_NET_MGMT_EVENT_SYSTEM_WORKQUEUE
ZTEST(mgmt_fn_test_suite, test_owned_info_workqueue_plugged)
{
	static struct test_owned_event rejected;
	int ret;

	init_owned_event(&rejected);
	k_sem_reset(&filler_delivered);
	atomic_clear(&static_calls);

	ret = k_work_queue_drain(&k_sys_work_q, true);
	zassert_true(ret >= 0);
	notify_owned_event(OWNED_TEST_EVENT, &rejected);
	zexpect_equal(atomic_get(&rejected.releases), 1);
	zassert_ok(k_work_queue_unplug(&k_sys_work_q));

	net_mgmt_event_notify(OWNED_TEST_EVENT, NULL);
	zexpect_ok(k_sem_take(&filler_delivered, K_SECONDS(2)));
	zexpect_equal(atomic_get(&static_calls), 0);
	zexpect_equal(atomic_get(&rejected.releases), 1);
}
#endif

#endif
