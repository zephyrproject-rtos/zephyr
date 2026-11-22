/*
 * Copyright the Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/ztest.h>

#include "shell_websocket_internal.h"

ZTEST_SUITE(shell_websocket_send_retry, NULL, NULL, NULL, NULL, NULL);

ZTEST(shell_websocket_send_retry, test_stalled_non_blocking_send_is_retryable)
{
	/* websocket_send_msg() reports a zero-timeout stall as -EAGAIN when the
	 * transmit queue is short of buffers and as -ETIMEDOUT when the receive
	 * window does not open in time.
	 */
	zassert_true(shell_websocket_send_is_retryable(-EAGAIN, false));
	zassert_true(shell_websocket_send_is_retryable(-ETIMEDOUT, false));
}

ZTEST(shell_websocket_send_retry, test_blocking_send_is_not_retryable)
{
	zassert_false(shell_websocket_send_is_retryable(-EAGAIN, true));
	zassert_false(shell_websocket_send_is_retryable(-ETIMEDOUT, true));
}

ZTEST(shell_websocket_send_retry, test_other_failures_are_not_retryable)
{
	zassert_false(shell_websocket_send_is_retryable(-EPIPE, false));
	zassert_false(shell_websocket_send_is_retryable(-ENOTCONN, false));
	zassert_false(shell_websocket_send_is_retryable(-ECANCELED, false));
	zassert_false(shell_websocket_send_is_retryable(0, false));
}
