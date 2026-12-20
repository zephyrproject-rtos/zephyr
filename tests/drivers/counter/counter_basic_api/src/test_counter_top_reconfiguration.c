/*
 * SPDX-FileCopyrightText: Copyright 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/devicetree.h>
#include <zephyr/drivers/counter.h>
#include <zephyr/irq.h>
#include <zephyr/sys/util.h>
#include <zephyr/ztest.h>

#define TEST_NODE    DT_PATH(zephyr_user)
#define TEST_DEVICES counter_top_reconfiguration_devices

#if DT_NODE_HAS_PROP(TEST_NODE, TEST_DEVICES)

#define TEST_PERIOD_US 5000U

BUILD_ASSERT(DT_PROP_LEN(TEST_NODE, TEST_DEVICES) == 2,
	     "counter-top-reconfiguration-devices must contain two counters");

/*
 * The selected counters must be stop-capable channels from the same
 * controller, share a maskable IRQ, and support top-value changes.
 */
static const struct device *const primary =
	DEVICE_DT_GET(DT_PHANDLE_BY_IDX(TEST_NODE, TEST_DEVICES, 0));
static const struct device *const peer =
	DEVICE_DT_GET(DT_PHANDLE_BY_IDX(TEST_NODE, TEST_DEVICES, 1));

struct top_event {
	struct k_sem ready;
	const struct device *dev;
};

static struct top_event event;
static struct top_event replacement;
static int reconfigure_result;

struct peer_reconfiguration {
	const struct device *self;
	const struct device *other;
};

static void top_callback(const struct device *dev, void *user_data)
{
	struct top_event *notification = user_data;

	notification->dev = dev;
	k_sem_give(&notification->ready);
}

static bool wait_for_timeout(const struct device *dev)
{
	return WAIT_FOR(counter_get_pending_int(dev) != 0U, 2 * TEST_PERIOD_US, k_busy_wait(1));
}

static bool wait_for_callback(struct top_event *notification)
{
	/* Keep the CPU awake so the counter can continue counting. */
	return WAIT_FOR(k_sem_take(&notification->ready, K_NO_WAIT) == 0, 4 * TEST_PERIOD_US,
			k_busy_wait(1));
}

static uint32_t test_period_ticks(const struct device *dev)
{
	uint32_t ticks = counter_us_to_ticks(dev, TEST_PERIOD_US);

	zassert_true(ticks > 0U, "%s cannot represent the test period", dev->name);
	zassert_true(ticks <= counter_get_max_top_value(dev) / 2U,
		     "%s cannot represent twice the test period", dev->name);

	return ticks;
}

ZTEST(counter_top_reconfiguration, test_stop_start_discards_pending_timeout)
{
	const struct counter_top_cfg cfg = {
		.ticks = test_period_ticks(primary),
		.callback = top_callback,
		.user_data = &event,
	};
	const struct counter_top_cfg peer_cfg = {
		.ticks = test_period_ticks(peer),
	};
	unsigned int key;
	bool expired;
	uint32_t pending, peer_pending;
	int start, peer_start, stop, restart;

	k_sem_init(&event.ready, 0, 1);
	zassert_ok(counter_set_top_value(primary, &cfg));
	zassert_ok(counter_set_top_value(peer, &peer_cfg));

	/* Keep the timeout pending in hardware until after the restart. */
	key = irq_lock();
	start = counter_start(primary);
	peer_start = counter_start(peer);
	expired = wait_for_timeout(primary) && wait_for_timeout(peer);
	stop = counter_stop(primary);
	restart = counter_start(primary);
	pending = counter_get_pending_int(primary);
	peer_pending = counter_get_pending_int(peer);
	irq_unlock(key);

	zassert_ok(start);
	zassert_ok(peer_start);
	zassert_true(expired, "both channels should expire before stop");
	zassert_ok(stop);
	zassert_ok(restart);
	zassert_equal(pending, 0U, "timeout from before stop is still pending");
	zassert_not_equal(peer_pending, 0U, "clearing a timeout discarded the peer's timeout");
	zassert_true(wait_for_callback(&event), "counter did not expire again after restart");
}

ZTEST(counter_top_reconfiguration, test_top_change_discards_pending_timeout)
{
	struct counter_top_cfg cfg = {
		.ticks = test_period_ticks(primary),
	};
	unsigned int key;
	bool expired;
	uint32_t pending;
	int start, ret;

	k_sem_init(&event.ready, 0, 1);
	zassert_ok(counter_set_top_value(primary, &cfg));
	cfg.ticks *= 2;
	cfg.callback = top_callback;
	cfg.user_data = &event;

	key = irq_lock();
	start = counter_start(primary);
	expired = wait_for_timeout(primary);
	ret = counter_set_top_value(primary, &cfg);
	pending = counter_get_pending_int(primary);
	irq_unlock(key);

	zassert_ok(start);
	zassert_true(expired, "counter did not expire before top change");
	zassert_ok(ret);
	zassert_equal(pending, 0U, "timeout from the old period is still pending");
	zassert_equal(counter_get_top_value(primary), cfg.ticks);
	zassert_true(wait_for_callback(&event), "counter did not expire using the new top");
}

ZTEST(counter_top_reconfiguration, test_top_callback_receives_device)
{
	const struct counter_top_cfg cfg = {
		.ticks = test_period_ticks(primary),
		.callback = top_callback,
		.user_data = &event,
	};

	k_sem_init(&event.ready, 0, 1);
	zassert_ok(counter_set_top_value(primary, &cfg));
	zassert_ok(counter_start(primary));
	zassert_true(wait_for_callback(&event), "top callback did not run");
	zassert_ok(counter_stop(primary));
	zassert_equal_ptr(event.dev, primary, "callback did not receive the registering device");
}

ZTEST(counter_top_reconfiguration, test_rejected_top_keeps_callback)
{
	const struct counter_top_cfg cfg = {
		.ticks = test_period_ticks(primary),
		.callback = top_callback,
		.user_data = &event,
	};
	const struct counter_top_cfg rejected = {
		.ticks = 2 * cfg.ticks,
		.user_data = &replacement,
		.flags = COUNTER_TOP_CFG_DONT_RESET,
	};
	unsigned int key;
	bool expired;
	uint32_t pending;
	int start, ret;

	k_sem_init(&event.ready, 0, 1);
	k_sem_init(&replacement.ready, 0, 1);
	zassert_ok(counter_set_top_value(primary, &cfg));

	key = irq_lock();
	start = counter_start(primary);
	expired = wait_for_timeout(primary);
	ret = counter_set_top_value(primary, &rejected);
	pending = counter_get_pending_int(primary);
	irq_unlock(key);

	zassert_ok(start);
	zassert_true(expired, "counter did not expire before the rejected top change");
	if (ret == 0) {
		TC_PRINT("%s supports changing the top value without a reset\n", primary->name);
		ztest_test_skip();
	}
	zassert_equal(ret, -ENOTSUP);
	zassert_equal(counter_get_top_value(primary), cfg.ticks);
	zassert_not_equal(pending, 0U, "a rejected request discarded the pending timeout");
	zassert_true(wait_for_callback(&event), "previous callback or data was lost");
}

static void reconfigure_peer(const struct device *dev, void *user_data)
{
	const struct peer_reconfiguration *context = user_data;
	const struct counter_top_cfg cfg = {
		.ticks = counter_get_max_top_value(context->other),
		.callback = top_callback,
		.user_data = &replacement,
	};

	if (reconfigure_result != -EINPROGRESS) {
		top_callback(dev, &replacement);
		return;
	}

	reconfigure_result = counter_set_top_value(context->other, &cfg);
	if (reconfigure_result == 0) {
		/* Only the long-period peer should still be running. */
		reconfigure_result = counter_stop(context->self);
	}
	top_callback(dev, &event);
}

ZTEST(counter_top_reconfiguration, test_top_change_from_callback_discards_peer_timeout)
{
	struct peer_reconfiguration primary_context = {
		.self = primary,
		.other = peer,
	};
	struct peer_reconfiguration peer_context = {
		.self = peer,
		.other = primary,
	};
	struct counter_top_cfg primary_cfg = {
		.ticks = test_period_ticks(primary),
		.callback = reconfigure_peer,
		.user_data = &primary_context,
	};
	struct counter_top_cfg peer_cfg = {
		.ticks = test_period_ticks(peer),
		.callback = reconfigure_peer,
		.user_data = &peer_context,
	};
	unsigned int key;
	bool expired;
	int start, peer_start;

	k_sem_init(&event.ready, 0, 1);
	k_sem_init(&replacement.ready, 0, 1);
	reconfigure_result = -EINPROGRESS;
	zassert_ok(counter_set_top_value(primary, &primary_cfg));
	zassert_ok(counter_set_top_value(peer, &peer_cfg));

	/* Let both channels expire before either callback can reconfigure the peer. */
	key = irq_lock();
	start = counter_start(primary);
	peer_start = counter_start(peer);
	expired = wait_for_timeout(primary) && wait_for_timeout(peer);
	irq_unlock(key);

	zassert_ok(start);
	zassert_ok(peer_start);
	zassert_true(expired, "both timeouts must be pending on entry to the shared IRQ");
	zassert_true(wait_for_callback(&event), "initial callback did not run");
	zassert_ok(reconfigure_result);
	zassert_equal(k_sem_count_get(&replacement.ready), 0U,
		      "the peer callback ran for a timeout from its old period");
}

static void *counter_top_reconfiguration_setup(void)
{
	zassert_true(device_is_ready(primary));
	zassert_true(device_is_ready(peer));
	zassert_true(primary != peer, "test counters must differ");
	return NULL;
}

static void counter_top_reconfiguration_reset(void *fixture)
{
	struct counter_top_cfg cfg = {
		.ticks = counter_get_max_top_value(primary),
	};

	ARG_UNUSED(fixture);
	zassert_ok(counter_stop(primary));
	zassert_ok(counter_stop(peer));
	zassert_ok(counter_set_top_value(primary, &cfg));
	cfg.ticks = counter_get_max_top_value(peer);
	zassert_ok(counter_set_top_value(peer, &cfg));
}

ZTEST_SUITE(counter_top_reconfiguration, NULL, counter_top_reconfiguration_setup,
	    counter_top_reconfiguration_reset, counter_top_reconfiguration_reset, NULL);

#endif /* DT_NODE_HAS_PROP(TEST_NODE, TEST_DEVICES) */
