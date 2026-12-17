/*
 * Copyright (c) 2024 Meta Platforms
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#undef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L /* for ctime_r() */

#include <time.h>

#include "time_impl.h"

char *ctime_r(const time_t *clock, char *buf)
{
	return z_ctime_impl(clock, buf);
}
