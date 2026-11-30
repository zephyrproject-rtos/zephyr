/*
 * Copyright (c) 2026 Picoheart Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdio.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/shell/shell.h>
#include <zephyr/shell/shell_dummy.h>
#include <zephyr/ztest.h>

#define TEST_CMD "shell_inject_test_cmd"
#define READY_TIMEOUT_MS 2000

static bool wait_ready(const struct shell *sh)
{
	for (int waited = 0; waited < READY_TIMEOUT_MS; waited += 10) {
		if (shell_ready(sh)) {
			return true;
		}

		k_sleep(K_MSEC(10));
	}

	return false;
}

static const char *get_output(size_t *size)
{
	return shell_backend_dummy_get_output(shell_backend_dummy_get_ptr(), size);
}

static int count_occurrences(const char *str, const char *sub)
{
	const char *p = str;
	int count = 0;

	while ((p = strstr(p, sub)) != NULL) {
		count++;
		p += strlen(sub);
	}

	return count;
}

static int inject_test_cmd(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);

	shell_print(sh, "INJECT_%s", argv[1]);

	return 0;
}

SHELL_CMD_ARG_REGISTER(shell_inject_test_cmd, NULL,
		       "Command used by the shell injection test",
		       inject_test_cmd, 2, 0);

static int inject_reenter_cmd(const struct shell *sh, size_t argc, char **argv)
{
	int err;

	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	err = shell_inject_cmd(sh, TEST_CMD " nested\n");
	shell_print(sh, "REENTER_%s", (err == -EDEADLK) ? "REJECTED" : "UNEXPECTED");

	return 0;
}

SHELL_CMD_REGISTER(shell_inject_reenter, NULL,
		   "Try to inject a command from command context",
		   inject_reenter_cmd);

ZTEST(shell_inject, test_basic_and_missing_newline)
{
	const struct shell *sh = shell_backend_dummy_get_ptr();
	const char *buf;
	size_t size;

	zassert_true(wait_ready(sh), "Shell is not ready");

	shell_backend_dummy_clear_output(sh);
	zassert_ok(shell_inject_cmd(sh, TEST_CMD " basic\n"), "Injection failed");
	buf = get_output(&size);
	zassert_not_null(buf, "No dummy backend output");
	zassert_not_null(strstr(buf, TEST_CMD " basic"),
			 "Injected command was not echoed");
	zassert_not_null(strstr(buf, "INJECT_basic"),
			 "Injected command was not executed");

	/* The last line does not need a trailing newline. */
	shell_backend_dummy_clear_output(sh);
	zassert_ok(shell_inject_cmd(sh, TEST_CMD " tail"), "Injection failed");
	buf = get_output(&size);
	zassert_not_null(strstr(buf, "INJECT_tail"),
			 "Line without trailing newline was not executed");

	/* An empty string is a valid no-op. */
	shell_backend_dummy_clear_output(sh);
	zassert_ok(shell_inject_cmd(sh, ""), "Empty injection failed");
}

ZTEST(shell_inject, test_too_long_line_rejected)
{
	const struct shell *sh = shell_backend_dummy_get_ptr();
	char cmd[CONFIG_SHELL_CMD_BUFF_SIZE + 8];
	const char *buf;
	size_t size;

	zassert_true(wait_ready(sh), "Shell is not ready");
	shell_backend_dummy_clear_output(sh);

	memset(cmd, 'a', sizeof(cmd) - 1);
	cmd[sizeof(cmd) - 1] = '\0';

	zassert_equal(shell_inject_cmd(sh, cmd), -E2BIG,
		      "Overlong line must be rejected");

	buf = get_output(&size);
	zassert_not_null(buf, "No dummy backend output");
	zassert_is_null(strstr(buf, "aaaa"),
			"Rejected line must not be executed");
}

ZTEST(shell_inject, test_command_context_rejected)
{
	const struct shell *sh = shell_backend_dummy_get_ptr();
	const char *buf;
	size_t size;

	zassert_true(wait_ready(sh), "Shell is not ready");
	shell_backend_dummy_clear_output(sh);

	zassert_ok(shell_inject_cmd(sh, "shell_inject_reenter\n"), "Injection failed");

	buf = get_output(&size);
	zassert_not_null(buf, "No dummy backend output");
	zassert_not_null(strstr(buf, "REENTER_REJECTED"),
			 "Injection from command context was not rejected");
	zassert_is_null(strstr(buf, "INJECT_nested"),
			"Nested injection must not be executed");
}

static struct k_thread inject_thread_a;
static struct k_thread inject_thread_b;
K_THREAD_STACK_DEFINE(inject_stack_a, 1536);
K_THREAD_STACK_DEFINE(inject_stack_b, 1536);
static atomic_t inject_errors;

static void inject_worker(void *p1, void *p2, void *p3)
{
	const struct shell *sh = p2;
	const char *arg = p1;
	char cmd[64];

	ARG_UNUSED(p3);

	for (int i = 0; i < 3; i++) {
		snprintf(cmd, sizeof(cmd), TEST_CMD " %s\n", arg);

		if (shell_inject_cmd(sh, cmd) != 0) {
			atomic_inc(&inject_errors);
		}
	}
}

ZTEST(shell_inject, test_concurrent_injection)
{
	const struct shell *sh = shell_backend_dummy_get_ptr();
	const char *buf;
	size_t size;

	zassert_true(wait_ready(sh), "Shell is not ready");
	shell_backend_dummy_clear_output(sh);
	atomic_set(&inject_errors, 0);

	k_thread_create(&inject_thread_a, inject_stack_a,
			K_THREAD_STACK_SIZEOF(inject_stack_a), inject_worker,
			"alpha", (void *)sh, NULL, K_PRIO_PREEMPT(5), 0, K_NO_WAIT);
	k_thread_create(&inject_thread_b, inject_stack_b,
			K_THREAD_STACK_SIZEOF(inject_stack_b), inject_worker,
			"beta", (void *)sh, NULL, K_PRIO_PREEMPT(5), 0, K_NO_WAIT);

	zassert_ok(k_thread_join(&inject_thread_a, K_SECONDS(5)),
		   "First injection thread is stuck");
	zassert_ok(k_thread_join(&inject_thread_b, K_SECONDS(5)),
		   "Second injection thread is stuck");
	zassert_equal(atomic_get(&inject_errors), 0, "Concurrent injection failed");

	buf = get_output(&size);
	zassert_not_null(buf, "No dummy backend output");
	zassert_equal(count_occurrences(buf, "INJECT_alpha"), 3,
		      "Unexpected number of alpha commands");
	zassert_equal(count_occurrences(buf, "INJECT_beta"), 3,
		      "Unexpected number of beta commands");
}

static struct k_thread bypass_inject_thread;
K_THREAD_STACK_DEFINE(bypass_inject_stack, 1536);
static atomic_t bypass_inject_result;

static void inject_bypass_cb(const struct shell *sh, uint8_t *data, size_t len,
			     void *user_data)
{
	ARG_UNUSED(sh);
	ARG_UNUSED(data);
	ARG_UNUSED(len);
	ARG_UNUSED(user_data);
}

static void bypass_inject_worker(void *p1, void *p2, void *p3)
{
	const struct shell *sh = p2;
	int err;

	ARG_UNUSED(p1);
	ARG_UNUSED(p3);

	err = shell_inject_cmd(sh, TEST_CMD " bypass\n");
	atomic_set(&bypass_inject_result, err);
}

ZTEST(shell_inject, test_bypass_defers_injection)
{
	const struct shell *sh = shell_backend_dummy_get_ptr();
	const char *buf;
	size_t size;

	zassert_true(wait_ready(sh), "Shell is not ready");
	shell_backend_dummy_clear_output(sh);
	atomic_set(&bypass_inject_result, -1);

	shell_set_bypass(sh, inject_bypass_cb, NULL);

	k_thread_create(&bypass_inject_thread, bypass_inject_stack,
			K_THREAD_STACK_SIZEOF(bypass_inject_stack),
			bypass_inject_worker, NULL, (void *)sh, NULL,
			K_PRIO_PREEMPT(5), 0, K_NO_WAIT);

	k_sleep(K_MSEC(200));
	zassert_equal(atomic_get(&bypass_inject_result), -1,
		      "Injection must wait until bypass ends");

	shell_set_bypass(sh, NULL, NULL);

	zassert_ok(k_thread_join(&bypass_inject_thread, K_SECONDS(5)),
		   "Injection thread is stuck");
	zassert_equal(atomic_get(&bypass_inject_result), 0,
		      "Injection failed after bypass ended");

	buf = get_output(&size);
	zassert_not_null(buf, "No dummy backend output");
	zassert_not_null(strstr(buf, "INJECT_bypass"),
			 "Deferred injection was not executed");
}

ZTEST_SUITE(shell_inject, NULL, NULL, NULL, NULL, NULL);
