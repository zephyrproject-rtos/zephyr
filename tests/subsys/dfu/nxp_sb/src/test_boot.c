/*
 * Copyright (c) 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 * @brief Boot loader backend for the NXP SB tests.
 *
 * Stores the update request in RAM and lets the tests play the part of the
 * boot loader: they set the result it would leave behind and inject errors.
 */

#include <zephyr/kernel.h>

#include <string.h>

#include "nxp_sb_boot.h"
#include "test_boot.h"

static struct {
	bool committed;
	struct nxp_sb_boot_req req;
	enum nxp_sb_result result;
	int commit_rc;
	int get_result_rc;
	int cancel_rc;
	unsigned int cancel_calls;
} boot;

const char *nxp_sb_boot_get_name(void)
{
	return "test boot";
}

int nxp_sb_boot_commit(const struct nxp_sb_boot_req *req)
{
	if (boot.commit_rc != 0) {
		return boot.commit_rc;
	}

	boot.req = *req;
	boot.committed = true;
	boot.result = NXP_SB_RESULT_NONE;

	return 0;
}

int nxp_sb_boot_get_result(enum nxp_sb_result *result)
{
	if (boot.get_result_rc != 0) {
		return boot.get_result_rc;
	}

	*result = boot.result;

	return 0;
}

int nxp_sb_boot_cancel(void)
{
	boot.cancel_calls++;

	if (boot.cancel_rc != 0) {
		return boot.cancel_rc;
	}

	boot.committed = false;
	boot.result = NXP_SB_RESULT_NONE;

	return 0;
}

void test_boot_reset(void)
{
	memset(&boot, 0, sizeof(boot));
}

bool test_boot_committed(struct nxp_sb_boot_req *req)
{
	if (boot.committed && req != NULL) {
		*req = boot.req;
	}

	return boot.committed;
}

void test_boot_set_result(enum nxp_sb_result result)
{
	boot.result = result;
}

void test_boot_fail(int commit_rc, int get_result_rc, int cancel_rc)
{
	boot.commit_rc = commit_rc;
	boot.get_result_rc = get_result_rc;
	boot.cancel_rc = cancel_rc;
}

unsigned int test_boot_cancel_calls(void)
{
	return boot.cancel_calls;
}
