/*
 * Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef __STDC_WANT_LIB_EXT1__
#define __STDC_WANT_LIB_EXT1__ 1 /* for strnlen_s() */
#endif

#include <stddef.h>
#include <string.h>

size_t strnlen_s(const char *s, size_t maxsize)
{
	const char *end;

	if (s == NULL) {
		return 0;
	}

	end = memchr(s, '\0', maxsize);

	return (end == NULL) ? maxsize : (size_t)(end - s);
}
