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

/* The encryption procedure failed on conn. If either device established the
 * connection with an RPA, the current RPAs are discarded: the roles that are
 * running get new ones, the others when they start. Only with
 * CONFIG_BT_PRIVACY.
 */
void bt_id_enc_failed(const struct bt_conn *conn);

void bt_id_pending_keys_update(void);

void bt_id_pending_keys_update_set(struct bt_keys *keys, uint8_t flag);

void bt_id_adv_limited_stopped(struct bt_le_ext_adv *adv);
