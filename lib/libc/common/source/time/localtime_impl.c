/*
 * Copyright (c) 2024 Meta Platforms
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <time.h>

#include "time_impl.h"

struct tm *z_localtime_impl(const time_t *timer, struct tm *result)
{
	return z_gmtime_impl(timer, result);
}
