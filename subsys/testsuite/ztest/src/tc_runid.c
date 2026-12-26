/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/toolchain.h>
#include <zephyr/ztest.h>

void tc_print_runid(void)
{
#ifdef TC_RUNID
	PRINT_DATA("RunID: " STRINGIFY(TC_RUNID) "\n");
#endif
}

void tc_print_runid_start(void)
{
#ifdef TC_RUNID
	PRINT_DATA("RunID started: " STRINGIFY(TC_RUNID) "\n");
#endif
}
