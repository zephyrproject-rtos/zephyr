/*
 * Copyright (c) 2024 Meta Platforms
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <time.h>

#include "time_impl.h"

#define DATE_STRING_BUF_SZ 26U

char *ctime(const time_t *clock)
{
	static char buf[DATE_STRING_BUF_SZ];

	return z_ctime_impl(clock, buf);
}
