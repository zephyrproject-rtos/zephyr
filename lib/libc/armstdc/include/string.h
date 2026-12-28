/*
 * Copyright (c) 2023 Intel
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_LIB_LIBC_ARMSTDC_INCLUDE_STRING_H_
#define ZEPHYR_LIB_LIBC_ARMSTDC_INCLUDE_STRING_H_

#include <stddef.h>
#include <zephyr/toolchain.h>

#include_next <string.h>

#ifdef __cplusplus
extern "C" {
#endif

extern size_t strnlen(const char *s, size_t maxlen);
#if defined(__STDC_WANT_LIB_EXT1__) && (__STDC_WANT_LIB_EXT1__ == 1)
extern size_t strnlen_s(const char *s, size_t maxsize);
#endif

#ifdef __cplusplus
}
#endif

#endif  /* ZEPHYR_LIB_LIBC_ARMSTDC_INCLUDE_STRING_H_ */
