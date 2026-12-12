/*
 * Copyright © 2021, Keith Packard <keithp@keithp.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "picolibc-hooks.h"

#if !defined(CONFIG_LIBC_ERRNO)

/*
 * Picolibc needs to be able to declare this itself so that the library
 * doesn't end up needing zephyr header files. That means using a regular
 * function instead of an inline.
 */
int *z_errno_wrap(void)
{
	return z_errno();
}

#elif defined(__PICOLIBC_ERRNO_FUNCTION)

/*
 * A picolibc built without thread-local storage support redirects errno to
 * z_errno_wrap(), because the library has no errno storage of its own. Such
 * a toolchain can still be used with CONFIG_LIBC_ERRNO when Zephyr provides
 * thread-local storage itself, so keep providing the accessor and back it
 * with Zephyr's thread-local storage.
 *
 * z_errno() cannot be used here: with CONFIG_LIBC_ERRNO it returns &errno,
 * which expands back to z_errno_wrap().
 */
static Z_THREAD_LOCAL int z_errno_wrap_value;

int *z_errno_wrap(void)
{
	return &z_errno_wrap_value;
}

#endif
