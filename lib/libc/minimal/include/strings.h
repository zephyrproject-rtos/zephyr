/* strings.h */

/*
 * Copyright (c) 2014 Wind River Systems, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_LIB_LIBC_MINIMAL_INCLUDE_STRINGS_H_
#define ZEPHYR_LIB_LIBC_MINIMAL_INCLUDE_STRINGS_H_

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Compare two strings, ignoring case.
 *
 * @param s1 First string.
 * @param s2 Second string.
 *
 * @return An integer less than, equal to or greater than zero if @p s1 is, ignoring case,
 *         less than, equal to or greater than @p s2.
 */
extern int strcasecmp(const char *s1, const char *s2);

/**
 * @brief Compare at most @p n characters of two strings, ignoring case.
 *
 * @param s1 First string.
 * @param s2 Second string.
 * @param n Maximum number of characters to compare.
 *
 * @return An integer less than, equal to or greater than zero if the first @p n characters
 *         of @p s1 are, ignoring case, less than, equal to or greater than those of @p s2.
 */
extern int strncasecmp(const char *s1, const char *s2, size_t n);

#ifdef __cplusplus
}
#endif

#endif  /* ZEPHYR_LIB_LIBC_MINIMAL_INCLUDE_STRINGS_H_ */
