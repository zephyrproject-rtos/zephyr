/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_LIB_LIBC_COMMON_INCLUDE_MACHINE__THREADS_H_
#define ZEPHYR_LIB_LIBC_COMMON_INCLUDE_MACHINE__THREADS_H_

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/condvar.h>
#include <zephyr/sys/mutex.h>
#include <zephyr/sys/thread_once.h>

#define ONCE_FLAG_INIT {0}

typedef struct sys_condvar cnd_t;
typedef struct sys_mutex mtx_t;
typedef struct k_thread *thrd_t;
typedef void *tss_t;
typedef sys_thread_once_t once_flag;

#ifdef __cplusplus
}
#endif

#endif /* ZEPHYR_LIB_LIBC_COMMON_INCLUDE_MACHINE__THREADS_H_ */
