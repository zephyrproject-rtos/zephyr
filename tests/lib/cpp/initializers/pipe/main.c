/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/ztest.h>

K_PIPE_DEFINE(test_pipe, 16, 4);

ZTEST(pipe_initializers, test_static_pipe)
{
	const uint8_t sent[] = {0x12, 0x34, 0x56, 0x78};
	uint8_t received[sizeof(sent)];
	int ret;

	zassert_equal(test_pipe.waiting, 0);
	zassert_true(ring_buf_is_empty(&test_pipe.buf));
	zassert_equal(ring_buf_capacity_get(&test_pipe.buf), 16);

	ret = k_pipe_write(&test_pipe, sent, sizeof(sent), K_NO_WAIT);
	zassert_equal(ret, sizeof(sent));
	ret = k_pipe_read(&test_pipe, received, sizeof(received), K_NO_WAIT);
	zassert_equal(ret, sizeof(received));
	zassert_mem_equal(received, sent, sizeof(sent));
}

ZTEST_SUITE(pipe_initializers, NULL, NULL, NULL, NULL, NULL);
