/*
 * Copyright (c) 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef TESTS_SUBSYS_DFU_NXP_SB_TEST_BOOT_H_
#define TESTS_SUBSYS_DFU_NXP_SB_TEST_BOOT_H_

#include <stdbool.h>

#include "nxp_sb_boot.h"

/** Forget any request, result and injected error. */
void test_boot_reset(void);

/** True when an update request is stored. Copies it to @p req when not NULL. */
bool test_boot_committed(struct nxp_sb_boot_req *req);

/** Result the boot loader "left behind" for the stored request. */
void test_boot_set_result(enum nxp_sb_result result);

/** Make the backend functions fail with the given errno values (0 = succeed). */
void test_boot_fail(int commit_rc, int get_result_rc, int cancel_rc);

/** Number of times nxp_sb_boot_cancel() was called. */
unsigned int test_boot_cancel_calls(void);

#endif /* TESTS_SUBSYS_DFU_NXP_SB_TEST_BOOT_H_ */
