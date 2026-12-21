/* SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdlib.h>
#include <string.h>

#include <zephyr/ztest.h>

#include "fail_test.hpp"

void fail_test_after_impl(void) {}

void fail_test_teardown_impl(void) {}

static void *fail_setup(void)
{
	zassert_true(false, nullptr);

	return nullptr;
}

static void unexpected_after(void *)
{
	exit(2);
}

static void unexpected_rule(const struct ztest_unit_test *test, void *)
{
	if (strcmp(test->test_suite_name, "fail_setup") == 0) {
		exit(3);
	}
}

ZTEST_RULE(fail_setup_rule, unexpected_rule, unexpected_rule);

ZTEST_SUITE(fail_setup, nullptr, fail_setup, nullptr, unexpected_after, nullptr);

ZTEST(fail_setup, test_not_run) {}
