/*
 * Copyright (c) 2024 Meta Platforms
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#undef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L /* for localtime_r() */

#include <time.h>

#include "time_impl.h"

struct tm *localtime_r(const time_t *timer, struct tm *result)
{
	return z_localtime_impl(timer, result);
}
