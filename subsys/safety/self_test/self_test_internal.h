/*
 * Copyright (c) 2026 Aerlync Labs Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Self-Test subsystem internals, shared with its test suite only
 */

#ifndef ZEPHYR_SUBSYS_SAFETY_SELF_TEST_SELF_TEST_INTERNAL_H_
#define ZEPHYR_SUBSYS_SAFETY_SELF_TEST_SELF_TEST_INTERNAL_H_

#include <stdint.h>

#include <zephyr/safety/self_test.h>

/* States of the failure record. Discard every other value */
#define Z_SELF_TEST_RECORD_NONE 0U
#define Z_SELF_TEST_RECORD_FAILED 0x5e1f7e57U
#define Z_SELF_TEST_RECORD_RUNNING (~Z_SELF_TEST_RECORD_FAILED)

/* Details of the last failed critical test. It is kept in RAM that start-up does not clear. */
struct z_self_test_failure_record {
	uint32_t state;
	const struct self_test *test;
	int error_code;
};

extern struct z_self_test_failure_record z_self_test_failure;

/*
 * Run every test of a level that has SELF_TEST_FLAG_BOOT_OK flag set.
 * Destructive tests are not skipped during start-up.
 */
void z_self_test_run_level(enum self_test_init_level level);

#endif /* ZEPHYR_SUBSYS_SAFETY_SELF_TEST_SELF_TEST_INTERNAL_H_ */
