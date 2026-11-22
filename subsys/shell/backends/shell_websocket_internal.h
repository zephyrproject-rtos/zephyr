/*
 * Copyright the Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_SUBSYS_SHELL_BACKENDS_SHELL_WEBSOCKET_INTERNAL_H_
#define ZEPHYR_SUBSYS_SHELL_BACKENDS_SHELL_WEBSOCKET_INTERNAL_H_

#include <errno.h>
#include <stdbool.h>

/**
 * @brief Whether a failed websocket send can be retried later.
 *
 * A send that was not started because the connection is out of transmit
 * buffers (-EAGAIN) or out of receive window (-ETIMEDOUT) did not put any
 * bytes on the wire, so the line can be sent again by the delayed send work
 * instead of treating the connection as broken.
 *
 * @param ret   Return value of websocket_send_msg().
 * @param block Whether the caller was prepared to block.
 *
 * @retval true  Nothing was sent and the line can be retried.
 * @retval false The send failed for good, or the caller was blocking.
 */
static inline bool shell_websocket_send_is_retryable(int ret, bool block)
{
	return !block && (ret == -EAGAIN || ret == -ETIMEDOUT);
}

#endif /* ZEPHYR_SUBSYS_SHELL_BACKENDS_SHELL_WEBSOCKET_INTERNAL_H_ */
