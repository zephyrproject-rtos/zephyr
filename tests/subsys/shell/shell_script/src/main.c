/*
 * Copyright (c) 2026 Picoheart Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/shell/shell.h>
#include <zephyr/shell/shell_dummy.h>
#include <zephyr/ztest.h>

static int script_test_cmd(const struct shell *sh, size_t argc, char **argv)
{
	ARG_UNUSED(argc);

	shell_print(sh, "SCRIPT_%s", argv[1]);

	return 0;
}

SHELL_CMD_ARG_REGISTER(shell_script_test_cmd, NULL,
		       "Command used by the shell script test",
		       script_test_cmd, 2, 0);

#define SCRIPT_TIMEOUT_MS 3000

static bool script_executed(const struct shell *sh, const char **buf, size_t *size)
{
	*buf = shell_backend_dummy_get_output(sh, size);

	return (*buf != NULL) && (strstr(*buf, "SCRIPT_one") != NULL) &&
	       (strstr(*buf, "SCRIPT_two") != NULL);
}

ZTEST(shell_script, test_autorun_on_selected_backend)
{
	const struct shell *sh = shell_backend_dummy_get_ptr();
	const char *buf = NULL;
	size_t size = 0;
	int waited = 0;

	/* The script thread runs after a delay; poll instead of sleeping a
	 * fixed amount of time to keep the test fast and non-flaky.
	 */
	while (!script_executed(sh, &buf, &size) && (waited < SCRIPT_TIMEOUT_MS)) {
		k_sleep(K_MSEC(50));
		waited += 50;
	}

	zassert_not_null(buf, "No dummy backend output");
	zassert_true(size > 0U, "Dummy backend output is empty");

	zassert_not_null(strstr(buf, "shell_script_test_cmd one"),
			 "Command was not echoed before execution");
	zassert_not_null(strstr(buf, "SCRIPT_one"),
			 "First script line was not executed");
	zassert_not_null(strstr(buf, "SCRIPT_two"),
			 "Second script line was not executed");
	zassert_is_null(strstr(buf, "SCRIPT_skipped"),
			"Comment line must not be executed");
}

ZTEST_SUITE(shell_script, NULL, NULL, NULL, NULL, NULL);
