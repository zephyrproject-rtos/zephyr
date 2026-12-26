/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Xiaomi Corporation
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_ARCH_POSIX_INCLUDE_POSIX_GUEST_STACK_H_
#define ZEPHYR_ARCH_POSIX_INCLUDE_POSIX_GUEST_STACK_H_

#include <stddef.h>

void posix_run_on_guest_stack(void *stack, size_t size, void (*entry)(void *entry_arg),
			     void *arg);
void posix_call_on_host_stack(void (*function)(void *function_arg), void *arg);

#endif /* ZEPHYR_ARCH_POSIX_INCLUDE_POSIX_GUEST_STACK_H_ */
