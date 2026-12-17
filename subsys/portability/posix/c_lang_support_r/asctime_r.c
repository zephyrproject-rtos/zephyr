/*
 * Copyright (c) 2024 Meta Platforms
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#undef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L /* for asctime_r() */

#include <time.h>

#include "time_impl.h"

char *asctime_r(const struct tm *tp, char *buf)
{
	return z_asctime_impl(tp, buf);
}
