/* Copyright (c) 2024 Nordic Semiconductor
 * SPDX-License-Identifier: Apache-2.0
 */
#include <zephyr/secure_storage/its.h>
#include <zephyr/secure_storage/its/store.h>
#include <zephyr/secure_storage/its/transform.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>
#include <zephyr/toolchain.h>
#include <string.h>

LOG_MODULE_REGISTER(secure_storage_its, CONFIG_SECURE_STORAGE_LOG_LEVEL);

BUILD_ASSERT(1 << SECURE_STORAGE_ITS_CALLER_ID_BIT_SIZE >= SECURE_STORAGE_ITS_CALLER_COUNT);

#ifndef CONFIG_SECURE_STORAGE_64_BIT_UID
BUILD_ASSERT(sizeof(secure_storage_its_uid_t) == 4); /* ITS UIDs are 32-bit */
BUILD_ASSERT(SECURE_STORAGE_ITS_CALLER_ID_BIT_SIZE + SECURE_STORAGE_ITS_UID_BIT_SIZE == 32);
#endif

/* For logging a `secure_storage_its_uid_t`. */
#define UID_FMT           "%u/" PSA_UID_FMT
#define UID_ARGS(its_uid) (its_uid).caller_id, PSA_UID_ARGS((its_uid).uid)

#ifdef CONFIG_SECURE_STORAGE_PS_IMPLEMENTATION_ITS
BUILD_ASSERT(CONFIG_SECURE_STORAGE_PS_MAX_DATA_SIZE <= CONFIG_SECURE_STORAGE_ITS_MAX_DATA_SIZE,
	     "PS entries are stored as ITS ones, which must be able to hold them.");
#endif

static psa_status_t make_its_uid(secure_storage_its_caller_id_t caller_id, psa_storage_uid_t uid,
				 secure_storage_its_uid_t *its_uid)
{
	if (uid == 0) {
		return PSA_ERROR_INVALID_ARGUMENT;
	}

#ifndef CONFIG_SECURE_STORAGE_64_BIT_UID
	/* Check that the UID is not bigger than the maximum defined size. */
	if (uid & GENMASK64(63, SECURE_STORAGE_ITS_UID_BIT_SIZE)) {
		LOG_DBG("UID %u/%#llx cannot be used as it has bits set past "
			"the first " STRINGIFY(SECURE_STORAGE_ITS_UID_BIT_SIZE) " ones.",
			caller_id, (unsigned long long)uid);
		return PSA_ERROR_INVALID_ARGUMENT;
	}
#endif /* !CONFIG_SECURE_STORAGE_64_BIT_UID */

	*its_uid = (secure_storage_its_uid_t){.caller_id = caller_id, .uid = uid};
	return PSA_SUCCESS;
}

static void log_failed_operation(const char *operation, const char *preposition, psa_status_t ret)
{
	LOG_ERR("Failed to %s data %s storage. (%d)", operation, preposition, ret);
}

static psa_status_t get_stored_data(
		secure_storage_its_uid_t uid,
		uint8_t stored_data[static SECURE_STORAGE_ITS_TRANSFORM_MAX_STORED_DATA_SIZE],
		size_t *stored_data_len)
{
	psa_status_t ret;

	ret = secure_storage_its_store_get(uid, SECURE_STORAGE_ITS_TRANSFORM_MAX_STORED_DATA_SIZE,
					   stored_data, stored_data_len);
	if (ret != PSA_SUCCESS) {
		if (ret != PSA_ERROR_DOES_NOT_EXIST) {
			log_failed_operation("retrieve", "from", ret);
		}
	}
	return ret;
}

static psa_status_t transform_stored_data(
		secure_storage_its_uid_t uid, size_t stored_data_len,
		const uint8_t stored_data[static SECURE_STORAGE_ITS_TRANSFORM_MAX_STORED_DATA_SIZE],
		size_t data_size, void *data, size_t *data_len,
		psa_storage_create_flags_t *create_flags)
{
	psa_status_t ret;

	ret = secure_storage_its_transform_from_store(uid, stored_data_len, stored_data,
						      data_size, data, data_len, create_flags);
	if (ret != PSA_SUCCESS) {
		log_failed_operation("transform", "from", ret);
		/* Not listed for the ITS API by the PSA specification, which assumes storage
		 * that is protected by hardware. Passed on because that isn't the case here.
		 */
		if (ret == PSA_ERROR_INVALID_SIGNATURE || ret == PSA_ERROR_DATA_CORRUPT) {
			return ret;
		}
		return PSA_ERROR_GENERIC_ERROR;
	}
	return PSA_SUCCESS;
}

static psa_status_t get_entry(secure_storage_its_uid_t uid, size_t data_size, uint8_t *data,
			      size_t *data_len, psa_storage_create_flags_t *create_flags)
{
	psa_status_t ret;
	uint8_t stored_data[SECURE_STORAGE_ITS_TRANSFORM_MAX_STORED_DATA_SIZE];
	size_t stored_data_len;

	ret = get_stored_data(uid, stored_data, &stored_data_len);
	if (ret != PSA_SUCCESS) {
		return ret;
	}

	return transform_stored_data(uid, stored_data_len, stored_data, data_size, data, data_len,
				     create_flags);
}

static bool keep_stored_entry(secure_storage_its_uid_t uid, size_t data_length, const void *p_data,
			      psa_storage_create_flags_t create_flags, psa_status_t *ret)
{
	psa_storage_create_flags_t existing_create_flags;
	uint8_t existing_data[CONFIG_SECURE_STORAGE_ITS_MAX_DATA_SIZE];
	size_t existing_data_len;
	bool keep = false;

	*ret = get_entry(uid, sizeof(existing_data), existing_data, &existing_data_len,
			 &existing_create_flags);
	if (*ret != PSA_SUCCESS) {
		if (*ret == PSA_ERROR_DOES_NOT_EXIST) {
			return false;
		}
		if (*ret == PSA_ERROR_INVALID_SIGNATURE || *ret == PSA_ERROR_DATA_CORRUPT) {
			LOG_WRN("%s entry " UID_FMT " that is corrupt. (%d)",
				"Overwriting", UID_ARGS(uid), *ret);
			return false;
		}
		return true;
	}
	if (existing_create_flags & PSA_STORAGE_FLAG_WRITE_ONCE) {
		*ret = PSA_ERROR_NOT_PERMITTED;
		keep = true;
	} else if (existing_data_len == data_length && existing_create_flags == create_flags
		 && !memcmp(existing_data, p_data, data_length)) {
		LOG_DBG("Not writing entry " UID_FMT " to storage because its stored data"
			" (of length %zu) is identical.", UID_ARGS(uid), data_length);
		*ret = PSA_SUCCESS;
		keep = true;
	}
	secure_storage_zeroize(existing_data, existing_data_len);
	return keep;
}

static psa_status_t store_entry(secure_storage_its_uid_t uid, size_t data_length,
				const void *p_data, psa_storage_create_flags_t create_flags)
{
	psa_status_t ret;
	uint8_t stored_data[SECURE_STORAGE_ITS_TRANSFORM_MAX_STORED_DATA_SIZE];
	size_t stored_data_len;

	ret = secure_storage_its_transform_to_store(uid, data_length, p_data, create_flags,
						    stored_data, &stored_data_len);
	if (ret != PSA_SUCCESS) {
		log_failed_operation("transform", "for", ret);
		return PSA_ERROR_GENERIC_ERROR;
	}

	ret = secure_storage_its_store_set(uid, stored_data_len, stored_data);
	if (ret != PSA_SUCCESS) {
		log_failed_operation("write", "to", ret);
	}
	return ret;
}

static psa_status_t its_set(secure_storage_its_caller_id_t caller_id, psa_storage_uid_t uid,
			    size_t data_length, const void *p_data,
			    psa_storage_create_flags_t create_flags)
{
	psa_status_t ret;
	secure_storage_its_uid_t its_uid;

	if (make_its_uid(caller_id, uid, &its_uid) != PSA_SUCCESS) {
		return PSA_ERROR_INVALID_ARGUMENT;
	}
	if (create_flags & ~SECURE_STORAGE_ALL_CREATE_FLAGS) {
		return PSA_ERROR_NOT_SUPPORTED;
	}
	if (data_length > CONFIG_SECURE_STORAGE_ITS_MAX_DATA_SIZE) {
		LOG_DBG("Passed data length (%zu) exceeds maximum allowed (%u).",
			data_length, CONFIG_SECURE_STORAGE_ITS_MAX_DATA_SIZE);
		return PSA_ERROR_INVALID_ARGUMENT;
	}

	if (keep_stored_entry(its_uid, data_length, p_data, create_flags, &ret)) {
		return ret;
	}

	ret = store_entry(its_uid, data_length, p_data, create_flags);
	return ret;
}

psa_status_t secure_storage_its_get(secure_storage_its_caller_id_t caller_id, psa_storage_uid_t uid,
				    size_t data_offset, size_t data_size,
				    void *p_data, size_t *p_data_length)
{
	psa_status_t ret;
	secure_storage_its_uid_t its_uid;
	uint8_t stored_data[SECURE_STORAGE_ITS_TRANSFORM_MAX_STORED_DATA_SIZE];
	size_t stored_data_len;
	psa_storage_create_flags_t create_flags;

	if (make_its_uid(caller_id, uid, &its_uid) != PSA_SUCCESS) {
		return PSA_ERROR_INVALID_ARGUMENT;
	}

	ret = get_stored_data(its_uid, stored_data, &stored_data_len);
	if (ret != PSA_SUCCESS) {
		return ret;
	}
	if (data_offset == 0
	 && data_size >= SECURE_STORAGE_ITS_TRANSFORM_DATA_SIZE(stored_data_len)) {
		/* All the data fits directly in the provided buffer. */
		return transform_stored_data(its_uid, stored_data_len, stored_data, data_size,
					     p_data, p_data_length, &create_flags);
	}
	uint8_t data[CONFIG_SECURE_STORAGE_ITS_MAX_DATA_SIZE];
	size_t data_len;

	ret = transform_stored_data(its_uid, stored_data_len, stored_data, sizeof(data), data,
				    &data_len, &create_flags);
	if (ret == PSA_SUCCESS) {
		if (data_offset > data_len) {
			LOG_DBG("Passed data offset (%zu) exceeds existing data length (%zu).",
				data_offset, data_len);
			ret = PSA_ERROR_INVALID_ARGUMENT;
		} else {
			*p_data_length = MIN(data_size, data_len - data_offset);
			memcpy(p_data, data + data_offset, *p_data_length);
		}
		secure_storage_zeroize(data, data_len);
	}
	return ret;
}

psa_status_t secure_storage_its_get_info(secure_storage_its_caller_id_t caller_id,
					 psa_storage_uid_t uid, struct psa_storage_info_t *p_info)
{
	psa_status_t ret;
	secure_storage_its_uid_t its_uid;
	uint8_t data[CONFIG_SECURE_STORAGE_ITS_MAX_DATA_SIZE];

	if (make_its_uid(caller_id, uid, &its_uid) != PSA_SUCCESS) {
		return PSA_ERROR_INVALID_ARGUMENT;
	}

	ret = get_entry(its_uid, sizeof(data), data, &p_info->size, &p_info->flags);
	if (ret == PSA_SUCCESS) {
		secure_storage_zeroize(data, p_info->size);
		p_info->capacity = p_info->size;
	}
	return ret;
}

static psa_status_t its_remove(secure_storage_its_caller_id_t caller_id, psa_storage_uid_t uid)
{
	psa_status_t ret;
	secure_storage_its_uid_t its_uid;
	psa_storage_create_flags_t create_flags;
	uint8_t data[CONFIG_SECURE_STORAGE_ITS_MAX_DATA_SIZE];
	size_t data_len;

	if (make_its_uid(caller_id, uid, &its_uid) != PSA_SUCCESS) {
		return PSA_ERROR_INVALID_ARGUMENT;
	}

	ret = get_entry(its_uid, sizeof(data), data, &data_len, &create_flags);
	if (ret == PSA_SUCCESS) {
		secure_storage_zeroize(data, data_len);
	}
	if (ret == PSA_SUCCESS && (create_flags & PSA_STORAGE_FLAG_WRITE_ONCE)) {
		return PSA_ERROR_NOT_PERMITTED;
	}
	/* Allow removing corrupted entries as well to not be stuck with them forever. */
	if (ret == PSA_SUCCESS ||
	    ret == PSA_ERROR_INVALID_SIGNATURE ||
	    ret == PSA_ERROR_DATA_CORRUPT) {
		if (ret != PSA_SUCCESS) {
			LOG_WRN("%s entry " UID_FMT " that is corrupt. (%d)",
				"Removing", UID_ARGS(its_uid), ret);
		}
		ret = secure_storage_its_store_remove(its_uid);
		if (ret != PSA_SUCCESS) {
			log_failed_operation("remove", "from", ret);
			return PSA_ERROR_STORAGE_FAILURE;
		}
	}
	return ret;
}

/* Serializes the operations that modify an entry, which read it back before deciding what
 * to write or remove. Retrieving an entry doesn't need it, as it makes a single call to the
 * store module and then works on its own copy of the data.
 */
static K_MUTEX_DEFINE(s_write_mutex);

psa_status_t secure_storage_its_set(secure_storage_its_caller_id_t caller_id, psa_storage_uid_t uid,
				    size_t data_length, const void *p_data,
				    psa_storage_create_flags_t create_flags)
{
	psa_status_t ret;

	k_mutex_lock(&s_write_mutex, K_FOREVER);
	ret = its_set(caller_id, uid, data_length, p_data, create_flags);
	k_mutex_unlock(&s_write_mutex);

	return ret;
}

psa_status_t secure_storage_its_remove(secure_storage_its_caller_id_t caller_id,
				       psa_storage_uid_t uid)
{
	psa_status_t ret;

	k_mutex_lock(&s_write_mutex, K_FOREVER);
	ret = its_remove(caller_id, uid);
	k_mutex_unlock(&s_write_mutex);

	return ret;
}
