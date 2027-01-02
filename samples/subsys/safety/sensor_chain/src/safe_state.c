/*
 * Copyright (c) 2026 Aerlync Labs Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/safety/self_test.h>
#include <zephyr/sys/atomic.h>

#include "sample_common.h"

LOG_MODULE_REGISTER(sample_safe_state, LOG_LEVEL_INF);

static atomic_t fault_flag;

bool sample_fault_latched(void)
{
	return atomic_get(&fault_flag) != 0;
}

static void on_completion(const struct self_test_context *ctx,
			  const struct self_test_result_record *rec)
{
	if (rec->result != SELF_TEST_RESULT_FAIL) {
		return;
	}

	atomic_set(&fault_flag, 1);

	/* At the first two levels the flag above is all we get. */
	if (self_test_can_log(ctx->init_level)) {
		LOG_ERR("test '%s' failed with %d after %u us", ctx->test->name, rec->error_code,
			rec->duration_us);
	}
}

SELF_TEST_COMPLETION_HOOK_DEFINE(sample_fault_hook, on_completion);

static enum self_test_action configured_action(void)
{
	if (IS_ENABLED(CONFIG_SAMPLE_SAFE_STATE_ACTION_RESET)) {
		return SELF_TEST_ACTION_RESET;
	}

	if (IS_ENABLED(CONFIG_SAMPLE_SAFE_STATE_ACTION_HALT)) {
		return SELF_TEST_ACTION_HALT;
	}

	return SELF_TEST_ACTION_CONTINUE;
}

static const char *action_name(enum self_test_action action)
{
	switch (action) {
	case SELF_TEST_ACTION_RESET:
		return "RESET";
	case SELF_TEST_ACTION_CONTINUE:
		return "CONTINUE";
	default:
		return "HALT";
	}
}

enum self_test_action self_test_safe_state(const struct self_test_context *ctx,
					   const struct self_test_result_record *rec)
{
	enum self_test_action action = configured_action();

	ARG_UNUSED(rec);

	/* First, because it needs no driver and works at every level. */
	sample_safe_output_set();

	/*
	 * What the board actually does is not decided here alone. With
	 * CONFIG_SELF_TEST_STRICT_CRITICAL set the subsystem refuses a
	 * CONTINUE and halts instead, so the same source produces two
	 * behaviours from configuration alone.
	 */
	if (self_test_can_log(ctx->init_level)) {
		LOG_ERR("safe state reached for '%s', returning %s", ctx->test->name,
			action_name(action));
	}

	return action;
}
