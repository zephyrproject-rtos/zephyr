/*
 * Copyright (c) 2018 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/autoconf.h>
#include <zephyr/bluetooth/addr.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/hci.h>
#include <zephyr/settings/settings.h>
#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/printk.h>
#include <zephyr/sys/util.h>
#include <zephyr/sys/util_macro.h>
#include <zephyr/toolchain.h>

#include "common/bt_settings_commit.h"
#include "common/bt_str.h"
#include "classic/br.h"
#include "hci_core.h"
#include "id.h"
#if defined(CONFIG_BT_PRIVACY)
#include "keys_psa.h"
#endif
#include "settings.h"
#include "sys/types.h"

#define LOG_LEVEL CONFIG_BT_SETTINGS_LOG_LEVEL
#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(bt_settings);

#if defined(CONFIG_BT_SETTINGS_USE_PRINTK)
int bt_settings_encode_key(char *path, size_t path_size, const char *subsys,
			    const bt_addr_le_t *addr, const char *key)
{
	int err;

	if (key) {
		err = snprintk(path, path_size, "bt/%s/%02x%02x%02x%02x%02x%02x%u/%s", subsys,
			       addr->a.val[5], addr->a.val[4], addr->a.val[3], addr->a.val[2],
			       addr->a.val[1], addr->a.val[0], addr->type, key);
	} else {
		err = snprintk(path, path_size, "bt/%s/%02x%02x%02x%02x%02x%02x%u", subsys,
			       addr->a.val[5], addr->a.val[4], addr->a.val[3], addr->a.val[2],
			       addr->a.val[1], addr->a.val[0], addr->type);
	}

	if ((err < 0) || (err >= path_size)) {
		/* Error or output was truncated */
		return -EINVAL;
	}

	LOG_DBG("Encoded path %s", path);

	return 0;
}

static int bt_settings_encode_key_no_addr(char *path, size_t path_size, const char *key)
{
	int err;

	err = snprintk(path, path_size, "bt/%s", key);
	if ((err < 0) || (err >= path_size)) {
		/* Error or output was truncated */
		return -EINVAL;
	}

	return 0;
}

#else /* !CONFIG_BT_SETTINGS_USE_PRINTK */
int bt_settings_encode_key(char *path, size_t path_size, const char *subsys,
			   const bt_addr_le_t *addr, const char *key)
{
	/* Key format:
	 *  "bt/<subsys>/<addr><type>/<key>", "/<key>" is optional
	 */
	const char delimiter = '/';
	const char null_term = '\0';
	const size_t prefix_len = sizeof("bt") - 1U;
	const size_t subsys_len = strlen(subsys);
	const size_t addr_str_len = sizeof("554433221100t") - 1U;
	const size_t key_len = (key == NULL) ? 0U : strlen(key);
	const size_t total_len = prefix_len +
				 sizeof(delimiter) + subsys_len +
				 sizeof(delimiter) + addr_str_len +
				 ((key == NULL) ? 0U : (sizeof(delimiter) + key_len)) +
				 sizeof(null_term);
	size_t offset = 0U;
	int err;

	if (path_size < total_len) {
		return -EINVAL;
	}

	memcpy(path, "bt", prefix_len);
	offset += prefix_len;

	path[offset] = delimiter;
	offset++;
	memcpy(&path[offset], subsys, subsys_len);
	offset += subsys_len;

	path[offset] = delimiter;
	offset++;
	for (int8_t i = 5; i >= 0; i--) {
		/* We supply valid 0-15 as input */
		err = hex2char(addr->a.val[i] >> 4, &path[offset]);
		__ASSERT_NO_MSG(err == 0);
		offset++;
		/* We supply valid 0-15 as input */
		err = hex2char(addr->a.val[i] & 0xf, &path[offset]);
		__ASSERT_NO_MSG(err == 0);
		offset++;
	}
	/* We are not checking hex2char return value as we supply valid 0-1 as input */
	err = hex2char(addr->type, &path[offset]);
	__ASSERT_NO_MSG(err == 0);
	offset++;

	if (key != NULL) {
		path[offset] = delimiter;
		offset++;
		memcpy(&path[offset], key, key_len);
		offset += key_len;
	}

	path[offset] = null_term;

	LOG_DBG("Encoded path %s", path);

	return 0;
}

static int bt_settings_encode_key_no_addr(char *path, size_t path_size, const char *key)
{
	/* Key format:
	 *  "bt/<key>"
	 */
	const char delimiter = '/';
	const char null_term = '\0';
	const size_t prefix_len = sizeof("bt") - 1U;
	const size_t key_len = strlen(key);
	const size_t total_len = prefix_len + sizeof(delimiter) + key_len + sizeof(null_term);
	size_t offset = 0U;

	if (path_size < total_len) {
		return -EINVAL;
	}

	memcpy(path, "bt", prefix_len);
	offset += prefix_len;

	path[offset] = delimiter;
	offset++;
	memcpy(&path[offset], key, key_len);
	offset += key_len;

	path[offset] = null_term;

	LOG_DBG("Encoded path %s", path);

	return 0;
}
#endif /* !CONFIG_BT_SETTINGS_USE_PRINTK */

int bt_settings_decode_key(const char *key, bt_addr_le_t *addr)
{
	if (settings_name_next(key, NULL) != 13) {
		return -EINVAL;
	}

	if (key[12] == '0') {
		addr->type = BT_ADDR_LE_PUBLIC;
	} else if (key[12] == '1') {
		addr->type = BT_ADDR_LE_RANDOM;
	} else {
		return -EINVAL;
	}

	for (uint8_t i = 0; i < 6; i++) {
		hex2bin(&key[i * 2], 2, &addr->a.val[5 - i], 1);
	}

	LOG_DBG("Decoded %s as %s", key, bt_addr_le_str(addr));

	return 0;
}

#if defined(CONFIG_BT_PRIVACY)
struct irk_psa_record {
	psa_key_id_t ids[CONFIG_BT_ID_MAX];
};

/* The persistent PSA keys of the IRKs in the record, as of the last load or store.
 *
 * A persistent PSA key in `bt_dev.irk` is one of them, the others are volatile.
 */
static psa_key_id_t irk_psa_ids[CONFIG_BT_ID_MAX];

/* Take the PSA key `key` of the IRK `idx` of the record in use.
 *
 * An unusable PSA key is destroyed and the null ID is returned, the other IRKs are not affected.
 */
static psa_key_id_t irk_psa_load_one(size_t idx, psa_key_id_t key_id)
{
	int err;

	if (key_id == PSA_KEY_ID_NULL) {
		return PSA_KEY_ID_NULL;
	}

	err = bt_keys_psa_load(key_id);
	if (err == 0) {
		return key_id;
	}

	LOG_ERR("Dropping IRK[%zu] of PSA key 0x%08x (err %d)", idx, (uint32_t)key_id, err);

	/* Other IDs may be keys of other PSA users, which must not be destroyed */
	if (bt_keys_psa_is_persistent(key_id)) {
		bt_keys_psa_del(key_id);
	}

	return PSA_KEY_ID_NULL;
}

static int irk_psa_load(size_t len_rd, settings_read_cb read_cb, void *cb_arg)
{
	struct irk_psa_record rec;
	ssize_t len;

	if (len_rd != sizeof(rec)) {
		LOG_ERR("Invalid length IRK in storage");
		return -EINVAL;
	}

	len = read_cb(cb_arg, &rec, sizeof(rec));
	if (len < 0) {
		return len;
	}

	if (len != sizeof(rec)) {
		LOG_ERR("Invalid IRK record in storage");
		return -EINVAL;
	}

	for (size_t i = 0; i < ARRAY_SIZE(rec.ids); i++) {
		const psa_key_id_t key_id = irk_psa_load_one(i, rec.ids[i]);

		if (key_id != rec.ids[i]) {
			/* The ID of a destroyed key can be allocated again */
			atomic_set_bit(bt_dev.flags, BT_DEV_STORE_ID);
		}

		irk_psa_ids[i] = key_id;
		bt_id_irk_set(i, key_id);
	}

	return 0;
}

/* Stage the IRK of the identity `id` in PSA storage and set its key ID in `new_id`.
 *
 * A volatile IRK is copied to a new persistent PSA key. `new_id` is left as the null ID for an
 * unset IRK.
 */
static int irk_psa_stage(size_t id, psa_key_id_t *new_id)
{
	const psa_key_id_t irk = bt_dev.irk[id];

	if (irk == PSA_KEY_ID_NULL) {
		return 0;
	}

	if (bt_keys_psa_is_persistent(irk)) {
		*new_id = irk;
		return 0;
	}

	return bt_keys_psa_persist(irk, new_id);
}

/* Destroy the PSA key of the identity `id` that is no longer needed and keep the other one.
 *
 * If the record was `committed`, the replaced key is obsolete, otherwise `new_id` is.
 */
static void irk_psa_finalize(size_t id, psa_key_id_t new_id, bool committed)
{
	const psa_key_id_t obsolete = committed ? irk_psa_ids[id] : new_id;
	const psa_key_id_t kept = committed ? new_id : irk_psa_ids[id];

	if (obsolete != kept) {
		bt_keys_psa_del(obsolete);
	}

	irk_psa_ids[id] = kept;
}

/* Store the IRKs of the identities in new PSA keys if they are volatile. The replaced PSA keys are
 * only destroyed after the record is written, so a failure leaves the previous record usable.
 */
static int irk_psa_store(void)
{
	struct irk_psa_record rec = { 0 };
	int err = 0;

	for (size_t i = 0; i < bt_dev.id_count; i++) {
		err = irk_psa_stage(i, &rec.ids[i]);
		if (err != 0) {
			break;
		}
	}

	if (err == 0) {
		err = bt_settings_store("irk", 0, NULL, &rec, sizeof(rec));
	}

	for (size_t i = 0; i < ARRAY_SIZE(rec.ids); i++) {
		irk_psa_finalize(i, rec.ids[i], err == 0);
	}

	return err;
}
#endif /* CONFIG_BT_PRIVACY */

static int set_setting(const char *name, size_t len_rd, settings_read_cb read_cb,
	       void *cb_arg)
{
	ssize_t len;
	const char *next;

	if (!atomic_test_bit(bt_dev.flags, BT_DEV_OPEN)) {
		/* The Bluetooth settings loader needs to communicate with the Bluetooth
		 * controller to setup identities. This will not work before
		 * bt_enable(). The doc on @ref bt_enable requires the "bt/" settings
		 * tree to be loaded after @ref bt_enable is completed, so this handler
		 * will be called again later.
		 */
		return 0;
	}

	if (!name) {
		LOG_ERR("Insufficient number of arguments");
		return -ENOENT;
	}

	len = settings_name_next(name, &next);

	if ((len == 2) && (memcmp(name, "id", len) == 0)) {
		/* Any previously provided identities supersede flash */
		if (atomic_test_bit(bt_dev.flags, BT_DEV_PRESET_ID)) {
			LOG_WRN("Ignoring identities stored in flash");
			return 0;
		}

		len = read_cb(cb_arg, &bt_dev.id_addr, sizeof(bt_dev.id_addr));
		if (len < sizeof(bt_dev.id_addr[0])) {
			if (len < 0) {
				LOG_ERR("Failed to read ID address from storage"
				       " (err %zd)", len);
			} else {
				LOG_ERR("Invalid length ID address in storage");
				LOG_HEXDUMP_DBG(&bt_dev.id_addr, len, "data read");
			}
			(void)memset(bt_dev.id_addr, 0,
				     sizeof(bt_dev.id_addr));
			bt_dev.id_count = 0U;
		} else {
			int i;

			bt_dev.id_count = len / sizeof(bt_dev.id_addr[0]);
			for (i = 0; i < bt_dev.id_count; i++) {
				LOG_DBG("ID[%d] %s", i, bt_addr_le_str(&bt_dev.id_addr[i]));
			}
		}

		return 0;
	}

#if defined(CONFIG_BT_DEVICE_NAME_DYNAMIC)
	if ((len == 4) && (memcmp(name, "name", len) == 0)) {
		len = read_cb(cb_arg, &bt_dev.name, sizeof(bt_dev.name) - 1);
		if (len < 0) {
			LOG_ERR("Failed to read device name from storage"
			       " (err %zd)", len);
		} else {
			bt_dev.name[len] = '\0';

			LOG_DBG("Name set to %s", bt_dev.name);
		}
		return 0;
	}
#endif

#if defined(CONFIG_BT_DEVICE_APPEARANCE_DYNAMIC)
	if ((len == 10) && (memcmp(name, "appearance", len) == 0)) {
		if (len_rd != sizeof(bt_dev.appearance)) {
			LOG_ERR("Ignoring settings entry 'bt/appearance'. Wrong length.");
			return -EINVAL;
		}

		len = read_cb(cb_arg, &bt_dev.appearance, sizeof(bt_dev.appearance));
		if (len < 0) {
			return len;
		}

		return 0;
	}
#endif

#if defined(CONFIG_BT_PRIVACY)
	if ((len == 3) && (memcmp(name, "irk", len) == 0)) {
		int err = irk_psa_load(len_rd, read_cb, cb_arg);

		if (err != 0) {
			LOG_ERR("Failed to load IRK from PSA storage (err %d)", err);
		}

		return 0;
	}
#endif /* CONFIG_BT_PRIVACY */

	return -ENOENT;
}

static int commit_settings(void)
{
	int err;

	LOG_DBG("");

	if (!atomic_test_bit(bt_dev.flags, BT_DEV_OPEN)) {
		/* The Bluetooth settings loader needs to communicate with the Bluetooth
		 * controller to setup identities. This will not work before
		 * bt_enable(). The doc on @ref bt_enable requires the "bt/" settings
		 * tree to be loaded after @ref bt_enable is completed, so this handler
		 * will be called again later.
		 */
		return 0;
	}

#if defined(CONFIG_BT_DEVICE_NAME_DYNAMIC)
	if (bt_dev.name[0] == '\0') {
		/* No name in flash — populate bt_dev.name with the default.
		 * Skip bt_set_name() to avoid an unnecessary flash write.
		 */
		strncpy(bt_dev.name, CONFIG_BT_DEVICE_NAME,
			CONFIG_BT_DEVICE_NAME_MAX);
		bt_dev.name[CONFIG_BT_DEVICE_NAME_MAX] = '\0';
	}

	/* Push the name (restored or default) to all transports.
	 * For BLE the GAP device name is already handled by the
	 * advertising / scan-response path; for BR/EDR we must
	 * issue the HCI Write Local Name command explicitly.
	 */
	if (IS_ENABLED(CONFIG_BT_CLASSIC)) {
		err = bt_br_write_local_name(bt_dev.name);
		if (err != 0) {
			LOG_ERR("Unable to set BR/EDR local name (err %d)", err);
			goto finalize;
		}
	}
#endif
	if (!bt_dev.id_count) {
		err = bt_setup_public_id_addr();
		if (err) {
			LOG_ERR("Unable to setup an identity address");
			goto finalize;
		}
	}

	if (!bt_dev.id_count) {
		err = bt_setup_random_id_addr();
		if (err) {
			LOG_ERR("Unable to setup an identity address");
			goto finalize;
		}
	}

	/* If any part of the Identity Information of the device has been
	 * generated this Identity needs to be saved persistently.
	 */
	if (atomic_test_and_clear_bit(bt_dev.flags, BT_DEV_STORE_ID)) {
		LOG_DBG("Storing Identity Information");
		bt_settings_store_id();
		bt_settings_store_irk();
	}

	err = 0;

finalize:
	bt_finalize_init(err);

	return err;
}

SETTINGS_STATIC_HANDLER_DEFINE_WITH_CPRIO(bt, "bt", NULL, set_setting, commit_settings, NULL,
					  BT_SETTINGS_CPRIO_0);

int bt_settings_init(void)
{
	int err;

	LOG_DBG("");

	err = settings_subsys_init();
	if (err) {
		LOG_ERR("settings_subsys_init failed (err %d)", err);
		return err;
	}

	return 0;
}

__weak void bt_testing_settings_store_hook(const char *key, const void *value, size_t val_len)
{
	ARG_UNUSED(key);
	ARG_UNUSED(value);
	ARG_UNUSED(val_len);
}

__weak void bt_testing_settings_delete_hook(const char *key)
{
	ARG_UNUSED(key);
}

int bt_settings_store(const char *key, uint8_t id, const bt_addr_le_t *addr, const void *value,
		      size_t val_len)
{
	char key_str[BT_SETTINGS_KEY_MAX];
	int err;

	if (addr) {
		char id_str[4];

		if (id) {
			u8_to_dec(id_str, sizeof(id_str), id);
		}

		err = bt_settings_encode_key(key_str, sizeof(key_str), key, addr,
					     (id ? id_str : NULL));
	} else {
		err = bt_settings_encode_key_no_addr(key_str, sizeof(key_str), key);
	}

	if (err != 0) {
		return err;
	}

	if (IS_ENABLED(CONFIG_BT_TESTING)) {
		bt_testing_settings_store_hook(key_str, value, val_len);
	}

	return settings_save_one(key_str, value, val_len);
}

int bt_settings_delete(const char *key, uint8_t id, const bt_addr_le_t *addr)
{
	char key_str[BT_SETTINGS_KEY_MAX];
	int err;

	if (addr) {
		char id_str[4];

		if (id) {
			u8_to_dec(id_str, sizeof(id_str), id);
		}

		err = bt_settings_encode_key(key_str, sizeof(key_str), key, addr,
					     (id ? id_str : NULL));
	} else {
		err = bt_settings_encode_key_no_addr(key_str, sizeof(key_str), key);
	}

	if (err != 0) {
		return err;
	}

	if (IS_ENABLED(CONFIG_BT_TESTING)) {
		bt_testing_settings_delete_hook(key_str);
	}

	return settings_delete(key_str);
}

int bt_settings_store_sc(uint8_t id, const bt_addr_le_t *addr, const void *value, size_t val_len)
{
	return bt_settings_store("sc", id, addr, value, val_len);
}

int bt_settings_delete_sc(uint8_t id, const bt_addr_le_t *addr)
{
	return bt_settings_delete("sc", id, addr);
}

int bt_settings_store_cf(uint8_t id, const bt_addr_le_t *addr, const void *value, size_t val_len)
{
	return bt_settings_store("cf", id, addr, value, val_len);
}

int bt_settings_delete_cf(uint8_t id, const bt_addr_le_t *addr)
{
	return bt_settings_delete("cf", id, addr);
}

int bt_settings_store_ccc(uint8_t id, const bt_addr_le_t *addr, const void *value, size_t val_len)
{
	return bt_settings_store("ccc", id, addr, value, val_len);
}

int bt_settings_delete_ccc(uint8_t id, const bt_addr_le_t *addr)
{
	return bt_settings_delete("ccc", id, addr);
}

int bt_settings_store_hash(const void *value, size_t val_len)
{
	return bt_settings_store("hash", 0, NULL, value, val_len);
}

int bt_settings_delete_hash(void)
{
	return bt_settings_delete("hash", 0, NULL);
}

int bt_settings_store_name(const void *value, size_t val_len)
{
	return bt_settings_store("name", 0, NULL, value, val_len);
}

int bt_settings_delete_name(void)
{
	return bt_settings_delete("name", 0, NULL);
}

int bt_settings_store_appearance(const void *value, size_t val_len)
{
	return bt_settings_store("appearance", 0, NULL, value, val_len);
}

int bt_settings_delete_appearance(void)
{
	return bt_settings_delete("appearance", 0, NULL);
}

static void do_store_id(struct k_work *work)
{
	int err = bt_settings_store("id", 0, NULL, &bt_dev.id_addr, ID_DATA_LEN(bt_dev.id_addr));

	if (err) {
		LOG_ERR("Failed to save ID (err %d)", err);
	}
}

K_WORK_DEFINE(store_id_work, do_store_id);

int bt_settings_store_id(void)
{
	bt_work_submit(&store_id_work);

	return 0;
}

int bt_settings_delete_id(void)
{
	return bt_settings_delete("id", 0, NULL);
}

static void do_store_irk(struct k_work *work)
{
#if defined(CONFIG_BT_PRIVACY)
	int err = irk_psa_store();
	if (err) {
		LOG_ERR("Failed to save IRK (err %d)", err);
	}
#endif
}

K_WORK_DEFINE(store_irk_work, do_store_irk);

int bt_settings_store_irk(void)
{
#if defined(CONFIG_BT_PRIVACY)
	bt_work_submit(&store_irk_work);
#endif /* defined(CONFIG_BT_PRIVACY) */
	return 0;
}

#if defined(CONFIG_BT_PRIVACY)
/* Move the IRK of the identity `id` from the persistent PSA key of the record to a volatile one */
static int irk_psa_detach(size_t id)
{
	uint8_t irk[BT_KEYS_PSA_KEY_SIZE];
	psa_key_id_t key;
	int err;

	if ((irk_psa_ids[id] == PSA_KEY_ID_NULL) || (bt_dev.irk[id] != irk_psa_ids[id])) {
		return 0;
	}

	err = bt_keys_psa_get(irk_psa_ids[id], irk);
	if (err == 0) {
		err = bt_keys_psa_put(irk, BT_KEYS_PSA_IRK, false, &key);
	}

	(void)memset(irk, 0, sizeof(irk));

	if (err == 0) {
		bt_dev.irk[id] = key;
	}

	return err;
}
#endif /* CONFIG_BT_PRIVACY */

int bt_settings_delete_irk(void)
{
#if defined(CONFIG_BT_PRIVACY)
	for (size_t i = 0; i < ARRAY_SIZE(irk_psa_ids); i++) {
		int err = irk_psa_detach(i);

		if (err != 0) {
			return err;
		}
	}
#endif

	int err = bt_settings_delete("irk", 0, NULL);

#if defined(CONFIG_BT_PRIVACY)
	if (err == 0) {
		for (size_t i = 0; i < ARRAY_SIZE(irk_psa_ids); i++) {
			bt_keys_psa_del(irk_psa_ids[i]);
			irk_psa_ids[i] = PSA_KEY_ID_NULL;
		}
	}
#endif

	return err;
}

void bt_settings_flush(void)
{
	struct k_work_sync sync;

	/* The store handlers read the identity state that bt_disable() is
	 * about to reset. Running after the reset they would persist empty or
	 * torn records, while canceling them would silently lose the latest
	 * identity update. Complete any pending stores now, while the state
	 * is still valid.
	 */
	(void)k_work_flush(&store_id_work, &sync);
	(void)k_work_flush(&store_irk_work, &sync);
}

int bt_settings_store_link_key(const bt_addr_le_t *addr, const void *value, size_t val_len)
{
	return bt_settings_store("link_key", 0, addr, value, val_len);
}

int bt_settings_delete_link_key(const bt_addr_le_t *addr)
{
	return bt_settings_delete("link_key", 0, addr);
}

int bt_settings_store_keys(uint8_t id, const bt_addr_le_t *addr, const void *value, size_t val_len)
{
	return bt_settings_store("keys", id, addr, value, val_len);
}

int bt_settings_delete_keys(uint8_t id, const bt_addr_le_t *addr)
{
	return bt_settings_delete("keys", id, addr);
}
