/*
 * Copyright (c) 2016 Wind River Systems, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * @file
 * @brief Basic C++ destructor module for globals
 *
 */

#include <zephyr/toolchain.h>

__weak void *__dso_handle;

#if !defined(CONFIG_ARCH_POSIX) || defined(CONFIG_NATIVE_LIBRARY)
/*
 * For the POSIX architecture we do not define an empty __cxa_atexit() as it otherwise
 * would override its host libC counterpart. And this would both disable the atexit()
 * hooks, and prevent possible test code global destructors from being registered.
 *
 * We make an exception for a native library: in that case, symbols starting with _ are
 * localized before the runner links it, so the empty __cxa_atexit() only applies to the
 * Zephyr image. Otherwise, the image's global destructors would run after Zephyr threads
 * have been stopped.
 */

/**
 * @brief Register destructor for a global object
 *
 * @param destructor the global object destructor function
 * @param objptr global object pointer
 * @param dso Dynamic Shared Object handle for shared libraries
 *
 * Function does nothing at the moment, assuming the global objects
 * do not need to be deleted
 *
 * @retval 0 on success.
 */
int __cxa_atexit(void (*destructor)(void *obj), void *objptr, void *dso)
{
	ARG_UNUSED(destructor);
	ARG_UNUSED(objptr);
	ARG_UNUSED(dso);
	return 0;
}
#endif
