/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/ztest.h>

#include "message.h"

ZBUS_OBS_DECLARE(test_listener, test_subscriber);

ZTEST(zbus_cpp, test_iterable_definitions)
{
	/* Each iterator stops when it finds the object declared above. */
	bool completed = zbus_iterate_over_channels(
		[](const struct zbus_channel *chan) { return chan != &test_chan; });

	zassert_false(completed, "Channel was not found");

	completed = zbus_iterate_over_observers(
		[](const struct zbus_observer *obs) { return obs != &test_listener; });
	zassert_false(completed, "Listener was not found");

	completed = zbus_iterate_over_observers(
		[](const struct zbus_observer *obs) { return obs != &test_subscriber; });
	zassert_false(completed, "Subscriber was not found");
}

ZTEST(zbus_cpp, test_publish)
{
	const struct test_message payload = {42U};
	const auto received = static_cast<const uint32_t *>(zbus_chan_user_data(&test_chan));

	zassert_ok(zbus_chan_pub(&test_chan, &payload, K_NO_WAIT));
	zassert_equal(*received, payload.value);
}

ZTEST_SUITE(zbus_cpp, NULL, NULL, NULL, NULL, NULL);
