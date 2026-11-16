/* keys_psa.h - Bluetooth host keys in PSA storage */

/*
 * Copyright (c) 2026 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_SUBSYS_BLUETOOTH_HOST_KEYS_PSA_H_
#define ZEPHYR_SUBSYS_BLUETOOTH_HOST_KEYS_PSA_H_

#include <stdbool.h>
#include <stdint.h>

#include <psa/crypto.h>

/** @cond INTERNAL_HIDDEN */

/** Size of the keys handled by this module (LTK and IRK) */
#define BT_KEYS_PSA_KEY_SIZE 16

/** Usage of a PSA key */
enum bt_keys_psa_kind {
	/** LTK, which is only exported */
	BT_KEYS_PSA_LTK,
	/** IRK, which is also used in the random address hash function ah */
	BT_KEYS_PSA_IRK,
};

/**
 * @brief Initialize PSA Crypto for this module
 *
 * Must be called once before any other function of this module, which do not initialize it.
 * It is safe to call when PSA Crypto is already initialized.
 *
 * @retval 0    Success.
 * @retval -EIO PSA failure.
 */
int bt_keys_psa_init(void);

/**
 * @brief Store a key as a new PSA key
 *
 * Key values are in the little-endian order of the Bluetooth specification.
 *
 * The ID of a persistent key is allocated from the Bluetooth host key ID range. The ID of a
 * volatile key is assigned by the PSA implementation, outside of that range. A volatile key can
 * be made persistent with @ref bt_keys_psa_persist.
 *
 * @param key        Key value.
 * @param kind       Usage of the key.
 * @param persistent Whether the PSA key is persistent or volatile.
 * @param id         Where to store the ID of the new PSA key.
 *
 * @retval 0       Success.
 * @retval -ENOMEM No free key ID.
 * @retval -EIO    PSA failure.
 */
int bt_keys_psa_put(const uint8_t key[BT_KEYS_PSA_KEY_SIZE], enum bt_keys_psa_kind kind,
		    bool persistent, psa_key_id_t *id);

/**
 * @brief Copy a volatile key to a new persistent PSA key
 *
 * The value of the key is not exported.
 *
 * @param id     ID of the volatile PSA key, which is kept.
 * @param new_id Where to store the ID of the new persistent PSA key.
 *
 * @retval 0       Success.
 * @retval -ENOENT The key does not exist.
 * @retval -ENOMEM No free key ID.
 * @retval -EIO    PSA failure.
 */
int bt_keys_psa_persist(psa_key_id_t id, psa_key_id_t *new_id);

/**
 * @brief Read the value of a key stored with @ref bt_keys_psa_put
 *
 * @param id  ID of the PSA key.
 * @param key Where to store the key value. It is cleared on failure.
 *
 * @retval 0        Success.
 * @retval -ENOENT  The key does not exist.
 * @retval -EIO     PSA failure.
 */
int bt_keys_psa_get(psa_key_id_t id, uint8_t key[BT_KEYS_PSA_KEY_SIZE]);

/**
 * @brief Take a persistent key of a loaded record in use
 *
 * The key is checked to exist and its ID is marked as in use, so it is not allocated again. The
 * value of the key is not exported.
 *
 * @param id ID of the PSA key.
 *
 * @retval 0        Success.
 * @retval -EINVAL  The ID is not in the Bluetooth host key ID range.
 * @retval -ENOENT  The key does not exist.
 * @retval -EIO     PSA failure.
 */
int bt_keys_psa_load(psa_key_id_t id);

/**
 * @brief Compute the random address hash function ah with an IRK
 *
 * ah(k, r) = e(k, r') mod 2^24, Core Specification, Vol 3, Part H, 2.2.2.
 *
 * @param irk  ID of the PSA key of the IRK.
 * @param r    Random part of the address, little-endian.
 * @param hash Where to store the hash, little-endian.
 *
 * @retval 0    Success.
 * @retval -EIO PSA failure.
 */
int bt_keys_psa_ah(psa_key_id_t irk, const uint8_t r[3], uint8_t hash[3]);

/**
 * @brief Check that a key ID is in the Bluetooth host key ID range of the persistent keys
 *
 * @param id ID of the PSA key.
 *
 * @return true if @p id is the ID of a persistent key, false otherwise.
 */
bool bt_keys_psa_is_persistent(psa_key_id_t id);

/**
 * @brief Destroy a PSA key of this module and release its ID
 *
 * A null ID and a key that does not exist are ignored. An ID outside of the Bluetooth host key ID
 * range is taken as the ID of a volatile key, so it must not come from the settings.
 *
 * @param id ID of the PSA key.
 */
void bt_keys_psa_del(psa_key_id_t id);

/**
 * @brief Mark all persistent key IDs as not in use
 *
 * The PSA keys are not destroyed.
 */
void bt_keys_psa_reset(void);

/** @endcond */

#endif /* ZEPHYR_SUBSYS_BLUETOOTH_HOST_KEYS_PSA_H_ */
