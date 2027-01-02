/*
 * Copyright (c) 2026 Dhruv Menon <dhruvmenon1104@gmail.com>
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* RAM ITS store with read and write failure injection */

#include <string.h>
#include <zephyr/secure_storage/its/store.h>
#include <zephyr/sys/util.h>

#include "its_store.h"

/* Callers hold llext_lock, so no locking here */
static struct {
	secure_storage_its_uid_t uid;
	size_t data_length;
	uint8_t data[SECURE_STORAGE_ITS_TRANSFORM_MAX_STORED_DATA_SIZE];
	bool used;
} entries[16];

static bool fail_reads;
static bool fail_writes;

void its_store_fail_reads(bool fail)
{
	fail_reads = fail;
}

void its_store_fail_writes(bool fail)
{
	fail_writes = fail;
}

static size_t find(secure_storage_its_uid_t uid, bool free_ok)
{
	size_t free_slot = ARRAY_SIZE(entries);

	for (size_t i = 0; i < ARRAY_SIZE(entries); i++) {
		if (!entries[i].used) {
			free_slot = i;
		} else if (memcmp(&uid, &entries[i].uid, sizeof(uid)) == 0) {
			return i;
		}
	}

	return free_ok ? free_slot : ARRAY_SIZE(entries);
}

psa_status_t secure_storage_its_store_set(secure_storage_its_uid_t uid, size_t data_length,
					  const void *data)
{
	size_t i = find(uid, true);

	if (fail_writes) {
		return PSA_ERROR_STORAGE_FAILURE;
	}

	if (i == ARRAY_SIZE(entries) || data_length > sizeof(entries[i].data)) {
		return PSA_ERROR_INSUFFICIENT_STORAGE;
	}

	entries[i].uid = uid;
	entries[i].used = true;
	entries[i].data_length = data_length;
	memcpy(entries[i].data, data, data_length);

	return PSA_SUCCESS;
}

psa_status_t secure_storage_its_store_get(secure_storage_its_uid_t uid, size_t data_size,
					  void *data, size_t *data_length)
{
	size_t i = find(uid, false);

	if (fail_reads) {
		return PSA_ERROR_STORAGE_FAILURE;
	}

	if (i == ARRAY_SIZE(entries)) {
		return PSA_ERROR_DOES_NOT_EXIST;
	}

	*data_length = MIN(data_size, entries[i].data_length);
	memcpy(data, entries[i].data, *data_length);

	return PSA_SUCCESS;
}

psa_status_t secure_storage_its_store_remove(secure_storage_its_uid_t uid)
{
	size_t i = find(uid, false);

	if (i == ARRAY_SIZE(entries)) {
		return PSA_ERROR_DOES_NOT_EXIST;
	}

	entries[i].used = false;

	return PSA_SUCCESS;
}
