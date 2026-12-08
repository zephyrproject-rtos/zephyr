/*
 * Copyright (c) 2026 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * The unit under test is included so the test can call its static init function, which the
 * unit_testing platform does not run.
 */

#include "rreq.c"

int uut_init(void)
{
	return bt_ras_rreq_init();
}
