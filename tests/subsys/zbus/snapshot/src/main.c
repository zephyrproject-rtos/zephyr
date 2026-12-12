/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/net_buf.h>
#include <zephyr/zbus/zbus.h>
#include <zephyr/ztest.h>

static uint32_t listener_calls;
static uint32_t listener_value;

static void record_message(const struct zbus_channel *chan)
{
	listener_value = *(const uint32_t *)zbus_chan_const_msg(chan);
	++listener_calls;
}

ZBUS_LISTENER_DEFINE(record_listener, record_message);
ZBUS_CHAN_DEFINE(listener_chan, uint32_t, NULL, NULL, ZBUS_OBSERVERS(record_listener),
		 ZBUS_MSG_INIT(0U));
NET_BUF_POOL_FIXED_DEFINE(listener_pool, 1U, sizeof(uint32_t), sizeof(struct zbus_channel *),
			  NULL);

ZTEST(snapshot, test_listener_only_with_empty_pool)
{
	const uint32_t sent = 10U;
	uint32_t value = 0U;
	struct net_buf *held;

	listener_calls = 0U;
	zbus_chan_set_msg_sub_pool(&listener_chan, &listener_pool);
	held = net_buf_alloc(&listener_pool, K_NO_WAIT);
	zassert_not_null(held);

	const int expected = IS_ENABLED(CONFIG_ZBUS_SKIP_UNUSED_SNAPSHOTS) ? 0 : -EFAULT;

	zexpect_equal(zbus_chan_pub(&listener_chan, &sent, K_NO_WAIT), expected);
	zexpect_equal(zbus_chan_notify(&listener_chan, K_NO_WAIT), expected);
	net_buf_unref(held);

	zassert_ok(zbus_chan_read(&listener_chan, &value, K_NO_WAIT));
	zassert_equal(value, sent);
	zassert_equal(listener_calls, expected == 0 ? 2U : 0U);
}

#if defined(CONFIG_ZBUS_RUNTIME_CHANNEL_REGISTRATION)
ZTEST(snapshot, test_runtime_channel_without_static_observations)
{
	struct zbus_runtime_channel runtime_channel;
	struct zbus_channel_data runtime_data;
	uint32_t message = 0U;
	const uint32_t sent = 42U;
	struct net_buf *held = net_buf_alloc(&listener_pool, K_NO_WAIT);

	zassert_not_null(held);
	zbus_runtime_channel_init(&runtime_channel, &runtime_data, "runtime_snapshot",
				  ZBUS_CHAN_ID_INVALID, NULL, &message, sizeof(message), NULL);
	zbus_chan_set_msg_sub_pool(&runtime_channel.channel, &listener_pool);
	zassert_ok(zbus_runtime_channel_register(&runtime_channel));
	const int expected = IS_ENABLED(CONFIG_ZBUS_SKIP_UNUSED_SNAPSHOTS) ? 0 : -EFAULT;

	zexpect_equal(zbus_chan_pub(&runtime_channel.channel, &sent, K_NO_WAIT), expected);
	zexpect_equal(zbus_chan_notify(&runtime_channel.channel, K_NO_WAIT), expected);
	zexpect_equal(message, sent);
	zassert_ok(zbus_runtime_channel_unregister(&runtime_channel));
	net_buf_unref(held);
}
#endif

static K_SEM_DEFINE(async_done, 0, 1);
static uint32_t async_value;

static void record_snapshot(const struct zbus_channel *chan, const void *message)
{
	ARG_UNUSED(chan);
	async_value = *(const uint32_t *)message;
	k_sem_give(&async_done);
}

ZBUS_MSG_SUBSCRIBER_DEFINE(snapshot_sub);
ZBUS_ASYNC_LISTENER_DEFINE(snapshot_async, record_snapshot);
ZBUS_CHAN_DEFINE(mixed_chan, uint32_t, NULL, NULL,
		 ZBUS_OBSERVERS(record_listener, snapshot_sub, snapshot_async), ZBUS_MSG_INIT(0U));
NET_BUF_POOL_FIXED_DEFINE(mixed_pool, 3U, sizeof(uint32_t), sizeof(struct zbus_channel *), NULL);

ZTEST(snapshot, test_mixed_observers_receive_published_value)
{
	const uint32_t sent = 20U;
	const struct zbus_channel *source;
	uint32_t value;

	zbus_chan_set_msg_sub_pool(&mixed_chan, &mixed_pool);
	listener_calls = 0U;
	zassert_ok(zbus_chan_pub(&mixed_chan, &sent, K_NO_WAIT));
	zassert_equal(listener_calls, 1U);
	zassert_equal(listener_value, sent);

	zassert_ok(zbus_sub_wait_msg(&snapshot_sub, &source, &value, K_NO_WAIT));
	zassert_equal_ptr(source, &mixed_chan);
	zassert_equal(value, sent);
	zassert_ok(k_sem_take(&async_done, K_SECONDS(1)));
	zassert_equal(async_value, sent);
}

ZBUS_CHAN_DECLARE(async_chan);
NET_BUF_POOL_FIXED_DEFINE(async_pool, 2U, sizeof(uint32_t), sizeof(struct zbus_channel *), NULL);

ZTEST(snapshot, test_async_only_clone_exhaustion_and_reuse)
{
	const uint32_t sent = 27U;
	struct net_buf *held;

	zbus_chan_set_msg_sub_pool(&async_chan, &async_pool);
	held = net_buf_alloc(&async_pool, K_NO_WAIT);
	zassert_not_null(held);

	/* One free buffer is enough for the snapshot, but not its clone. */
	zexpect_equal(zbus_chan_pub(&async_chan, &sent, K_NO_WAIT), -ENOMEM);
	net_buf_unref(held);
	zassert_ok(zbus_chan_notify(&async_chan, K_NO_WAIT));
	zassert_ok(k_sem_take(&async_done, K_SECONDS(1)));
	zassert_equal(async_value, sent);
}

#if defined(CONFIG_ZBUS_RUNTIME_OBSERVERS)
ZBUS_MSG_SUBSCRIBER_DEFINE(runtime_sub);
ZBUS_MSG_SUBSCRIBER_DEFINE(second_runtime_sub);
static struct zbus_observer_node runtime_node;

static int add_runtime_observer(const struct zbus_channel *chan, const struct zbus_observer *obs,
				struct zbus_observer_node *node)
{
#if defined(CONFIG_ZBUS_RUNTIME_OBSERVERS_NODE_ALLOC_NONE)
	return zbus_chan_add_obs_with_node(chan, obs, node, K_NO_WAIT);
#else
	ARG_UNUSED(node);
	return zbus_chan_add_obs(chan, obs, K_NO_WAIT);
#endif
}

static unsigned int register_listener_calls;
static int register_result;

#if defined(CONFIG_ZBUS_RUNTIME_OBSERVERS_NODE_ALLOC_NONE)
ZBUS_MSG_SUBSCRIBER_DEFINE(early_sub);
ZBUS_CHAN_DEFINE(early_chan, uint32_t, NULL, NULL, ZBUS_OBSERVERS_EMPTY, ZBUS_MSG_INIT(0U));
static struct zbus_observer_node early_node;
static int early_add_result;

static int register_early_subscriber(void)
{
	early_add_result = add_runtime_observer(&early_chan, &early_sub, &early_node);
	return early_add_result;
}
SYS_INIT(register_early_subscriber, APPLICATION, 0);

ZTEST(snapshot, test_subscriber_registered_before_zbus_init)
{
	const uint32_t sent = 42U;
	const struct zbus_channel *source;
	uint32_t received;

	zassert_ok(early_add_result);
	zbus_chan_set_msg_sub_pool(&early_chan, &mixed_pool);
	zassert_ok(zbus_chan_pub(&early_chan, &sent, K_NO_WAIT));
	zassert_ok(zbus_sub_wait_msg(&early_sub, &source, &received, K_NO_WAIT));
	zassert_equal_ptr(source, &early_chan);
	zassert_equal(received, sent);
	zassert_ok(zbus_chan_rm_obs(&early_chan, &early_sub, K_NO_WAIT));
}
#endif

static void register_subscriber(const struct zbus_channel *chan)
{
	++register_listener_calls;
	register_result = add_runtime_observer(chan, &runtime_sub, &runtime_node);
}

ZBUS_LISTENER_DEFINE(register_listener, register_subscriber);
ZBUS_CHAN_DEFINE(runtime_chan, uint32_t, NULL, NULL, ZBUS_OBSERVERS(register_listener),
		 ZBUS_MSG_INIT(0U));
NET_BUF_POOL_FIXED_DEFINE(runtime_pool, 2U, sizeof(uint32_t), sizeof(struct zbus_channel *), NULL);

ZTEST(snapshot, test_register_subscriber_during_publish)
{
	const uint32_t sent = 30U;
	const struct zbus_channel *source;
	uint32_t value;

	register_listener_calls = 0U;
	register_result = 0;
	zbus_chan_set_msg_sub_pool(&runtime_chan, &runtime_pool);
	zassert_ok(zbus_obs_set_chan_notification_mask(&register_listener, &runtime_chan, false));
	zassert_ok(zbus_chan_pub(&runtime_chan, &sent, K_NO_WAIT));
	zassert_equal(register_listener_calls, 1U);
	zassert_equal(register_result, -EBUSY);
	zassert_equal(zbus_sub_wait_msg(&runtime_sub, &source, &value, K_NO_WAIT), -ENOMSG);

	zassert_ok(zbus_obs_set_chan_notification_mask(&register_listener, &runtime_chan, true));
	zassert_ok(add_runtime_observer(&runtime_chan, &runtime_sub, &runtime_node));
	zassert_ok(zbus_chan_notify(&runtime_chan, K_NO_WAIT));
	zassert_ok(zbus_sub_wait_msg(&runtime_sub, &source, &value, K_NO_WAIT));
	zassert_equal_ptr(source, &runtime_chan);
	zassert_equal(value, sent);

	zassert_ok(zbus_chan_rm_obs(&runtime_chan, &runtime_sub, K_NO_WAIT));
}

ZTEST(snapshot, test_remove_runtime_subscriber_preserves_static_snapshot)
{
	const uint32_t sent = 32U;
	const struct zbus_channel *source;
	uint32_t received;

	zbus_chan_set_msg_sub_pool(&mixed_chan, &mixed_pool);
	zassert_ok(add_runtime_observer(&mixed_chan, &runtime_sub, &runtime_node));
	zassert_ok(zbus_chan_rm_obs(&mixed_chan, &runtime_sub, K_NO_WAIT));
	zassert_ok(zbus_chan_pub(&mixed_chan, &sent, K_NO_WAIT));
	zassert_ok(zbus_sub_wait_msg(&snapshot_sub, &source, &received, K_NO_WAIT));
	zassert_equal_ptr(source, &mixed_chan);
	zassert_equal(received, sent);
	zassert_ok(k_sem_take(&async_done, K_SECONDS(1)));
}

ZTEST(snapshot, test_channel_outside_static_table)
{
	const uint32_t sent = 34U;
	const struct zbus_channel *source;
	uint32_t message = 0U;
	uint32_t received;
	struct zbus_channel_data data = {
		.observers_start_idx = -1,
		.observers_end_idx = -1,
	};
	const struct zbus_channel channel = {
		.data = &data,
		.message = &message,
		.message_size = sizeof(message),
	};

	k_sem_init(&data.sem, 1, 1);
	zbus_chan_set_msg_sub_pool(&channel, &runtime_pool);
	zassert_ok(zbus_chan_pub(&channel, &sent, K_NO_WAIT));
	zassert_ok(add_runtime_observer(&channel, &runtime_sub, &runtime_node));
	zassert_ok(zbus_chan_notify(&channel, K_NO_WAIT));
	zassert_ok(zbus_sub_wait_msg(&runtime_sub, &source, &received, K_NO_WAIT));
	zassert_equal_ptr(source, &channel);
	zassert_equal(received, sent);
	zassert_ok(zbus_chan_rm_obs(&channel, &runtime_sub, K_NO_WAIT));
}

ZTEST(snapshot, test_runtime_listener_only_after_removing_subscriber)
{
	struct zbus_observer_node listener_node = {0};
	struct zbus_observer_node second_node = {0};
	struct net_buf *held[2];
	const uint32_t sent = 36U;

	listener_calls = 0U;
	zbus_chan_set_msg_sub_pool(&runtime_chan, &runtime_pool);
	zassert_ok(zbus_obs_set_chan_notification_mask(&register_listener, &runtime_chan, true));
	zassert_ok(add_runtime_observer(&runtime_chan, &record_listener, &listener_node));
	zassert_ok(add_runtime_observer(&runtime_chan, &runtime_sub, &runtime_node));
	zassert_ok(add_runtime_observer(&runtime_chan, &second_runtime_sub, &second_node));
	ARRAY_FOR_EACH(held, i) {
		held[i] = net_buf_alloc(&runtime_pool, K_NO_WAIT);
		zassert_not_null(held[i]);
	}
	zexpect_equal(zbus_chan_pub(&runtime_chan, &sent, K_NO_WAIT), -EFAULT);
	zexpect_equal(listener_calls, 0U);

	zassert_ok(zbus_chan_rm_obs(&runtime_chan, &runtime_sub, K_NO_WAIT));
	zexpect_equal(zbus_chan_notify(&runtime_chan, K_NO_WAIT), -EFAULT);
	zexpect_equal(listener_calls, 0U);
	zassert_ok(zbus_chan_rm_obs(&runtime_chan, &second_runtime_sub, K_NO_WAIT));
	if (IS_ENABLED(CONFIG_ZBUS_SKIP_UNUSED_SNAPSHOTS)) {
		zexpect_ok(zbus_chan_notify(&runtime_chan, K_NO_WAIT));
		zexpect_equal(listener_calls, 1U);
		zexpect_equal(listener_value, sent);
	} else {
		zexpect_equal(zbus_chan_notify(&runtime_chan, K_NO_WAIT), -EFAULT);
		zexpect_equal(listener_calls, 0U);
	}
	ARRAY_FOR_EACH(held, i) {
		net_buf_unref(held[i]);
	}
	zassert_ok(zbus_chan_rm_obs(&runtime_chan, &record_listener, K_NO_WAIT));
}

#if defined(CONFIG_ZBUS_RUNTIME_CHANNEL_REGISTRATION)
ZTEST(snapshot, test_runtime_channel_snapshot_flag)
{
	struct zbus_runtime_channel channel;
	struct zbus_channel_data data;
	const struct zbus_channel *source;
	uint32_t message = 0U;
	uint32_t received;
	const uint32_t sent = 48U;

	zbus_runtime_channel_init(&channel, &data, "runtime_subscriber", ZBUS_CHAN_ID_INVALID,
				  NULL, &message, sizeof(message), NULL);
	zbus_chan_set_msg_sub_pool(&channel.channel, &runtime_pool);
	zassert_ok(zbus_runtime_channel_register(&channel));
	zassert_ok(add_runtime_observer(&channel.channel, &runtime_sub, &runtime_node));
	zassert_equal(data.observers_start_idx, data.observers_end_idx);
	zassert_ok(zbus_chan_pub(&channel.channel, &sent, K_NO_WAIT));
	zassert_ok(zbus_sub_wait_msg(&runtime_sub, &source, &received, K_NO_WAIT));
	zassert_equal_ptr(source, &channel.channel);
	zassert_equal(received, sent);
	zassert_ok(zbus_chan_rm_obs(&channel.channel, &runtime_sub, K_NO_WAIT));

	struct net_buf *first = net_buf_alloc(&runtime_pool, K_NO_WAIT);
	struct net_buf *second = net_buf_alloc(&runtime_pool, K_NO_WAIT);

	zassert_not_null(first);
	zassert_not_null(second);
	zexpect_equal(zbus_chan_notify(&channel.channel, K_NO_WAIT),
		      IS_ENABLED(CONFIG_ZBUS_SKIP_UNUSED_SNAPSHOTS) ? 0 : -EFAULT);
	net_buf_unref(second);
	net_buf_unref(first);
	zassert_ok(zbus_runtime_channel_unregister(&channel));
}
#endif
#endif

ZBUS_MSG_SUBSCRIBER_DEFINE_WITH_ENABLE(gated_sub, false);

static void enable_subscriber(const struct zbus_channel *chan)
{
	zassert_ok(zbus_obs_set_enable(&gated_sub, true));
	zassert_ok(zbus_obs_set_chan_notification_mask(&gated_sub, chan, false));
}

ZBUS_LISTENER_DEFINE(enable_listener, enable_subscriber);
ZBUS_CHAN_DEFINE(gated_chan, uint32_t, NULL, NULL, ZBUS_OBSERVERS(enable_listener),
		 ZBUS_MSG_INIT(0U));
ZBUS_CHAN_ADD_OBS_WITH_MASK(gated_chan, gated_sub, true, 9);
NET_BUF_POOL_FIXED_DEFINE(gated_pool, 2U, sizeof(uint32_t), sizeof(struct zbus_channel *), NULL);

ZTEST(snapshot, test_enable_and_unmask_during_notify)
{
	const struct zbus_channel *source;
	uint32_t before_notify;
	uint32_t value;

	zbus_chan_set_msg_sub_pool(&gated_chan, &gated_pool);
	zassert_ok(zbus_obs_set_enable(&gated_sub, false));
	zassert_ok(zbus_obs_set_chan_notification_mask(&gated_sub, &gated_chan, true));

	zassert_ok(zbus_chan_read(&gated_chan, &before_notify, K_NO_WAIT));
	zassert_ok(zbus_chan_notify(&gated_chan, K_NO_WAIT));
	zassert_ok(zbus_sub_wait_msg(&gated_sub, &source, &value, K_NO_WAIT));
	zassert_equal_ptr(source, &gated_chan);
	zassert_equal(value, before_notify);
}

ZTEST_SUITE(snapshot, NULL, NULL, NULL, NULL, NULL);
