/*
 * Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_LIB_LIBC_EXTERNAL_INCLUDE_STRING_H_
#define ZEPHYR_LIB_LIBC_EXTERNAL_INCLUDE_STRING_H_

#include_next <string.h>

#if defined(__STDC_WANT_LIB_EXT1__) && (__STDC_WANT_LIB_EXT1__ == 1) && !defined(__STDC_LIB_EXT1__)

#ifdef __cplusplus
extern "C" {
#endif

size_t strnlen_s(const char *s, size_t maxsize);

#ifdef __cplusplus
}
#endif

#endif

#endif /* ZEPHYR_LIB_LIBC_EXTERNAL_INCLUDE_STRING_H_ */
