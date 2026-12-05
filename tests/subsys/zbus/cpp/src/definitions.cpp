/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include "message.h"

static uint32_t received;

/* The observer list provides the listener's first declaration in this file. */
ZBUS_CHAN_DEFINE(test_chan, struct test_message, NULL, &received, ZBUS_OBSERVERS(test_listener),
		 ZBUS_MSG_INIT(0U));

static void on_message(const struct zbus_channel *chan)
{
	received = static_cast<const struct test_message *>(zbus_chan_const_msg(chan))->value;
}

ZBUS_LISTENER_DEFINE(test_listener, on_message);

/* This observer has no earlier declaration in this file. */
ZBUS_SUBSCRIBER_DEFINE(test_subscriber, 1);
