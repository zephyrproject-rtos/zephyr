/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Xiaomi Corporation
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <ucontext.h>

#include "posix_guest_stack.h"

#if !defined(__linux__) || !defined(__x86_64__) || !defined(__GLIBC__)
#error "The POSIX guest stack backend requires x86-64 Linux with glibc"
#endif

struct stack_bridge {
	ucontext_t guest;
	ucontext_t host;
	void (*entry)(void *arg);
	void *entry_arg;
	void (*host_call)(void *arg);
	void *host_arg;
	int saved_errno;
};

/* Zephyr can publish the next thread before the current pthread yields. */
static _Thread_local struct stack_bridge *active_bridge;

static void switch_context(ucontext_t *from, ucontext_t *to)
{
	if (swapcontext(from, to) != 0) {
		perror("swapcontext");
		abort();
	}
}

static void enter_guest(void)
{
	struct stack_bridge *bridge = active_bridge;

	bridge->entry(bridge->entry_arg);
}

void posix_run_on_guest_stack(void *stack, size_t size, void (*entry)(void *entry_arg),
			     void *arg)
{
	struct stack_bridge bridge = {
		.entry = entry,
		.entry_arg = arg,
		.saved_errno = errno,
	};

	if (getcontext(&bridge.guest) != 0) {
		perror("getcontext");
		abort();
	}

	bridge.guest.uc_stack.ss_sp = stack;
	bridge.guest.uc_stack.ss_size = size;
	bridge.guest.uc_stack.ss_flags = 0;
	bridge.guest.uc_link = &bridge.host;
	makecontext(&bridge.guest, enter_guest, 0);

	for (;;) {
		active_bridge = &bridge;
		switch_context(&bridge.host, &bridge.guest);
		active_bridge = NULL;

		if (bridge.host_call == NULL) {
			return;
		}

		errno = bridge.saved_errno;
		bridge.host_call(bridge.host_arg);
		bridge.saved_errno = errno;
		bridge.host_call = NULL;
	}
}

void posix_call_on_host_stack(void (*function)(void *function_arg), void *arg)
{
	struct stack_bridge *bridge = active_bridge;

	if (bridge == NULL) {
		function(arg);
		return;
	}

	bridge->host_call = function;
	bridge->host_arg = arg;
	bridge->saved_errno = errno;
	switch_context(&bridge->guest, &bridge->host);
	errno = bridge->saved_errno;
}
