/*
 * Copyright (c) 2017-2021 Nordic Semiconductor ASA
 * Copyright (c) 2015-2016 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <stdbool.h>
#include <stdint.h>

#include <zephyr/bluetooth/addr.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/time_units.h>
#include <zephyr/sys/clock.h>

#include "keys.h"

#define RPA_TIMEOUT_MS(_rpa_timeout) (_rpa_timeout * MSEC_PER_SEC)

/* An RPA is considered new for this long after its timeout was started. */
#define BT_ID_RPA_NEW_TIME_MS 500U

static inline bool bt_id_rpa_is_new(void)
{
#if defined(CONFIG_BT_PRIVACY)
	/* TODO: To get bt_dev we should include "hci_core.h" but that gives redefinitions
	 * Should we have an API to get the rpa_update value?
	 */
	uint32_t remaining_ms = k_ticks_to_ms_floor32(
		k_work_delayable_remaining_get(&bt_dev.rpa_update));
	return remaining_ms > (RPA_TIMEOUT_MS(bt_dev.rpa_update_timeout) - BT_ID_RPA_NEW_TIME_MS);
#else
	return false;
#endif
}

int bt_id_init(void);

int bt_gen_irk(uint8_t id);

/**
 * @brief Read the IRK of a local identity from its PSA key
 *
 * @param id  Local identity.
 * @param irk Where to store the IRK, little-endian. It is cleared on failure.
 *
 * @retval 0       Success.
 * @retval -EINVAL Invalid identity.
 * @retval -ENOENT The identity has no IRK, which is always the case without privacy.
 * @retval -EIO    PSA failure.
 */
int bt_id_irk_export(uint8_t id, uint8_t irk[16]);

#if defined(CONFIG_BT_PRIVACY)

/**
 * @brief Replace the PSA key of the IRK of a local identity
 *
 * Only available with privacy, as the functions below. They own the PSA keys of the local IRKs
 * and destroy a key once it is neither in use, in the IRK record of the settings, nor in the
 * record being written.
 *
 * @param id  Local identity, which must be valid.
 * @param irk ID of the new PSA key, which is owned from now on, or PSA_KEY_ID_NULL to unset the
 *            IRK.
 */
void bt_id_irk_set(uint8_t id, psa_key_id_t irk);

/**
 * @brief Use the PSA keys of the IRKs of the record loaded from the settings
 *
 * The keys in use and the keys of the previous record are replaced. A key that cannot be used
 * is dropped, and destroyed if it is in the Bluetooth host key ID range.
 *
 * @param ids IDs of the PSA keys of the record, PSA_KEY_ID_NULL for an identity without IRK.
 *
 * @return true if a key was dropped, so the record must be written again, false otherwise.
 */
bool bt_id_irk_record_load(const psa_key_id_t ids[CONFIG_BT_ID_MAX]);

/**
 * @brief Prepare the IRK record to be written to the settings
 *
 * The volatile keys in use are replaced with persistent copies. Must be followed by
 * @ref bt_id_irk_record_done, also on failure. Only one record can be prepared at a time.
 *
 * @param ids Where to store the IDs of the PSA keys of the record.
 *
 * @retval 0       Success.
 * @retval -ENOENT A key does not exist.
 * @retval -ENOMEM No free key ID.
 * @retval -EIO    PSA failure.
 */
int bt_id_irk_record_prepare(psa_key_id_t ids[CONFIG_BT_ID_MAX]);

/**
 * @brief Prepare the IRK record to be deleted from the settings
 *
 * The persistent keys in use are replaced with volatile copies. Must be followed by
 * @ref bt_id_irk_record_done, also on failure. Only one record can be prepared at a time.
 *
 * @retval 0       Success.
 * @retval -ENOENT A key does not exist.
 * @retval -EIO    PSA failure.
 */
int bt_id_irk_record_detach(void);

/**
 * @brief Finish the writing or the deletion of the IRK record
 *
 * On success, the prepared record replaces the previous one, otherwise it is discarded. The keys
 * that are no longer referenced are destroyed.
 *
 * @param err Result of the settings operation, or of the preparation.
 */
void bt_id_irk_record_done(int err);

#endif /* CONFIG_BT_PRIVACY */

uint8_t bt_id_read_public_addr(bt_addr_le_t *addr);

int bt_id_set_create_conn_own_addr(bool use_filter, uint8_t *own_addr_type);

int bt_id_set_scan_own_addr(bool active_scan, uint8_t *own_addr_type);

int bt_id_set_adv_own_addr(struct bt_le_ext_adv *adv, uint32_t options,
			   bool dir_adv, uint8_t *own_addr_type);

/* Set adv->adv_addr, the address the set advertises with, for the own
 * address types whose address is not programmed per-set through
 * bt_id_set_adv_random_addr(): identity addresses, and the device-wide
 * random address on controllers without the extended advertising feature.
 * In the advertising parameter setting path this must be called only after
 * the parameters have been accepted by the controller, so that a failed
 * parameter command does not change the reported address.
 */
void bt_id_save_adv_addr(struct bt_le_ext_adv *adv, uint8_t own_addr_type);

bool bt_id_adv_random_addr_check(const struct bt_le_adv_param *param);

bool bt_id_scan_random_addr_check(void);

bool bt_id_conn_random_addr_check(void);

int bt_id_set_adv_random_addr(struct bt_le_ext_adv *adv,
			      const bt_addr_t *addr);
int bt_id_set_adv_private_addr(struct bt_le_ext_adv *adv, uint32_t options);

int bt_id_set_private_addr(uint8_t id);

void bt_id_pending_keys_update(void);

void bt_id_pending_keys_update_set(struct bt_keys *keys, uint8_t flag);

void bt_id_adv_limited_stopped(struct bt_le_ext_adv *adv);
