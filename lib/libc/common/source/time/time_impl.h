/*
 * Copyright The Zephyr Project Contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_LIB_LIBC_COMMON_SOURCE_TIME_TIME_IMPL_H_
#define ZEPHYR_LIB_LIBC_COMMON_SOURCE_TIME_TIME_IMPL_H_

#include <time.h>

#include <zephyr/toolchain.h>

/*
 * Implementations shared by the ISO C and POSIX time functions. They live in the common C library
 * to avoid duplicating code, to keep POSIX layered on ISO C (the POSIX functions wrap them, ISO C
 * does not depend on POSIX), and so that the ISO C functions work whether POSIX is in-tree or a
 * module.
 */
char *z_asctime_impl(const struct tm *tp, char *buf);
char *z_ctime_impl(const time_t *clock, char *buf);
struct tm *z_gmtime_impl(const time_t *ZRESTRICT timep, struct tm *ZRESTRICT result);
struct tm *z_localtime_impl(const time_t *timer, struct tm *result);

#endif /* ZEPHYR_LIB_LIBC_COMMON_SOURCE_TIME_TIME_IMPL_H_ */
