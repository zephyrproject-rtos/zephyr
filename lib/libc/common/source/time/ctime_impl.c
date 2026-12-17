/*
 * Copyright (c) 2024 Meta Platforms
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <time.h>

#include "time_impl.h"

/**
 * `ctime()` is equivalent to `asctime(localtime(clock))`
 * See: https://pubs.opengroup.org/onlinepubs/009695399/functions/ctime.html
 */
char *z_ctime_impl(const time_t *clock, char *buf)
{
	struct tm tmp;

	return z_asctime_impl(z_localtime_impl(clock, &tmp), buf);
}
