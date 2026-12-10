/* keys.c - Bluetooth key handling */

/*
 * Copyright (c) 2015-2016 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <errno.h>
#include <stdbool.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/bluetooth/addr.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/buf.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/hci.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/settings/settings.h>
#include <zephyr/sys/__assert.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/util.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util_macro.h>

#include "common/bt_str.h"
#include "conn_internal.h"
#include "gatt_internal.h"
#include "hci_core.h"
#include "id.h"
#include "keys.h"
#include "settings.h"
#include "smp.h"
#include "sys/types.h"

#define LOG_LEVEL CONFIG_BT_KEYS_LOG_LEVEL
LOG_MODULE_REGISTER(bt_keys);

static struct bt_keys key_pool[CONFIG_BT_MAX_PAIRED];

/* Makes each decision to keep, detach or free a key pool entry of an LE
 * connection atomic: on the single CPU that Bluetooth requires, no code that
 * sets conn->le.keys runs during it. clear_ext() blocks, so it runs outside the
 * lock, on a copy of the entry.
 */
static struct k_spinlock pool_lock;

#define BT_KEYS_STORAGE_LEN_COMPAT (BT_KEYS_STORAGE_LEN - sizeof(uint32_t))

/* Configuration version used to detect if the device has configuration flags present in the stored
 * keys. Shall be higher than the maximum value of the `enc_size` field (16).
 */
#define STORAGE_CFG_VERSION_MIN		17U
#define STORAGE_CFG_VERSION		17U
BUILD_ASSERT(STORAGE_CFG_VERSION >= STORAGE_CFG_VERSION_MIN, "STORAGE_CFG_VERSION is too small");
BUILD_ASSERT(STORAGE_CFG_VERSION <= UINT8_MAX, "STORAGE_CFG_VERSION is too large");
/* Configuration flags for storage. Based on the bt_keys_cfg_flags enum. */
#define STORAGE_CFG_FLAGS                                                                          \
	((IS_ENABLED(CONFIG_BT_SMP_SC_PAIR_ONLY) ? BT_KEYS_CFG_SC_PAIR_ONLY : 0) |                 \
	 (IS_ENABLED(CONFIG_BT_KEYS_OVERWRITE_OLDEST) ? BT_KEYS_CFG_OVERWRITE_OLDEST : 0))
BUILD_ASSERT(STORAGE_CFG_FLAGS < BIT(24), "STORAGE_CFG_FLAGS is too large");

#if defined(CONFIG_BT_KEYS_OVERWRITE_OLDEST)
static uint32_t aging_counter_val;
static struct bt_keys *last_keys_updated;

struct key_data {
	bool in_use;
	uint8_t id;
};

static void find_key_in_use(struct bt_conn *conn, void *data)
{
	struct key_data *kdata = data;
	struct bt_keys *key;

	__ASSERT_NO_MSG(conn != NULL);
	__ASSERT_NO_MSG(data != NULL);

	/* A connection keeps its entry until it releases it, see bt_keys_detach_conn() */
	if (conn->le.keys == &key_pool[kdata->id]) {
		kdata->in_use = true;
		return;
	}

	/* A link that is being disconnected can still be encrypted with the
	 * key of the entry.
	 */
	if (conn->state == BT_CONN_CONNECTED || conn->state == BT_CONN_DISCONNECTING) {
		key = bt_keys_find_addr(conn->id, bt_conn_get_dst(conn));
		if (key == NULL) {
			return;
		}

		/* Ensure that the reference returned matches the current pool item */
		if (key == &key_pool[kdata->id]) {
			kdata->in_use = true;
			LOG_DBG("Connected device %s is using key_pool[%d]",
				bt_conn_dst_str(conn), kdata->id);
		}
	}
}

static bool key_is_in_use(uint8_t id)
{
	struct key_data kdata = { false, id };

	bt_conn_foreach(BT_CONN_TYPE_LE, find_key_in_use, &kdata);

	return kdata.in_use;
}
#endif /* CONFIG_BT_KEYS_OVERWRITE_OLDEST */

void bt_keys_reset(void)
{
	memset(key_pool, 0, sizeof(key_pool));
}

bool bt_keys_has_bond(uint8_t id)
{
	for (size_t i = 0U; i < ARRAY_SIZE(key_pool); i++) {
		if ((key_pool[i].keys != 0U) && (key_pool[i].id == id)) {
			return true;
		}
	}

	return false;
}

struct bt_keys *bt_keys_get_addr(uint8_t id, const bt_addr_le_t *addr)
{
	struct bt_keys *keys;
	int i;
	size_t first_free_slot = ARRAY_SIZE(key_pool);

	__ASSERT_NO_MSG(addr != NULL);

	LOG_DBG("%s", bt_addr_le_str(addr));

	for (i = 0; i < ARRAY_SIZE(key_pool); i++) {
		keys = &key_pool[i];

		if (keys->id == id && bt_addr_le_eq(&keys->addr, addr)) {
			return keys;
		}
		if (first_free_slot == ARRAY_SIZE(key_pool) &&
		    bt_addr_le_eq(&keys->addr, BT_ADDR_LE_ANY)) {
			first_free_slot = i;
		}
	}

#if defined(CONFIG_BT_KEYS_OVERWRITE_OLDEST)
	if (first_free_slot == ARRAY_SIZE(key_pool)) {
		struct bt_keys *oldest = NULL;
		bt_addr_le_t oldest_addr;

		for (i = 0; i < ARRAY_SIZE(key_pool); i++) {
			struct bt_keys *current = &key_pool[i];
			bool key_in_use = key_is_in_use(i);

			if (key_in_use) {
				continue;
			}

			if ((oldest == NULL) || (current->aging_counter < oldest->aging_counter)) {
				oldest = current;
			}
		}

		if (oldest == NULL) {
			LOG_DBG("unable to create keys for %s", bt_addr_le_str(addr));
			return NULL;
		}

		/* Use a copy as bt_unpair will clear the oldest key. */
		bt_addr_le_copy(&oldest_addr, &oldest->addr);
		bt_unpair(oldest->id, &oldest_addr);
		if (bt_addr_le_eq(&oldest->addr, BT_ADDR_LE_ANY)) {
			first_free_slot = oldest - &key_pool[0];
		}
	}

#endif  /* CONFIG_BT_KEYS_OVERWRITE_OLDEST */
	if (first_free_slot < ARRAY_SIZE(key_pool)) {
		keys = &key_pool[first_free_slot];
		keys->id = id;
		bt_addr_le_copy(&keys->addr, addr);
		keys->cfg_version = STORAGE_CFG_VERSION;
		sys_put_le24(STORAGE_CFG_FLAGS, keys->cfg_flags);
#if defined(CONFIG_BT_KEYS_OVERWRITE_OLDEST)
		keys->aging_counter = ++aging_counter_val;
		last_keys_updated = keys;
#endif  /* CONFIG_BT_KEYS_OVERWRITE_OLDEST */
		LOG_DBG("created %p for %s", keys, bt_addr_le_str(addr));
		return keys;
	}

	LOG_DBG("unable to create keys for %s", bt_addr_le_str(addr));

	return NULL;
}

void bt_foreach_bond(uint8_t id, void (*func)(const struct bt_bond_info *info,
					   void *user_data),
		     void *user_data)
{
	int i;

	__ASSERT_NO_MSG(func != NULL);

	for (i = 0; i < ARRAY_SIZE(key_pool); i++) {
		struct bt_keys *keys = &key_pool[i];

		if (keys->keys && keys->id == id) {
			struct bt_bond_info info;

			bt_addr_le_copy(&info.addr, &keys->addr);
			func(&info, user_data);
		}
	}
}

enum bt_le_addr_res_support bt_le_bond_addr_res_support(uint8_t id, const bt_addr_le_t *peer)
{
	struct bt_keys *keys;

	__ASSERT_NO_MSG(peer != NULL);

	if (!IS_ENABLED(CONFIG_BT_GATT_AUTO_READ_CENTRAL_ADDR_RES)) {
		/* Also ignores an answer stored by a previous firmware that
		 * had the option enabled.
		 */
		return BT_LE_ADDR_RES_SUPPORT_UNKNOWN;
	}

	keys = bt_keys_find_addr(id, peer);
	if (keys == NULL || (keys->flags & BT_KEYS_CENTRAL_ADDR_RES_KNOWN) == 0) {
		return BT_LE_ADDR_RES_SUPPORT_UNKNOWN;
	}

	if ((keys->flags & BT_KEYS_CENTRAL_ADDR_RES_SUPPORT) != 0) {
		return BT_LE_ADDR_RES_SUPPORT_YES;
	}

	return BT_LE_ADDR_RES_SUPPORT_NO;
}

void bt_keys_foreach_type(enum bt_keys_type type, void (*func)(struct bt_keys *keys, void *data),
			  void *data)
{
	int i;

	__ASSERT_NO_MSG(func != NULL);

	for (i = 0; i < ARRAY_SIZE(key_pool); i++) {
		if ((key_pool[i].keys & type)) {
			func(&key_pool[i], data);
		}
	}
}

struct bt_keys *bt_keys_find(enum bt_keys_type type, uint8_t id, const bt_addr_le_t *addr)
{
	int i;

	__ASSERT_NO_MSG(addr != NULL);

	LOG_DBG("type %d %s", type, bt_addr_le_str(addr));

	for (i = 0; i < ARRAY_SIZE(key_pool); i++) {
		if ((key_pool[i].keys & type) && key_pool[i].id == id &&
		    bt_addr_le_eq(&key_pool[i].addr, addr)) {
			return &key_pool[i];
		}
	}

	return NULL;
}

struct bt_keys *bt_keys_get_type(enum bt_keys_type type, uint8_t id, const bt_addr_le_t *addr)
{
	struct bt_keys *keys;

	__ASSERT_NO_MSG(addr != NULL);

	LOG_DBG("type %d %s", type, bt_addr_le_str(addr));

	keys = bt_keys_find(type, id, addr);
	if (keys) {
		return keys;
	}

	keys = bt_keys_get_addr(id, addr);
	if (!keys) {
		return NULL;
	}

	bt_keys_add_type(keys, type);

	return keys;
}

struct bt_keys *bt_keys_find_irk(uint8_t id, const bt_addr_le_t *addr)
{
	int i;

	__ASSERT_NO_MSG(addr != NULL);

	LOG_DBG("%s", bt_addr_le_str(addr));

	if (!bt_addr_le_is_rpa(addr)) {
		return NULL;
	}

	for (i = 0; i < ARRAY_SIZE(key_pool); i++) {
		if (!(key_pool[i].keys & BT_KEYS_IRK)) {
			continue;
		}

		if (key_pool[i].id == id &&
		    bt_addr_eq(&addr->a, &key_pool[i].irk.rpa)) {
			LOG_DBG("cached RPA %s for %s", bt_addr_str(&key_pool[i].irk.rpa),
				bt_addr_le_str(&key_pool[i].addr));
			return &key_pool[i];
		}
	}

	for (i = 0; i < ARRAY_SIZE(key_pool); i++) {
		if (!(key_pool[i].keys & BT_KEYS_IRK)) {
			continue;
		}

		if (key_pool[i].id != id) {
			continue;
		}

		if (bt_addr_matches_irk(&addr->a, key_pool[i].irk.val)) {
			LOG_DBG("RPA %s matches %s", bt_addr_str(&key_pool[i].irk.rpa),
				bt_addr_le_str(&key_pool[i].addr));

			bt_addr_copy(&key_pool[i].irk.rpa, &addr->a);

			return &key_pool[i];
		}
	}

	LOG_DBG("No IRK for %s", bt_addr_le_str(addr));

	return NULL;
}

struct bt_keys *bt_keys_find_addr(uint8_t id, const bt_addr_le_t *addr)
{
	int i;

	__ASSERT_NO_MSG(addr != NULL);

	LOG_DBG("%s", bt_addr_le_str(addr));

	for (i = 0; i < ARRAY_SIZE(key_pool); i++) {
		if (key_pool[i].id == id &&
		    bt_addr_le_eq(&key_pool[i].addr, addr)) {
			return &key_pool[i];
		}
	}

	return NULL;
}

void bt_keys_add_type(struct bt_keys *keys, enum bt_keys_type type)
{
	__ASSERT_NO_MSG(keys != NULL);

	keys->keys |= type;
}

/* The part of clearing an entry that waits for the Controller or for the
 * settings backend. The entry stays allocated to its ID and address.
 */
static void clear_ext(struct bt_keys *keys)
{
	if ((keys->state & BT_KEYS_ID_ADDED) != 0U) {
		bt_id_del(keys);
	}

	if (IS_ENABLED(CONFIG_BT_SETTINGS)) {
		/* Delete stored keys from flash */
		bt_settings_delete_keys(keys->id, &keys->addr);
	}
}

void bt_keys_clear(struct bt_keys *keys)
{
	__ASSERT_NO_MSG(keys != NULL);

	LOG_DBG("%s (keys 0x%04x)", bt_addr_le_str(&keys->addr), keys->keys);

	clear_ext(keys);

	(void)memset(keys, 0, sizeof(*keys));
}

struct keys_user_data {
	const struct bt_keys *keys;
	bool found;
};

static void find_keys_user(struct bt_conn *conn, void *data)
{
	struct keys_user_data *kdata = data;

	if (conn->le.keys == kdata->keys) {
		kdata->found = true;
	}
}

/* Whether conn->le.keys of an LE connection points to keys */
static bool used_by_conn(const struct bt_keys *keys)
{
	struct keys_user_data kdata = {
		.keys = keys,
		.found = false,
	};

	bt_conn_foreach(BT_CONN_TYPE_LE, find_keys_user, &kdata);

	return kdata.found;
}

/* Whether the entry holds a bond: debug keys do not unless they are stored */
static bool keys_hold_bond(const struct bt_keys *keys)
{
	return keys->keys != 0U &&
	       (IS_ENABLED(CONFIG_BT_STORE_DEBUG_KEYS) || (keys->flags & BT_KEYS_DEBUG) == 0U);
}

/* An encrypted LE link in these states has yet to release its entry, see bt_keys_detach_conn() */
static bool conn_keeps_keys(const struct bt_conn *conn)
{
	return conn->encrypt != 0U &&
	       (conn->state == BT_CONN_CONNECTED || conn->state == BT_CONN_DISCONNECTING ||
		conn->state == BT_CONN_DISCONNECT_COMPLETE);
}

/* Run clear_ext() on a copy of an entry, without pool_lock. Returns whether it
 * removed the peer from the resolving list. The entry keeps BT_KEYS_ID_ADDED
 * until the caller records the removal, so that a rebuild of the list by
 * id_del() meanwhile adds the peer again.
 */
static bool clear_ext_copy(struct bt_keys *copy)
{
	bool id_added = (copy->state & BT_KEYS_ID_ADDED) != 0U;

	clear_ext(copy);

	return id_added && (copy->state & BT_KEYS_ID_ADDED) == 0U;
}

/* Whether the entry is free */
static bool keys_free(const struct bt_keys *keys)
{
	return bt_addr_le_eq(&keys->addr, BT_ADDR_LE_ANY);
}

/* Whether the entry is still allocated to the peer of the copy */
static bool keys_match(const struct bt_keys *keys, const struct bt_keys *copy)
{
	return keys->id == copy->id && bt_addr_le_eq(&keys->addr, &copy->addr);
}

/* Clear the keys of an entry that stays allocated to its ID and address */
static void clear_keys_keep_addr(struct bt_keys *keys)
{
	/* The peer can still be on the resolving list: a later clear removes it */
	keys->state &= BT_KEYS_ID_ADDED;
	(void)memset(keys->storage_start, 0, BT_KEYS_STORAGE_LEN);
	keys->cfg_version = STORAGE_CFG_VERSION;
	sys_put_le24(STORAGE_CFG_FLAGS, keys->cfg_flags);
}

/* Finish clearing an entry that clear_ext_copy() has cleared by its copy.
 * Called with pool_lock held.
 */
static void clear_commit(struct bt_keys *keys, const struct bt_keys *copy, bool id_removed,
			 struct bt_conn *conn)
{
	/* Freed meanwhile */
	if (!keys_match(keys, copy)) {
		return;
	}

	if (id_removed) {
		keys->state &= ~BT_KEYS_ID_ADDED;
	}

	if (conn != NULL && conn_keeps_keys(conn) &&
	    (conn->le.keys == keys || conn->le.keys == NULL)) {
		clear_keys_keep_addr(keys);
		conn->le.keys = keys;
		return;
	}

	if (conn != NULL && conn->le.keys == keys) {
		conn->le.keys = NULL;
	}

	/* Another LE connection with the peer uses it, and releases it later */
	if (used_by_conn(keys)) {
		clear_keys_keep_addr(keys);
	} else {
		(void)memset(keys, 0, sizeof(*keys));
	}
}

void bt_keys_take_conn(struct bt_conn *conn, uint8_t *id, bt_addr_le_t *addr)
{
	k_spinlock_key_t key;

	key = k_spin_lock(&pool_lock);

	if (conn->le.keys != NULL && !keys_free(conn->le.keys)) {
		*id = conn->le.keys->id;
		bt_addr_le_copy(addr, &conn->le.keys->addr);
	}

	conn->le.keys = NULL;

	k_spin_unlock(&pool_lock, key);
}

bool bt_keys_clear_peer(uint8_t id, const bt_addr_le_t *addr, struct bt_conn *conn)
{
	struct bt_keys copy;
	struct bt_keys *keys;
	k_spinlock_key_t key;
	bool id_removed;
	bool bonded;

	key = k_spin_lock(&pool_lock);

	keys = (conn != NULL) ? conn->le.keys : NULL;
	if (keys == NULL) {
		keys = bt_keys_find_addr(id, addr);
	}

	if (keys == NULL || keys_free(keys)) {
		k_spin_unlock(&pool_lock, key);
		return false;
	}

	bonded = keys->keys != 0U;
	copy = *keys;

	k_spin_unlock(&pool_lock, key);

	id_removed = clear_ext_copy(&copy);

	key = k_spin_lock(&pool_lock);
	clear_commit(keys, &copy, id_removed, conn);
	k_spin_unlock(&pool_lock, key);

	return bonded;
}

void bt_keys_clear_conn(struct bt_conn *conn)
{
	struct bt_keys copy;
	struct bt_keys *keys;
	k_spinlock_key_t key;
	bool id_removed;

	key = k_spin_lock(&pool_lock);

	keys = conn->le.keys;
	if (keys == NULL || keys_free(keys)) {
		k_spin_unlock(&pool_lock, key);
		return;
	}

	copy = *keys;

	k_spin_unlock(&pool_lock, key);

	id_removed = clear_ext_copy(&copy);

	key = k_spin_lock(&pool_lock);
	clear_commit(keys, &copy, id_removed, conn);
	k_spin_unlock(&pool_lock, key);
}

/* Detach conn->le.keys from its entry, from an entry with a bond only if
 * bond_too, and free an entry without a bond that no other LE connection uses.
 */
static void release(struct bt_conn *conn, bool bond_too)
{
	struct bt_keys copy;
	struct bt_keys *keys;
	k_spinlock_key_t key;
	bool id_removed;

	key = k_spin_lock(&pool_lock);

	keys = conn->le.keys;
	if (keys == NULL || (!bond_too && keys_hold_bond(keys))) {
		k_spin_unlock(&pool_lock, key);
		return;
	}

	conn->le.keys = NULL;

	if (keys_free(keys) || keys_hold_bond(keys) || used_by_conn(keys)) {
		k_spin_unlock(&pool_lock, key);
		return;
	}

	copy = *keys;

	k_spin_unlock(&pool_lock, key);

	id_removed = clear_ext_copy(&copy);

	key = k_spin_lock(&pool_lock);

	/* Unless it was freed, or a connection with the peer uses it, meanwhile */
	if (keys_match(keys, &copy)) {
		if (id_removed) {
			keys->state &= ~BT_KEYS_ID_ADDED;
		}

		if (!keys_hold_bond(keys) && !used_by_conn(keys)) {
			(void)memset(keys, 0, sizeof(*keys));
		}
	}

	k_spin_unlock(&pool_lock, key);
}

void bt_keys_release_conn(struct bt_conn *conn)
{
	release(conn, false);
}

void bt_keys_detach_conn(struct bt_conn *conn)
{
	release(conn, true);
}

#if defined(CONFIG_BT_SETTINGS)
int bt_keys_store(struct bt_keys *keys)
{
	int err;

	__ASSERT_NO_MSG(keys != NULL);

	err = bt_settings_store_keys(keys->id, &keys->addr, keys->storage_start,
				     BT_KEYS_STORAGE_LEN);
	if (err) {
		LOG_ERR("Failed to save keys (err %d)", err);
		return err;
	}

	LOG_DBG("Stored keys for %s", bt_addr_le_str(&keys->addr));

	return 0;
}

static int keys_set(const char *name, size_t len_rd, settings_read_cb read_cb,
		    void *cb_arg)
{
	struct bt_keys *keys;
	bt_addr_le_t addr;
	uint8_t id;
	ssize_t len;
	int err;
	char val[BT_KEYS_STORAGE_LEN];
	const char *next;

	if (!name) {
		LOG_ERR("Insufficient number of arguments");
		return -EINVAL;
	}

	len = read_cb(cb_arg, val, sizeof(val));
	if (len < 0) {
		LOG_ERR("Failed to read value (err %zd)", len);
		return -EINVAL;
	}

	LOG_DBG("name %s val %s", name, (len) ? bt_hex(val, sizeof(val)) : "(null)");

	err = bt_settings_decode_key(name, &addr);
	if (err) {
		LOG_ERR("Unable to decode address %s", name);
		return -EINVAL;
	}

	settings_name_next(name, &next);

	if (!next) {
		id = BT_ID_DEFAULT;
	} else {
		unsigned long next_id = strtoul(next, NULL, 10);

		if (next_id >= CONFIG_BT_ID_MAX) {
			LOG_ERR("Invalid local identity %lu", next_id);
			return -EINVAL;
		}

		id = (uint8_t)next_id;
	}

	if (!len) {
		keys = bt_keys_find(BT_KEYS_ALL, id, &addr);
		if (keys) {
			(void)memset(keys, 0, sizeof(*keys));
			LOG_DBG("Cleared keys for %s", bt_addr_le_str(&addr));
		} else {
			LOG_WRN("Unable to find deleted keys for %s", bt_addr_le_str(&addr));
		}

		return 0;
	}

	keys = bt_keys_get_addr(id, &addr);
	if (!keys) {
		LOG_ERR("Failed to allocate keys for %s", bt_addr_le_str(&addr));
		return -ENOMEM;
	}
	if (len != BT_KEYS_STORAGE_LEN) {
		if ((uint8_t)val[0] < (uint8_t)STORAGE_CFG_VERSION_MIN &&
		    len == BT_KEYS_STORAGE_LEN_COMPAT) {
			/* This check migrates keys without configuration flags to the new format
			 * granted only the configuration version and flags are missing. Older keys
			 * are recognized by the first octet being the enc_size field.
			 */
			LOG_DBG("Keys for %s do not have configuration flags, adding automatically",
				bt_addr_le_str(&addr));
			keys->cfg_version = STORAGE_CFG_VERSION;
			sys_put_le24(STORAGE_CFG_FLAGS, keys->cfg_flags);
			memcpy((char *)keys + offsetof(struct bt_keys, enc_size), val, len);
		} else if (IS_ENABLED(CONFIG_BT_KEYS_OVERWRITE_OLDEST) &&
			   len == BT_KEYS_STORAGE_LEN_COMPAT) {
			/* Load shorter structure for compatibility with old
			 * records format with no counter.
			 */
			LOG_WRN("Keys for %s have no aging counter", bt_addr_le_str(&addr));
			memcpy(keys->storage_start, val, len);
		} else {
			LOG_ERR("Invalid key length %zd != %zu", len, BT_KEYS_STORAGE_LEN);
			bt_keys_clear(keys);

			return -EINVAL;
		}
	} else if (IS_ENABLED(CONFIG_BT_SMP_SC_PAIR_ONLY) &&
		   (uint8_t)val[0] < (uint8_t)STORAGE_CFG_VERSION_MIN) {
		/* Migrate `bt_keys` stored with extra data to the new format in the most common
		 * scenario where legacy pairing support is disabled. This allows to still properly
		 * load and use the keys after firmware upgrade.
		 */
		size_t load_size = BT_KEYS_STORAGE_LEN_COMPAT;

		if (IS_ENABLED(CONFIG_BT_KEYS_OVERWRITE_OLDEST)) {
			/* Restoring aging counter is not implemented for this use-case. */
			LOG_WRN("Skip aging counter - keys for %s", bt_addr_le_str(&addr));
			/* `aging_counter` is an `uint32_t` */
			load_size -= sizeof(uint32_t);
		}

		if (len >= load_size) {
			LOG_DBG("Adding configuration flags to keys for %s", bt_addr_le_str(&addr));
			keys->cfg_version = STORAGE_CFG_VERSION;
			sys_put_le24(STORAGE_CFG_FLAGS, keys->cfg_flags);
			(void)memcpy((char *)keys + offsetof(struct bt_keys, enc_size),
				     val, load_size);
			/* Ensure no unsupported key types are set. */
			keys->keys &= (BT_KEYS_IRK | BT_KEYS_LTK_P256);
			if ((keys->keys & BT_KEYS_LTK_P256) == 0U) {
				LOG_WRN("Dropping keys for %s, no SC LTK", bt_addr_le_str(&addr));
				bt_keys_clear(keys);
				return -EINVAL;
			}
		}
	} else {
		memcpy(keys->storage_start, val, len);
	}

	/* Some Kconfig options can change the size of the keys structure. This check will clear
	 * the stored keys if the config flags are not matching between firmware updates.
	 */
	if ((keys->cfg_version != STORAGE_CFG_VERSION) ||
	    (sys_get_le24(keys->cfg_flags) != STORAGE_CFG_FLAGS)) {
		LOG_ERR("Stored keys for %s do not match current config flags or version",
			bt_addr_le_str(&addr));
		bt_keys_clear(keys);
		return -EINVAL;
	}

	/* As of Core v6.2, authenticated keys are only valid for OOB or LE SC pairing
	 * methods. This check ensures that keys are valid if a device is updated from a
	 * previous version that did not enforce this requirement.
	 */
	if ((keys->flags & BT_KEYS_AUTHENTICATED) &&
	    !(keys->flags & (BT_KEYS_OOB | BT_KEYS_SC))) {
		LOG_WRN("The keys for %s are downgraded to unauthenticated as they no longer meet "
			"authentication requirements",
			bt_addr_le_str(&addr));
		keys->flags &= ~BT_KEYS_AUTHENTICATED;
	}

	LOG_DBG("Successfully restored keys for %s", bt_addr_le_str(&addr));
#if defined(CONFIG_BT_KEYS_OVERWRITE_OLDEST)
	if (aging_counter_val < keys->aging_counter) {
		aging_counter_val = keys->aging_counter;
	}
#endif  /* CONFIG_BT_KEYS_OVERWRITE_OLDEST */
	return 0;
}

static void id_add(struct bt_keys *keys, void *user_data)
{
	__ASSERT_NO_MSG(keys != NULL);

	if ((keys->state & BT_KEYS_ID_ADDED) != 0U) {
		return;
	}

	/* Only mark as pending here. Keys are added to the controller RL on
	 * demand when advertising or scanning starts, avoiding bt_id_add()
	 * blocking settings_load() on HCI.
	 */
	bt_id_pending_keys_update_set(keys, BT_KEYS_ID_PENDING_ADD);
}

static int keys_commit(void)
{
	/* We do this in commit() rather than add() since add() may get
	 * called multiple times for the same address, especially if
	 * the keys were already removed.
	 */
	if (IS_ENABLED(CONFIG_BT_CENTRAL) && IS_ENABLED(CONFIG_BT_PRIVACY)) {
		bt_keys_foreach_type(BT_KEYS_ALL, id_add, NULL);
	} else {
		bt_keys_foreach_type(BT_KEYS_IRK, id_add, NULL);
	}

	return 0;
}

BT_SETTINGS_DEFINE(keys, "keys", keys_set, keys_commit);

#endif /* CONFIG_BT_SETTINGS */

#if defined(CONFIG_BT_KEYS_OVERWRITE_OLDEST)
void bt_keys_update_usage(uint8_t id, const bt_addr_le_t *addr)
{
	__ASSERT_NO_MSG(addr != NULL);

	struct bt_keys *keys = bt_keys_find_addr(id, addr);

	if (!keys) {
		return;
	}

	if (last_keys_updated == keys) {
		return;
	}

	keys->aging_counter = ++aging_counter_val;
	last_keys_updated = keys;

	LOG_DBG("Aging counter for %s is set to %u", bt_addr_le_str(addr), keys->aging_counter);

	/* An entry without keys is no bond: it is kept only for an encrypted
	 * link until its teardown, see bt_keys_clear_peer().
	 */
	if (IS_ENABLED(CONFIG_BT_KEYS_SAVE_AGING_COUNTER_ON_PAIRING) && keys->keys != 0U) {
		bt_keys_store(keys);
	}
}

#endif  /* CONFIG_BT_KEYS_OVERWRITE_OLDEST */

#if defined(CONFIG_BT_LOG_SNIFFER_INFO)
void bt_keys_show_sniffer_info(struct bt_keys *keys, void *data)
{
	uint8_t ltk[16];

	__ASSERT_NO_MSG(keys != NULL);

	if (keys->keys & BT_KEYS_LTK_P256) {
		sys_memcpy_swap(ltk, keys->ltk.val, keys->enc_size);
		LOG_INF("SC LTK: 0x%s", bt_hex(ltk, keys->enc_size));
	}

#if !defined(CONFIG_BT_SMP_SC_PAIR_ONLY)
	if (keys->keys & BT_KEYS_PERIPH_LTK) {
		sys_memcpy_swap(ltk, keys->periph_ltk.val, keys->enc_size);
		LOG_INF("Legacy LTK: 0x%s (peripheral)", bt_hex(ltk, keys->enc_size));
	}
#endif /* !CONFIG_BT_SMP_SC_PAIR_ONLY */

	if (keys->keys & BT_KEYS_LTK) {
		sys_memcpy_swap(ltk, keys->ltk.val, keys->enc_size);
		LOG_INF("Legacy LTK: 0x%s (central)", bt_hex(ltk, keys->enc_size));
	}
}
#endif /* defined(CONFIG_BT_LOG_SNIFFER_INFO) */

#ifdef ZTEST_UNITTEST
struct bt_keys *bt_keys_get_key_pool(void)
{
	return key_pool;
}

#if defined(CONFIG_BT_KEYS_OVERWRITE_OLDEST)
uint32_t bt_keys_get_aging_counter_val(void)
{
	return aging_counter_val;
}

struct bt_keys *bt_keys_get_last_keys_updated(void)
{
	return last_keys_updated;
}
#endif /* CONFIG_BT_KEYS_OVERWRITE_OLDEST */
#endif /* ZTEST_UNITTEST */
