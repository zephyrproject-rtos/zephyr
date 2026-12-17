/*
 * Copyright (c) 2024 Meta Platforms
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <time.h>

struct tm *localtime(const time_t *timer)
{
	return gmtime(timer);
}
