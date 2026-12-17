/*
 * Copyright (c) 2024 Meta Platforms
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <time.h>

#include "time_impl.h"

#define DATE_STRING_BUF_SZ 26U

char *asctime(const struct tm *tp)
{
	static char buf[DATE_STRING_BUF_SZ];

	return z_asctime_impl(tp, buf);
}
