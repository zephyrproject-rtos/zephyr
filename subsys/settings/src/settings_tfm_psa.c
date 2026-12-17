/*
 * Copyright (c) 2019 Laczen
 * Copyright (c) 2019 Nordic Semiconductor ASA
 * Copyright (c) 2025-2026 Analog Devices, Inc.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef __STDC_WANT_LIB_EXT1__
#define __STDC_WANT_LIB_EXT1__ 1 /* for strnlen_s() */
#endif

#include <config_tfm.h>
#include <zephyr/settings/settings.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

/* TF-M config file containing ITS_MAX_ASSET_SIZE */
#include <config_base.h>

#include "settings_tfm_psa_priv.h"

LOG_MODULE_DECLARE(settings, CONFIG_SETTINGS_LOG_LEVEL);

K_MUTEX_DEFINE(worker_mutex);
static struct k_work_delayable worker;

static struct setting_entry entries[CONFIG_SETTINGS_TFM_PSA_NUM_ENTRIES];
static int entries_count;

static int settings_psa_load(struct settings_store *cs, const struct settings_load_arg *arg);
static int settings_psa_save(struct settings_store *cs, const char *name, const char *value,
			     size_t val_len);

static const struct settings_store_itf settings_psa_itf = {
	.csi_load = settings_psa_load,
	.csi_save = settings_psa_save,
};

static struct settings_store default_settings_psa = {.cs_itf = &settings_psa_itf};

#if defined(CONFIG_SETTINGS_TFM_PSA_BACKEND_PS)
#include <psa/protected_storage.h>
#include <zephyr/psa/ps_ids.h>

#define SETTINGS_PSA_MAX_ASSET_SIZE PS_MAX_ASSET_SIZE
#define SETTINGS_PSA_UID_RANGE_BEGIN ZEPHYR_PSA_SETTINGS_TFM_PS_UID_RANGE_BEGIN
#define SETTINGS_PSA_UID_RANGE_SIZE ZEPHYR_PSA_SETTINGS_TFM_PS_UID_RANGE_SIZE
#define SETTINGS_PSA_SET psa_ps_set
#define SETTINGS_PSA_GET psa_ps_get

#elif defined(CONFIG_SETTINGS_TFM_PSA_BACKEND_ITS)
#include <psa/internal_trusted_storage.h>
#include <zephyr/psa/its_ids.h>

#define SETTINGS_PSA_MAX_ASSET_SIZE ITS_MAX_ASSET_SIZE
#define SETTINGS_PSA_UID_RANGE_BEGIN ZEPHYR_PSA_SETTINGS_TFM_ITS_UID_RANGE_BEGIN
#define SETTINGS_PSA_UID_RANGE_SIZE ZEPHYR_PSA_SETTINGS_TFM_ITS_UID_RANGE_SIZE
#define SETTINGS_PSA_SET psa_its_set
#define SETTINGS_PSA_GET psa_its_get

#else
#error "No PSA backend selected"
#endif /* CONFIG_SETTINGS_TFM_PSA_BACKEND */

struct chunk_work_data {
	const uint8_t *data_ptr;
	size_t remaining;
	psa_storage_uid_t uid;
	struct k_work_delayable dwork;
};

static struct chunk_work_data chunk_worker_data;

/* Ensure Key configured max size does not exceed reserved Key range */
BUILD_ASSERT((sizeof(entries) - 1) / SETTINGS_PSA_MAX_ASSET_SIZE <
	     SETTINGS_PSA_UID_RANGE_SIZE,
	     "entries array exceeds reserved PSA storage UID range");

static void store_chunk_fn(struct k_work *work)
{
	struct k_work_delayable *delayable = k_work_delayable_from_work(work);
	struct chunk_work_data *data = CONTAINER_OF(delayable, struct chunk_work_data, dwork);
	psa_status_t status;
	size_t write_size;

	write_size = MIN(data->remaining, SETTINGS_PSA_MAX_ASSET_SIZE);
	status = SETTINGS_PSA_SET(data->uid, write_size, data->data_ptr, PSA_STORAGE_FLAG_NONE);
	if (status != PSA_SUCCESS) {
		LOG_ERR("Error storing %zu bytes of metadata! Bytes Remaining: %zu, status: "
			"%d",
			write_size, data->remaining, status);
		return;
	}

	data->data_ptr += write_size;
	data->remaining -= write_size;
	data->uid++;

	if (data->remaining > 0) {
		k_work_schedule(&chunk_worker_data.dwork,
				K_MSEC(CONFIG_SETTINGS_TFM_PSA_CHUNK_DELAY_MS));
	} else {
		LOG_DBG("PSA entries stored successfully - bytes_saved: %zu num_entries: %d "
			"max_uid: %lld",
			sizeof(entries), entries_count, data->uid);
	}
}

static void store_entries(struct k_work *work)
{
	ARG_UNUSED(work);

	chunk_worker_data.uid = SETTINGS_PSA_UID_RANGE_BEGIN;
	chunk_worker_data.remaining = sizeof(entries);
	chunk_worker_data.data_ptr = (const uint8_t *)&entries;

	k_work_reschedule(&chunk_worker_data.dwork, K_NO_WAIT);
}

static int store_entries_sync(void)
{
	psa_status_t status;
	psa_storage_uid_t uid = SETTINGS_PSA_UID_RANGE_BEGIN;
	size_t remaining = sizeof(entries);
	size_t write_size;
	const uint8_t *data_ptr = (const uint8_t *)&entries;

	while (remaining > 0) {
		write_size = MIN(remaining, SETTINGS_PSA_MAX_ASSET_SIZE);
		status = SETTINGS_PSA_SET(uid, write_size, data_ptr, PSA_STORAGE_FLAG_NONE);
		if (status) {
			LOG_ERR("Error storing %zu bytes of metadata! Bytes Remaining: %zu, "
				"status: %d",
				write_size, remaining, status);
			return status;
		}

		data_ptr += write_size;
		remaining -= write_size;
		uid++;
	}

	LOG_DBG("PSA entries stored successfully - bytes_saved: %zu num_entries: %d max_uid: %lld",
		sizeof(entries), entries_count, uid);

	return 0;
}

static int load_entries(void)
{
	psa_status_t status;
	size_t bytes_read;
	psa_storage_uid_t uid = SETTINGS_PSA_UID_RANGE_BEGIN;
	size_t read_size = SETTINGS_PSA_MAX_ASSET_SIZE;
	size_t remaining = sizeof(entries);
	uint8_t *data_ptr = (uint8_t *)&entries;
	int i;

	/*
	 * Each storage UID is treated like a sector. Data is written to each KV pair until
	 * that data field is full, before incrementing the UID. This is done to minimize the
	 * number of allocated UIDs and to allocate bytes in the most efficient way.
	 */
	while (remaining > 0) {
		if (remaining < SETTINGS_PSA_MAX_ASSET_SIZE) {
			read_size = remaining;
		}

		status = SETTINGS_PSA_GET(uid, 0, read_size, data_ptr, &bytes_read);
		if (status) {
			return status;
		}

		data_ptr += bytes_read;
		remaining -= bytes_read;
		uid++;
	}

	for (i = 0; i < CONFIG_SETTINGS_TFM_PSA_NUM_ENTRIES; i++) {
		if (strnlen_s(entries[i].name, SETTINGS_MAX_NAME_LEN) != 0) {
			entries_count++;
		}
	}

	LOG_DBG("PSA storage entries restored successfully - bytes_loaded: %d, num_entries: %d",
		sizeof(entries), entries_count);

	return 0;
}

/* void *back_end is the index of the entry in metadata entries struct */
static ssize_t settings_psa_read_fn(void *back_end, void *data, size_t len)
{
	int index = *(int *)back_end;

	LOG_DBG("reading index: %d", index);

	if (index < 0 || index >= CONFIG_SETTINGS_TFM_PSA_NUM_ENTRIES) {
		LOG_ERR("Invalid index %d in metadata", index);
		return 0;
	}

	memcpy(data, entries[index].value, len);

	/*
	 * Callback expects return value of the number of bytes read
	 */
	return entries[index].val_len;
}

static int settings_psa_load(struct settings_store *cs, const struct settings_load_arg *arg)
{
	int i;
	int ret;

	for (i = 0; i < entries_count; i++) {
		if (strnlen_s(entries[i].name, SETTINGS_MAX_NAME_LEN) != 0) {
			/*
			 * Pass the key to the settings handler with it's index as an argument,
			 * to be read during callback function later.
			 */
			ret = settings_call_set_handler(entries[i].name, entries[i].val_len,
							settings_psa_read_fn, (void *)&i,
							arg);
			if (ret) {
				return ret;
			}
		}
	}

	return 0;
}

static int settings_psa_save(struct settings_store *cs, const char *name, const char *value,
			     size_t val_len)
{
	int index;
	bool delete;

	if (entries_count >= CONFIG_SETTINGS_TFM_PSA_NUM_ENTRIES) {
		LOG_ERR("%s: Max settings reached: %d", __func__,
			CONFIG_SETTINGS_TFM_PSA_NUM_ENTRIES);
		return -ENOMEM;
	}

	if (val_len > SETTINGS_MAX_VAL_LEN) {
		LOG_ERR("%s: Invalid settings size - val_len: %d", __func__, val_len);
		return -EINVAL;
	}

	/* Find out if we are doing a delete */
	delete = ((value == NULL) || (val_len == 0));

	/* Lock mutex before manipulating settings array */
	k_mutex_lock(&worker_mutex, K_FOREVER);

	/*
	 * Search metadata to see if entry already exists. Array is compacted, so first blank entry
	 * signals end of settings.
	 */
	for (index = 0; index < CONFIG_SETTINGS_TFM_PSA_NUM_ENTRIES; index++) {
		if (strncmp(entries[index].name, name, SETTINGS_MAX_NAME_LEN) == 0) {
			break;
		} else if (entries[index].val_len == 0) {
			/* Setting already deleted */
			if (delete) {
				LOG_DBG("%s: %s Already deleted!", __func__, name);
				k_mutex_unlock(&worker_mutex);
				return 0;
			}

			/* New setting being entered */
			entries_count++;
			break;
		}
	}

	LOG_DBG("writing index %d: name %s, val_len %d", index, name, val_len);

	if (delete) {
		/* Clear metadata */
		memset(entries[index].name, 0, SETTINGS_MAX_NAME_LEN);
		memset(entries[index].value, 0, SETTINGS_MAX_VAL_LEN);
		entries[index].val_len = 0;

		/* If setting not at end of array, shift entries */
		if (index < entries_count - 1) {
			memcpy(&entries[index], &entries[index + 1],
			       (entries_count - index - 1) * sizeof(struct setting_entry));
			/* Remove duplicate entry at end of array */
			memset(&entries[entries_count - 1], 0, sizeof(struct setting_entry));
		}

		entries_count--;
	} else {
		/* Update metadata */
		strncpy(entries[index].name, name, SETTINGS_MAX_NAME_LEN);
		memcpy(entries[index].value, value, val_len);
		entries[index].val_len = val_len;
	}

	k_mutex_unlock(&worker_mutex);
	k_work_schedule(&worker, K_MSEC(CONFIG_SETTINGS_TFM_PSA_LAZY_PERSIST_DELAY_MS));

	return 0;
}

int settings_backend_init(void)
{
	/* Load settings from storage */
	psa_status_t status = load_entries();

	if (status != PSA_SUCCESS) {
		if (status != PSA_ERROR_DOES_NOT_EXIST) {
			LOG_ERR("Error %s metadata: status %d", "loading", status);
			return -EIO;
		}

		/* If resource does not exist, we need to allocate it */
		status = store_entries_sync();
		if (status != PSA_SUCCESS) {
			LOG_ERR("Error %s metadata: status %d", "storing", status);
			return -EIO;
		}
	}

	settings_dst_register(&default_settings_psa);
	settings_src_register(&default_settings_psa);

	k_work_init_delayable(&chunk_worker_data.dwork, store_chunk_fn);
	k_work_init_delayable(&worker, store_entries);

	return 0;
}
