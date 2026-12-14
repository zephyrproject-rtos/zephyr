/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/* Access to the storage of the objects managers can change. */

#include <errno.h>

#include <zephyr/net/snmp.h>
#include <zephyr/sys/atomic.h>

#include "snmp_storage.h"

#if defined(CONFIG_SNMP_STORAGE_RAM)
/* The agent's storage in RAM, snmp_storage_ram.c. */
extern const struct snmp_storage snmp_storage_ram;

#define DEFAULT_STORAGE ((void *)&snmp_storage_ram)
#else
#define DEFAULT_STORAGE NULL
#endif

/* An atomic pointer: the storage is replaced with the agent stopped, but the
 * application's setters use it from any thread.
 */
static atomic_ptr_t storage = ATOMIC_PTR_INIT(DEFAULT_STORAGE);

void snmp_storage_set(const struct snmp_storage *s)
{
	(void)atomic_ptr_set(&storage, (s != NULL) ? (void *)s : DEFAULT_STORAGE);
}

int snmp_storage_load(enum snmp_storage_item item, void *buf, size_t size)
{
	const struct snmp_storage *s = atomic_ptr_get(&storage);
	int ret;

	if (s == NULL) {
		return -ENOENT;
	}

	ret = s->load(item, buf, size);

	return (ret > (int)size) ? -EMSGSIZE : ret;
}

int snmp_storage_store(enum snmp_storage_item item, const void *data, size_t len)
{
	const struct snmp_storage *s = atomic_ptr_get(&storage);

	if (s == NULL) {
		return -ENOENT;
	}

	return s->store(item, data, len);
}
