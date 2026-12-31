/*
 * SPDX-FileCopyrightText: Copyright (c) 2026 Xiaomi Corporation
 * SPDX-License-Identifier: Apache-2.0
 */

#include <pthread.h>
#include <stdlib.h>

#include "host.h"

bool probe_pthread_stack(uintptr_t *host_address)
{
	pthread_attr_t attr;
	void *base;
	size_t size;
	volatile uint8_t local[1024];

	local[0] = 1U;
	local[sizeof(local) - 1U] = local[0];
	*host_address = (uintptr_t)&local[0];

	if (pthread_getattr_np(pthread_self(), &attr) != 0) {
		abort();
	}

	if (pthread_attr_getstack(&attr, &base, &size) != 0 ||
	    pthread_attr_destroy(&attr) != 0) {
		abort();
	}

	return *host_address >= (uintptr_t)base && *host_address - (uintptr_t)base < size;
}
