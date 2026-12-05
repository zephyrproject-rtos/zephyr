/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/shell/shell_fprintf.h>
#include <zephyr/ztest.h>

static void write_output(const void *context, const char *data, size_t length)
{
	ARG_UNUSED(context);
	ARG_UNUSED(data);
	ARG_UNUSED(length);
}

ZTEST(initializer_probe, test_shell)
{
	static uint8_t shell_buffer[16];
	static int shell_context;

	Z_SHELL_FPRINTF_DEFINE(output, &shell_context, shell_buffer, sizeof(shell_buffer), true,
			       write_output);

	zassert_equal_ptr(output.buffer, shell_buffer);
	zassert_equal(output.buffer_size, sizeof(shell_buffer));
	zassert_equal_ptr(output.user_ctx, &shell_context);
	zassert_true(output.fwrite == write_output);
	zassert_true(output.ctrl_blk->autoflush);
	zassert_equal(output.ctrl_blk->buffer_cnt, 0);
}

ZTEST_SUITE(initializer_probe, NULL, NULL, NULL, NULL, NULL);
