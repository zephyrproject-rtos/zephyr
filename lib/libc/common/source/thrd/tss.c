/*
 * Copyright (c) 2023, Meta
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <threads.h>

#include <zephyr/kernel.h>

int tss_create(tss_t *key, tss_dtor_t destructor)
{
	switch (k_thread_key_create((void **)key, (k_thread_key_destructor_t)destructor)) {
	case 0:
		return thrd_success;
	case -ENOMEM:
		return thrd_nomem;
	default:
		return thrd_error;
	}
}

void *tss_get(tss_t key)
{
	void *value = NULL;

	if (k_thread_getspecific(key, &value) == 0) {
		return value;
	}

	return NULL;
}

int tss_set(tss_t key, void *val)
{
	switch (k_thread_setspecific(key, val)) {
	case 0:
		return thrd_success;
	case -ENOMEM:
		return thrd_nomem;
	default:
		return thrd_error;
	}
}

void tss_delete(tss_t key)
{
	(void)k_thread_key_delete(key);
}
