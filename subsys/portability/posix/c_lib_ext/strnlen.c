/*
 * Copyright (c) 2021 Synopsys.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef __STDC_WANT_LIB_EXT1__
#define __STDC_WANT_LIB_EXT1__ 1 /* for strnlen_s() */
#endif

#include <string.h>

size_t strnlen(const char *s, size_t maxlen)
{
	return strnlen_s(s, maxlen);
}
