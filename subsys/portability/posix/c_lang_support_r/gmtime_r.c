/*
 * Copyright (c) 2019 Peter Bigot Consulting, LLC
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <time.h>

#include <zephyr/toolchain.h>

#include "time_impl.h"

struct tm *gmtime_r(const time_t *ZRESTRICT timep, struct tm *ZRESTRICT result)
{
	return z_gmtime_impl(timep, result);
}
