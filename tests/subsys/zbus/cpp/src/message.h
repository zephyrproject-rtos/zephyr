/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef TESTS_SUBSYS_ZBUS_CPP_SRC_MESSAGE_H_
#define TESTS_SUBSYS_ZBUS_CPP_SRC_MESSAGE_H_

#include <zephyr/zbus/zbus.h>

struct test_message {
	uint32_t value;
};

ZBUS_CHAN_DECLARE(test_chan);

#endif /* TESTS_SUBSYS_ZBUS_CPP_SRC_MESSAGE_H_ */
