/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifdef CONFIG_TEST_NET_MGMT_OWNED_INFO

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
LOG_MODULE_DECLARE(net_test, CONFIG_NET_MGMT_EVENT_LOG_LEVEL);

#include <zephyr/net/net_mgmt.h>
#include <zephyr/sys/memref.h>
#include <zephyr/ztest.h>

#include "net_private.h"

#define OWNED_TEST_EVENT                                                                           \
	(NET_MGMT_EVENT_BIT | NET_MGMT_LAYER(NET_MGMT_LAYER_L3) | \
	 NET_MGMT_LAYER_CODE(0x7e) | BIT64(0))
#define UNHANDLED_EVENT (OWNED_TEST_EVENT | BIT64(47))

struct test_owned_info {
	uint8_t payload[NET_EVENT_INFO_MAX_SIZE + 1U];
	atomic_t *releases;
};

/* Two events can be in flight while a previous destroy callback returns. */
MEMREF_K_MEM_SLAB_DEFINE(mgmt_test_slab, sizeof(struct test_owned_info), 3, sizeof(void *));

static struct test_owned_info *delivered;
static atomic_t delivered_releases;
static K_SEM_DEFINE(released, 0, 2);
static atomic_t static_calls;
static atomic_t dynamic_calls;
static atomic_t block_callback;
static K_SEM_DEFINE(callback_entered, 0, 1);
static K_SEM_DEFINE(unblock_callback, 0, 1);
static K_SEM_DEFINE(filler_delivered, 0, UINT_MAX);

static void release_info(void *mem)
{
	const struct test_owned_info *info = mem;

	atomic_inc(info->releases);
	k_sem_give(&released);
}

static struct test_owned_info *alloc_owned_info(atomic_t *releases)
{
	struct test_owned_info *info;

	info = memref_block_alloc_with_destroy(&mgmt_test_slab, release_info);
	zassert_not_null(info);
	atomic_clear(releases);
	memset(info->payload, 0, sizeof(info->payload));
	info->payload[sizeof(info->payload) - 1U] = 0xabU;
	info->releases = releases;
	return info;
}

static void notify_owned_event(uint64_t event, struct test_owned_info *info)
{
	net_mgmt_event_notify_owned_info(event, NULL, info, sizeof(info->payload));
}

static void expect_live_payload(const void *info, size_t length)
{
	const size_t payload_size = sizeof(delivered->payload);

	zexpect_equal_ptr(info, delivered);
	zexpect_equal(length, payload_size);
	zexpect_equal(atomic_get(&delivered_releases), 0);
	if (info == delivered) {
		zexpect_equal(((const uint8_t *)info)[payload_size - 1U], 0xabU);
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
	notify_owned_event(OWNED_TEST_EVENT, delivered);
}

ZTEST(mgmt_fn_test_suite, test_owned_info_deliver)
{
	static K_WORK_DELAYABLE_DEFINE(notifier, owned_notify_work);
	static struct net_mgmt_event_callback callback;
	const void *info;
	size_t length = sizeof(delivered->payload);
	uint64_t event = 0U;
	int ret;

	delivered = alloc_owned_info(&delivered_releases);
	info = delivered;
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
	zexpect_equal(atomic_get(&delivered_releases), 1);
}

ZTEST(mgmt_fn_test_suite, test_owned_info_unhandled)
{
	static atomic_t unhandled_releases;
	struct test_owned_info *unhandled = alloc_owned_info(&unhandled_releases);

	/* The discarded event must consume only the reference given to it. */
	notify_owned_event(UNHANDLED_EVENT, memref_ref(unhandled));
	zassert_equal(atomic_get(&unhandled_releases), 0);
	memref_unref(unhandled);
	zexpect_equal(atomic_get(&unhandled_releases), 1);
}

#ifdef CONFIG_NET_MGMT_EVENT_QUEUE
ZTEST(mgmt_fn_test_suite, test_owned_info_queue_full)
{
	static struct net_mgmt_event_callback callback;
	static atomic_t dropped_releases;
	struct test_owned_info *dropped;

	delivered = alloc_owned_info(&delivered_releases);
	dropped = alloc_owned_info(&dropped_releases);
	k_sem_reset(&released);
	k_sem_reset(&filler_delivered);
	atomic_clear(&static_calls);
	atomic_clear(&dynamic_calls);
	atomic_set(&block_callback, 1);
	net_mgmt_init_event_callback(&callback, owned_dynamic_cb, OWNED_TEST_EVENT);
	net_mgmt_add_event_callback(&callback);

	notify_owned_event(OWNED_TEST_EVENT, delivered);
	zexpect_ok(k_sem_take(&callback_entered, K_SECONDS(2)));

	for (uint32_t i = 0U; i < CONFIG_NET_MGMT_EVENT_QUEUE_SIZE; i++) {
		net_mgmt_event_notify(OWNED_TEST_EVENT, NULL);
	}

	notify_owned_event(OWNED_TEST_EVENT, dropped);
	zexpect_equal(atomic_get(&dropped_releases), 1);
	zexpect_equal(atomic_get(&delivered_releases), 0);
	k_sem_give(&unblock_callback);

	zexpect_ok(k_sem_take(&released, K_SECONDS(2)));
	zexpect_ok(k_sem_take(&released, K_SECONDS(2)));
	for (uint32_t i = 0U; i < CONFIG_NET_MGMT_EVENT_QUEUE_SIZE; i++) {
		zexpect_ok(k_sem_take(&filler_delivered, K_SECONDS(2)));
	}
	net_mgmt_del_event_callback(&callback);
	zexpect_equal(atomic_get(&static_calls), 1);
	zexpect_equal(atomic_get(&dynamic_calls), 1);
	zexpect_equal(atomic_get(&delivered_releases), 1);
	zexpect_equal(atomic_get(&dropped_releases), 1);
}
#endif

#ifdef CONFIG_NET_MGMT_EVENT_SYSTEM_WORKQUEUE
ZTEST(mgmt_fn_test_suite, test_owned_info_workqueue_plugged)
{
	static atomic_t rejected_releases;
	struct test_owned_info *rejected = alloc_owned_info(&rejected_releases);
	int ret;

	k_sem_reset(&filler_delivered);
	atomic_clear(&static_calls);

	ret = k_work_queue_drain(&k_sys_work_q, true);
	zassert_true(ret >= 0);
	notify_owned_event(OWNED_TEST_EVENT, rejected);
	zexpect_equal(atomic_get(&rejected_releases), 1);
	zassert_ok(k_work_queue_unplug(&k_sys_work_q));

	net_mgmt_event_notify(OWNED_TEST_EVENT, NULL);
	zexpect_ok(k_sem_take(&filler_delivered, K_SECONDS(2)));
	zexpect_equal(atomic_get(&static_calls), 0);
	zexpect_equal(atomic_get(&rejected_releases), 1);
}
#endif

#endif
