/* keys_psa.c - Bluetooth host keys in PSA storage */

/*
 * Copyright (c) 2026 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/psa/key_ids.h>
#include <zephyr/sys/__assert.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/byteorder.h>

#include <psa/crypto.h>

#include "keys_psa.h"

LOG_MODULE_REGISTER(bt_keys_psa, CONFIG_BT_KEYS_LOG_LEVEL);

#define KEY_ID_BEGIN ZEPHYR_PSA_BT_HOST_KEY_ID_RANGE_BEGIN

/* The LTK, peripheral LTK and IRK of the bonded peers */
#if defined(CONFIG_BT_SMP)
#define PEER_KEY_COUNT (3 * CONFIG_BT_MAX_PAIRED)
#else
#define PEER_KEY_COUNT 0
#endif

/* The factor 2 leaves room for the replacement of every key (copy-on-write).
 */
#define KEY_ID_COUNT (2 * (PEER_KEY_COUNT + CONFIG_BT_ID_MAX))

BUILD_ASSERT(KEY_ID_COUNT <= ZEPHYR_PSA_BT_HOST_KEY_ID_RANGE_SIZE,
	     "Too many Bluetooth host PSA keys for the key ID range");

static ATOMIC_DEFINE(used_ids, KEY_ID_COUNT);

static bool id_in_range(psa_key_id_t id)
{
	return (id >= KEY_ID_BEGIN) && (id < KEY_ID_BEGIN + KEY_ID_COUNT);
}

static psa_key_id_t id_alloc(void)
{
	for (size_t i = 0; i < KEY_ID_COUNT; i++) {
		if (!atomic_test_and_set_bit(used_ids, i)) {
			return KEY_ID_BEGIN + i;
		}
	}

	return PSA_KEY_ID_NULL;
}

static void id_assign(psa_key_id_t id)
{
	atomic_set_bit(used_ids, id - KEY_ID_BEGIN);
}

static void id_free(psa_key_id_t id)
{
	atomic_clear_bit(used_ids, id - KEY_ID_BEGIN);
}

static bool status_is_missing(psa_status_t status)
{
	return (status == PSA_ERROR_DOES_NOT_EXIST) || (status == PSA_ERROR_INVALID_HANDLE);
}

static int status_to_errno(psa_status_t status)
{
	return status_is_missing(status) ? -ENOENT : -EIO;
}

int bt_keys_psa_init(void)
{
	const psa_status_t status = psa_crypto_init();

	if (status != PSA_SUCCESS) {
		LOG_ERR("psa_crypto_init() failed %d", status);
		return -EIO;
	}

	return 0;
}

static void set_attributes(psa_key_attributes_t *attr, enum bt_keys_psa_kind kind, bool persistent)
{
	psa_key_usage_t usage = PSA_KEY_USAGE_EXPORT;

	psa_set_key_type(attr, PSA_KEY_TYPE_AES);
	psa_set_key_bits(attr, BT_KEYS_PSA_KEY_SIZE * 8);

	if (kind == BT_KEYS_PSA_IRK) {
		usage |= PSA_KEY_USAGE_ENCRYPT;
		psa_set_key_algorithm(attr, PSA_ALG_ECB_NO_PADDING);
	}

	if (!persistent) {
		usage |= PSA_KEY_USAGE_COPY;
	}

	psa_set_key_usage_flags(attr, usage);
}

/* Allocate the ID of a new persistent key and set it in `attr` */
static psa_key_id_t set_persistent(psa_key_attributes_t *attr)
{
	const psa_key_id_t id = id_alloc();

	if (id == PSA_KEY_ID_NULL) {
		LOG_ERR("No free PSA key ID");
		return PSA_KEY_ID_NULL;
	}

	psa_set_key_lifetime(attr, PSA_KEY_LIFETIME_PERSISTENT);
	psa_set_key_id(attr, id);

	return id;
}

/* A leftover key, which the host does not reference, may have the ID of a new persistent key */
static bool replace_leftover(psa_status_t status, psa_key_id_t new_id)
{
	if ((new_id == PSA_KEY_ID_NULL) || (status != PSA_ERROR_ALREADY_EXISTS)) {
		return false;
	}

	LOG_WRN("PSA key 0x%08x already exists, replacing it", (uint32_t)new_id);
	(void)psa_destroy_key(new_id);

	return true;
}

/* Return the ID of a key created as `new_id`, which is the null ID for a volatile key */
static int finish_create(psa_status_t status, psa_key_id_t new_id, psa_key_id_t out_id,
			 psa_key_id_t *id)
{
	if (status != PSA_SUCCESS) {
		LOG_ERR("Failed to create PSA key (status %d)", status);
		if (new_id != PSA_KEY_ID_NULL) {
			id_free(new_id);
		}
		return status_to_errno(status);
	}

	/* The persistence of a key is told by its ID, see bt_keys_psa_is_persistent() */
	__ASSERT((new_id != PSA_KEY_ID_NULL) || !id_in_range(out_id),
		 "Volatile PSA key ID 0x%08x is in the persistent key ID range", (uint32_t)out_id);

	*id = out_id;

	return 0;
}

int bt_keys_psa_put(const uint8_t key[BT_KEYS_PSA_KEY_SIZE], enum bt_keys_psa_kind kind,
		    bool persistent, psa_key_id_t *id)
{
	psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
	psa_key_id_t new_id = PSA_KEY_ID_NULL;
	psa_key_id_t out_id = PSA_KEY_ID_NULL;
	uint8_t be_key[BT_KEYS_PSA_KEY_SIZE];
	psa_status_t status;

	__ASSERT_NO_MSG(key != NULL);
	__ASSERT_NO_MSG(id != NULL);

	set_attributes(&attr, kind, persistent);

	if (persistent) {
		new_id = set_persistent(&attr);
		if (new_id == PSA_KEY_ID_NULL) {
			psa_reset_key_attributes(&attr);
			return -ENOMEM;
		}
	}

	/* PSA takes the AES key in big-endian, see bt_encrypt_le() */
	sys_memcpy_swap(be_key, key, sizeof(be_key));

	status = psa_import_key(&attr, be_key, sizeof(be_key), &out_id);
	if (replace_leftover(status, new_id)) {
		status = psa_import_key(&attr, be_key, sizeof(be_key), &out_id);
	}

	(void)memset(be_key, 0, sizeof(be_key));
	psa_reset_key_attributes(&attr);

	return finish_create(status, new_id, out_id, id);
}

int bt_keys_psa_persist(psa_key_id_t id, psa_key_id_t *new_id)
{
	psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
	psa_key_id_t persistent_id;
	psa_key_id_t out_id = PSA_KEY_ID_NULL;
	psa_status_t status;

	__ASSERT_NO_MSG(new_id != NULL);

	status = psa_get_key_attributes(id, &attr);
	if (status != PSA_SUCCESS) {
		psa_reset_key_attributes(&attr);
		LOG_ERR("Failed to read PSA key 0x%08x (status %d)", (uint32_t)id, status);
		return status_to_errno(status);
	}

	persistent_id = set_persistent(&attr);
	if (persistent_id == PSA_KEY_ID_NULL) {
		psa_reset_key_attributes(&attr);
		return -ENOMEM;
	}

	psa_set_key_usage_flags(&attr, psa_get_key_usage_flags(&attr) & ~PSA_KEY_USAGE_COPY);

	status = psa_copy_key(id, &attr, &out_id);
	if (replace_leftover(status, persistent_id)) {
		status = psa_copy_key(id, &attr, &out_id);
	}

	psa_reset_key_attributes(&attr);

	return finish_create(status, persistent_id, out_id, new_id);
}

int bt_keys_psa_get(psa_key_id_t id, uint8_t key[BT_KEYS_PSA_KEY_SIZE])
{
	psa_status_t status;
	size_t len;

	__ASSERT_NO_MSG(key != NULL);

	status = psa_export_key(id, key, BT_KEYS_PSA_KEY_SIZE, &len);
	if ((status == PSA_SUCCESS) && (len != BT_KEYS_PSA_KEY_SIZE)) {
		status = PSA_ERROR_DATA_CORRUPT;
	}

	if (status != PSA_SUCCESS) {
		LOG_ERR("Failed to export PSA key 0x%08x (status %d)", (uint32_t)id, status);
		(void)memset(key, 0, BT_KEYS_PSA_KEY_SIZE);
		return status_to_errno(status);
	}

	sys_mem_swap(key, BT_KEYS_PSA_KEY_SIZE);

	return 0;
}

int bt_keys_psa_load(psa_key_id_t id)
{
	psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
	psa_status_t status;

	if (!id_in_range(id)) {
		LOG_ERR("PSA key ID 0x%08x out of range", (uint32_t)id);
		return -EINVAL;
	}

	status = psa_get_key_attributes(id, &attr);
	psa_reset_key_attributes(&attr);

	if (status != PSA_SUCCESS) {
		LOG_ERR("Failed to read PSA key 0x%08x (status %d)", (uint32_t)id, status);
		return status_to_errno(status);
	}

	id_assign(id);

	return 0;
}

int bt_keys_psa_ah(psa_key_id_t irk, const uint8_t r[3], uint8_t hash[3])
{
	uint8_t r_prime[BT_KEYS_PSA_KEY_SIZE] = {0};
	uint8_t enc[BT_KEYS_PSA_KEY_SIZE];
	psa_status_t status;
	size_t len;

	__ASSERT_NO_MSG(r != NULL);
	__ASSERT_NO_MSG(hash != NULL);

	/* r' = padding || r, in the big-endian order of PSA */
	sys_memcpy_swap(&r_prime[sizeof(r_prime) - 3], r, 3);

	status = psa_cipher_encrypt(irk, PSA_ALG_ECB_NO_PADDING, r_prime, sizeof(r_prime), enc,
				    sizeof(enc), &len);
	if ((status != PSA_SUCCESS) || (len != sizeof(enc))) {
		LOG_ERR("Failed to encrypt with PSA key 0x%08x (status %d)", (uint32_t)irk, status);
		return -EIO;
	}

	/* The least significant 24 bits of e(k, r') */
	sys_memcpy_swap(hash, &enc[sizeof(enc) - 3], 3);

	return 0;
}

bool bt_keys_psa_is_persistent(psa_key_id_t id)
{
	return id_in_range(id);
}

void bt_keys_psa_del(psa_key_id_t id)
{
	psa_status_t status;

	if (id == PSA_KEY_ID_NULL) {
		return;
	}

	status = psa_destroy_key(id);
	if ((status != PSA_SUCCESS) && !status_is_missing(status)) {
		LOG_ERR("Failed to destroy PSA key 0x%08x (status %d)", (uint32_t)id, status);
	}

	if (id_in_range(id)) {
		id_free(id);
	}
}

void bt_keys_psa_reset(void)
{
	for (size_t i = 0; i < ARRAY_SIZE(used_ids); i++) {
		(void)atomic_clear(&used_ids[i]);
	}
}
