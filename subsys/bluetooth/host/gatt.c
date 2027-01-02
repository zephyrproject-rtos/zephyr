/* gatt.c - Generic Attribute Profile handling */

/*
 * Copyright (c) 2015-2016 Intel Corporation
 * Copyright (c) 2023 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "sys/types.h"
#include <errno.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <zephyr/autoconf.h>
#include <zephyr/bluetooth/addr.h>
#include <zephyr/bluetooth/att.h>
#include <zephyr/bluetooth/hci.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/classic/classic.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/hci_types.h>
#include <zephyr/bluetooth/uuid.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net_buf.h>
#include <zephyr/settings/settings.h>
#include <zephyr/sys/__assert.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/iterable_sections.h>
#include <zephyr/sys/slist.h>
#include <zephyr/sys/util.h>
#include <zephyr/sys/util_macro.h>
#include <zephyr/sys/clock.h>
#include <zephyr/toolchain.h>

#if defined(CONFIG_BT_GATT_CACHING)
#include <psa/crypto.h>
#include <psa/crypto_struct.h>
#include <psa/crypto_types.h>
#include <psa/crypto_values.h>
#endif /* CONFIG_BT_GATT_CACHING */

#include "att_internal.h"
#include "conn_internal.h"
#include "common/bt_str.h"
#include "gatt_internal.h"
#include "hci_core.h"
#include "keys.h"
#include "common/long_wq.h"
#include "l2cap_internal.h"
#include "settings.h"
#include "smp.h"

#define LOG_LEVEL CONFIG_BT_GATT_LOG_LEVEL
LOG_MODULE_REGISTER(bt_gatt);

#define SC_TIMEOUT	K_MSEC(10)
#define DB_HASH_TIMEOUT	K_MSEC(10)
/* The value of db_hash.hash_generation before the first computation */
#define DB_HASH_GENERATION_NONE 0U

static uint16_t last_static_handle;

#if defined(CONFIG_BT_ATT_BR)
/* GATT state is keyed by bt_addr_le_t. A BR/EDR peer is stored with its
 * BD_ADDR as a public address, the same convention as the BR/EDR link keys
 * in the settings (classic/keys_br.c). These two functions are the only
 * place where the conversion is done.
 */
static void gatt_br_addr_to_peer(const bt_addr_t *addr, bt_addr_le_t *peer)
{
	peer->type = BT_ADDR_LE_PUBLIC;
	bt_addr_copy(&peer->a, addr);
}

/* BD_ADDR of a stored peer, or NULL if the peer cannot be a BR/EDR peer */
static const bt_addr_t *gatt_br_peer_to_addr(uint8_t id, const bt_addr_le_t *peer)
{
	if (id != BT_ID_DEFAULT || peer->type != BT_ADDR_LE_PUBLIC) {
		return NULL;
	}

	return &peer->a;
}

/* Storage for the peer addresses returned by gatt_br_conn_dst() */
static bt_addr_le_t br_peer_addr[CONFIG_BT_MAX_CONN];

static const bt_addr_le_t *gatt_br_conn_dst(const struct bt_conn *conn)
{
	bt_addr_le_t *peer = &br_peer_addr[bt_conn_index(conn)];

	gatt_br_addr_to_peer(&conn->br.dst, peer);

	return peer;
}

static bool gatt_br_conn_is_peer(const struct bt_conn *conn, uint8_t id, const bt_addr_le_t *peer)
{
	const bt_addr_t *addr = gatt_br_peer_to_addr(id, peer);

	return addr != NULL && id == conn->id && bt_addr_eq(addr, &conn->br.dst);
}

static bool gatt_br_bond_exists(uint8_t id, const bt_addr_le_t *peer)
{
	const bt_addr_t *addr = gatt_br_peer_to_addr(id, peer);
	struct bt_conn *conn;
	bool bonded;

	if ((addr == NULL) || !bt_br_bond_exists(addr)) {
		return false;
	}

	/* The link key of a pairing without bonding is kept until its ACL
	 * has disconnected, and GATT handles the disconnection before.
	 */
	conn = bt_conn_lookup_addr_br(addr);
	if (conn == NULL) {
		return true;
	}

	bonded = !atomic_test_bit(conn->flags, BT_CONN_BR_NOBOND);
	bt_conn_unref(conn);

	return bonded;
}

/* A BR/EDR connection is a GATT peer only while its ATT bearer is connected */
static struct bt_conn *gatt_br_conn_lookup(uint8_t id, const bt_addr_le_t *peer)
{
	const bt_addr_t *addr = gatt_br_peer_to_addr(id, peer);
	struct bt_conn *conn;

	if (addr == NULL) {
		return NULL;
	}

	conn = bt_conn_lookup_addr_br(addr);
	if (conn != NULL && !bt_att_br_chan_connected(conn)) {
		bt_conn_drop(&conn);
	}

	return conn;
}

/* The BR/EDR counterpart of bt_gatt_le_bond_deleted() */
static void gatt_br_bond_deleted(const bt_addr_t *addr)
{
	bt_addr_le_t peer;

	gatt_br_addr_to_peer(addr, &peer);

	/* The LE bond of a dual-mode peer uses the same state */
	if (bt_le_bond_exists(BT_ID_DEFAULT, &peer)) {
		return;
	}

	(void)bt_gatt_clear(BT_ID_DEFAULT, &peer);
}
#endif /* CONFIG_BT_ATT_BR */

/* Accessors for the peer identity that GATT state is keyed by */
static const bt_addr_le_t *gatt_conn_dst(const struct bt_conn *conn)
{
#if defined(CONFIG_BT_ATT_BR)
	if (bt_conn_is_br(conn)) {
		return gatt_br_conn_dst(conn);
	}
#endif /* CONFIG_BT_ATT_BR */

	return &conn->le.dst;
}

static bool gatt_conn_is_peer(const struct bt_conn *conn, uint8_t id, const bt_addr_le_t *peer)
{
#if defined(CONFIG_BT_ATT_BR)
	if (bt_conn_is_br(conn)) {
		return gatt_br_conn_is_peer(conn, id, peer);
	}
#endif /* CONFIG_BT_ATT_BR */

	return bt_conn_is_peer_addr_le(conn, id, peer);
}

static bool gatt_bond_exists(uint8_t id, const bt_addr_le_t *peer)
{
	if (bt_le_bond_exists(id, peer)) {
		return true;
	}

#if defined(CONFIG_BT_ATT_BR)
	return gatt_br_bond_exists(id, peer);
#else
	return false;
#endif /* CONFIG_BT_ATT_BR */
}

#if defined(CONFIG_BT_SMP)
/* The key that tells Insufficient Encryption from Insufficient Authentication
 * on an unencrypted link: an LTK on LE, a link key on BR/EDR
 */
static bool gatt_conn_key_present(const struct bt_conn *conn)
{
#if defined(CONFIG_BT_ATT_BR)
	if (bt_conn_is_br(conn)) {
		return conn->br.link_key != NULL;
	}
#endif /* CONFIG_BT_ATT_BR */

	return bt_conn_ltk_present(conn);
}

/* The key of the link comes from (LE) Secure Connections */
static bool gatt_conn_key_sc(const struct bt_conn *conn)
{
	const struct bt_keys *keys;

#if defined(CONFIG_BT_ATT_BR)
	if (bt_conn_is_br(conn)) {
		return (conn->br.link_key != NULL) &&
		       ((conn->br.link_key->flags & BT_LINK_KEY_SC) != 0U);
	}
#endif /* CONFIG_BT_ATT_BR */

	keys = conn->le.keys;

	return (keys != NULL) && ((keys->flags & BT_KEYS_SC) != 0);
}
#endif /* CONFIG_BT_SMP */

static bool gatt_conn_bonded(const struct bt_conn *conn)
{
	return gatt_bond_exists(conn->id, gatt_conn_dst(conn));
}

/* Look up a connection with an ATT bearer to a peer of the GATT state */
static struct bt_conn *gatt_conn_lookup(uint8_t id, const bt_addr_le_t *peer)
{
	struct bt_conn *conn = bt_conn_lookup_addr_le(id, peer);

#if defined(CONFIG_BT_ATT_BR)
	/* A pending or disconnected LE connection does not hide a BR/EDR one */
	if (conn == NULL || conn->state != BT_CONN_CONNECTED) {
		struct bt_conn *br_conn = gatt_br_conn_lookup(id, peer);

		if (br_conn != NULL) {
			if (conn != NULL) {
				bt_conn_unref(conn);
			}

			conn = br_conn;
		}
	}
#endif /* CONFIG_BT_ATT_BR */

	return conn;
}

static struct bt_conn *gatt_conn_lookup_connected(uint8_t id, const bt_addr_le_t *peer)
{
	struct bt_conn *conn = bt_conn_lookup_state_le(id, peer, BT_CONN_CONNECTED);

#if defined(CONFIG_BT_ATT_BR)
	if (conn == NULL) {
		conn = gatt_br_conn_lookup(id, peer);
		if (conn != NULL && conn->state != BT_CONN_CONNECTED) {
			bt_conn_drop(&conn);
		}
	}
#endif /* CONFIG_BT_ATT_BR */

	return conn;
}

/* Whether the other connection of a dual-mode peer, LE or BR/EDR with its ATT
 * bearer, is up and so uses the GATT state that both share
 */
static bool gatt_peer_other_conn(const struct bt_conn *conn)
{
#if defined(CONFIG_BT_ATT_BR)
	const bt_addr_le_t *peer = gatt_conn_dst(conn);
	struct bt_conn *other;
	bool found;

	if (bt_conn_is_br(conn)) {
		other = bt_conn_lookup_state_le(conn->id, peer, BT_CONN_CONNECTED);
	} else {
		other = gatt_br_conn_lookup(conn->id, peer);
	}

	found = (other != NULL) && (other != conn) && (other->state == BT_CONN_CONNECTED);

	if (other != NULL) {
		bt_conn_unref(other);
	}

	return found;
#else
	ARG_UNUSED(conn);

	return false;
#endif /* CONFIG_BT_ATT_BR */
}

/* Persistent storage format for GATT CCC */
struct ccc_store {
	uint16_t handle;
	uint16_t value;
};

struct gatt_sub {
	uint8_t id;
	bt_addr_le_t peer;
	sys_slist_t list;
};

#if defined(CONFIG_BT_GATT_CLIENT)
#define SUB_MAX (CONFIG_BT_MAX_PAIRED + CONFIG_BT_MAX_CONN)
#else
#define SUB_MAX 0
#endif /* CONFIG_BT_GATT_CLIENT */

/**
 * Entry x is free for reuse whenever (subscriptions[x].peer == BT_ADDR_LE_ANY).
 * Invariant: (sys_slist_is_empty(subscriptions[x].list))
 *              <=> (subscriptions[x].peer == BT_ADDR_LE_ANY).
 */
static struct gatt_sub subscriptions[SUB_MAX];

/* What an iteration over the subscriptions on the RX workqueue goes to next. A
 * callback or a wait during it can outlast that subscription, so removing a
 * subscription moves this on.
 */
static struct bt_gatt_subscribe_params *sub_iter_next;
static sys_slist_t callback_list = SYS_SLIST_STATIC_INIT(&callback_list);

#if defined(CONFIG_BT_GATT_DYNAMIC_DB)
static sys_slist_t db;

/* Held while db is iterated or changed, and for db_iters. Changes are also
 * made under the host lock, so code that holds the host lock can read db
 * without it. It is never held while another lock is taken or while the stack
 * calls out of the GATT core, so that it can be taken under any other lock, as
 * in the settings handlers that iterate db.
 */
static K_MUTEX_DEFINE(db_mutex);

static void db_lock(void)
{
	__maybe_unused int err = k_mutex_lock(&db_mutex, K_FOREVER);

	__ASSERT(err == 0, "failed to lock the GATT database (err %d)", err);
}

static void db_unlock(void)
{
	__maybe_unused int err = k_mutex_unlock(&db_mutex);

	__ASSERT(err == 0, "failed to unlock the GATT database (err %d)", err);
}

#define DB_LOCK_ASSERT()                                                                           \
	__ASSERT(db_mutex.owner == k_current_get(), "GATT database lock not held by %p",           \
		 k_current_get())

/* An iteration of db lets go of db_mutex while it calls back into an
 * attribute. This record of it keeps other threads from unregistering svc
 * meanwhile, so that the iteration can carry on from svc, and the callback can
 * use svc. The thread itself can unregister svc from the callback: the iteration
 * then finds its place again by handle, and the record goes on keeping other
 * threads out, in case the callback registers svc again.
 */
struct db_iter {
	sys_snode_t node;
	const struct bt_gatt_service *svc;
	k_tid_t thread;
	bool svc_unregistered;
};

static sys_slist_t db_iters;
#endif /* CONFIG_BT_GATT_DYNAMIC_DB */

enum gatt_global_flags {
	GATT_INITIALIZED,
	GATT_SERVICE_INITIALIZED,

	GATT_NUM_FLAGS,
};

static ATOMIC_DEFINE(gatt_flags, GATT_NUM_FLAGS);

#if defined (CONFIG_BT_GAP_PERIPHERAL_PREF_PARAMS)
/* This checks if the range entered is valid */
BUILD_ASSERT(!(CONFIG_BT_PERIPHERAL_PREF_MIN_INT > 3200 &&
	     CONFIG_BT_PERIPHERAL_PREF_MIN_INT < 0xffff));
BUILD_ASSERT(!(CONFIG_BT_PERIPHERAL_PREF_MAX_INT > 3200 &&
	     CONFIG_BT_PERIPHERAL_PREF_MAX_INT < 0xffff));
BUILD_ASSERT(!(CONFIG_BT_PERIPHERAL_PREF_TIMEOUT > 3200 &&
	     CONFIG_BT_PERIPHERAL_PREF_TIMEOUT < 0xffff));
BUILD_ASSERT((CONFIG_BT_PERIPHERAL_PREF_MIN_INT == 0xffff) ||
	     (CONFIG_BT_PERIPHERAL_PREF_MIN_INT <=
	     CONFIG_BT_PERIPHERAL_PREF_MAX_INT));
BUILD_ASSERT((CONFIG_BT_PERIPHERAL_PREF_TIMEOUT * 4U) >
	     ((1U + CONFIG_BT_PERIPHERAL_PREF_LATENCY) *
	      CONFIG_BT_PERIPHERAL_PREF_MAX_INT));
#endif
struct sc_data {
	uint16_t start;
	uint16_t end;
} __packed;

struct gatt_sc_cfg {
	uint8_t		id;
	bt_addr_le_t	peer;
	struct {
		uint16_t		start;
		uint16_t		end;
	} data;
};

#if defined(CONFIG_BT_GATT_SERVICE_CHANGED)
#define SC_CFG_MAX (CONFIG_BT_MAX_PAIRED + CONFIG_BT_MAX_CONN)
#else
#define SC_CFG_MAX 0
#endif
static struct gatt_sc_cfg sc_cfg[SC_CFG_MAX];
BUILD_ASSERT(sizeof(struct sc_data) == sizeof(sc_cfg[0].data));

/* Saved entry that the restored Service Changed indication waiting for
 * completion on each connection clears when it is confirmed. A range added
 * to the entry meanwhile takes this away, so that the range is kept.
 */
static struct gatt_sc_cfg *sc_restore_target[CONFIG_BT_MAX_CONN];

static void sc_restore_invalidate(const struct gatt_sc_cfg *cfg)
{
	for (size_t i = 0; i < ARRAY_SIZE(sc_restore_target); i++) {
		if (sc_restore_target[i] == cfg) {
			sc_restore_target[i] = NULL;
		}
	}
}

enum {
	SC_RANGE_CHANGED,    /* SC range changed */
	SC_INDICATE_PENDING, /* SC indicate pending */
	SC_LOAD,	     /* SC has been loaded from settings */
	SC_WAIT_SETTINGS,    /* Waiting for the bonds to be loaded from settings */

	DB_HASH_LOAD,        /* Database hash loaded from settings. */
	DB_HASH_LOAD_PROC,   /* DB hash loaded from settings has been processed. */
	DB_HASH_STORE,       /* DB hash differs from settings and is to be stored. */

	/* Total number of flags - must be at the end of the enum */
	SC_NUM_FLAGS,
};

#if defined(CONFIG_BT_GATT_SERVICE_CHANGED)
static struct gatt_sc {
	uint16_t start;
	uint16_t end;
	struct k_work_delayable work;

	ATOMIC_DEFINE(flags, SC_NUM_FLAGS);
	/* Number of the last dispatch of sc_process(). Its responses carry it, so
	 * that one of an older dispatch does not end the pending one.
	 */
	uint32_t dispatch;
} gatt_sc;

/* Parameters that bt_gatt_cancel() looks for, see gatt_indicate_sc() */
BUILD_ASSERT(__alignof__(struct bt_gatt_exchange_params) > 1 &&
	     __alignof__(struct bt_gatt_discover_params) > 1 &&
	     __alignof__(struct bt_gatt_read_params) > 1 &&
	     __alignof__(struct bt_gatt_write_params) > 1 &&
	     __alignof__(struct bt_gatt_subscribe_params) > 1,
	     "Service Changed tokens must not match parameter addresses");
#endif /* defined(CONFIG_BT_GATT_SERVICE_CHANGED) */

struct notify_data {
	const struct bt_gatt_attr *attr;
	uint16_t handle;
	int err;
	uint16_t type;
	/* Connections that the Service Changed indication of sc_process() was
	 * queued to, and whether its configurations were visited
	 */
	uint8_t sc_accepted;
	bool sc_visited;
	/* The indication is the Service Changed one of sc_process() */
	bool sc_own;
	union {
		struct bt_gatt_notify_params *nfy_params;
		struct bt_gatt_indicate_params *ind_params;
	};
};

#if defined(CONFIG_BT_GATT_CACHING)
static struct {
	uint8_t hash[BT_GATT_DB_HASH_SIZE];
#if defined(CONFIG_BT_SETTINGS)
	uint8_t stored_hash[BT_GATT_DB_HASH_SIZE];
#endif
	/* Database generation, incremented on every change */
	atomic_t db_generation;
	/* The generation that hash was computed for: hash is valid while this
	 * equals db_generation.
	 */
	atomic_t hash_generation;
	/* Protects hash and hash_generation together */
	struct k_spinlock lock;
	struct k_work_delayable work;
	struct k_work_sync sync;
} db_hash = {
	.db_generation = ATOMIC_INIT(DB_HASH_GENERATION_NONE + 1),
	.hash_generation = ATOMIC_INIT(DB_HASH_GENERATION_NONE),
};

static bool db_hash_is_valid(void)
{
	return atomic_get(&db_hash.hash_generation) == atomic_get(&db_hash.db_generation);
}

/* A Service Changed confirmation makes a robust caching client change-aware
 * only if the indications that it confirmed cover every database change, see
 * sc_aware_check(). The changes are counted by db_hash.db_generation, which
 * skips 0: generation 0 means that an indication covers none.
 */
static struct {
	/* Indications queued to the connection that have not completed */
	uint8_t count;
	/* Latest generation that those cover, or 0 if one of them covers none
	 * and no full range was queued after it
	 */
	atomic_val_t gen;
} sc_conn[CONFIG_BT_MAX_CONN];

/* Generation covered by the last dispatched range, and so by the ranges saved
 * for the peers that were not connected then
 */
static atomic_val_t sc_covered_gen;
/* Generation covered by the range being dispatched */
static atomic_val_t sc_dispatch_gen;
/* Whether the range being dispatched is the full range */
static bool sc_dispatch_full;

/* Generations are compared within half of their range */
static bool gen_newer(atomic_val_t a, atomic_val_t b)
{
	unsigned long delta = (unsigned long)a - (unsigned long)b;

	return delta != 0UL && delta <= LONG_MAX;
}

/* Called before an indication is queued to conn, returns what to pass to
 * sc_conn_unqueue() if queueing fails. A generation of 0 is unknown: only a
 * full range covers the changes before it, a narrower range does not.
 */
static atomic_val_t sc_conn_queue(struct bt_conn *conn, atomic_val_t covered, bool full)
{
	uint8_t index = bt_conn_index(conn);
	atomic_val_t prev = sc_conn[index].gen;

	if ((sc_conn[index].count == 0U) || (covered == 0) || (prev == 0 && full) ||
	    (prev != 0 && gen_newer(covered, prev))) {
		sc_conn[index].gen = covered;
	}

	sc_conn[index].count++;

	return prev;
}

static void sc_conn_unqueue(struct bt_conn *conn, atomic_val_t prev)
{
	uint8_t index = bt_conn_index(conn);

	sc_conn[index].count--;
	sc_conn[index].gen = prev;
}

/* Called for every completion, returns whether none is left */
static bool sc_conn_complete(struct bt_conn *conn)
{
	uint8_t index = bt_conn_index(conn);

	__ASSERT(sc_conn[index].count > 0U, "No Service Changed indication queued");

	if (sc_conn[index].count > 0U) {
		sc_conn[index].count--;
	}

	return sc_conn[index].count == 0U;
}
#endif

static struct gatt_sc_cfg *find_sc_cfg(uint8_t id, const bt_addr_le_t *addr)
{
	LOG_DBG("id: %u, addr: %s", id, bt_addr_le_str(addr));

	for (size_t i = 0; i < ARRAY_SIZE(sc_cfg); i++) {
		if (id == sc_cfg[i].id &&
		    bt_addr_le_eq(&sc_cfg[i].peer, addr)) {
			return &sc_cfg[i];
		}
	}

	return NULL;
}

static void sc_store(struct gatt_sc_cfg *cfg)
{
	/* The entry can change while the settings are written */
	const struct gatt_sc_cfg stored = *cfg;
	int err;

	err = bt_settings_store_sc(stored.id, &stored.peer, &stored.data, sizeof(stored.data));
	if (err) {
		LOG_ERR("failed to store SC (err %d)", err);
		return;
	}

	/* bt_unpair() can clear the peer (bt_gatt_clear_sc()) and delete its
	 * settings while they are being stored: delete them again so that they
	 * do not outlive the bond.
	 */
	if (find_sc_cfg(stored.id, &stored.peer) == NULL) {
		err = bt_settings_delete_sc(stored.id, &stored.peer);
		if (err) {
			LOG_ERR("failed to delete SC (err %d)", err);
		}

		LOG_DBG("SC for %s cleared while being stored", bt_addr_le_str(&stored.peer));
		return;
	}

	LOG_DBG("stored SC for %s (0x%04x-0x%04x)", bt_addr_le_str(&stored.peer), stored.data.start,
		stored.data.end);
}

static void clear_sc_cfg(struct gatt_sc_cfg *cfg)
{
	sc_restore_invalidate(cfg);
	memset(cfg, 0, sizeof(*cfg));
}

static int bt_gatt_clear_sc(uint8_t id, const bt_addr_le_t *addr)
{

	struct gatt_sc_cfg *cfg;
	bt_addr_le_t peer;

	cfg = find_sc_cfg(id, (bt_addr_le_t *)addr);
	if (!cfg) {
		return 0;
	}

	/* Clear the entry before deleting its setting, so that a store of the
	 * entry that completes meanwhile deletes it again (see sc_store())
	 */
	bt_addr_le_copy(&peer, &cfg->peer);
	clear_sc_cfg(cfg);

	if (IS_ENABLED(CONFIG_BT_SETTINGS)) {
		int err;

		err = bt_settings_delete_sc(id, &peer);
		if (err) {
			LOG_ERR("failed to delete SC (err %d)", err);
		} else {
			LOG_DBG("deleted SC for %s", bt_addr_le_str(&peer));
		}
	}

	return 0;
}

static void sc_clear(struct bt_conn *conn)
{
	if (gatt_conn_bonded(conn)) {
		int err;

		err = bt_gatt_clear_sc(conn->id, gatt_conn_dst(conn));
		if (err) {
			LOG_ERR("Failed to clear SC %d", err);
		}
	} else {
		struct gatt_sc_cfg *cfg;

		cfg = find_sc_cfg(conn->id, gatt_conn_dst(conn));
		if (cfg) {
			clear_sc_cfg(cfg);
		}
	}
}

static void sc_reset(struct gatt_sc_cfg *cfg)
{
	LOG_DBG("peer %s", bt_addr_le_str(&cfg->peer));

	memset(&cfg->data, 0, sizeof(cfg->data));

	/* A range can also be kept for a peer that is not bonded */
	if (IS_ENABLED(CONFIG_BT_SETTINGS) && gatt_bond_exists(cfg->id, &cfg->peer)) {
		sc_store(cfg);
	}
}

static bool update_range(uint16_t *start, uint16_t *end, uint16_t new_start,
			 uint16_t new_end)
{
	LOG_DBG("start 0x%04x end 0x%04x new_start 0x%04x new_end 0x%04x", *start, *end, new_start,
		new_end);

	__ASSERT(new_start <= new_end, "New start is greater than new end");

	/* Check if inside existing range */
	if (new_start >= *start && new_end <= *end) {
		return false;
	}

	/* Update range */
	if (*start > new_start) {
		*start = new_start;
	}

	if (*end < new_end) {
		*end = new_end;
	}

	return true;
}

static void sc_cfg_update(struct gatt_sc_cfg *cfg, uint16_t start, uint16_t end)
{
	bool modified = false;

	LOG_DBG("peer %s start 0x%04x end 0x%04x", bt_addr_le_str(&cfg->peer), start, end);

	if (start == 0U && end == 0U) {
		/* The peer subscribed: keep the range saved for it, if any */
		if (cfg->data.start != 0U || cfg->data.end != 0U) {
			return;
		}
	} else {
		/* A new change, which a restore already sent does not cover */
		sc_restore_invalidate(cfg);
	}

	/* Check if there is any change stored */
	if (!(cfg->data.start || cfg->data.end)) {
		cfg->data.start = start;
		cfg->data.end = end;
		modified = true;
		goto done;
	}

	modified = update_range(&cfg->data.start, &cfg->data.end, start, end);

done:
	if (IS_ENABLED(CONFIG_BT_SETTINGS) && modified && gatt_bond_exists(cfg->id, &cfg->peer)) {
		sc_store(cfg);
	}
}

static void sc_save(uint8_t id, const bt_addr_le_t *peer, uint16_t start, uint16_t end)
{
	struct gatt_sc_cfg *cfg;

	cfg = find_sc_cfg(id, peer);
	if (!cfg) {
		/* Find and initialize a free sc_cfg entry */
		cfg = find_sc_cfg(BT_ID_DEFAULT, BT_ADDR_LE_ANY);
		if (!cfg) {
			LOG_ERR("unable to save SC: no cfg left");
			return;
		}

		cfg->id = id;
		bt_addr_le_copy(&cfg->peer, peer);
	}

	sc_cfg_update(cfg, start, end);
}

/* Keep a range the peer has not confirmed, for the next connection. Only an
 * existing entry is updated: the peer may have unsubscribed or been unpaired
 * since the indication was sent.
 */
static void sc_keep(uint8_t id, const bt_addr_le_t *peer, uint16_t start, uint16_t end)
{
	struct gatt_sc_cfg *cfg;

	/* The peer may have been unpaired meanwhile: do not take a free entry */
	if (bt_addr_le_eq(peer, BT_ADDR_LE_ANY)) {
		return;
	}

	cfg = find_sc_cfg(id, peer);
	if (cfg != NULL) {
		sc_cfg_update(cfg, start, end);
	}
}

static ssize_t sc_ccc_cfg_write(struct bt_conn *conn,
				const struct bt_gatt_attr *attr, uint16_t value)
{
	LOG_DBG("value 0x%04x", value);

	if ((value & BT_GATT_CCC_INDICATE) != 0U) {
		/* Create a new SC configuration entry if subscribed; the CCC
		 * value is a bit field and Reserved bits are ignored.
		 */
		sc_save(conn->id, gatt_conn_dst(conn), 0, 0);
	} else {
		sc_clear(conn);
	}

	return sizeof(value);
}

static struct bt_gatt_ccc_managed_user_data sc_ccc =
	BT_GATT_CCC_MANAGED_USER_DATA_INIT(NULL, sc_ccc_cfg_write, NULL);

/* Do not shuffle the values in this enum, they are used as bit offsets when
 * saving the CF flags to NVS (i.e. NVS persists between FW upgrades).
 */
enum {
	CF_CHANGE_AWARE,	/* Client is changed aware */
	CF_DB_HASH_READ,	/* The client has read the database hash */

	/* Total number of flags - must be at the end of the enum */
	CF_NUM_FLAGS,
};

#define CF_BIT_ROBUST_CACHING	0
#define CF_BIT_EATT		1
#define CF_BIT_NOTIFY_MULTI	2
#define CF_BIT_LAST		CF_BIT_NOTIFY_MULTI

#define CF_NUM_BITS		(CF_BIT_LAST + 1)
#define CF_NUM_BYTES		((CF_BIT_LAST / 8) + 1)
#define CF_FLAGS_STORE_LEN	1

#define CF_ROBUST_CACHING(_cfg) (_cfg->data[0] & BIT(CF_BIT_ROBUST_CACHING))
#define CF_EATT(_cfg) (_cfg->data[0] & BIT(CF_BIT_EATT))
#define CF_NOTIFY_MULTI(_cfg) (_cfg->data[0] & BIT(CF_BIT_NOTIFY_MULTI))

struct gatt_cf_cfg {
	uint8_t			id;
	bt_addr_le_t		peer;
	uint8_t			data[CF_NUM_BYTES];
	ATOMIC_DEFINE(flags, CF_NUM_FLAGS);
};

#if defined(CONFIG_BT_GATT_CACHING)
#define CF_CFG_MAX (CONFIG_BT_MAX_PAIRED + CONFIG_BT_MAX_CONN)
#else
#define CF_CFG_MAX 0
#endif /* CONFIG_BT_GATT_CACHING */

static struct gatt_cf_cfg cf_cfg[CF_CFG_MAX] = {};

static void clear_cf_cfg(struct gatt_cf_cfg *cfg)
{
	bt_addr_le_copy(&cfg->peer, BT_ADDR_LE_ANY);
	memset(cfg->data, 0, sizeof(cfg->data));
	atomic_set(cfg->flags, 0);
}

enum delayed_store_flags {
	DELAYED_STORE_CCC,
	DELAYED_STORE_CF,
	DELAYED_STORE_NUM_FLAGS
};

#if defined(CONFIG_BT_SETTINGS_DELAYED_STORE)
static void gatt_delayed_store_enqueue(uint8_t id, const bt_addr_le_t *peer_addr,
				       enum delayed_store_flags flag);
#endif

bool bt_gatt_is_db_hash_valid(void)
{
#if defined(CONFIG_BT_GATT_CACHING)
	return db_hash_is_valid();
#else
	return false;
#endif
}

#if defined(CONFIG_BT_GATT_CACHING)
static bool set_change_aware_no_store(struct gatt_cf_cfg *cfg, bool aware)
{
	bool changed;

	if (aware) {
		changed = !atomic_test_and_set_bit(cfg->flags, CF_CHANGE_AWARE);
	} else {
		changed = atomic_test_and_clear_bit(cfg->flags, CF_CHANGE_AWARE);
	}

	LOG_DBG("peer is now change-%saware", aware ? "" : "un");

	return changed;
}

static void set_change_aware(struct gatt_cf_cfg *cfg, bool aware)
{
	bool changed = set_change_aware_no_store(cfg, aware);

#if defined(CONFIG_BT_SETTINGS_DELAYED_STORE)
	if (changed) {
		gatt_delayed_store_enqueue(cfg->id, &cfg->peer, DELAYED_STORE_CF);
	}
#else
	(void)changed;
#endif
}

static int bt_gatt_store_cf(uint8_t id, const bt_addr_le_t *peer);

static void settings_store_all_cf(void)
{
	if (!IS_ENABLED(CONFIG_BT_SETTINGS)) {
		return;
	}

	ARRAY_FOR_EACH_PTR(cf_cfg, cfg) {
		/* A copy, as bt_unpair() can clear the entry meanwhile */
		bt_addr_le_t peer = cfg->peer;

		if (!bt_addr_le_eq(&peer, BT_ADDR_LE_ANY)) {
			bt_gatt_store_cf(cfg->id, &peer);
		}
	}
}

static void set_all_change_unaware(void)
{
#if defined(CONFIG_BT_SETTINGS)
	/* Mark all bonded peers as change-unaware.
	 * - Can be called when not in a connection with said peers
	 * - Doesn't have any effect when no bonds are in memory. This is the
	 *   case when the device has just booted and `settings_load` hasn't yet
	 *   been called.
	 * - Expensive to call, as it will write the new status to settings
	 *   right away.
	 */
	for (size_t i = 0; i < ARRAY_SIZE(cf_cfg); i++) {
		struct gatt_cf_cfg *cfg = &cf_cfg[i];
		/* A copy, as bt_unpair() can clear the entry meanwhile */
		bt_addr_le_t peer = cfg->peer;

		if (!bt_addr_le_eq(&peer, BT_ADDR_LE_ANY)) {
			set_change_aware_no_store(cfg, false);
			bt_gatt_store_cf(cfg->id, &peer);
		}
	}
#endif	/* CONFIG_BT_SETTINGS */
}

static struct gatt_cf_cfg *find_cf_cfg(struct bt_conn *conn)
{
	int i;

	for (i = 0; i < ARRAY_SIZE(cf_cfg); i++) {
		struct gatt_cf_cfg *cfg = &cf_cfg[i];

		if (!conn) {
			if (bt_addr_le_eq(&cfg->peer, BT_ADDR_LE_ANY)) {
				return cfg;
			}
		} else if (gatt_conn_is_peer(conn, cfg->id, &cfg->peer)) {
			return cfg;
		}
	}

	return NULL;
}

static ssize_t cf_read(struct bt_conn *conn, const struct bt_gatt_attr *attr,
		       void *buf, uint16_t len, uint16_t offset)
{
	struct gatt_cf_cfg *cfg;
	uint8_t data[1] = {};

	cfg = find_cf_cfg(conn);
	if (cfg) {
		memcpy(data, cfg->data, sizeof(data));
	}

	return bt_gatt_attr_read(conn, attr, buf, len, offset, data,
				 sizeof(data));
}

static bool cf_set_value(struct gatt_cf_cfg *cfg, const uint8_t *value, uint16_t len)
{
	uint16_t i;

	/* Validate the bits */
	for (i = 0U; i <= CF_BIT_LAST && (i / 8) < len; i++) {
		if ((cfg->data[i / 8] & BIT(i % 8)) &&
		    !(value[i / 8] & BIT(i % 8))) {
			/* A client shall never clear a bit it has set */
			return false;
		}
	}

	/* Set the bits for each octet */
	for (i = 0U; i < len && i < CF_NUM_BYTES; i++) {
		if (i == (CF_NUM_BYTES - 1)) {
			cfg->data[i] |= value[i] & BIT_MASK(CF_NUM_BITS % BITS_PER_BYTE);
		} else {
			cfg->data[i] |= value[i];
		}

		LOG_DBG("byte %u: data 0x%02x value 0x%02x", i, cfg->data[i], value[i]);
	}

	return true;
}

static ssize_t cf_write(struct bt_conn *conn, const struct bt_gatt_attr *attr,
			const void *buf, uint16_t len, uint16_t offset, uint8_t flags)
{
	struct gatt_cf_cfg *cfg;
	const uint8_t *value = buf;

	if (offset > sizeof(cfg->data)) {
		return BT_GATT_ERR(BT_ATT_ERR_INVALID_OFFSET);
	}

	if (offset + len > sizeof(cfg->data)) {
		return BT_GATT_ERR(BT_ATT_ERR_INVALID_ATTRIBUTE_LEN);
	}

	cfg = find_cf_cfg(conn);
	if (!cfg) {
		cfg = find_cf_cfg(NULL);
	}

	if (!cfg) {
		LOG_WRN("No space to store Client Supported Features");
		return BT_GATT_ERR(BT_ATT_ERR_INSUFFICIENT_RESOURCES);
	}

	LOG_DBG("handle 0x%04x len %u", attr->handle, len);

	if (!cf_set_value(cfg, value, len)) {
		return BT_GATT_ERR(BT_ATT_ERR_VALUE_NOT_ALLOWED);
	}

	bt_addr_le_copy(&cfg->peer, gatt_conn_dst(conn));
	cfg->id = conn->id;
	set_change_aware(cfg, true);

	return len;
}

struct gen_hash_state {
	psa_mac_operation_t operation;
	psa_key_id_t key;
	int err;
};

static int db_hash_setup(struct gen_hash_state *state, uint8_t *key)
{
	psa_key_attributes_t key_attr = PSA_KEY_ATTRIBUTES_INIT;
	psa_status_t ret;

	psa_set_key_type(&key_attr, PSA_KEY_TYPE_AES);
	psa_set_key_bits(&key_attr, 128);
	psa_set_key_usage_flags(&key_attr, PSA_KEY_USAGE_SIGN_MESSAGE);
	psa_set_key_algorithm(&key_attr, PSA_ALG_CMAC);

	ret = psa_import_key(&key_attr, key, 16, &(state->key));
	if (ret != PSA_SUCCESS) {
		LOG_ERR("Unable to import the key for AES CMAC %d", ret);
		return -EIO;
	}
	memset(&state->operation, 0, sizeof(state->operation));

	ret = psa_mac_sign_setup(&(state->operation), state->key, PSA_ALG_CMAC);
	if (ret != PSA_SUCCESS) {
		LOG_ERR("CMAC operation init failed %d", ret);

		ret = psa_destroy_key(state->key);
		if (ret != PSA_SUCCESS) {
			LOG_ERR("key destroy failed %d", ret);
		}
		return -EIO;
	}
	return 0;
}

static int db_hash_update(struct gen_hash_state *state, uint8_t *data, size_t len)
{
	psa_status_t ret = psa_mac_update(&(state->operation), data, len);

	if (ret != PSA_SUCCESS) {
		LOG_ERR("CMAC update failed %d", ret);
		return -EIO;
	}
	return 0;
}

static int db_hash_finish(struct gen_hash_state *state, uint8_t hash[BT_GATT_DB_HASH_SIZE])
{
	size_t mac_length;
	psa_status_t ret =
		psa_mac_sign_finish(&(state->operation), hash, BT_GATT_DB_HASH_SIZE, &mac_length);

	psa_destroy_key(state->key);

	if (ret != PSA_SUCCESS) {
		LOG_ERR("CMAC finish failed %d", ret);
		return -EIO;
	}
	return 0;
}

union hash_attr_value {
	/* Bluetooth Core Specification Version 5.3 | Vol 3, Part G
	 * Table 3.1: Service declaration
	 */
	union {
		uint16_t uuid16;
		uint8_t  uuid128[BT_UUID_SIZE_128];
	} __packed service;
	/* Bluetooth Core Specification Version 5.3 | Vol 3, Part G
	 * Table 3.2: Include declaration
	 */
	struct {
		uint16_t attribute_handle;
		uint16_t end_group_handle;
		uint16_t uuid16;
	} __packed inc;
	/* Bluetooth Core Specification Version 5.3 | Vol 3, Part G
	 * Table 3.3: Characteristic declaration
	 */
	struct {
		uint8_t properties;
		uint16_t value_handle;
		union {
			uint16_t uuid16;
			uint8_t  uuid128[BT_UUID_SIZE_128];
		} __packed;
	} __packed chrc;
	/* Bluetooth Core Specification Version 5.3 | Vol 3, Part G
	 * Table 3.5: Characteristic Properties bit field
	 */
	struct {
		uint16_t properties;
	} __packed cep;
} __packed;

static uint8_t gen_hash_m(const struct bt_gatt_attr *attr, uint16_t handle,
			  void *user_data)
{
	struct gen_hash_state *state = user_data;
	struct bt_uuid_16 *u16;
	uint8_t data[sizeof(union hash_attr_value)];
	ssize_t len;
	uint16_t value;

	if (attr->uuid->type != BT_UUID_TYPE_16) {
		return BT_GATT_ITER_CONTINUE;
	}

	u16 = (struct bt_uuid_16 *)attr->uuid;

	switch (u16->val) {
	/* Attributes to hash: handle + UUID + value */
	case BT_UUID_GATT_PRIMARY_VAL:
	case BT_UUID_GATT_SECONDARY_VAL:
	case BT_UUID_GATT_INCLUDE_VAL:
	case BT_UUID_GATT_CHRC_VAL:
	case BT_UUID_GATT_CEP_VAL:
		value = sys_cpu_to_le16(handle);
		if (db_hash_update(state, (uint8_t *)&value,
				   sizeof(handle)) != 0) {
			state->err = -EINVAL;
			return BT_GATT_ITER_STOP;
		}

		value = sys_cpu_to_le16(u16->val);
		if (db_hash_update(state, (uint8_t *)&value,
				   sizeof(u16->val)) != 0) {
			state->err = -EINVAL;
			return BT_GATT_ITER_STOP;
		}

		len = attr->read(NULL, attr, data, sizeof(data), 0);
		if (len < 0) {
			state->err = len;
			return BT_GATT_ITER_STOP;
		}

		if (db_hash_update(state, data, len) != 0) {
			state->err = -EINVAL;
			return BT_GATT_ITER_STOP;
		}

		break;
	/* Attributes to hash: handle + UUID */
	case BT_UUID_GATT_CUD_VAL:
	case BT_UUID_GATT_CCC_VAL:
	case BT_UUID_GATT_SCC_VAL:
	case BT_UUID_GATT_CPF_VAL:
	case BT_UUID_GATT_CAF_VAL:
		value = sys_cpu_to_le16(handle);
		if (db_hash_update(state, (uint8_t *)&value,
				   sizeof(handle)) != 0) {
			state->err = -EINVAL;
			return BT_GATT_ITER_STOP;
		}

		value = sys_cpu_to_le16(u16->val);
		if (db_hash_update(state, (uint8_t *)&value,
				   sizeof(u16->val)) != 0) {
			state->err = -EINVAL;
			return BT_GATT_ITER_STOP;
		}

		break;
	default:
		return BT_GATT_ITER_CONTINUE;
	}

	return BT_GATT_ITER_CONTINUE;
}

static void db_hash_store(void)
{
#if defined(CONFIG_BT_SETTINGS)
	atomic_val_t stored_generation;

	/* Store the current hash, which can be newer than that of the caller.
	 * Repeat if a newer one is published meanwhile, as the store of that
	 * one can complete first.
	 */
	do {
		k_spinlock_key_t key = k_spin_lock(&db_hash.lock);
		uint8_t hash[BT_GATT_DB_HASH_SIZE];
		int err;

		(void)memcpy(hash, db_hash.hash, sizeof(hash));
		stored_generation = atomic_get(&db_hash.hash_generation);
		k_spin_unlock(&db_hash.lock, key);

		err = bt_settings_store_hash(hash, sizeof(hash));
		if (err != 0) {
			LOG_ERR("Failed to save Database Hash (err %d)", err);
			return;
		}
	} while (atomic_get(&db_hash.hash_generation) != stored_generation);

	LOG_DBG("Database Hash stored");
#endif	/* CONFIG_BT_SETTINGS */
}

/* The database can change while it is walked: the hash is then not
 * published. Computations can overlap.
 */
static int db_hash_gen(void)
{
	atomic_val_t walk_generation = atomic_get(&db_hash.db_generation);
	uint8_t key[16] = {};
	struct gen_hash_state state;
	k_spinlock_key_t lock_key;
	uint8_t hash[BT_GATT_DB_HASH_SIZE];

	if (db_hash_setup(&state, key) != 0) {
		return -EIO;
	}

	bt_gatt_foreach_attr(0x0001, 0xffff, gen_hash_m, &state);

	if (db_hash_finish(&state, hash) != 0) {
		return -EIO;
	}

	/**
	 * Core 5.1 does not state the endianness of the hash.
	 * However Vol 3, Part F, 3.3.1 says that multi-octet Characteristic
	 * Values shall be LE unless otherwise defined. PTS expects hash to be
	 * in little endianness as well. bt_smp_aes_cmac calculates the hash in
	 * big endianness so we have to swap.
	 */
	sys_mem_swap(hash, sizeof(hash));

	LOG_HEXDUMP_DBG(hash, sizeof(hash), "Hash: ");

	lock_key = k_spin_lock(&db_hash.lock);

	if (walk_generation == atomic_get(&db_hash.db_generation)) {
		(void)memcpy(db_hash.hash, hash, sizeof(hash));
		(void)atomic_set(&db_hash.hash_generation, walk_generation);
	}

	k_spin_unlock(&db_hash.lock, lock_key);

	return 0;
}

/* Copy the hash of the database as it is now to hash, or the last one published
 * if the computation fails, and its generation to hash_generation, and return
 * whether it had to be computed.
 */
static bool db_hash_get(uint8_t hash[BT_GATT_DB_HASH_SIZE], atomic_val_t *hash_generation)
{
	bool computed = false;
	int err = 0;

	/* Repeat the computation if the database changed during it. After a
	 * failed one only copy again, as another computation can have
	 * published meanwhile.
	 */
	while (true) {
		k_spinlock_key_t key = k_spin_lock(&db_hash.lock);
		bool valid = db_hash_is_valid();

		(void)memcpy(hash, db_hash.hash, sizeof(db_hash.hash));
		*hash_generation = atomic_get(&db_hash.hash_generation);
		k_spin_unlock(&db_hash.lock, key);

		if (valid || err != 0) {
			return computed;
		}

		if (computed) {
			LOG_DBG("Database changed during the hash computation, repeating it");
		}

		computed = true;
		err = db_hash_gen();
	}
}

#if defined(CONFIG_BT_GATT_DYNAMIC_DB) ||                                                          \
	(defined(CONFIG_BT_GATT_CACHING) && defined(CONFIG_BT_SETTINGS))
static void sc_indicate(uint16_t start, uint16_t end);
#endif /* BT_GATT_DYNAMIC_DB || (BT_GATT_CACHING && BT_SETTINGS) */

static void do_db_hash(void)
{
	uint8_t hash[BT_GATT_DB_HASH_SIZE];
	atomic_val_t hash_generation;
	__maybe_unused bool new_hash = db_hash_get(hash, &hash_generation);

#if defined(CONFIG_BT_SETTINGS)
	bool hash_loaded_from_settings =
		atomic_test_bit(gatt_sc.flags, DB_HASH_LOAD);
	bool already_processed =
		atomic_test_bit(gatt_sc.flags, DB_HASH_LOAD_PROC);

	if (!hash_loaded_from_settings) {
		/* we want to generate the hash, but not overwrite the hash
		 * stored in settings, that we haven't yet loaded.
		 */
		return;
	}

	if (already_processed) {
		/* hash has been loaded from settings and we have already
		 * executed the special case below once. we can now safely save
		 * the calculated hash to settings (if it has changed).
		 */
		bool store = atomic_test_and_clear_bit(gatt_sc.flags, DB_HASH_STORE);

		if (new_hash) {
			set_all_change_unaware();
			db_hash_store();
		} else if (store) {
			settings_store_all_cf();
			db_hash_store();
		} else {
			/* Nothing to store */
		}
	} else {
		int err;

		/* this is only supposed to run once, on bootup, after the hash
		 * has been loaded from settings.
		 */
		atomic_set_bit(gatt_sc.flags, DB_HASH_LOAD_PROC);

		/* Check if hash matches then skip SC update */
		if (!memcmp(db_hash.stored_hash, hash, sizeof(db_hash.stored_hash))) {
			LOG_DBG("Database Hash matches");

			/* Unless the database changed since: the range of that
			 * change is to be indicated. Registrations change the
			 * generation before they set the range.
			 */
			k_sched_lock();
			if (atomic_get(&db_hash.db_generation) == hash_generation) {
				(void)k_work_cancel_delayable(&gatt_sc.work);
				atomic_clear_bit(gatt_sc.flags, SC_RANGE_CHANGED);
				/* The saved ranges cover every change */
				sc_covered_gen = hash_generation;
			}
			k_sched_unlock();

			return;
		}

		LOG_HEXDUMP_DBG(hash, sizeof(hash), "New Hash: ");

		/* GATT database has been modified since last boot, likely due
		 * to a firmware update or a dynamic service that was not
		 * re-registered on boot.
		 * Indicate Service Changed to all bonded devices for the full
		 * database range to invalidate client-side cache and force
		 * discovery on reconnect.
		 * Until that is sent, no confirmation covers every change.
		 */
		k_sched_lock();
		sc_covered_gen = 0;
		sc_indicate(0x0001, 0xffff);

		/* Hash did not match, so all peers are change-unaware from here
		 * on. This runs in the thread that called settings_load(), so
		 * leave storing the state of the peers and the current hash to
		 * the work item.
		 */
		ARRAY_FOR_EACH_PTR(cf_cfg, cfg) {
			if (!bt_addr_le_eq(&cfg->peer, BT_ADDR_LE_ANY)) {
				set_change_aware_no_store(cfg, false);
			}
		}
		k_sched_unlock();

		atomic_set_bit(gatt_sc.flags, DB_HASH_STORE);

		if (IS_ENABLED(CONFIG_BT_LONG_WQ)) {
			err = bt_long_wq_reschedule(&db_hash.work, K_NO_WAIT);
		} else {
			err = bt_work_reschedule(&db_hash.work, K_NO_WAIT);
		}

		if (err < 0) {
			LOG_ERR("Failed to schedule storing the hash (err %d)", err);
		}
	}
#endif /* defined(CONFIG_BT_SETTINGS) */
}

static void db_hash_process(struct k_work *work)
{
	do_db_hash();
}

static ssize_t db_hash_read(struct bt_conn *conn,
			    const struct bt_gatt_attr *attr,
			    void *buf, uint16_t len, uint16_t offset)
{
	struct gatt_cf_cfg *cfg;
	uint8_t hash[BT_GATT_DB_HASH_SIZE];
	atomic_val_t hash_generation;

	/* Check if db_hash is already pending in which case it shall be
	 * generated immediately instead of waiting for the work to complete.
	 */
	(void)k_work_cancel_delayable_sync(&db_hash.work, &db_hash.sync);
	if (db_hash_get(hash, &hash_generation)) {
		if (IS_ENABLED(CONFIG_BT_SETTINGS)) {
			atomic_clear_bit(gatt_sc.flags, DB_HASH_STORE);
			set_all_change_unaware();
			db_hash_store();
		}
	} else if (atomic_test_and_clear_bit(gatt_sc.flags, DB_HASH_STORE)) {
		/* The work item that was to do this has just been canceled */
		settings_store_all_cf();
		db_hash_store();
	} else {
		/* The stored hash is current */
	}

	/* BLUETOOTH CORE SPECIFICATION Version 5.1 | Vol 3, Part G page 2347:
	 * 2.5.2.1 Robust Caching
	 * A connected client becomes change-aware when...
	 * The client reads the Database Hash characteristic and then the server
	 * receives another ATT request from the client.
	 */
	cfg = find_cf_cfg(conn);
	if (cfg &&
	    CF_ROBUST_CACHING(cfg) &&
	    !atomic_test_bit(cfg->flags, CF_CHANGE_AWARE)) {
		/* Not if the database changed since the hash was computed, as
		 * the settings updates above can block: the peer then stays
		 * change-unaware. The generation changes and the flag is
		 * cleared with the scheduler locked.
		 */
		k_sched_lock();
		if (atomic_get(&db_hash.db_generation) == hash_generation) {
			atomic_set_bit(cfg->flags, CF_DB_HASH_READ);
		}
		k_sched_unlock();
	}

	return bt_gatt_attr_read(conn, attr, buf, len, offset, hash, sizeof(hash));
}

static void remove_cf_cfg(struct bt_conn *conn)
{
	struct gatt_cf_cfg *cfg;

	cfg = find_cf_cfg(conn);
	if (!cfg) {
		return;
	}

	/* BLUETOOTH CORE SPECIFICATION Version 5.1 | Vol 3, Part G page 2405:
	 * For clients with a trusted relationship, the characteristic value
	 * shall be persistent across connections. For clients without a
	 * trusted relationship the characteristic value shall be set to the
	 * default value at each connection.
	 */
	if (!gatt_conn_bonded(conn)) {
		clear_cf_cfg(cfg);
	} else {
		/* Update address in case it has changed */
		bt_addr_le_copy(&cfg->peer, gatt_conn_dst(conn));
	}
}

#if defined(CONFIG_BT_EATT)
#define SF_BIT_EATT	0
#define SF_BIT_LAST	SF_BIT_EATT

static ssize_t sf_read(struct bt_conn *conn, const struct bt_gatt_attr *attr,
		       void *buf, uint16_t len, uint16_t offset)
{
	uint8_t value = BIT(SF_BIT_EATT);

	return bt_gatt_attr_read(conn, attr, buf, len, offset, &value,
				 sizeof(value));
}
#endif /* CONFIG_BT_EATT */
#endif /* CONFIG_BT_GATT_CACHING */

static struct gatt_cf_cfg *find_cf_cfg_by_addr(uint8_t id,
					       const bt_addr_le_t *addr);

static int bt_gatt_store_cf(uint8_t id, const bt_addr_le_t *peer)
{
#if defined(CONFIG_BT_GATT_CACHING)
	struct gatt_cf_cfg *cfg;
	char dst[CF_NUM_BYTES + CF_FLAGS_STORE_LEN];
	char *str;
	size_t len;
	int err;

	cfg = find_cf_cfg_by_addr(id, peer);
	if (!cfg) {
		/* No cfg found, just clear it */
		LOG_DBG("No config for CF");
		str = NULL;
		len = 0;
	} else {
		str = (char *)cfg->data;
		len = sizeof(cfg->data);

		/* add the CF data to a temp array */
		memcpy(dst, str, len);

		/* add the change-aware flag */
		bool is_change_aware = atomic_test_bit(cfg->flags, CF_CHANGE_AWARE);

		dst[len] = 0;
		WRITE_BIT(dst[len], CF_CHANGE_AWARE, is_change_aware);
		len += CF_FLAGS_STORE_LEN;

		str = dst;
	}

	err = bt_settings_store_cf(id, peer, str, len);
	if (err) {
		LOG_ERR("Failed to store Client Features (err %d)", err);
		return err;
	}

	/* bt_unpair() can clear the peer (bt_gatt_clear_cf()) after the lookup
	 * above and delete its settings before they are stored: delete them
	 * again so that they do not outlive the bond.
	 */
	if ((cfg != NULL) && (find_cf_cfg_by_addr(id, peer) == NULL)) {
		err = bt_settings_delete_cf(id, peer);
		if (err != 0) {
			LOG_ERR("Failed to delete Client Features (err %d)", err);
			return err;
		}

		LOG_DBG("CF for %s cleared while being stored", bt_addr_le_str(peer));
		return 0;
	}

	LOG_DBG("Stored CF for %s", bt_addr_le_str(peer));
	LOG_HEXDUMP_DBG(str, len, "Saved data");
#endif /* CONFIG_BT_GATT_CACHING */
	return 0;

}

static bool is_host_managed_ccc(const struct bt_gatt_attr *attr)
{
	return (attr->write == bt_gatt_attr_write_ccc);
}

#if defined(CONFIG_BT_SETTINGS)
static int gatt_store_ccc(uint8_t id, const bt_addr_le_t *addr);
#else
static int gatt_store_ccc(uint8_t id, const bt_addr_le_t *addr)
{
	/* This function shall never be used without CONFIG_BT_SETTINGS. */
	__ASSERT_NO_MSG(false);

	return -ENOTSUP;
}
#endif /* CONFIG_BT_SETTINGS */


#if defined(CONFIG_BT_SMP)
/** Struct used to store both the id and the random address of a device when replacing
 * random addresses in the ccc attribute's cfg array with the device's id address after
 * pairing complete.
 */
struct addr_match {
	const bt_addr_le_t *private_addr;
	const bt_addr_le_t *id_addr;
};

static uint8_t convert_to_id_on_match(const struct bt_gatt_attr *attr,
				      uint16_t handle, void *user_data)
{
	struct bt_gatt_ccc_managed_user_data *ccc;
	struct addr_match *match = user_data;

	if (!is_host_managed_ccc(attr)) {
		return BT_GATT_ITER_CONTINUE;
	}

	ccc = attr->user_data;

	/* Copy the device's id address to the config's address if the config's address is the
	 * same as the device's private address
	 */
	for (size_t i = 0; i < ARRAY_SIZE(ccc->cfg); i++) {
		if (bt_addr_le_eq(&ccc->cfg[i].peer, match->private_addr)) {
			bt_addr_le_copy(&ccc->cfg[i].peer, match->id_addr);
		}
	}

	return BT_GATT_ITER_CONTINUE;
}

static void bt_gatt_identity_resolved(struct bt_conn *conn, const bt_addr_le_t *private_addr,
				      const bt_addr_le_t *id_addr)
{
	/* Update the ccc cfg addresses */
	struct addr_match user_data = {
		.private_addr = private_addr,
		.id_addr      = id_addr
	};
	bool is_bonded = gatt_conn_bonded(conn);

	/* Also without CONFIG_BT_SETTINGS, so that the configurations are found
	 * for the peer later
	 */
	bt_gatt_foreach_attr(0x0001, 0xffff, convert_to_id_on_match, &user_data);

	/* Store the ccc */
	if (IS_ENABLED(CONFIG_BT_SETTINGS) && is_bonded) {
		gatt_store_ccc(conn->id, gatt_conn_dst(conn));
	}

	/* Update the cf addresses and store it if we get a match */
	struct gatt_cf_cfg *cfg = find_cf_cfg_by_addr(conn->id, private_addr);

	if (cfg) {
		bt_addr_le_copy(&cfg->peer, id_addr);
		if (IS_ENABLED(CONFIG_BT_SETTINGS) && is_bonded) {
			bt_gatt_store_cf(conn->id, gatt_conn_dst(conn));
		}
	}

	if (IS_ENABLED(CONFIG_BT_GATT_SERVICE_CHANGED)) {
		/* Keep Service Changed bookkeeping aligned with the bonded identity
		 * address so restore-on-reconnect works when privacy is enabled.
		 */
		struct gatt_sc_cfg *sc = find_sc_cfg(conn->id, private_addr);

		if (sc != NULL) {
			struct gatt_sc_cfg *sc_id = find_sc_cfg(conn->id, id_addr);

			if ((sc_id != NULL) && (sc_id != sc)) {
				if (sc->data.start != 0U || sc->data.end != 0U) {
					sc_restore_invalidate(sc_id);

					/* An empty range is (0, 0): do not merge with it */
					if (sc_id->data.start == 0U && sc_id->data.end == 0U) {
						sc_id->data = sc->data;
					} else {
						(void)update_range(&sc_id->data.start,
								   &sc_id->data.end,
								   sc->data.start, sc->data.end);
					}
				}
				clear_sc_cfg(sc);
				sc = sc_id;
			} else {
				bt_addr_le_copy(&sc->peer, id_addr);
			}

			if (IS_ENABLED(CONFIG_BT_SETTINGS) && is_bonded) {
				sc_store(sc);
			}
		}
	}
}
#endif /* CONFIG_BT_SMP */

#if defined(CONFIG_BT_SETTINGS) && defined(CONFIG_BT_SMP)
static void bt_gatt_pairing_complete(struct bt_conn *conn, bool bonded)
{
	/* Pairings over BR/EDR are reported too. Without the ATT bearer GATT
	 * has no state for a BR/EDR peer. With it, the state may not be loaded
	 * yet, with CONFIG_BT_SETTINGS_CCC_LAZY_LOADING, before the bearer
	 * connects. Storing it then would overwrite the stored state with an
	 * empty one.
	 */
	if (!bt_conn_is_le(conn) &&
	    (!IS_ENABLED(CONFIG_BT_ATT_BR) ||
	     (!bt_att_br_chan_connected(conn) && !gatt_peer_other_conn(conn)))) {
		return;
	}

	if (bonded) {
		/* Store the ccc and cf data */
		gatt_store_ccc(conn->id, gatt_conn_dst(conn));
		bt_gatt_store_cf(conn->id, gatt_conn_dst(conn));

		if (IS_ENABLED(CONFIG_BT_GATT_SERVICE_CHANGED)) {
			struct gatt_sc_cfg *cfg = find_sc_cfg(conn->id, gatt_conn_dst(conn));

			/* A client may subscribe to Service Changed before it
			 * bonds, in which case sc_save() created the entry but
			 * had no bond to persist it against. Store it now that
			 * there is one.
			 */
			if (cfg != NULL) {
				sc_store(cfg);
			}
		}
	}
}
#endif /* CONFIG_BT_SETTINGS && CONFIG_BT_SMP */

BT_GATT_SERVICE_DEFINE(_1_gatt_svc,
	BT_GATT_PRIMARY_SERVICE(BT_UUID_GATT),
#if defined(CONFIG_BT_GATT_SERVICE_CHANGED)
	/* Bluetooth 5.0, Vol3 Part G:
	 * The Service Changed characteristic Attribute Handle on the server
	 * shall not change if the server has a trusted relationship with any
	 * client.
	 */
	BT_GATT_CHARACTERISTIC(BT_UUID_GATT_SC, BT_GATT_CHRC_INDICATE,
			       BT_GATT_PERM_NONE, NULL, NULL, NULL),
	BT_GATT_CCC_MANAGED(&sc_ccc, BT_GATT_PERM_READ | BT_GATT_PERM_WRITE),
#if defined(CONFIG_BT_GATT_CACHING)
	BT_GATT_CHARACTERISTIC(BT_UUID_GATT_CLIENT_FEATURES,
			       BT_GATT_CHRC_READ | BT_GATT_CHRC_WRITE,
			       BT_GATT_PERM_READ | BT_GATT_PERM_WRITE,
			       cf_read, cf_write, NULL),
	BT_GATT_CHARACTERISTIC(BT_UUID_GATT_DB_HASH,
			       BT_GATT_CHRC_READ, BT_GATT_PERM_READ,
			       db_hash_read, NULL, NULL),
#if defined(CONFIG_BT_EATT)
	BT_GATT_CHARACTERISTIC(BT_UUID_GATT_SERVER_FEATURES,
			       BT_GATT_CHRC_READ, BT_GATT_PERM_READ,
			       sf_read, NULL, NULL),
#endif /* CONFIG_BT_EATT */
#endif /* CONFIG_BT_GATT_CACHING */
#endif /* CONFIG_BT_GATT_SERVICE_CHANGED */
);

static uint8_t found_attr(const struct bt_gatt_attr *attr, uint16_t handle,
			  void *user_data)
{
	const struct bt_gatt_attr **found = user_data;

	*found = attr;

	return BT_GATT_ITER_STOP;
}

static const struct bt_gatt_attr *find_attr(uint16_t handle)
{
	const struct bt_gatt_attr *attr = NULL;

	bt_gatt_foreach_attr(handle, handle, found_attr, &attr);

	return attr;
}

#if defined(CONFIG_BT_GATT_DYNAMIC_DB)
static void gatt_insert(struct bt_gatt_service *svc, uint16_t last_handle)
{
	struct bt_gatt_service *tmp, *prev = NULL;

	DB_LOCK_ASSERT();

	if (last_handle == 0 || svc->attrs[0].handle > last_handle) {
		sys_slist_append(&db, &svc->node);
		return;
	}

	/* DB shall always have its service in ascending order */
	SYS_SLIST_FOR_EACH_CONTAINER(&db, tmp, node) {
		if (tmp->attrs[0].handle > svc->attrs[0].handle) {
			if (prev) {
				sys_slist_insert(&db, &prev->node, &svc->node);
			} else {
				sys_slist_prepend(&db, &svc->node);
			}
			return;
		}

		prev = tmp;
	}
}

/* Find the first attribute in db with a handle of at least handle */
static bool db_find(uint16_t handle, struct bt_gatt_service **found, size_t *attr_index)
{
	struct bt_gatt_service *svc;

	DB_LOCK_ASSERT();

	SYS_SLIST_FOR_EACH_CONTAINER(&db, svc, node) {
		/* The application owns svc and could have emptied it */
		__ASSERT(svc->attr_count > 0U, "GATT service %p has no attributes", svc);
		if (svc->attr_count == 0U || svc->attrs[svc->attr_count - 1].handle < handle) {
			continue;
		}

		for (size_t i = 0; i < svc->attr_count; i++) {
			if (svc->attrs[i].handle >= handle) {
				*found = svc;
				*attr_index = i;
				return true;
			}
		}
	}

	return false;
}

static int gatt_register(struct bt_gatt_service *svc)
{
	struct bt_gatt_service *last;
	uint16_t handle, last_handle;
	struct bt_gatt_attr *attrs = svc->attrs;
	uint16_t count = svc->attr_count;

	BT_DEV_LOCK_ASSERT();

	if (sys_slist_is_empty(&db)) {
		handle = last_static_handle;
		last_handle = 0;
		goto populate;
	}

	last = SYS_SLIST_PEEK_TAIL_CONTAINER(&db, last, node);
	handle = last->attrs[last->attr_count - 1].handle;
	last_handle = handle;

populate:
	/* Populate the handles and append them to the list */
	for (; attrs && count; attrs++, count--) {
		attrs->_auto_assigned_handle = 0;
		if (!attrs->handle) {
			/* Allocate handle if not set already */
			attrs->handle = ++handle;
			attrs->_auto_assigned_handle = 1;
		} else if (attrs->handle > handle) {
			/* Use existing handle if valid */
			handle = attrs->handle;
		} else if (find_attr(attrs->handle)) {
			/* Service has conflicting handles */
			LOG_ERR("Unable to register handle 0x%04x", attrs->handle);
			return -EINVAL;
		}

		LOG_DBG("attr %p handle 0x%04x uuid %s perm 0x%02x", attrs, attrs->handle,
			bt_uuid_str(attrs->uuid), attrs->perm);
	}

	db_lock();
	gatt_insert(svc, last_handle);
	db_unlock();

	return 0;
}
#endif /* CONFIG_BT_GATT_DYNAMIC_DB */

static inline void sc_work_submit(k_timeout_t timeout)
{
#if defined(CONFIG_BT_GATT_SERVICE_CHANGED)
	bt_work_reschedule(&gatt_sc.work, timeout);
#endif
}

#if defined(CONFIG_BT_GATT_SERVICE_CHANGED)
/* Whether the range waiting to be indicated can be sent now */
static bool sc_can_send(void)
{
	return !atomic_test_bit(gatt_sc.flags, SC_INDICATE_PENDING) &&
	       !atomic_test_bit(gatt_sc.flags, SC_WAIT_SETTINGS) && bt_is_ready();
}

/* Add a range to the one waiting to be indicated */
static void sc_range_add(uint16_t start, uint16_t end)
{
	if (!atomic_test_and_set_bit(gatt_sc.flags, SC_RANGE_CHANGED)) {
		gatt_sc.start = start;
		gatt_sc.end = end;
		return;
	}

	(void)update_range(&gatt_sc.start, &gatt_sc.end, start, end);
}

#if defined(CONFIG_BT_GATT_CACHING)
/* BLUETOOTH CORE SPECIFICATION Version 5.3 | Vol 3, Part G page 1476:
 * 2.5.2.1 Robust Caching
 * ... a change-unaware connected client using exactly one ATT bearer
 * becomes change-aware when ...
 * The client receives and confirms a Handle Value Indication
 * for the Service Changed characteristic
 *
 * Only if the indications that the client confirmed cover every change of the
 * database: none is left to complete, they cover the current generation, and
 * no range that could not be sent is saved for the peer.
 */
static void sc_aware_check(struct bt_conn *conn, uint8_t err, bool drained)
{
	uint8_t index = bt_conn_index(conn);
	struct gatt_sc_cfg *sc;
	struct gatt_cf_cfg *cfg;

	if (err != BT_ATT_ERR_SUCCESS || !drained) {
		return;
	}

	/* A database change takes its generation and sets its range under the
	 * host lock
	 */
	bt_dev_lock();

	sc = find_sc_cfg(conn->id, gatt_conn_dst(conn));

	if ((sc_conn[index].gen != 0) &&
	    (sc_conn[index].gen == atomic_get(&db_hash.db_generation)) &&
	    (sc != NULL) && (sc->data.start == 0U) && (sc->data.end == 0U) &&
	    bt_att_fixed_chan_only(conn)) {
		cfg = find_cf_cfg(conn);
		if (cfg && CF_ROBUST_CACHING(cfg)) {
			set_change_aware(cfg, true);
		}
	}

	bt_dev_unlock();
}
#endif /* CONFIG_BT_GATT_CACHING */

static uint8_t att_err_from_int(int err);

/* Response to the Service Changed indication of sc_process(). It does not use
 * shared indication parameters, as a dispatch can start before all responses
 * to the previous one have come.
 */
static void sc_indicate_rsp(struct bt_conn *conn, int att_err, const void *pdu, uint16_t length,
			    void *user_data)
{
	/* See gatt_indicate_sc() */
	uint32_t dispatch = (uint32_t)((uintptr_t)user_data >> 1);
	uint8_t err = att_err_from_int(att_err);
	bool current;
#if defined(CONFIG_BT_GATT_CACHING)
	bool drained = sc_conn_complete(conn);
#endif

	ARG_UNUSED(pdu);
	ARG_UNUSED(length);

	LOG_DBG("err 0x%02x dispatch %u", err, dispatch);

	if (err != BT_ATT_ERR_SUCCESS) {
		/* The response does not carry the range, and another
		 * indication may have been sent since. Ask the peer to discover
		 * everything again at its next connection.
		 */
		sc_keep(conn->id, gatt_conn_dst(conn), BT_ATT_FIRST_ATTRIBUTE_HANDLE,
			BT_ATT_LAST_ATTRIBUTE_HANDLE);
	}

	/* The first response to the last dispatch ends it. sc_process() starts a
	 * dispatch under the host lock.
	 */
	bt_dev_lock();
	current = (dispatch == gatt_sc.dispatch);
	if (current) {
		atomic_clear_bit(gatt_sc.flags, SC_INDICATE_PENDING);
	}
	bt_dev_unlock();

	/* Check if there is new change in the meantime */
	if (current && atomic_test_bit(gatt_sc.flags, SC_RANGE_CHANGED) && sc_can_send()) {
		/* Reschedule without any delay since it is waiting already */
		sc_work_submit(K_NO_WAIT);
	}

#if defined(CONFIG_BT_GATT_CACHING)
	sc_aware_check(conn, err, drained);
#endif /* CONFIG_BT_GATT_CACHING */
}

static int gatt_indicate_common(struct bt_conn *conn, struct bt_gatt_indicate_params *params,
				bool sc_own, struct notify_data *data_out);

#if defined(CONFIG_BT_TESTING)
__weak void bt_testing_gatt_sc_dispatch(uint8_t accepted)
{
	ARG_UNUSED(accepted);
}

__weak bool bt_testing_gatt_sc_hold(void)
{
	return false;
}

void bt_testing_gatt_sc_release(void)
{
	(void)bt_work_reschedule(&gatt_sc.work, K_NO_WAIT);
}
#endif /* CONFIG_BT_TESTING */

static void sc_process(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct gatt_sc *sc = CONTAINER_OF(dwork, struct gatt_sc, work);
	struct bt_gatt_indicate_params params = {0};
	struct notify_data data;
	uint16_t sc_range[2];
	uint16_t start;
	uint16_t end;
	bool keep;
	int err;

#if defined(CONFIG_BT_TESTING)
	if (bt_testing_gatt_sc_hold()) {
		return;
	}
#endif /* CONFIG_BT_TESTING */

	/* A database change takes its generation and sets its range under the
	 * host lock: take the range and its generation together
	 */
	bt_dev_lock();

	/* Nothing can be sent while the host is not ready, and while the
	 * Bluetooth settings are loaded again after bt_disable() the bonded
	 * peers are not known, so the range could not be saved for them.
	 * Keep it until bt_gatt_ready() or sc_commit(). Rescheduling does
	 * not take back work that is already queued, so this can also run
	 * while an indication is pending, or with no range.
	 */
	if (!sc_can_send() || !atomic_test_bit(sc->flags, SC_RANGE_CHANGED)) {
		bt_dev_unlock();
		return;
	}

	start = sc->start;
	end = sc->end;

	LOG_DBG("start 0x%04x end 0x%04x", start, end);

	sc_range[0] = sys_cpu_to_le16(start);
	sc_range[1] = sys_cpu_to_le16(end);

	atomic_clear_bit(sc->flags, SC_RANGE_CHANGED);
	sc->start = 0U;
	sc->end = 0U;

#if defined(CONFIG_BT_GATT_CACHING)
	sc_dispatch_gen = atomic_get(&db_hash.db_generation);

	sc_dispatch_full = (start == BT_ATT_FIRST_ATTRIBUTE_HANDLE) &&
			   (end == BT_ATT_LAST_ATTRIBUTE_HANDLE);
#endif /* CONFIG_BT_GATT_CACHING */

	/* Only used while sending: the responses come to sc_indicate_rsp() */
	params.attr = &_1_gatt_svc.attrs[2];
	params.data = &sc_range[0];
	params.len = sizeof(sc_range);
#if defined(CONFIG_BT_EATT)
	params.chan_opt = BT_ATT_CHAN_OPT_NONE;
#endif /* CONFIG_BT_EATT */

	/* Saving the range for a peer that the indication cannot be sent to can
	 * block. A change made meanwhile must wait for this indication, not run
	 * this work again, so mark it pending before sending.
	 */
	atomic_set_bit(sc->flags, SC_INDICATE_PENDING);
	/* 31 bits, so that it survives the token of gatt_indicate_sc() */
	sc->dispatch = (sc->dispatch + 1U) & (UINT32_MAX >> 1);

	bt_dev_unlock();

	err = gatt_indicate_common(NULL, &params, true, &data);

	/* Keep the range if it was not processed, as the host was not ready,
	 * or if Bluetooth was disabled meanwhile, as the bonded peers that it
	 * was saved for may not keep it. These get the same range again, which
	 * does not change what they have.
	 */
	keep = !data.sc_visited || atomic_test_bit(sc->flags, SC_WAIT_SETTINGS) ||
	       !bt_is_ready();

#if defined(CONFIG_BT_GATT_CACHING)
	/* The range is now saved for the peers that are not connected */
	if (!keep) {
		sc_covered_gen = sc_dispatch_gen;
	}
#endif /* CONFIG_BT_GATT_CACHING */

#if defined(CONFIG_BT_TESTING)
	bt_testing_gatt_sc_dispatch(data.sc_accepted);
#endif /* CONFIG_BT_TESTING */

	bt_dev_lock();

	if (keep) {
		sc_range_add(start, end);
	}

	if (data.sc_accepted == 0U) {
		atomic_clear_bit(sc->flags, SC_INDICATE_PENDING);
	}

	bt_dev_unlock();

	if (data.sc_accepted > 0U) {
		/* Wait for the responses */
		return;
	}

	LOG_DBG("No indication sent (err %d)", err);

	if (atomic_test_bit(sc->flags, SC_RANGE_CHANGED) && sc_can_send()) {
		sc_work_submit(SC_TIMEOUT);
	}
}
#endif /* defined(CONFIG_BT_GATT_SERVICE_CHANGED) */

void bt_gatt_ready(void)
{
#if defined(CONFIG_BT_GATT_SERVICE_CHANGED)
	/* Send a range that was kept while the host was not ready */
	if (atomic_test_bit(gatt_flags, GATT_INITIALIZED) &&
	    atomic_test_bit(gatt_sc.flags, SC_RANGE_CHANGED) && sc_can_send()) {
		sc_work_submit(K_NO_WAIT);
	}
#endif /* CONFIG_BT_GATT_SERVICE_CHANGED */
}

void bt_gatt_disable(void)
{
#if defined(CONFIG_BT_GATT_SERVICE_CHANGED) && defined(CONFIG_BT_SETTINGS)
	/* The keys of the bonded peers are reset, and they are known again
	 * only once the Bluetooth settings are loaded. Until then a change
	 * cannot be saved for them, so wait for it as at the first start.
	 */
	atomic_set_bit(gatt_sc.flags, SC_WAIT_SETTINGS);
#endif /* CONFIG_BT_GATT_SERVICE_CHANGED && CONFIG_BT_SETTINGS */
}

static void clear_ccc_cfg(struct bt_gatt_ccc_cfg *cfg)
{
	bt_addr_le_copy(&cfg->peer, BT_ADDR_LE_ANY);
	cfg->id = 0U;
	cfg->value = 0U;
}

static void gatt_store_ccc_cf(uint8_t id, const bt_addr_le_t *peer_addr);

struct ds_peer {
	uint8_t id;
	bt_addr_le_t peer;

	ATOMIC_DEFINE(flags, DELAYED_STORE_NUM_FLAGS);
};

IF_ENABLED(CONFIG_BT_SETTINGS_DELAYED_STORE, (
static struct gatt_delayed_store {
	struct ds_peer peer_list[CONFIG_BT_MAX_PAIRED + CONFIG_BT_MAX_CONN];
	struct k_work_delayable work;
} gatt_delayed_store;
))

static struct ds_peer *gatt_delayed_store_find(uint8_t id,
					       const bt_addr_le_t *peer_addr)
{
	IF_ENABLED(CONFIG_BT_SETTINGS_DELAYED_STORE, ({
		struct ds_peer *el;

		for (size_t i = 0; i < ARRAY_SIZE(gatt_delayed_store.peer_list); i++) {
			el = &gatt_delayed_store.peer_list[i];
			if (el->id == id &&
			bt_addr_le_eq(peer_addr, &el->peer)) {
				return el;
			}
		}
	}))

	return NULL;
}

static void gatt_delayed_store_free(struct ds_peer *el)
{
	if (el) {
		el->id = 0;
		memset(&el->peer, 0, sizeof(el->peer));
		atomic_set(el->flags, 0);
	}
}

#if defined(CONFIG_BT_SETTINGS_DELAYED_STORE)
static struct ds_peer *gatt_delayed_store_alloc(uint8_t id,
						const bt_addr_le_t *peer_addr)
{
	struct ds_peer *el;

	for (size_t i = 0; i < ARRAY_SIZE(gatt_delayed_store.peer_list); i++) {
		el = &gatt_delayed_store.peer_list[i];

		/* Checking for the flags is cheaper than a memcmp for the
		 * address, so we use that to signal that a given slot is
		 * free.
		 */
		if (atomic_get(el->flags) == 0) {
			bt_addr_le_copy(&el->peer, peer_addr);
			el->id = id;

			return el;
		}
	}

	return NULL;
}

static void gatt_delayed_store_enqueue(uint8_t id, const bt_addr_le_t *peer_addr,
				       enum delayed_store_flags flag)
{
	bool bonded = gatt_bond_exists(id, peer_addr);
	struct ds_peer *el = gatt_delayed_store_find(id, peer_addr);

	if (bonded) {
		if (el == NULL) {
			el = gatt_delayed_store_alloc(id, peer_addr);
			__ASSERT(el != NULL, "Can't save CF / CCC to flash");
		}

		atomic_set_bit(el->flags, flag);

		bt_work_reschedule(&gatt_delayed_store.work,
				   K_MSEC(CONFIG_BT_SETTINGS_DELAYED_STORE_MS));
	}
}

static void delayed_store(struct k_work *work)
{
	struct ds_peer *el;
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct gatt_delayed_store *store =
		CONTAINER_OF(dwork, struct gatt_delayed_store, work);

	for (size_t i = 0; i < ARRAY_SIZE(gatt_delayed_store.peer_list); i++) {
		el = &store->peer_list[i];

		gatt_store_ccc_cf(el->id, &el->peer);
	}
}
#endif	/* CONFIG_BT_SETTINGS_DELAYED_STORE */

static void gatt_store_ccc_cf(uint8_t id, const bt_addr_le_t *peer_addr)
{
	struct ds_peer *el = gatt_delayed_store_find(id, peer_addr);

	if (gatt_bond_exists(id, peer_addr)) {
		if (!IS_ENABLED(CONFIG_BT_SETTINGS_CCC_STORE_ON_WRITE) ||
		    (IS_ENABLED(CONFIG_BT_SETTINGS_CCC_STORE_ON_WRITE) && el &&
		     atomic_test_and_clear_bit(el->flags, DELAYED_STORE_CCC))) {
			gatt_store_ccc(id, peer_addr);
		}

		if (!IS_ENABLED(CONFIG_BT_SETTINGS_CF_STORE_ON_WRITE) ||
		    (IS_ENABLED(CONFIG_BT_SETTINGS_CF_STORE_ON_WRITE) && el &&
		     atomic_test_and_clear_bit(el->flags, DELAYED_STORE_CF))) {
			bt_gatt_store_cf(id, peer_addr);
		}

		if (el && atomic_get(el->flags) == 0) {
			gatt_delayed_store_free(el);
		}
	}
}

#if defined(CONFIG_BT_SMP)
BT_CONN_CB_DEFINE(gatt_conn_cb) = {
	/* Also update the address of CCC or CF writes that happened before the
	 * identity resolution. Note that to increase security in the future, we
	 * might want to explicitly not do this and treat a bonded device as a
	 * brand-new peer.
	 */
	.identity_resolved = bt_gatt_identity_resolved,
};
#endif /* CONFIG_BT_SMP */

static void bt_gatt_service_init(void)
{
	if (atomic_test_and_set_bit(gatt_flags, GATT_SERVICE_INITIALIZED)) {
		return;
	}

	STRUCT_SECTION_FOREACH(bt_gatt_service_static, svc) {
		last_static_handle += svc->attr_count;
	}
}

static void central_addr_res_pairing_complete(struct bt_conn *conn, bool bonded);

void bt_gatt_init(void)
{
	if (atomic_test_and_set_bit(gatt_flags, GATT_INITIALIZED)) {
		return;
	}

	bt_gatt_service_init();

#if defined(CONFIG_BT_GATT_CACHING)
	k_work_init_delayable(&db_hash.work, db_hash_process);

	/* Submit work to Generate initial hash as there could be static
	 * services already in the database.
	 */
	if (IS_ENABLED(CONFIG_BT_LONG_WQ)) {
		bt_long_wq_schedule(&db_hash.work, DB_HASH_TIMEOUT);
	} else {
		bt_work_schedule(&db_hash.work, DB_HASH_TIMEOUT);
	}
#endif /* CONFIG_BT_GATT_CACHING */

#if defined(CONFIG_BT_GATT_SERVICE_CHANGED)
	k_work_init_delayable(&gatt_sc.work, sc_process);
	if (IS_ENABLED(CONFIG_BT_SETTINGS)) {
		/* Make sure to not send SC indications until SC
		 * settings are loaded
		 */
		atomic_set_bit(gatt_sc.flags, SC_WAIT_SETTINGS);
	}
#endif /* defined(CONFIG_BT_GATT_SERVICE_CHANGED) */

#if defined(CONFIG_BT_SETTINGS_DELAYED_STORE)
	k_work_init_delayable(&gatt_delayed_store.work, delayed_store);
#endif

#if defined(CONFIG_BT_SETTINGS) && defined(CONFIG_BT_SMP)
	static struct bt_conn_auth_info_cb gatt_conn_auth_info_cb = {
		.pairing_complete = bt_gatt_pairing_complete,
	};

	/* Register the gatt module for authentication info callbacks so it can
	 * be notified when pairing has completed. This is used to enable CCC
	 * and CF storage on pairing complete.
	 */
	bt_conn_auth_info_cb_register(&gatt_conn_auth_info_cb);
#endif /* CONFIG_BT_SETTINGS && CONFIG_BT_SMP */

#if defined(CONFIG_BT_ATT_BR)
	/* The state of a bonded peer is kept in RAM without settings too */
	static struct bt_conn_auth_info_cb gatt_br_auth_info_cb = {
		.br_bond_deleted = gatt_br_bond_deleted,
	};

	(void)bt_conn_auth_info_cb_register(&gatt_br_auth_info_cb);
#endif /* CONFIG_BT_ATT_BR */

	if (IS_ENABLED(CONFIG_BT_GATT_AUTO_READ_CENTRAL_ADDR_RES)) {
		static struct bt_conn_auth_info_cb central_addr_res_auth_info_cb = {
			.pairing_complete = central_addr_res_pairing_complete,
		};
		int err;

		/* Read the peer's Central Address Resolution support once a
		 * bond has been created.
		 */
		err = bt_conn_auth_info_cb_register(&central_addr_res_auth_info_cb);
		if (err != 0) {
			LOG_ERR("Unable to register pairing callbacks (err %d)", err);
		}
	}
}

#if defined(CONFIG_BT_GATT_DYNAMIC_DB) ||                                                          \
	(defined(CONFIG_BT_GATT_CACHING) && defined(CONFIG_BT_SETTINGS))
static void sc_indicate(uint16_t start, uint16_t end)
{
	LOG_DBG("start 0x%04x end 0x%04x", start, end);

	if (!atomic_test_and_set_bit(gatt_sc.flags, SC_RANGE_CHANGED)) {
		gatt_sc.start = start;
		gatt_sc.end = end;
		goto submit;
	}

	if (!update_range(&gatt_sc.start, &gatt_sc.end, start, end)) {
		return;
	}

submit:
	if (!sc_can_send()) {
		LOG_DBG("indicate pending or not ready, waiting...");
		return;
	}

	/* Reschedule since the range has changed */
	sc_work_submit(SC_TIMEOUT);
}
#endif /* BT_GATT_DYNAMIC_DB || (BT_GATT_CACHING && BT_SETTINGS) */

void bt_gatt_cb_register(struct bt_gatt_cb *cb)
{
	sys_slist_append(&callback_list, &cb->node);
}

int bt_gatt_cb_unregister(struct bt_gatt_cb *cb)
{
	if (cb == NULL) {
		return -EINVAL;
	}

	if (!sys_slist_find_and_remove(&callback_list, &cb->node)) {
		return -ENOENT;
	}

	return 0;
}

#if defined(CONFIG_BT_GATT_DYNAMIC_DB)
static void db_changed(void)
{
#if defined(CONFIG_BT_GATT_CACHING)
	struct bt_conn *conn;
	int i;

	/* Skip 0, see sc_conn. Changes are made under the host lock. */
	if (atomic_get(&db_hash.db_generation) == -1) {
		atomic_set(&db_hash.db_generation, 1);
	} else {
		(void)atomic_inc(&db_hash.db_generation);
	}

	if (IS_ENABLED(CONFIG_BT_LONG_WQ)) {
		bt_long_wq_reschedule(&db_hash.work, DB_HASH_TIMEOUT);
	} else {
		bt_work_reschedule(&db_hash.work, DB_HASH_TIMEOUT);
	}

	for (i = 0; i < ARRAY_SIZE(cf_cfg); i++) {
		struct gatt_cf_cfg *cfg = &cf_cfg[i];

		if (bt_addr_le_eq(&cfg->peer, BT_ADDR_LE_ANY)) {
			continue;
		}

		if (CF_ROBUST_CACHING(cfg)) {
			/* Core Spec 5.1 | Vol 3, Part G, 2.5.2.1 Robust Caching
			 *... the database changes again before the client
			 * becomes change-aware in which case the error response
			 * shall be sent again.
			 */
			conn = gatt_conn_lookup(cfg->id, &cfg->peer);
			if (conn) {
				bt_att_clear_out_of_sync_sent(conn);
				bt_conn_unref(conn);
			}

			atomic_clear_bit(cfg->flags, CF_DB_HASH_READ);
			set_change_aware(cfg, false);
		}
	}
#endif
}

static void gatt_unregister_ccc(struct bt_gatt_ccc_managed_user_data *ccc)
{
	ccc->value = 0;

	for (size_t i = 0; i < ARRAY_SIZE(ccc->cfg); i++) {
		struct bt_gatt_ccc_cfg *cfg = &ccc->cfg[i];

		if (!bt_addr_le_eq(&cfg->peer, BT_ADDR_LE_ANY)) {
			struct bt_conn *conn;
			bool store = true;

			conn = gatt_conn_lookup(cfg->id, &cfg->peer);
			if (conn) {
				if (conn->state == BT_CONN_CONNECTED) {
#if defined(CONFIG_BT_SETTINGS_CCC_STORE_ON_WRITE)
					gatt_delayed_store_enqueue(conn->id, gatt_conn_dst(conn),
								   DELAYED_STORE_CCC);
#endif
					store = false;
				}

				bt_conn_unref(conn);
			}

			if (IS_ENABLED(CONFIG_BT_SETTINGS) && store &&
			    gatt_bond_exists(cfg->id, &cfg->peer)) {
				gatt_store_ccc(cfg->id, &cfg->peer);
			}

			clear_ccc_cfg(cfg);
		}
	}
}

/* Whether another thread's iteration is calling back into an attribute of svc */
static bool db_iter_in_svc(const struct bt_gatt_service *svc)
{
	struct db_iter *iter;

	DB_LOCK_ASSERT();

	SYS_SLIST_FOR_EACH_CONTAINER(&db_iters, iter, node) {
		if (iter->svc == svc && iter->thread != k_current_get()) {
			return true;
		}
	}

	return false;
}

/* Tell the iterations of this thread that call back into svc that it is gone */
static void db_iters_svc_unregistered(const struct bt_gatt_service *svc)
{
	struct db_iter *iter;

	DB_LOCK_ASSERT();

	SYS_SLIST_FOR_EACH_CONTAINER(&db_iters, iter, node) {
		if (iter->svc == svc) {
			iter->svc_unregistered = true;
		}
	}
}

static int gatt_unregister(struct bt_gatt_service *svc)
{
	db_lock();

	if (db_iter_in_svc(svc)) {
		db_unlock();
		return -EBUSY;
	}

	if (!sys_slist_find_and_remove(&db, &svc->node)) {
		db_unlock();
		return -ENOENT;
	}

	db_iters_svc_unregistered(svc);
	db_unlock();

	/* Before the CCC values are stored below, which can block: a client
	 * must not read the hash of the database with svc meanwhile.
	 */
	if (atomic_test_bit(gatt_flags, GATT_INITIALIZED)) {
		db_changed();
	}

	for (uint16_t i = 0; i < svc->attr_count; i++) {
		struct bt_gatt_attr *attr = &svc->attrs[i];

		if (is_host_managed_ccc(attr)) {
			gatt_unregister_ccc(attr->user_data);
		}

		/* The stack should not clear any handles set by the user. */
		if (attr->_auto_assigned_handle) {
			attr->handle = 0;
			attr->_auto_assigned_handle = 0;
		}
	}

	return 0;
}

int bt_gatt_service_register(struct bt_gatt_service *svc)
{
	int err;

	__ASSERT(svc, "invalid parameters\n");
	__ASSERT(svc->attrs, "invalid parameters\n");
	__ASSERT(svc->attr_count, "invalid parameters\n");

	if (IS_ENABLED(CONFIG_BT_SETTINGS) &&
	    atomic_test_bit(gatt_flags, GATT_INITIALIZED) &&
	    !atomic_test_bit(gatt_sc.flags, SC_LOAD)) {
		LOG_DBG("Can't register service after init and before settings are loaded.");
		return -EINVAL;
	}

	/* Init GATT core services */
	bt_gatt_service_init();

	/* Do no allow to register mandatory services twice */
	if (!bt_uuid_cmp(svc->attrs[0].uuid, BT_UUID_GAP) ||
	    !bt_uuid_cmp(svc->attrs[0].uuid, BT_UUID_GATT)) {
		return -EALREADY;
	}

	bt_dev_lock();

	/* The database itself is under db_mutex, but the RX-path readers of
	 * the other state that is changed here do not take the host lock and
	 * rely on cooperative scheduling: hold the scheduler lock as well so
	 * that they cannot preempt a preemptible caller mid-update.
	 */
	k_sched_lock();

	err = gatt_register(svc);
	if (err < 0) {
		k_sched_unlock();
		bt_dev_unlock();
		return err;
	}

	/* Don't submit any work until the stack is initialized */
	if (!atomic_test_bit(gatt_flags, GATT_INITIALIZED)) {
		k_sched_unlock();
		bt_dev_unlock();
		return 0;
	}

	db_changed();

	sc_indicate(svc->attrs[0].handle,
		    svc->attrs[svc->attr_count - 1].handle);

	k_sched_unlock();
	bt_dev_unlock();

	return 0;
}

int bt_gatt_service_unregister(struct bt_gatt_service *svc)
{
	uint16_t sc_start_handle;
	uint16_t sc_end_handle;
	int err;

	__ASSERT(svc, "invalid parameters\n");

	/* gatt_unregister() clears handles when those were auto-assigned
	 * by host
	 */
	sc_start_handle = svc->attrs[0].handle;
	sc_end_handle = svc->attrs[svc->attr_count - 1].handle;

	bt_dev_lock();

	/* See bt_gatt_service_register() for why the scheduler lock is
	 * held as well.
	 */
	k_sched_lock();

	err = gatt_unregister(svc);
	if (err) {
		k_sched_unlock();
		bt_dev_unlock();
		return err;
	}

	/* Don't submit any work until the stack is initialized */
	if (!atomic_test_bit(gatt_flags, GATT_INITIALIZED)) {
		k_sched_unlock();
		bt_dev_unlock();
		return 0;
	}

	sc_indicate(sc_start_handle, sc_end_handle);

	k_sched_unlock();
	bt_dev_unlock();

	return 0;
}

bool bt_gatt_service_is_registered(const struct bt_gatt_service *svc)
{
	bool registered = false;
	sys_snode_t *node;

	bt_dev_lock();
	SYS_SLIST_FOR_EACH_NODE(&db, node) {
		if (&svc->node == node) {
			registered = true;
			break;
		}
	}

	bt_dev_unlock();

	return registered;
}
#endif /* CONFIG_BT_GATT_DYNAMIC_DB */

ssize_t bt_gatt_attr_read(struct bt_conn *conn, const struct bt_gatt_attr *attr,
			  void *buf, uint16_t buf_len, uint16_t offset,
			  const void *value, uint16_t value_len)
{
	uint16_t len;

	if (offset > value_len) {
		return BT_GATT_ERR(BT_ATT_ERR_INVALID_OFFSET);
	}

	if (value_len != 0U && value == NULL) {
		LOG_DBG("value_len of %u provided for NULL value", value_len);

		return BT_GATT_ERR(BT_ATT_ERR_UNLIKELY);
	}

	if (value_len == 0U) {
		len = 0U;
	} else {
		len = MIN(buf_len, value_len - offset);
		memcpy(buf, (uint8_t *)value + offset, len);
	}

	LOG_DBG("handle 0x%04x offset %u length %u", attr->handle, offset, len);

	return len;
}

ssize_t bt_gatt_attr_read_service(struct bt_conn *conn,
				  const struct bt_gatt_attr *attr,
				  void *buf, uint16_t len, uint16_t offset)
{
	const struct bt_uuid *uuid = attr->user_data;

	if (uuid->type == BT_UUID_TYPE_16) {
		uint16_t uuid16 = sys_cpu_to_le16(BT_UUID_16(uuid)->val);

		return bt_gatt_attr_read(conn, attr, buf, len, offset,
					 &uuid16, 2);
	}

	return bt_gatt_attr_read(conn, attr, buf, len, offset,
				 BT_UUID_128(uuid)->val, 16);
}

struct gatt_incl {
	uint16_t start_handle;
	uint16_t end_handle;
	uint16_t uuid16;
} __packed;

static uint8_t get_service_handles(const struct bt_gatt_attr *attr,
				   uint16_t handle, void *user_data)
{
	struct gatt_incl *include = user_data;

	/* Stop if attribute is a service */
	if (!bt_uuid_cmp(attr->uuid, BT_UUID_GATT_PRIMARY) ||
	    !bt_uuid_cmp(attr->uuid, BT_UUID_GATT_SECONDARY)) {
		return BT_GATT_ITER_STOP;
	}

	include->end_handle = sys_cpu_to_le16(handle);

	return BT_GATT_ITER_CONTINUE;
}

uint16_t bt_gatt_attr_get_handle(const struct bt_gatt_attr *attr)
{
	uint16_t handle = 1;

	if (!attr) {
		return 0;
	}

	if (attr->handle) {
		return attr->handle;
	}

	STRUCT_SECTION_FOREACH(bt_gatt_service_static, static_svc) {
		/* Skip ahead if start is not within service attributes array */
		if ((attr < &static_svc->attrs[0]) ||
		    (attr > &static_svc->attrs[static_svc->attr_count - 1])) {
			handle += static_svc->attr_count;
			continue;
		}

		for (size_t i = 0; i < static_svc->attr_count; i++, handle++) {
			if (attr == &static_svc->attrs[i]) {
				return handle;
			}
		}
	}

	return 0;
}

ssize_t bt_gatt_attr_read_included(struct bt_conn *conn,
				   const struct bt_gatt_attr *attr,
				   void *buf, uint16_t len, uint16_t offset)
{
	if ((attr == NULL) || (attr->user_data == NULL)) {
		return BT_GATT_ERR(BT_ATT_ERR_UNLIKELY);
	}

	struct bt_gatt_attr *incl = attr->user_data;
	uint16_t handle = bt_gatt_attr_get_handle(incl);
	struct bt_uuid *uuid = incl->user_data;
	struct gatt_incl pdu;
	uint8_t value_len;

	/* first attr points to the start handle */
	pdu.start_handle = sys_cpu_to_le16(handle);
	value_len = sizeof(pdu.start_handle) + sizeof(pdu.end_handle);

	/*
	 * Core 4.2, Vol 3, Part G, 3.2,
	 * The Service UUID shall only be present when the UUID is a
	 * 16-bit Bluetooth UUID.
	 */
	if (uuid->type == BT_UUID_TYPE_16) {
		pdu.uuid16 = sys_cpu_to_le16(BT_UUID_16(uuid)->val);
		value_len += sizeof(pdu.uuid16);
	}

	/* Lookup for service end handle */
	bt_gatt_foreach_attr(handle + 1, 0xffff, get_service_handles, &pdu);

	return bt_gatt_attr_read(conn, attr, buf, len, offset, &pdu, value_len);
}

struct gatt_chrc {
	uint8_t properties;
	uint16_t value_handle;
	union {
		uint16_t uuid16;
		uint8_t  uuid[16];
	} __packed;
} __packed;

uint16_t bt_gatt_attr_value_handle(const struct bt_gatt_attr *attr)
{
	uint16_t handle = 0;

	if (attr != NULL && bt_uuid_cmp(attr->uuid, BT_UUID_GATT_CHRC) == 0) {
		struct bt_gatt_chrc *chrc = attr->user_data;

		handle = chrc->value_handle;
		if (handle == 0) {
			/* Fall back to Zephyr value handle policy */
			handle = bt_gatt_attr_get_handle(attr) + 1U;
		}
	}

	return handle;
}

ssize_t bt_gatt_attr_read_chrc(struct bt_conn *conn,
			       const struct bt_gatt_attr *attr, void *buf,
			       uint16_t len, uint16_t offset)
{
	struct bt_gatt_chrc *chrc = attr->user_data;
	struct gatt_chrc pdu;
	uint8_t value_len;

	pdu.properties = chrc->properties;
	/* BLUETOOTH SPECIFICATION Version 4.2 [Vol 3, Part G] page 534:
	 * 3.3.2 Characteristic Value Declaration
	 * The Characteristic Value declaration contains the value of the
	 * characteristic. It is the first Attribute after the characteristic
	 * declaration. All characteristic definitions shall have a
	 * Characteristic Value declaration.
	 */
	pdu.value_handle = sys_cpu_to_le16(bt_gatt_attr_value_handle(attr));

	value_len = sizeof(pdu.properties) + sizeof(pdu.value_handle);

	if (chrc->uuid->type == BT_UUID_TYPE_16) {
		pdu.uuid16 = sys_cpu_to_le16(BT_UUID_16(chrc->uuid)->val);
		value_len += 2U;
	} else {
		memcpy(pdu.uuid, BT_UUID_128(chrc->uuid)->val, 16);
		value_len += 16U;
	}

	return bt_gatt_attr_read(conn, attr, buf, len, offset, &pdu, value_len);
}

/* Whether attr has the UUID and the user data asked for. A NULL uuid or
 * attr_data matches any attribute.
 */
static bool gatt_attr_matches(const struct bt_gatt_attr *attr, const struct bt_uuid *uuid,
			      const void *attr_data)
{
	return (uuid == NULL || bt_uuid_cmp(uuid, attr->uuid) == 0) &&
	       (attr_data == NULL || attr_data == attr->user_data);
}

static uint8_t gatt_foreach_iter(const struct bt_gatt_attr *attr,
				 uint16_t handle, uint16_t start_handle,
				 uint16_t end_handle,
				 const struct bt_uuid *uuid,
				 const void *attr_data, uint16_t *num_matches,
				 bt_gatt_attr_func_t func, void *user_data)
{
	uint8_t result;

	/* Stop if over the requested range */
	if (handle > end_handle) {
		return BT_GATT_ITER_STOP;
	}

	/* Check if attribute handle is within range */
	if (handle < start_handle) {
		return BT_GATT_ITER_CONTINUE;
	}

	if (!gatt_attr_matches(attr, uuid, attr_data)) {
		return BT_GATT_ITER_CONTINUE;
	}

	*num_matches -= 1;

	result = func(attr, handle, user_data);

	if (!*num_matches) {
		return BT_GATT_ITER_STOP;
	}

	return result;
}

/* Iterate db with the matching of gatt_foreach_iter(). db_mutex is held while
 * the attributes are found and matched, and let go of while the iteration calls
 * back into them. Services can then be added or removed, but only this thread
 * can remove the one that the iteration is in (see struct db_iter).
 */
static void foreach_attr_type_dyndb(uint16_t start_handle, uint16_t end_handle,
				    const struct bt_uuid *uuid,
				    const void *attr_data, uint16_t num_matches,
				    bt_gatt_attr_func_t func, void *user_data)
{
#if defined(CONFIG_BT_GATT_DYNAMIC_DB)
	struct bt_gatt_service *svc;
	struct db_iter iter;
	size_t attr_index;

	db_lock();

	if (!db_find(start_handle, &svc, &attr_index)) {
		db_unlock();
		return;
	}

	while (true) {
		const struct bt_gatt_attr *attr;
		uint16_t handle;
		uint8_t result;

		if (attr_index >= svc->attr_count) {
			/* Go on with the next service, also past an empty one */
			svc = SYS_SLIST_PEEK_NEXT_CONTAINER(svc, node);
			if (svc == NULL) {
				break;
			}

			attr_index = 0;
			continue;
		}

		attr = &svc->attrs[attr_index];
		handle = attr->handle;
		if (handle > end_handle) {
			break;
		}

		if (gatt_attr_matches(attr, uuid, attr_data)) {
			/* num_matches counts the matches that are still to
			 * be called back for
			 */
			num_matches--;

			iter.svc = svc;
			iter.thread = k_current_get();
			iter.svc_unregistered = false;
			sys_slist_append(&db_iters, &iter.node);
			db_unlock();

			result = func(attr, handle, user_data);

			db_lock();
			(void)sys_slist_find_and_remove(&db_iters, &iter.node);

			if (result == BT_GATT_ITER_STOP || num_matches == 0U) {
				break;
			}

			if (iter.svc_unregistered) {
				/* The callback unregistered the service: carry on
				 * after the attribute just visited.
				 */
				if (handle == BT_ATT_LAST_ATTRIBUTE_HANDLE) {
					break;
				}

				if (!db_find(handle + 1U, &svc, &attr_index)) {
					break;
				}

				continue;
			}
		}

		attr_index++;
	}

	db_unlock();
#endif /* CONFIG_BT_GATT_DYNAMIC_DB */
}

void bt_gatt_foreach_attr_type(uint16_t start_handle, uint16_t end_handle,
			       const struct bt_uuid *uuid,
			       const void *attr_data, uint16_t num_matches,
			       bt_gatt_attr_func_t func, void *user_data)
{
	size_t i;

	if (!num_matches) {
		num_matches = UINT16_MAX;
	}

	if (start_handle <= last_static_handle) {
		uint16_t handle = 1;

		STRUCT_SECTION_FOREACH(bt_gatt_service_static, static_svc) {
			/* Skip ahead if start is not within service handles */
			if (handle + static_svc->attr_count < start_handle) {
				handle += static_svc->attr_count;
				continue;
			}

			for (i = 0; i < static_svc->attr_count; i++, handle++) {
				if (gatt_foreach_iter(&static_svc->attrs[i],
						      handle, start_handle,
						      end_handle, uuid,
						      attr_data, &num_matches,
						      func, user_data) ==
				    BT_GATT_ITER_STOP) {
					return;
				}
			}
		}
	}

	/* Iterate over dynamic db */
	foreach_attr_type_dyndb(start_handle, end_handle, uuid, attr_data,
				num_matches, func, user_data);
}

static uint8_t find_next(const struct bt_gatt_attr *attr, uint16_t handle,
			 void *user_data)
{
	struct bt_gatt_attr **next = user_data;

	*next = (struct bt_gatt_attr *)attr;

	return BT_GATT_ITER_STOP;
}

struct bt_gatt_attr *bt_gatt_attr_next(const struct bt_gatt_attr *attr)
{
	struct bt_gatt_attr *next = NULL;
	uint16_t handle = bt_gatt_attr_get_handle(attr);

	bt_gatt_foreach_attr(handle + 1, handle + 1, find_next, &next);

	return next;
}

static struct bt_gatt_ccc_cfg *find_ccc_cfg(const struct bt_conn *conn,
					    struct bt_gatt_ccc_managed_user_data *ccc)
{
	for (size_t i = 0; i < ARRAY_SIZE(ccc->cfg); i++) {
		struct bt_gatt_ccc_cfg *cfg = &ccc->cfg[i];

		if (conn) {
			if (gatt_conn_is_peer(conn, cfg->id, &cfg->peer)) {
				return cfg;
			}
		} else if (bt_addr_le_eq(&cfg->peer, BT_ADDR_LE_ANY)) {
			return cfg;
		}
	}

	return NULL;
}

ssize_t bt_gatt_attr_read_ccc(struct bt_conn *conn,
			      const struct bt_gatt_attr *attr, void *buf,
			      uint16_t len, uint16_t offset)
{
	struct bt_gatt_ccc_managed_user_data *ccc = attr->user_data;
	const struct bt_gatt_ccc_cfg *cfg;
	uint16_t value;

	cfg = find_ccc_cfg(conn, ccc);
	if (cfg) {
		value = sys_cpu_to_le16(cfg->value);
	} else {
		/* Default to disable if there is no cfg for the peer */
		value = 0x0000;
	}

	return bt_gatt_attr_read(conn, attr, buf, len, offset, &value,
				 sizeof(value));
}

static void gatt_ccc_changed(const struct bt_gatt_attr *attr,
			     struct bt_gatt_ccc_managed_user_data *ccc)
{
	int i;
	uint16_t value = 0x0000;

	for (i = 0; i < ARRAY_SIZE(ccc->cfg); i++) {
		/* `ccc->value` shall be a summary of connected peers' CCC values, but
		 * `ccc->cfg` can contain entries for bonded but not connected peers.
		 */
		struct bt_conn *conn = gatt_conn_lookup(ccc->cfg[i].id, &ccc->cfg[i].peer);

		if (conn) {
			/* Leave out Reserved bits, which a receiver ignores:
			 * callbacks compare the value with BT_GATT_CCC_NOTIFY or
			 * BT_GATT_CCC_INDICATE.
			 */
			uint16_t peer_value =
				ccc->cfg[i].value & (BT_GATT_CCC_NOTIFY | BT_GATT_CCC_INDICATE);

			if (peer_value > value) {
				value = peer_value;
			}

			bt_conn_unref(conn);
		}
	}

	LOG_DBG("ccc %p value 0x%04x", ccc, value);

	if (value != ccc->value) {
		ccc->value = value;
		if (ccc->cfg_changed) {
			ccc->cfg_changed(attr, value);
		}
	}
}

/* Look up the properties of the characteristic that the given CCC descriptor
 * belongs to, i.e. the nearest preceding characteristic declaration that is not
 * separated from it by a service declaration.
 *
 * Returns false if no such declaration could be found or read, in which case
 * the caller must not draw any conclusion from the properties.
 */
static bool ccc_get_chrc_props(const struct bt_gatt_attr *ccc_attr, uint8_t *properties)
{
	uint16_t ccc_handle = bt_gatt_attr_get_handle(ccc_attr);
	uint16_t handle;

	if (ccc_handle <= BT_ATT_FIRST_ATTRIBUTE_HANDLE) {
		return false;
	}

	for (handle = ccc_handle - 1; handle >= BT_ATT_FIRST_ATTRIBUTE_HANDLE; handle--) {
		const struct bt_gatt_attr *attr = find_attr(handle);
		ssize_t len;

		if (attr == NULL) {
			return false;
		}

		/* Service and include declarations can only appear before the
		 * characteristic definitions of a service, so finding one means
		 * no owning declaration exists.
		 */
		if (bt_uuid_cmp(attr->uuid, BT_UUID_GATT_PRIMARY) == 0 ||
		    bt_uuid_cmp(attr->uuid, BT_UUID_GATT_SECONDARY) == 0 ||
		    bt_uuid_cmp(attr->uuid, BT_UUID_GATT_INCLUDE) == 0) {
			LOG_WRN("CCC 0x%04x has no characteristic declaration", ccc_handle);
			return false;
		}

		if (bt_uuid_cmp(attr->uuid, BT_UUID_GATT_CHRC) != 0) {
			continue;
		}

		if (attr->read == NULL) {
			LOG_WRN("Characteristic declaration 0x%04x is not readable", handle);
			return false;
		}

		/* The characteristic properties are the first octet of the
		 * declaration value.
		 */
		len = attr->read(NULL, attr, properties, sizeof(*properties), 0);
		if (len != sizeof(*properties)) {
			LOG_WRN("Reading characteristic declaration 0x%04x failed (%zd != %zu)",
				handle, len, sizeof(*properties));
			return false;
		}

		return true;
	}

	return false;
}

ssize_t bt_gatt_attr_write_ccc(struct bt_conn *conn,
			       const struct bt_gatt_attr *attr, const void *buf,
			       uint16_t len, uint16_t offset, uint8_t flags)
{
	struct bt_gatt_ccc_managed_user_data *ccc = attr->user_data;
	struct bt_gatt_ccc_cfg *cfg;
	bool value_changed;
	uint16_t value;

	if (offset) {
		return BT_GATT_ERR(BT_ATT_ERR_INVALID_OFFSET);
	}

	if (!len || len > sizeof(uint16_t)) {
		return BT_GATT_ERR(BT_ATT_ERR_INVALID_ATTRIBUTE_LEN);
	}

	if (len < sizeof(uint16_t)) {
		value = *(uint8_t *)buf;
	} else {
		value = sys_get_le16(buf);
	}

	if ((value & (BT_GATT_CCC_NOTIFY | BT_GATT_CCC_INDICATE)) != 0) {
		uint8_t properties;

		/* Reject configurations the characteristic cannot deliver
		 * with Write Request Rejected, the code for a write that
		 * cannot be fulfilled (Core Specification Supplement, Part B,
		 * Section 2.4). If the declaration cannot be located the
		 * write is let through, so that a database built by other
		 * means than the BT_GATT_CHARACTERISTIC() macros keeps
		 * working.
		 */
		if (ccc_get_chrc_props(attr, &properties)) {
			if (((value & BT_GATT_CCC_NOTIFY) != 0 &&
			     (properties & BT_GATT_CHRC_NOTIFY) == 0) ||
			    ((value & BT_GATT_CCC_INDICATE) != 0 &&
			     (properties & BT_GATT_CHRC_INDICATE) == 0)) {
				LOG_DBG("CCC 0x%04x value 0x%04x unsupported by properties 0x%02x",
					bt_gatt_attr_get_handle(attr), value, properties);
				return BT_GATT_ERR(BT_ATT_ERR_WRITE_REQ_REJECTED);
			}
		}
	}

	cfg = find_ccc_cfg(conn, ccc);
	if (!cfg) {
		/* If there's no existing entry, but the new value is zero,
		 * we don't need to do anything, since a disabled CCC is
		 * behaviorally the same as no written CCC.
		 */
		if (!value) {
			return len;
		}

		cfg = find_ccc_cfg(NULL, ccc);
		if (!cfg) {
			LOG_WRN("No space to store CCC cfg");
			return BT_GATT_ERR(BT_ATT_ERR_INSUFFICIENT_RESOURCES);
		}

		bt_addr_le_copy(&cfg->peer, gatt_conn_dst(conn));
		cfg->id = conn->id;
	}

	/* Confirm write if cfg is managed by application */
	if (ccc->cfg_write) {
		ssize_t write = ccc->cfg_write(conn, attr, value);

		if (write < 0) {
			return write;
		}

		/* Accept size=1 for backwards compatibility */
		if (write != sizeof(value) && write != 1) {
			return BT_GATT_ERR(BT_ATT_ERR_UNLIKELY);
		}
	}

	value_changed = cfg->value != value;
	cfg->value = value;

	LOG_DBG("handle 0x%04x value %u", attr->handle, cfg->value);

	/* Update cfg if don't match */
	if (cfg->value != ccc->value) {
		gatt_ccc_changed(attr, ccc);
	}

	if (value_changed) {
#if defined(CONFIG_BT_SETTINGS_CCC_STORE_ON_WRITE)
		/* Enqueue CCC store if value has changed for the connection */
		gatt_delayed_store_enqueue(conn->id, gatt_conn_dst(conn), DELAYED_STORE_CCC);
#endif
	}

	/* Disabled CCC is the same as no configured CCC, so clear the entry */
	if (!value) {
		clear_ccc_cfg(cfg);
	}

	return len;
}

ssize_t bt_gatt_attr_read_cep(struct bt_conn *conn,
			      const struct bt_gatt_attr *attr, void *buf,
			      uint16_t len, uint16_t offset)
{
	const struct bt_gatt_cep *value = attr->user_data;
	uint16_t props = sys_cpu_to_le16(value->properties);

	return bt_gatt_attr_read(conn, attr, buf, len, offset, &props,
				 sizeof(props));
}

ssize_t bt_gatt_attr_read_cud(struct bt_conn *conn,
			      const struct bt_gatt_attr *attr, void *buf,
			      uint16_t len, uint16_t offset)
{
	const char *value = attr->user_data;

	return bt_gatt_attr_read(conn, attr, buf, len, offset, value,
				 strlen(value));
}

struct gatt_cpf {
	uint8_t  format;
	int8_t   exponent;
	uint16_t unit;
	uint8_t  name_space;
	uint16_t description;
} __packed;

ssize_t bt_gatt_attr_read_cpf(struct bt_conn *conn,
			      const struct bt_gatt_attr *attr, void *buf,
			      uint16_t len, uint16_t offset)
{
	const struct bt_gatt_cpf *cpf = attr->user_data;
	struct gatt_cpf value;

	value.format = cpf->format;
	value.exponent = cpf->exponent;
	value.unit = sys_cpu_to_le16(cpf->unit);
	value.name_space = cpf->name_space;
	value.description = sys_cpu_to_le16(cpf->description);

	return bt_gatt_attr_read(conn, attr, buf, len, offset, &value,
				 sizeof(value));
}

#if defined(CONFIG_BT_GATT_NOTIFY_MULTIPLE)

/* Pending notification batch of each connection. The notifying threads, the
 * flush work and the disconnection cleanup all take and send or drop these
 * buffers, so every access holds the host lock.
 */
static struct net_buf *nfy_mult[CONFIG_BT_MAX_CONN];

static int gatt_notify_mult_send(struct bt_conn *conn, struct net_buf *buf)
{
	uint8_t *pdu = buf->data;
	/* PDU structure is [Opcode (1)] [Handle (2)] [Length (2)] [Value (Length)] */
	uint16_t first_attr_len = sys_get_le16(&pdu[3]);

	/* Convert to ATT_HANDLE_VALUE_NTF if containing a single handle. */
	if (buf->len ==
	    (1 + sizeof(struct bt_att_notify_mult) + first_attr_len)) {
		/* Store attr handle */
		uint16_t handle = sys_get_le16(&pdu[1]);

		/* Remove the ATT_MULTIPLE_HANDLE_VALUE_NTF opcode,
		 * attribute handle and length
		 */
		(void)net_buf_pull(buf, 1 + sizeof(struct bt_att_notify_mult));

		/* Add back an ATT_HANDLE_VALUE_NTF opcode and attr handle */
		/* PDU structure is now [Opcode (1)] [Handle (1)] [Value] */
		net_buf_push_le16(buf, handle);
		net_buf_push_u8(buf, BT_ATT_OP_NOTIFY);
		LOG_DBG("Converted BT_ATT_OP_NOTIFY_MULT with single attr to BT_ATT_OP_NOTIFY");
	}

	return bt_att_send(conn, buf);
}

static void notify_mult_process(struct k_work *work)
{
	int i;

	bt_dev_lock();

	/* Send to any connection with an allocated buffer */
	for (i = 0; i < ARRAY_SIZE(nfy_mult); i++) {
		struct net_buf **buf = &nfy_mult[i];

		if (*buf) {
			struct bt_conn *conn = bt_conn_lookup_index(i);

			gatt_notify_mult_send(conn, *buf);
			*buf = NULL;
			bt_conn_unref(conn);
		}
	}

	bt_dev_unlock();
}

K_WORK_DELAYABLE_DEFINE(nfy_mult_work, notify_mult_process);

static bool gatt_cf_notify_multi(struct bt_conn *conn)
{
	struct gatt_cf_cfg *cfg;

	cfg = find_cf_cfg(conn);
	if (!cfg) {
		return false;
	}

	return CF_NOTIFY_MULTI(cfg);
}

static int gatt_notify_flush(struct bt_conn *conn)
{
	int err = 0;
	struct net_buf **buf = &nfy_mult[bt_conn_index(conn)];

	bt_dev_lock();

	if (*buf) {
		err = gatt_notify_mult_send(conn, *buf);
		*buf = NULL;
	}

	bt_dev_unlock();

	return err;
}

static void cleanup_notify(struct bt_conn *conn)
{
	struct net_buf **buf = &nfy_mult[bt_conn_index(conn)];

	bt_dev_lock();
	net_buf_drop(buf);
	bt_dev_unlock();
}

static void gatt_add_nfy_to_buf(struct net_buf *buf,
				uint16_t handle,
				struct bt_gatt_notify_params *params)
{
	struct bt_att_notify_mult *nfy;

	nfy = net_buf_add(buf, sizeof(*nfy) + params->len);
	nfy->handle = sys_cpu_to_le16(handle);
	nfy->len = sys_cpu_to_le16(params->len);
	(void)memcpy(nfy->value, params->data, params->len);
}

#if (CONFIG_BT_GATT_NOTIFY_MULTIPLE_FLUSH_MS != 0)
static int gatt_notify_mult(struct bt_conn *conn, uint16_t handle,
			    struct bt_gatt_notify_params *params)
{
	struct net_buf **buf = &nfy_mult[bt_conn_index(conn)];
	struct net_buf *new_buf;
	int ret;

	LOG_DBG("handle 0x%04x len %u", handle, params->len);

	bt_dev_lock();

	/* Check if we can fit more data into it, in case it doesn't fit send
	 * the existing buffer and proceed to create a new one. The ATT buffers
	 * are sized for the local ATT_MTU, which the negotiated one can be
	 * smaller than.
	 */
	if (*buf && ((net_buf_tailroom(*buf) < sizeof(struct bt_att_notify_mult) + params->len) ||
	    ((*buf)->len + sizeof(struct bt_att_notify_mult) + params->len >
	     bt_att_get_mtu(conn)) ||
	    !bt_att_tx_meta_data_match(*buf, params->func, params->user_data,
				       BT_ATT_CHAN_OPT(params)))) {
		ret = gatt_notify_mult_send(conn, *buf);
		*buf = NULL;
		if (ret < 0) {
			bt_dev_unlock();
			return ret;
		}
	}

	if (*buf != NULL) {
		/* Increment the number of handles, ensuring the notify callback
		 * gets called once for every attribute.
		 */
		bt_att_increment_tx_meta_data_attr_count(*buf, 1);
		gatt_add_nfy_to_buf(*buf, handle, params);
		bt_work_schedule(&nfy_mult_work, K_MSEC(CONFIG_BT_GATT_NOTIFY_MULTIPLE_FLUSH_MS));
		bt_dev_unlock();

		return 0;
	}

	bt_dev_unlock();

	/* The allocation can block, so the host lock is not held across it */
	new_buf = bt_att_create_pdu(conn, BT_ATT_OP_NOTIFY_MULT,
				    sizeof(struct bt_att_notify_mult) + params->len);
	if (new_buf == NULL) {
		return -ENOMEM;
	}

	bt_att_set_tx_meta_data(new_buf, params->func, params->user_data, BT_ATT_CHAN_OPT(params));
	gatt_add_nfy_to_buf(new_buf, handle, params);

	bt_dev_lock();

	/* During the allocation the connection may have been disconnected,
	 * and its cleanup would not drop a buffer stored after it, or another
	 * thread may have started a batch.
	 */
	if (conn->state != BT_CONN_CONNECTED) {
		bt_dev_unlock();
		net_buf_unref(new_buf);
		return -ENOTCONN;
	}

	if (*buf != NULL) {
		ret = gatt_notify_mult_send(conn, *buf);
		*buf = NULL;
		if (ret < 0) {
			bt_dev_unlock();
			net_buf_unref(new_buf);
			return ret;
		}
	}

	*buf = new_buf;

	/* Use `bt_work_schedule` to keep the original deadline, instead of
	 * re-setting the timeout whenever a new notification is appended.
	 */
	bt_work_schedule(&nfy_mult_work, K_MSEC(CONFIG_BT_GATT_NOTIFY_MULTIPLE_FLUSH_MS));

	bt_dev_unlock();

	return 0;
}
#endif /* CONFIG_BT_GATT_NOTIFY_MULTIPLE_FLUSH_MS != 0 */
#endif /* CONFIG_BT_GATT_NOTIFY_MULTIPLE */

static int gatt_notify(struct bt_conn *conn, uint16_t handle,
		       struct bt_gatt_notify_params *params)
{
	struct net_buf *buf;
	struct bt_att_notify *nfy;

#if defined(CONFIG_BT_GATT_ENFORCE_CHANGE_UNAWARE)
	/* BLUETOOTH CORE SPECIFICATION Version 5.3
	 * Vol 3, Part G 2.5.3 (page 1479):
	 *
	 * Except for a Handle Value indication for the Service Changed
	 * characteristic, the server shall not send notifications and
	 * indications to such a client until it becomes change-aware.
	 */
	if (!bt_gatt_change_aware(conn, false)) {
		return -EAGAIN;
	}
#endif

	/* Confirm that the connection has the correct level of security */
	if (bt_gatt_check_perm(conn, params->attr, BT_GATT_PERM_READ_ENCRYPT_MASK)) {
		LOG_DBG("Link is not encrypted");
		return -EPERM;
	}

	if (IS_ENABLED(CONFIG_BT_GATT_ENFORCE_SUBSCRIPTION)) {
		/* Check if client has subscribed before sending notifications.
		 * This is not really required in the Bluetooth specification,
		 * but follows its spirit.
		 */
		if (!bt_gatt_is_subscribed(conn, params->attr, BT_GATT_CCC_NOTIFY)) {
			LOG_DBG("Device is not subscribed to characteristic");
			return -EINVAL;
		}
	}

	if (IS_ENABLED(CONFIG_BT_EATT) &&
	    !bt_att_chan_opt_valid(conn, BT_ATT_CHAN_OPT(params))) {
		return -EINVAL;
	}

#if defined(CONFIG_BT_GATT_NOTIFY_MULTIPLE) && (CONFIG_BT_GATT_NOTIFY_MULTIPLE_FLUSH_MS != 0)
	if (gatt_cf_notify_multi(conn)) {
		const size_t mult_overhead =
			sizeof(struct bt_att_notify_mult) - sizeof(struct bt_att_notify);
		const int max_ntf_size =
			bt_att_get_max_notify_size(conn, BT_ATT_CHAN_OPT(params));
		int err;

		/* Not connected anymore, or invalid channel options */
		if (max_ntf_size < 0) {
			return max_ntf_size;
		}

		if ((size_t)max_ntf_size >= mult_overhead + params->len) {
			return gatt_notify_mult(conn, handle, params);
		}

		/* Keep already batched notifications ahead of this one. */
		err = gatt_notify_flush(conn);
		if (err < 0) {
			return err;
		}
	}
#endif /* CONFIG_BT_GATT_NOTIFY_MULTIPLE */

	buf = bt_att_create_pdu(conn, BT_ATT_OP_NOTIFY,
				sizeof(*nfy) + params->len);
	if (!buf) {
		LOG_DBG("No buffer available to send notification");
		return -ENOMEM;
	}

	LOG_DBG("conn %p handle 0x%04x", conn, handle);

	nfy = net_buf_add(buf, sizeof(*nfy) + params->len);
	nfy->handle = sys_cpu_to_le16(handle);
	memcpy(nfy->value, params->data, params->len);

	bt_att_set_tx_meta_data(buf, params->func, params->user_data, BT_ATT_CHAN_OPT(params));
	return bt_att_send(conn, buf);
}

/* Converts error (negative errno) to ATT Error code */
static uint8_t att_err_from_int(int err)
{
	LOG_DBG("%d", err);

	/* ATT error codes are 1 byte values, so any value outside the range is unknown */
	if (!IN_RANGE(err, 0, UINT8_MAX)) {
		return BT_ATT_ERR_UNLIKELY;
	}

	return err;
}

static void gatt_indicate_rsp(struct bt_conn *conn, int err,
			      const void *pdu, uint16_t length, void *user_data)
{
	struct bt_gatt_indicate_params *params = user_data;

	if (params->func) {
		params->func(conn, params, att_err_from_int(err));
	}

	params->_ref--;
	if (params->destroy && (params->_ref == 0)) {
		params->destroy(params);
	}
}

static struct bt_att_req *gatt_req_alloc(bt_att_func_t func, void *params,
					 bt_att_encode_t encode,
					 uint8_t op,
					 size_t len)
{
	struct bt_att_req *req;

	/* Allocate new request */
	req = bt_att_req_alloc(BT_ATT_TIMEOUT);
	if (!req) {
		return NULL;
	}

#if defined(CONFIG_BT_ATT_RETRY_ON_SEC_ERR)
	req->att_op = op;
	req->len = len;
	req->encode = encode;
#else
	ARG_UNUSED(encode);
	ARG_UNUSED(op);
	ARG_UNUSED(len);
#endif /* CONFIG_BT_ATT_RETRY_ON_SEC_ERR */
	req->func = func;
	req->user_data = params;

	return req;
}

#ifdef CONFIG_BT_GATT_CLIENT
/* Decides whether a request is still wanted once its request and buffer are
 * there, which can take a long time.
 */
typedef int (*gatt_req_revalidate_t)(struct bt_conn *conn, void *params);

static int gatt_req_encode_send(struct bt_conn *conn, struct bt_att_req *req,
				bt_att_encode_t encode, size_t len, void *params)
{
	int err;

	err = encode(req->buf, len, params);
	if (err == 0) {
		err = bt_att_req_send(conn, req);
	}

	return err;
}

static int gatt_req_send_revalidated(struct bt_conn *conn, bt_att_func_t func, void *params,
				     bt_att_encode_t encode, uint8_t op, size_t len,
				     enum bt_att_chan_opt chan_opt,
				     gatt_req_revalidate_t revalidate)
{
	struct bt_att_req *req;
	struct net_buf *buf;
	int err;

	if (IS_ENABLED(CONFIG_BT_EATT) &&
	    !bt_att_chan_opt_valid(conn, chan_opt)) {
		return -EINVAL;
	}

	req = gatt_req_alloc(func, params, encode, op, len);
	if (!req) {
		return -ENOMEM;
	}

	buf = bt_att_create_pdu(conn, op, len);
	if (!buf) {
		bt_att_req_free(req);
		return -ENOMEM;
	}

	bt_att_set_tx_meta_data(buf, NULL, NULL, chan_opt);

	req->buf = buf;

	if (revalidate != NULL) {
		/* Wait for the host lock here, so that nothing waits from the
		 * check until the request is queued.
		 */
		bt_dev_lock();

		err = revalidate(conn, params);
		if (err == 0) {
			err = gatt_req_encode_send(conn, req, encode, len, params);
		}

		bt_dev_unlock();
	} else {
		err = gatt_req_encode_send(conn, req, encode, len, params);
	}

	if (err != 0) {
		bt_att_req_free(req);
	}

	return err;
}

static int gatt_req_send(struct bt_conn *conn, bt_att_func_t func, void *params,
			 bt_att_encode_t encode, uint8_t op, size_t len,
			 enum bt_att_chan_opt chan_opt)
{
	return gatt_req_send_revalidated(conn, func, params, encode, op, len, chan_opt, NULL);
}
#endif

/* Send an indication. The response goes to func with user_data. */
static int gatt_indicate_send(struct bt_conn *conn, uint16_t handle,
			      struct bt_gatt_indicate_params *params, bt_att_func_t func,
			      void *user_data, bool sc)
{
	struct net_buf *buf;
	struct bt_att_indicate *ind;
	struct bt_att_req *req;
	size_t len;
	int err;

#if defined(CONFIG_BT_GATT_ENFORCE_CHANGE_UNAWARE)
	/* BLUETOOTH CORE SPECIFICATION Version 5.1 | Vol 3, Part G page 2350:
	 * Except for the Handle Value indication, the  server shall not send
	 * notifications and indications to such a client until it becomes
	 * change-aware.
	 */
	if (!sc && !bt_gatt_change_aware(conn, false)) {
		return -EAGAIN;
	}
#endif

	/* Confirm that the connection has the correct level of security */
	if (bt_gatt_check_perm(conn, params->attr, BT_GATT_PERM_READ_ENCRYPT_MASK)) {
		LOG_DBG("Link is not encrypted");
		return -EPERM;
	}

	if (IS_ENABLED(CONFIG_BT_GATT_ENFORCE_SUBSCRIPTION)) {
		/* Check if client has subscribed before sending notifications.
		 * This is not really required in the Bluetooth specification,
		 * but follows its spirit.
		 */
		if (!bt_gatt_is_subscribed(conn, params->attr, BT_GATT_CCC_INDICATE)) {
			LOG_DBG("Device is not subscribed to characteristic");
			return -EINVAL;
		}
	}

	if (IS_ENABLED(CONFIG_BT_EATT) &&
	    !bt_att_chan_opt_valid(conn, BT_ATT_CHAN_OPT(params))) {
		return -EINVAL;
	}

	len = sizeof(*ind) + params->len;

	req = gatt_req_alloc(func, user_data, NULL, BT_ATT_OP_INDICATE, len);
	if (!req) {
		return -ENOMEM;
	}

	buf = bt_att_create_pdu(conn, BT_ATT_OP_INDICATE, len);
	if (!buf) {
		LOG_DBG("No buffer available to send indication");
		bt_att_req_free(req);
		return -ENOMEM;
	}

	bt_att_set_tx_meta_data(buf, NULL, NULL, BT_ATT_CHAN_OPT(params));

	ind = net_buf_add(buf, sizeof(*ind) + params->len);
	ind->handle = sys_cpu_to_le16(handle);
	memcpy(ind->value, params->data, params->len);

	LOG_DBG("conn %p handle 0x%04x", conn, handle);

	req->buf = buf;

	err = bt_att_req_send(conn, req);
	if (err) {
		bt_att_req_free(req);
	}

	return err;
}

#if defined(CONFIG_BT_GATT_SERVICE_CHANGED)
static void sc_restore_rsp(struct bt_conn *conn, struct bt_gatt_indicate_params *params,
			   uint8_t err);
#endif /* CONFIG_BT_GATT_SERVICE_CHANGED */

static int gatt_indicate(struct bt_conn *conn, uint16_t handle,
			 struct bt_gatt_indicate_params *params)
{
	bool sc = false;

#if defined(CONFIG_BT_GATT_SERVICE_CHANGED)
	sc = (params->func == sc_restore_rsp);
#endif /* CONFIG_BT_GATT_SERVICE_CHANGED */

	return gatt_indicate_send(conn, handle, params, gatt_indicate_rsp, params, sc);
}

/* The Service Changed indication of sc_process(): the response carries the
 * number of the dispatch, not the parameters. The number is made odd, so that
 * it never matches the aligned address of parameters that bt_gatt_cancel()
 * looks for.
 */
static int gatt_indicate_sc(struct bt_conn *conn, uint16_t handle,
			    struct bt_gatt_indicate_params *params)
{
#if defined(CONFIG_BT_GATT_SERVICE_CHANGED)
	uintptr_t token = ((uintptr_t)gatt_sc.dispatch << 1) | 1U;

	return gatt_indicate_send(conn, handle, params, sc_indicate_rsp, (void *)token, true);
#else
	return gatt_indicate(conn, handle, params);
#endif /* CONFIG_BT_GATT_SERVICE_CHANGED */
}

/* Keep the range of a Service Changed indication that could not be sent to a
 * subscribed peer, for its next connection
 */
static void notify_sc_keep(const struct notify_data *data, uint8_t id, const bt_addr_le_t *peer)
{
	const struct sc_data *sc = data->ind_params->data;

	sc_keep(id, peer, sys_le16_to_cpu(sc->start), sys_le16_to_cpu(sc->end));
}

static uint8_t notify_cb(const struct bt_gatt_attr *attr, uint16_t handle,
			 void *user_data)
{
	struct notify_data *data = user_data;
	struct bt_gatt_ccc_managed_user_data *ccc;
	bool attempted = false;
	bool own_sc = false;
	bool sc;
	size_t i;

	if (!is_host_managed_ccc(attr)) {
		return BT_GATT_ITER_CONTINUE;
	}

	ccc = attr->user_data;
	sc = IS_ENABLED(CONFIG_BT_GATT_SERVICE_CHANGED) && ccc == &sc_ccc &&
	     data->type == BT_GATT_CCC_INDICATE;
#if defined(CONFIG_BT_GATT_SERVICE_CHANGED)
	own_sc = sc && data->sc_own;
	if (own_sc) {
		data->sc_visited = true;
	}
#endif /* CONFIG_BT_GATT_SERVICE_CHANGED */

	/* Save Service Changed data if peer is not connected */
	if (IS_ENABLED(CONFIG_BT_GATT_SERVICE_CHANGED) && ccc == &sc_ccc) {
		for (i = 0; i < ARRAY_SIZE(sc_cfg); i++) {
			struct gatt_sc_cfg *cfg = &sc_cfg[i];
			struct bt_conn *conn;

			if (bt_addr_le_eq(&cfg->peer, BT_ADDR_LE_ANY)) {
				continue;
			}

			conn = gatt_conn_lookup_connected(cfg->id, &cfg->peer);
			if (!conn) {
				struct sc_data *sc_range;

				sc_range = (struct sc_data *)data->ind_params->data;
				sc_cfg_update(cfg, sys_le16_to_cpu(sc_range->start),
					      sys_le16_to_cpu(sc_range->end));
				continue;
			}

			bt_conn_unref(conn);
		}
	}

	/* Notify all peers configured */
	for (i = 0; i < ARRAY_SIZE(ccc->cfg); i++) {
		struct bt_gatt_ccc_cfg *cfg = &ccc->cfg[i];
		struct bt_conn *conn;
		bt_addr_le_t peer;
		uint8_t id;
		int err;

		/* The consolidated value may be for a different peer, and the
		 * CCC value is a bit field: a peer may have enabled both
		 * notifications and indications, and Reserved bits are ignored.
		 */
		if ((cfg->value & data->type) == 0U) {
			continue;
		}

		/* Sending can block, and the peer can be unpaired meanwhile */
		id = cfg->id;
		bt_addr_le_copy(&peer, &cfg->peer);

		conn = gatt_conn_lookup(id, &peer);
		if (conn != NULL && conn->state != BT_CONN_CONNECTED) {
			bt_conn_unref(conn);
			conn = NULL;
		}

		if (conn == NULL) {
			if (sc) {
				/* Disconnected since the check above */
				notify_sc_keep(data, id, &peer);
			}

			continue;
		}

		/* Confirm match if cfg is managed by application */
		if (ccc->cfg_match && !ccc->cfg_match(conn, attr)) {
			bt_conn_unref(conn);
			continue;
		}

		/* Confirm that the connection has the correct level of security */
		if (bt_gatt_check_perm(conn, attr, BT_GATT_PERM_READ_ENCRYPT_MASK)) {
			LOG_DBG("Link %p is not encrypted", (void *)conn);
			bt_conn_unref(conn);
			continue;
		}

		/* Use the Characteristic Value handle discovered since the
		 * Client Characteristic Configuration descriptor may occur
		 * in any position within the characteristic definition after
		 * the Characteristic Value.
		 * Only notify or indicate devices which are subscribed.
		 */
		if ((data->type == BT_GATT_CCC_INDICATE) &&
		    (cfg->value & BT_GATT_CCC_INDICATE)) {
#if defined(CONFIG_BT_GATT_CACHING)
			atomic_val_t prev = 0;

			if (own_sc) {
				prev = sc_conn_queue(conn, sc_dispatch_gen, sc_dispatch_full);
			}
#endif /* CONFIG_BT_GATT_CACHING */

			if (own_sc) {
				err = gatt_indicate_sc(conn, data->handle, data->ind_params);
			} else {
				err = gatt_indicate(conn, data->handle, data->ind_params);
			}

			if (err == 0) {
				if (own_sc) {
					data->sc_accepted++;
				} else {
					data->ind_params->_ref++;
				}
			} else if (sc) {
#if defined(CONFIG_BT_GATT_CACHING)
				if (own_sc) {
					sc_conn_unqueue(conn, prev);
				}
#endif /* CONFIG_BT_GATT_CACHING */
				notify_sc_keep(data, id, &peer);
			}
		} else if ((data->type == BT_GATT_CCC_NOTIFY) &&
			   (cfg->value & BT_GATT_CCC_NOTIFY)) {
			err = gatt_notify(conn, data->handle, data->nfy_params);
		} else {
			err = 0;
		}

		bt_conn_unref(conn);

		/* Keep the first error unless at least one peer accepts the value. */
		if (!attempted || err == 0) {
			data->err = err;
		}
		attempted = true;

		if (err < 0) {
			LOG_DBG("Failed to send to subscriber %zu (%d)", i, err);
		}
	}

	return BT_GATT_ITER_CONTINUE;
}

static uint8_t match_uuid(const struct bt_gatt_attr *attr, uint16_t handle,
			  void *user_data)
{
	struct notify_data *data = user_data;

	data->attr = attr;
	data->handle = handle;

	return BT_GATT_ITER_STOP;
}

static bool gatt_find_by_uuid(struct notify_data *found,
			      const struct bt_uuid *uuid)
{
	found->attr = NULL;

	bt_gatt_foreach_attr_type(found->handle, 0xffff, uuid, NULL, 1,
				  match_uuid, found);

	return found->attr ? true : false;
}

struct bt_gatt_attr *bt_gatt_find_by_uuid(const struct bt_gatt_attr *attr,
					  uint16_t attr_count,
					  const struct bt_uuid *uuid)
{
	struct bt_gatt_attr *found = NULL;
	uint16_t start_handle = bt_gatt_attr_get_handle(attr);
	uint16_t end_handle = start_handle && attr_count
				      ? MIN(start_handle + attr_count, BT_ATT_LAST_ATTRIBUTE_HANDLE)
				      : BT_ATT_LAST_ATTRIBUTE_HANDLE;

	if (attr != NULL && start_handle == 0U) {
		/* If start_handle is 0 then `attr` is not in our database, and should not be used
		 * as a starting point for the search
		 */
		LOG_DBG("Could not find handle of attr %p", attr);
		return NULL;
	}

	bt_gatt_foreach_attr_type(start_handle, end_handle, uuid, NULL, 1, find_next, &found);

	return found;
}

/**
 * This function is meant to resolve attr to the characteristic value attribute.
 * If attr is a characteristic declaration, returns the next attribute (the value).
 * Otherwise returns attr unchanged.
 */
static const struct bt_gatt_attr *
bt_gatt_attr_resolve_value(const struct bt_gatt_attr *attr)
{
	/* Due to the following requirement in the Core Spec Version 6.3 | Vol 3, Part G,
	 * Section 3.3 we can always assume that the next attribute is the Characteristic Value:
	 * The Characteristic Value declaration shall exist immediately following the
	 * characteristic declaration.
	 */
	if (bt_uuid_cmp(attr->uuid, BT_UUID_GATT_CHRC) == 0) {
		return bt_gatt_attr_next(attr);
	}

	return attr;
}

int bt_gatt_notify_cb(struct bt_conn *conn,
		      struct bt_gatt_notify_params *params)
{
	struct notify_data data;

	__ASSERT(params, "invalid parameters\n");
	__ASSERT(params->attr || params->uuid, "invalid parameters\n");

	if (!atomic_test_bit(bt_dev.flags, BT_DEV_READY)) {
		return -EAGAIN;
	}

	if (conn && conn->state != BT_CONN_CONNECTED) {
		return -ENOTCONN;
	}

	data.attr = params->attr;
	data.handle = bt_gatt_attr_get_handle(data.attr);

	/* Lookup UUID if it was given */
	if (params->uuid) {
		if (!gatt_find_by_uuid(&data, params->uuid)) {
			return -ENOENT;
		}

		params->attr = data.attr;
	} else {
		if (!data.handle) {
			return -ENOENT;
		}
	}

	/* Check if attribute is a characteristic then adjust the handle */
	if (!bt_uuid_cmp(data.attr->uuid, BT_UUID_GATT_CHRC)) {
		struct bt_gatt_chrc *chrc = data.attr->user_data;

		if (!(chrc->properties & BT_GATT_CHRC_NOTIFY)) {
			return -EINVAL;
		}

		data.handle = bt_gatt_attr_value_handle(data.attr);
	}

	/* If attribute is a characteristic declaration, resolve to the value
	 * attribute to ensure the correct permissions are checked
	 */
	params->attr = bt_gatt_attr_resolve_value(data.attr);
	if (params->attr == NULL) {
		return -EINVAL;
	}

	if (conn) {
		return gatt_notify(conn, data.handle, params);
	}

	data.err = -ENOTCONN;
	data.type = BT_GATT_CCC_NOTIFY;
	data.nfy_params = params;

	bt_gatt_foreach_attr_type(data.handle, 0xffff, BT_UUID_GATT_CCC, NULL,
				  1, notify_cb, &data);

	return data.err;
}

#if defined(CONFIG_BT_GATT_NOTIFY_MULTIPLE)
static int gatt_notify_multiple_verify_args(struct bt_conn *conn,
					    struct bt_gatt_notify_params params[],
					    uint16_t num_params)
{
	__ASSERT(params, "invalid parameters\n");
	__ASSERT(params->attr, "invalid parameters\n");

	if (num_params < 2) {
		/* Use the standard notification API when sending only one
		 * notification.
		 */
		return -EINVAL;
	}

	if (conn == NULL) {
		/* Use the standard notification API to send to all connected
		 * peers.
		 */
		return -EINVAL;
	}

	if (!atomic_test_bit(bt_dev.flags, BT_DEV_READY)) {
		return -EAGAIN;
	}

	if (conn->state != BT_CONN_CONNECTED) {
		return -ENOTCONN;
	}

#if defined(CONFIG_BT_GATT_ENFORCE_CHANGE_UNAWARE)
	/* BLUETOOTH CORE SPECIFICATION Version 5.3
	 * Vol 3, Part G 2.5.3 (page 1479):
	 *
	 * Except for a Handle Value indication for the Service Changed
	 * characteristic, the server shall not send notifications and
	 * indications to such a client until it becomes change-aware.
	 */
	if (!bt_gatt_change_aware(conn, false)) {
		return -EAGAIN;
	}
#endif

	/* This API guarantees an ATT_MULTIPLE_HANDLE_VALUE_NTF over the air. */
	if (!gatt_cf_notify_multi(conn)) {
		return -EOPNOTSUPP;
	}

	return 0;
}

static int gatt_notify_multiple_verify_params(struct bt_conn *conn,
					     struct bt_gatt_notify_params params[],
					     uint16_t num_params, size_t *total_len)
{
	const struct bt_gatt_attr *attr = NULL;

	for (uint16_t i = 0; i < num_params; i++) {
		/* Compute the total PDU length: each value is preceded by its
		 * handle and length.
		 */
		*total_len += sizeof(struct bt_att_notify_mult) + params[i].len;

		/* PDU length is specified with a 16-bit value. Checking it
		 * for every value also keeps the sum from wrapping.
		 */
		if (*total_len > UINT16_MAX) {
			return -ERANGE;
		}

		/* If attribute is a characteristic declaration, resolve to the value
		 * attribute to ensure the correct permissions are checked
		 */
		attr = bt_gatt_attr_resolve_value(params[i].attr);
		if (attr == NULL) {
			return -EINVAL;
		}

		/* Confirm that the connection has the correct level of security. */
		if (bt_gatt_check_perm(conn, attr, BT_GATT_PERM_READ_ENCRYPT_MASK)) {
			LOG_DBG("Link %p is not encrypted", (void *)conn);
			return -EPERM;
		}

		/* The current implementation requires the same callbacks and
		 * user_data.
		 */
		if ((params[0].func != params[i].func) ||
		    (params[0].user_data != params[i].user_data)) {
			return -EINVAL;
		}

		/* This API doesn't support passing UUIDs. */
		if (params[i].uuid) {
			return -EINVAL;
		}

		/* Check if the supplied handle is invalid. */
		if (!bt_gatt_attr_get_handle(params[i].attr)) {
			return -EINVAL;
		}

		/* Check if the characteristic is subscribed. */
		if (IS_ENABLED(CONFIG_BT_GATT_ENFORCE_SUBSCRIPTION) &&
		    !bt_gatt_is_subscribed(conn, params[i].attr,
					   BT_GATT_CCC_NOTIFY)) {
			LOG_WRN("Device is not subscribed to characteristic");
			return -EINVAL;
		}
	}

	/* Check there is a bearer with a high enough MTU. */
	if (bt_att_get_mtu(conn) < (sizeof(struct bt_att_hdr) + *total_len)) {
		return -ERANGE;
	}

	return 0;
}

int bt_gatt_notify_multiple(struct bt_conn *conn,
			    uint16_t num_params,
			    struct bt_gatt_notify_params params[])
{
	int err;
	size_t total_len = 0;
	struct net_buf *buf;

	/* Validate arguments, connection state and feature support. */
	err = gatt_notify_multiple_verify_args(conn, params, num_params);
	if (err) {
		return err;
	}

	/* Validate all the attributes that we want to notify.
	 * Also gets us the total length of the PDU as a side-effect.
	 */
	err = gatt_notify_multiple_verify_params(conn, params, num_params, &total_len);
	if (err) {
		return err;
	}

	/* Send any outstanding notifications.
	 * Frees up buffer space for our PDU.
	 */
	gatt_notify_flush(conn);

	/* Build the PDU */
	buf = bt_att_create_pdu(conn, BT_ATT_OP_NOTIFY_MULT, total_len);
	if (!buf) {
		return -ENOMEM;
	}

	/* Register the callback. It will be called num_params times. */
	bt_att_set_tx_meta_data(buf, params->func, params->user_data, BT_ATT_CHAN_OPT(params));
	bt_att_increment_tx_meta_data_attr_count(buf, num_params - 1);

	for (uint16_t i = 0; i < num_params; i++) {
		struct notify_data data;

		data.attr = params[i].attr;
		data.handle = bt_gatt_attr_get_handle(data.attr);

		/* Check if attribute is a characteristic then adjust the
		 * handle
		 */
		if (!bt_uuid_cmp(data.attr->uuid, BT_UUID_GATT_CHRC)) {
			data.handle = bt_gatt_attr_value_handle(data.attr);
		}

		/* Add handle and data to the command buffer. */
		gatt_add_nfy_to_buf(buf, data.handle, &params[i]);
	}

	/* Send the buffer. */
	return gatt_notify_mult_send(conn, buf);
}
#endif /* CONFIG_BT_GATT_NOTIFY_MULTIPLE */

static int gatt_indicate_common(struct bt_conn *conn, struct bt_gatt_indicate_params *params,
				bool sc_own, struct notify_data *data_out)
{
	struct notify_data data;

	data_out->sc_accepted = 0U;
	data_out->sc_visited = false;

	__ASSERT(params, "invalid parameters\n");
	__ASSERT(params->attr || params->uuid, "invalid parameters\n");

	if (!atomic_test_bit(bt_dev.flags, BT_DEV_READY)) {
		return -EAGAIN;
	}

	if (conn && conn->state != BT_CONN_CONNECTED) {
		return -ENOTCONN;
	}

	data.attr = params->attr;
	data.handle = bt_gatt_attr_get_handle(data.attr);

	/* Lookup UUID if it was given */
	if (params->uuid) {
		if (!gatt_find_by_uuid(&data, params->uuid)) {
			return -ENOENT;
		}

		params->attr = data.attr;
	} else {
		if (!data.handle) {
			return -ENOENT;
		}
	}

	/* Check if attribute is a characteristic then adjust the handle */
	if (!bt_uuid_cmp(data.attr->uuid, BT_UUID_GATT_CHRC)) {
		struct bt_gatt_chrc *chrc = data.attr->user_data;

		if (!(chrc->properties & BT_GATT_CHRC_INDICATE)) {
			return -EINVAL;
		}

		data.handle = bt_gatt_attr_value_handle(data.attr);
	}

	/* If attribute is a characteristic declaration, resolve to the value
	 * attribute to ensure the correct permissions are checked
	 */
	params->attr = bt_gatt_attr_resolve_value(data.attr);
	if (params->attr == NULL) {
		return -EINVAL;
	}

	if (conn) {
		params->_ref = 1;
		return gatt_indicate(conn, data.handle, params);
	}

	data.err = -ENOTCONN;
	data.type = BT_GATT_CCC_INDICATE;
	data.ind_params = params;
	data.sc_accepted = 0U;
	data.sc_visited = false;
	data.sc_own = sc_own;

	params->_ref = 0;
	bt_gatt_foreach_attr_type(data.handle, 0xffff, BT_UUID_GATT_CCC, NULL,
				  1, notify_cb, &data);

	data_out->sc_accepted = data.sc_accepted;
	data_out->sc_visited = data.sc_visited;

	return data.err;
}

int bt_gatt_indicate(struct bt_conn *conn,
		     struct bt_gatt_indicate_params *params)
{
	struct notify_data data;

	return gatt_indicate_common(conn, params, false, &data);
}

uint16_t bt_gatt_get_mtu(struct bt_conn *conn)
{
	return bt_att_get_mtu(conn);
}

uint16_t bt_gatt_get_uatt_mtu(struct bt_conn *conn)
{
	return bt_att_get_uatt_mtu(conn);
}

static bool gatt_attr_is_readable(const struct bt_gatt_attr *attr)
{
	return (bt_gatt_attr_deferred_read(attr) != NULL) || (attr->read != NULL);
}

/* A Write Command needs the Write Command method of a deferred attribute, any
 * other write its write method
 */
static bool gatt_attr_is_writable(const struct bt_gatt_attr *attr, uint8_t op)
{
	if (op == BT_ATT_OP_WRITE_CMD) {
		return (bt_gatt_attr_deferred_write_cmd(attr) != NULL) || (attr->write != NULL);
	}

	return (bt_gatt_attr_deferred_write(attr) != NULL) || (attr->write != NULL);
}

static uint8_t gatt_check_perm(struct bt_conn *conn, const struct bt_gatt_attr *attr,
			       uint16_t mask, uint8_t op)
{
	if ((mask & BT_GATT_PERM_READ) &&
	    (!(attr->perm & BT_GATT_PERM_READ_MASK) || !gatt_attr_is_readable(attr))) {
		return BT_ATT_ERR_READ_NOT_PERMITTED;
	}

	if ((mask & BT_GATT_PERM_WRITE) &&
	    (!(attr->perm & BT_GATT_PERM_WRITE_MASK) || !gatt_attr_is_writable(attr, op))) {
		return BT_ATT_ERR_WRITE_NOT_PERMITTED;
	}

	if (IS_ENABLED(CONFIG_BT_CONN_DISABLE_SECURITY)) {
		return 0;
	}

	mask &= attr->perm;

	/*
	 * Core Specification 5.4 Vol. 3 Part C 10.3.1
	 *
	 * If neither an LTK nor an STK is available, the service
	 * request shall be rejected with the error code
	 * “Insufficient Authentication”.
	 * Note: When the link is not encrypted, the error code
	 * “Insufficient Authentication” does not indicate that
	 *  MITM protection is required.
	 *
	 * If an LTK or an STK is available and encryption is
	 * required (LE security mode 1) but encryption is not
	 * enabled, the service request shall be rejected with
	 * the error code “Insufficient Encryption”.
	 */

	if (mask &
	    (BT_GATT_PERM_ENCRYPT_MASK | BT_GATT_PERM_AUTHEN_MASK | BT_GATT_PERM_LESC_MASK)) {
		/* Core 7.0 Vol 3 Part C 10.3.3: a TAK meets a requirement only where the profile
		 * permits it.
		 */
		if (bt_conn_le_non_paired(conn)) {
			if (!bt_conn_le_tak_encrypted(conn)) {
				return BT_ATT_ERR_INSUFFICIENT_ENCRYPTION;
			}

			if ((attr->perm & BT_GATT_PERM_TAK) != 0U) {
				return 0;
			}

			if ((mask & (BT_GATT_PERM_AUTHEN_MASK | BT_GATT_PERM_LESC_MASK)) != 0U) {
				return BT_ATT_ERR_AUTHENTICATION;
			}

			return BT_ATT_ERR_INSUFFICIENT_ENCRYPTION;
		}

#if defined(CONFIG_BT_SMP)
		if (!conn->encrypt) {
			if (gatt_conn_key_present(conn)) {
				return BT_ATT_ERR_INSUFFICIENT_ENCRYPTION;
			} else {
				return BT_ATT_ERR_AUTHENTICATION;
			}
		}

		if (mask & BT_GATT_PERM_AUTHEN_MASK) {
			if (bt_conn_get_security(conn) < BT_SECURITY_L3) {
				return BT_ATT_ERR_AUTHENTICATION;
			}
		}

		if (mask & BT_GATT_PERM_LESC_MASK) {
			if (!gatt_conn_key_sc(conn)) {
				return BT_ATT_ERR_AUTHENTICATION;
			}
		}
#else
		return BT_ATT_ERR_AUTHENTICATION;
#endif /* CONFIG_BT_SMP */
	}

	return 0;
}

uint8_t bt_gatt_check_perm(struct bt_conn *conn, const struct bt_gatt_attr *attr,
			   uint16_t mask)
{
	/* A write is checked as a request */
	return gatt_check_perm(conn, attr, mask, BT_ATT_OP_WRITE_REQ);
}

#if defined(CONFIG_BT_GATT_DEFERRED_RSP)
uint8_t bt_gatt_check_write_perm(struct bt_conn *conn, const struct bt_gatt_attr *attr,
				 uint8_t op)
{
	return gatt_check_perm(conn, attr, BT_GATT_PERM_WRITE_MASK, op);
}

int bt_gatt_deferred_rsp(uint32_t id, const void *data, uint16_t len)
{
	if ((data == NULL) && (len != 0U)) {
		return -EINVAL;
	}

	return bt_att_rsp(id, data, len);
}

int bt_gatt_deferred_error_rsp(uint32_t id, int err)
{
	/* BT_GATT_ERR() of an ATT error code, 0x01 to 0xff */
	if ((err >= 0) || (err < -UINT8_MAX)) {
		return -EINVAL;
	}

	return bt_att_rsp_error(id, (uint8_t)-err);
}
#endif /* CONFIG_BT_GATT_DEFERRED_RSP */

/* Connections with a restored Service Changed indication waiting for completion */
static ATOMIC_DEFINE(sc_restore_pending, CONFIG_BT_MAX_CONN);
#if defined(CONFIG_BT_GATT_CACHING)
/* Of those, the connections where it is the full range of a change-unaware
 * peer that had no range saved
 */
static ATOMIC_DEFINE(sc_restore_full, CONFIG_BT_MAX_CONN);
#endif /* CONFIG_BT_GATT_CACHING */

static void sc_restore_rsp(struct bt_conn *conn,
			   struct bt_gatt_indicate_params *params, uint8_t err)
{
	uint8_t index = bt_conn_index(conn);
	struct gatt_sc_cfg *target = sc_restore_target[index];
#if defined(CONFIG_BT_GATT_CACHING)
	bool drained = sc_conn_complete(conn);
	bool full = atomic_test_and_clear_bit(sc_restore_full, index);
#endif

	LOG_DBG("err 0x%02x", err);

	sc_restore_target[index] = NULL;
	atomic_clear_bit(sc_restore_pending, index);

#if defined(CONFIG_BT_GATT_CACHING)
	/* Nothing was saved for the full range, keep it for the next connection */
	if ((err != BT_ATT_ERR_SUCCESS) && full) {
		sc_keep(conn->id, gatt_conn_dst(conn), BT_ATT_FIRST_ATTRIBUTE_HANDLE,
			BT_ATT_LAST_ATTRIBUTE_HANDLE);
	}
#endif /* CONFIG_BT_GATT_CACHING */

	/* Clear the saved range only if nothing was added to it since it was
	 * sent, otherwise keep it for the next connection.
	 */
	if (!err && IS_ENABLED(CONFIG_BT_GATT_SERVICE_CHANGED) && target != NULL &&
	    target == find_sc_cfg(conn->id, gatt_conn_dst(conn))) {
		sc_reset(target);
	}

#if defined(CONFIG_BT_GATT_CACHING)
	sc_aware_check(conn, err, drained);
#endif /* CONFIG_BT_GATT_CACHING */
}

static struct bt_gatt_indicate_params sc_restore_params[CONFIG_BT_MAX_CONN];
static uint16_t sc_range[CONFIG_BT_MAX_CONN][2];

#if defined(CONFIG_BT_GATT_CACHING)
/* Whether a change-unaware peer with no range saved is to be sent the full
 * range: it has nothing queued yet that covers the current database. Without
 * a Service Changed entry (cfg is NULL), what is queued cannot make it
 * change-aware, see sc_aware_check(), and may not cover the changes made
 * before.
 */
static bool sc_restore_unaware(struct bt_conn *conn, const struct gatt_sc_cfg *cfg)
{
	uint8_t index = bt_conn_index(conn);
	atomic_val_t gen;

	if (bt_gatt_change_aware(conn, false)) {
		return false;
	}

	if (cfg == NULL) {
		return true;
	}

	gen = atomic_get(&db_hash.db_generation);

	return !((sc_conn[index].count > 0U) && (sc_conn[index].gen == gen));
}
#endif /* CONFIG_BT_GATT_CACHING */

/* Send the range saved for the peer. When the link is encrypted (encrypted is
 * true) and the peer is change-unaware with no range saved, send the full range,
 * to this peer only.
 */
static void sc_restore(struct bt_conn *conn, bool encrypted)
{
	struct gatt_sc_cfg *cfg;
	uint8_t index;
	bool full = false;
#if defined(CONFIG_BT_GATT_CACHING)
	atomic_val_t prev;
#endif /* CONFIG_BT_GATT_CACHING */

	cfg = find_sc_cfg(conn->id, gatt_conn_dst(conn));

	if ((cfg == NULL) || ((cfg->data.start == 0U) && (cfg->data.end == 0U))) {
#if defined(CONFIG_BT_GATT_CACHING)
		full = encrypted && sc_restore_unaware(conn, cfg);
#else
		ARG_UNUSED(encrypted);
#endif /* CONFIG_BT_GATT_CACHING */
		if (!full) {
			LOG_DBG("no SC data to send");
			return;
		}
	}

	index = bt_conn_index(conn);

	/* This is called again when the link is encrypted and when an EATT
	 * bearer connects. The saved range is cleared when the indication
	 * already sent is confirmed, so do not send it again meanwhile.
	 */
	if (atomic_test_and_set_bit(sc_restore_pending, index)) {
		LOG_DBG("SC restore already pending");
		return;
	}

	if (full) {
#if defined(CONFIG_BT_GATT_CACHING)
		/* Bonds made before the entry was stored with the subscription
		 * have none. Without one, the confirmation cannot make the peer
		 * change-aware, see sc_aware_check().
		 */
		if (cfg == NULL) {
			sc_save(conn->id, gatt_conn_dst(conn), 0, 0);
		}

		LOG_DBG("change-unaware peer %s, full range", bt_addr_le_str(gatt_conn_dst(conn)));

		sc_range[index][0] = sys_cpu_to_le16(BT_ATT_FIRST_ATTRIBUTE_HANDLE);
		sc_range[index][1] = sys_cpu_to_le16(BT_ATT_LAST_ATTRIBUTE_HANDLE);
		/* Nothing saved to clear on confirmation */
		sc_restore_target[index] = NULL;
		atomic_set_bit(sc_restore_full, index);

		/* The full range covers the database as it is now */
		prev = sc_conn_queue(conn, atomic_get(&db_hash.db_generation), true);
#endif /* CONFIG_BT_GATT_CACHING */
	} else {
		LOG_DBG("peer %s start 0x%04x end 0x%04x", bt_addr_le_str(&cfg->peer),
			cfg->data.start, cfg->data.end);

		sc_range[index][0] = sys_cpu_to_le16(cfg->data.start);
		sc_range[index][1] = sys_cpu_to_le16(cfg->data.end);
		sc_restore_target[index] = cfg;

#if defined(CONFIG_BT_GATT_CACHING)
		/* The saved range covers what was dispatched until now */
		prev = sc_conn_queue(conn, sc_covered_gen, false);
#endif /* CONFIG_BT_GATT_CACHING */
	}

	sc_restore_params[index].attr = &_1_gatt_svc.attrs[2];
	sc_restore_params[index].func = sc_restore_rsp;
	sc_restore_params[index].data = &sc_range[index][0];
	sc_restore_params[index].len = sizeof(sc_range[index]);

	if (bt_gatt_indicate(conn, &sc_restore_params[index])) {
#if defined(CONFIG_BT_GATT_CACHING)
		sc_conn_unqueue(conn, prev);
		atomic_clear_bit(sc_restore_full, index);
		if (full) {
			sc_keep(conn->id, gatt_conn_dst(conn), BT_ATT_FIRST_ATTRIBUTE_HANDLE,
				BT_ATT_LAST_ATTRIBUTE_HANDLE);
		}
#endif /* CONFIG_BT_GATT_CACHING */
		sc_restore_target[index] = NULL;
		atomic_clear_bit(sc_restore_pending, index);
		LOG_ERR("SC restore indication failed");
	}
}

struct conn_data {
	struct bt_conn *conn;
	bt_security_t sec;
	/* Called for the encryption of the link */
	bool encrypted;
};

static uint8_t update_ccc(const struct bt_gatt_attr *attr, uint16_t handle,
			  void *user_data)
{
	struct conn_data *data = user_data;
	struct bt_conn *conn = data->conn;
	struct bt_gatt_ccc_managed_user_data *ccc;
	size_t i;
	uint8_t err;

	if (!is_host_managed_ccc(attr)) {
		return BT_GATT_ITER_CONTINUE;
	}

	ccc = attr->user_data;

	for (i = 0; i < ARRAY_SIZE(ccc->cfg); i++) {
		struct bt_gatt_ccc_cfg *cfg = &ccc->cfg[i];

		/* Ignore configuration for different peer or not active */
		if (cfg->value == 0U || !gatt_conn_is_peer(conn, cfg->id, &cfg->peer)) {
			continue;
		}

		/* Check if attribute requires encryption/authentication */
		err = bt_gatt_check_perm(conn, attr, BT_GATT_PERM_WRITE_MASK);
		if (err) {
			bt_security_t sec;

			if (err == BT_ATT_ERR_WRITE_NOT_PERMITTED) {
				LOG_WRN("CCC %p not writable", attr);
				continue;
			}

			sec = BT_SECURITY_L2;

			if (err == BT_ATT_ERR_AUTHENTICATION) {
				sec = BT_SECURITY_L3;
			}

			/* Check if current security is enough */
			if (IS_ENABLED(CONFIG_BT_SMP) &&
			    bt_conn_get_security(conn) < sec) {
				if (data->sec < sec) {
					data->sec = sec;
				}
				continue;
			}
		}

		gatt_ccc_changed(attr, ccc);

		/* The CCC value is a bit field, see sc_ccc_cfg_write() */
		if (IS_ENABLED(CONFIG_BT_GATT_SERVICE_CHANGED) && ccc == &sc_ccc &&
		    (cfg->value & BT_GATT_CCC_INDICATE) != 0U) {
			sc_restore(conn, data->encrypted);
		}

		return BT_GATT_ITER_CONTINUE;
	}

	return BT_GATT_ITER_CONTINUE;
}

static uint8_t disconnected_cb(const struct bt_gatt_attr *attr, uint16_t handle,
			       void *user_data)
{
	struct bt_conn *conn = user_data;
	struct bt_gatt_ccc_managed_user_data *ccc;
	bool value_used;
	size_t i;

	if (!is_host_managed_ccc(attr)) {
		return BT_GATT_ITER_CONTINUE;
	}

	ccc = attr->user_data;

	/* If already disabled skip */
	if (!ccc->value) {
		return BT_GATT_ITER_CONTINUE;
	}

	/* Checking if all values are disabled */
	value_used = false;

	for (i = 0; i < ARRAY_SIZE(ccc->cfg); i++) {
		struct bt_gatt_ccc_cfg *cfg = &ccc->cfg[i];

		/* Ignore configurations with disabled value */
		if (!cfg->value) {
			continue;
		}

		if (!gatt_conn_is_peer(conn, cfg->id, &cfg->peer)) {
			struct bt_conn *tmp;

			/* Skip if there is another peer connected */
			tmp = gatt_conn_lookup(cfg->id, &cfg->peer);
			if (tmp) {
				if (tmp->state == BT_CONN_CONNECTED) {
					value_used = true;
				}

				bt_conn_unref(tmp);
			}
		} else {
#if defined(CONFIG_BT_ATT_BR)
			struct bt_conn *other;

			/* A dual-mode peer shares the configuration between its LE
			 * and BR/EDR connections, keep it while the other one is up.
			 */
			other = gatt_conn_lookup(cfg->id, &cfg->peer);
			if (other != NULL) {
				bool other_connected =
					(other != conn) && (other->state == BT_CONN_CONNECTED);

				bt_conn_unref(other);

				if (other_connected) {
					value_used = true;
					continue;
				}
			}
#endif /* CONFIG_BT_ATT_BR */

			/* Clear value if not paired */
			if (!gatt_conn_bonded(conn)) {
				if (ccc == &sc_ccc) {
					sc_clear(conn);
				}

				clear_ccc_cfg(cfg);
			} else {
				/* Update address in case it has changed */
				bt_addr_le_copy(&cfg->peer, gatt_conn_dst(conn));
			}
		}
	}

	/* If all values are now disabled, reset value while disconnected */
	if (!value_used) {
		ccc->value = 0U;
		if (ccc->cfg_changed) {
			ccc->cfg_changed(attr, ccc->value);
		}

		LOG_DBG("ccc %p reset", ccc);
	}

	return BT_GATT_ITER_CONTINUE;
}

bool bt_gatt_is_subscribed(struct bt_conn *conn,
			   const struct bt_gatt_attr *attr, uint16_t ccc_type)
{
	uint16_t ccc_bits;
	uint8_t ccc_bits_encoded[sizeof(ccc_bits)];
	ssize_t len;

	__ASSERT(conn, "invalid parameter\n");
	__ASSERT(attr, "invalid parameter\n");

	if (conn->state != BT_CONN_CONNECTED) {
		return false;
	}

	/* Check if attribute is a characteristic declaration */
	if (!bt_uuid_cmp(attr->uuid, BT_UUID_GATT_CHRC)) {
		uint8_t properties;

		if (!attr->read) {
			LOG_ERR("Read method not set");
			return false;
		}
		/* The characteristic properties is the first byte of the attribute value */
		len = attr->read(NULL, attr, &properties, sizeof(properties), 0);
		if (len < 0) {
			LOG_ERR("Failed to read attribute %p (err %zd)", attr, len);
			return false;
		} else if (len != sizeof(properties)) {
			LOG_ERR("Invalid read length: %zd", len);
			return false;
		}

		if (!(properties & (BT_GATT_CHRC_NOTIFY | BT_GATT_CHRC_INDICATE))) {
			/* Characteristic doesn't support subscription */
			return false;
		}

		/* Each lookup is an iteration of its own, and another thread can
		 * unregister the service in between
		 */
		attr = bt_gatt_attr_next(attr);
		if (attr == NULL) {
			return false;
		}
	}

	/* Check if attribute is a characteristic value */
	if (bt_uuid_cmp(attr->uuid, BT_UUID_GATT_CCC) != 0) {
		attr = bt_gatt_attr_next(attr);
		if (attr == NULL) {
			return false;
		}
	}

	/* Find the CCC Descriptor */
	while (bt_uuid_cmp(attr->uuid, BT_UUID_GATT_CCC) &&
	       /* Also stop if we leave the current characteristic definition */
	       bt_uuid_cmp(attr->uuid, BT_UUID_GATT_CHRC) &&
	       bt_uuid_cmp(attr->uuid, BT_UUID_GATT_PRIMARY) &&
	       bt_uuid_cmp(attr->uuid, BT_UUID_GATT_SECONDARY)) {
		attr = bt_gatt_attr_next(attr);
		if (!attr) {
			return false;
		}
	}

	if (bt_uuid_cmp(attr->uuid, BT_UUID_GATT_CCC) != 0) {
		return false;
	}

	if (!attr->read) {
		LOG_ERR("Read method not set");
		return false;
	}

	len = attr->read(conn, attr, ccc_bits_encoded, sizeof(ccc_bits_encoded), 0);
	if (len < 0) {
		LOG_ERR("Failed to read attribute %p (err %zd)", attr, len);
		return false;
	} else if (len != sizeof(ccc_bits_encoded)) {
		LOG_ERR("Invalid read length: %zd", len);
		return false;
	}

	ccc_bits = sys_get_le16(ccc_bits_encoded);

	/* Check if the CCC bits match the subscription type */
	if (ccc_bits & ccc_type) {
		return true;
	}

	return false;
}

static bool gatt_sub_is_empty(struct gatt_sub *sub)
{
	return sys_slist_is_empty(&sub->list);
}

/** @brief Free sub for reuse.
 */
static void gatt_sub_free(struct gatt_sub *sub)
{
	__ASSERT_NO_MSG(gatt_sub_is_empty(sub));
	bt_addr_le_copy(&sub->peer, BT_ADDR_LE_ANY);
}

static void sub_iter_skip(struct bt_gatt_subscribe_params *params)
{
	if (sub_iter_next == params) {
		sub_iter_next = SYS_SLIST_PEEK_NEXT_CONTAINER(params, node);
	}
}

static void gatt_sub_remove(struct bt_conn *conn, struct gatt_sub *sub,
			    sys_snode_t *prev,
			    struct bt_gatt_subscribe_params *params)
{
	if (params) {
		sub_iter_skip(params);
		/* Remove subscription from the list*/
		sys_slist_remove(&sub->list, prev, &params->node);
		/* Notify removal */
		params->notify(conn, params, NULL, 0);
	}

	if (gatt_sub_is_empty(sub)) {
		gatt_sub_free(sub);
	}
}

static void gatt_cancel(struct bt_conn *conn, void *params, bool run_completion)
{
	struct bt_att_req *req;
	bt_att_func_t func = NULL;

	bt_dev_lock();

	/* att_handle_rsp() processes the request state on the RX workqueue
	 * without the host lock, relying on cooperative scheduling: hold the
	 * scheduler lock as well so that it cannot preempt a preemptible
	 * caller mid-cancel, or hand the params back before the completion.
	 */
	k_sched_lock();

	req = bt_att_find_req_by_user_data(conn, params);
	if (req != NULL) {
		func = req->func;
		bt_att_req_cancel(conn, req);
	}

	bt_dev_unlock();

	if (run_completion && func != NULL) {
		func(conn, BT_ATT_ERR_UNLIKELY, NULL, 0, params);
	}

	k_sched_unlock();
}

#if defined(CONFIG_BT_GATT_CLIENT)
static struct gatt_sub *gatt_sub_find(struct bt_conn *conn)
{
	for (int i = 0; i < ARRAY_SIZE(subscriptions); i++) {
		struct gatt_sub *sub = &subscriptions[i];

		if (!conn) {
			if (bt_addr_le_eq(&sub->peer, BT_ADDR_LE_ANY)) {
				return sub;
			}
		} else if (gatt_conn_is_peer(conn, sub->id, &sub->peer)) {
			return sub;
		}
	}

	return NULL;
}

/* The subscriptions of the connection, if the params are among them */
static struct gatt_sub *gatt_sub_find_params(struct bt_conn *conn,
					     const struct bt_gatt_subscribe_params *params)
{
	struct gatt_sub *sub = gatt_sub_find(conn);

	if (sub != NULL && sys_slist_find(&sub->list, &params->node, NULL)) {
		return sub;
	}

	return NULL;
}

static struct gatt_sub *gatt_sub_add(struct bt_conn *conn)
{
	struct gatt_sub *sub;

	sub = gatt_sub_find(conn);
	if (!sub) {
		sub = gatt_sub_find(NULL);
		if (sub) {
			bt_addr_le_copy(&sub->peer, gatt_conn_dst(conn));
			sub->id = conn->id;
		}
	}

	return sub;
}

static struct gatt_sub *gatt_sub_find_by_addr(uint8_t id,
					      const bt_addr_le_t *addr)
{
	for (int i = 0; i < ARRAY_SIZE(subscriptions); i++) {
		struct gatt_sub *sub = &subscriptions[i];

		if (id == sub->id && bt_addr_le_eq(&sub->peer, addr)) {
			return sub;
		}
	}

	return NULL;
}

static struct gatt_sub *gatt_sub_add_by_addr(uint8_t id,
					     const bt_addr_le_t *addr)
{
	struct gatt_sub *sub;

	sub = gatt_sub_find_by_addr(id, addr);
	if (!sub) {
		sub = gatt_sub_find(NULL);
		if (sub) {
			bt_addr_le_copy(&sub->peer, addr);
			sub->id = id;
		}
	}

	return sub;
}

static bool check_subscribe_security_level(struct bt_conn *conn,
					   const struct bt_gatt_subscribe_params *params)
{
#if defined(CONFIG_BT_SMP)
	return conn->sec_level >= params->min_security;
#endif
	return true;
}

static void call_notify_cb_and_maybe_unsubscribe(struct bt_conn *conn, struct gatt_sub *sub,
						 uint16_t handle, const void *data, uint16_t length)
{
	struct bt_gatt_subscribe_params *params;
	int err;

	/* Core Specification Vol 3, Part F, Section 3.2.9: the maximum length
	 * of an attribute value is 512 octets.
	 */
	if (length > BT_ATT_MAX_ATTRIBUTE_LEN) {
		LOG_WRN("Ignoring value with invalid length %u for handle 0x%04x", length,
			handle);
		return;
	}

	for (params = SYS_SLIST_PEEK_HEAD_CONTAINER(&sub->list, params, node); params != NULL;
	     params = sub_iter_next) {
		sub_iter_next = SYS_SLIST_PEEK_NEXT_CONTAINER(params, node);

		if (handle != params->value_handle) {
			continue;
		}

		if (check_subscribe_security_level(conn, params)) {
			if (params->notify(conn, params, data, length) == BT_GATT_ITER_STOP) {
				err = bt_gatt_unsubscribe(conn, params);
				if (err != 0) {
					LOG_WRN("Failed to unsubscribe (err %d)", err);
				}
			}
		}
	}
}

void bt_gatt_notification(struct bt_conn *conn, uint16_t handle,
			  const void *data, uint16_t length)
{
	struct gatt_sub *sub;

	LOG_DBG("handle 0x%04x length %u", handle, length);

	sub = gatt_sub_find(conn);
	if (!sub) {
		return;
	}

	call_notify_cb_and_maybe_unsubscribe(conn, sub, handle, data, length);
}

void bt_gatt_mult_notification(struct bt_conn *conn, const void *data,
			       uint16_t length)
{
	const struct bt_att_notify_mult *nfy;
	struct net_buf_simple buf;
	struct gatt_sub *sub;

	LOG_DBG("length %u", length);

	sub = gatt_sub_find(conn);
	if (!sub) {
		return;
	}

	/* This is fine since there no write operation to the buffer.  */
	net_buf_simple_init_with_data(&buf, (void *)data, length);

	while (buf.len > sizeof(*nfy)) {
		uint16_t handle;
		uint16_t len;

		nfy = net_buf_simple_pull_mem(&buf, sizeof(*nfy));
		handle = sys_cpu_to_le16(nfy->handle);
		len = sys_cpu_to_le16(nfy->len);

		LOG_DBG("handle 0x%02x len %u", handle, len);

		if (len > buf.len) {
			LOG_ERR("Invalid data len %u > %u", len, length);
			return;
		}

		call_notify_cb_and_maybe_unsubscribe(conn, sub, handle, nfy->value, len);

		net_buf_simple_pull_mem(&buf, len);
	}
}

static void gatt_sub_update(struct bt_conn *conn, struct gatt_sub *sub)
{
	if (sub->peer.type == BT_ADDR_LE_PUBLIC) {
		return;
	}

	/* Update address */
	bt_addr_le_copy(&sub->peer, gatt_conn_dst(conn));
}

static void remove_subscriptions(struct bt_conn *conn)
{
	struct gatt_sub *sub;
	struct bt_gatt_subscribe_params *params, *tmp;
	sys_snode_t *prev = NULL;

	sub = gatt_sub_find(conn);
	if (!sub) {
		return;
	}

	/* Lookup existing subscriptions */
	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&sub->list, params, tmp, node) {
		atomic_clear_bit(params->flags, BT_GATT_SUBSCRIBE_FLAG_SENT);

		if (!gatt_conn_bonded(conn) ||
		    (atomic_test_bit(params->flags, BT_GATT_SUBSCRIBE_FLAG_VOLATILE))) {
			/* Remove subscription */
			params->value = 0U;
			gatt_sub_remove(conn, sub, prev, params);
		} else {
			gatt_sub_update(conn, sub);
			prev = &params->node;
		}
	}
}

static void gatt_mtu_rsp(struct bt_conn *conn, int err, const void *pdu,
			 uint16_t length, void *user_data)
{
	struct bt_gatt_exchange_params *params = user_data;

	params->func(conn, att_err_from_int(err), params);
}

static int gatt_exchange_mtu_encode(struct net_buf *buf, size_t len,
				    void *user_data)
{
	struct bt_att_exchange_mtu_req *req;
	uint16_t mtu;

	mtu = BT_LOCAL_ATT_MTU_UATT;

	LOG_DBG("Client MTU %u", mtu);

	req = net_buf_add(buf, sizeof(*req));
	req->mtu = sys_cpu_to_le16(mtu);

	return 0;
}

int bt_gatt_exchange_mtu(struct bt_conn *conn,
			 struct bt_gatt_exchange_params *params)
{
	int err;

	__ASSERT(conn, "invalid parameter\n");
	__ASSERT(params && params->func, "invalid parameters\n");

	if (conn->state != BT_CONN_CONNECTED) {
		return -ENOTCONN;
	}

	/* Core v6.2 Vol 3 Part G 4.3.1: not used on a BR/EDR physical link */
	if (!bt_conn_is_le(conn)) {
		return -ENOTSUP;
	}

	/* This request shall only be sent once during a connection by the client. */
	if (atomic_test_and_set_bit(conn->flags, BT_CONN_ATT_MTU_EXCHANGED)) {
		return -EALREADY;
	}

	err = gatt_req_send(conn, gatt_mtu_rsp, params,
			    gatt_exchange_mtu_encode, BT_ATT_OP_MTU_REQ,
			    sizeof(struct bt_att_exchange_mtu_req),
			    BT_ATT_CHAN_OPT_UNENHANCED_ONLY);
	if (err) {
		atomic_clear_bit(conn->flags, BT_CONN_ATT_MTU_EXCHANGED);
	}

	return err;
}

static void gatt_discover_next(struct bt_conn *conn, uint16_t last_handle,
			       struct bt_gatt_discover_params *params)
{
	/* Skip if last_handle is not set */
	if (!last_handle) {
		goto discover;
	}

	/* Continue from the last found handle */
	params->start_handle = last_handle;
	if (params->start_handle < UINT16_MAX) {
		params->start_handle++;
	} else {
		goto done;
	}

	/* Stop if over the range or the requests */
	if (params->start_handle > params->end_handle) {
		goto done;
	}

discover:
	/* Discover next range */
	if (!bt_gatt_discover(conn, params)) {
		return;
	}

done:
	params->func(conn, NULL, params);
}

/* A server reports attributes from the range the client asked for, which never includes 0.
 *
 * The parameters belong to the caller of bt_gatt_discover() and are read without a lock. The
 * checks are only valid if the caller leaves them alone while the discovery is in progress.
 */
static bool gatt_discovered_handle_valid(const struct bt_gatt_discover_params *params,
					 uint16_t handle)
{
	return handle >= params->start_handle && handle <= params->end_handle;
}

static bool gatt_discovered_group_valid(const struct bt_gatt_discover_params *params,
					uint16_t start_handle, uint16_t end_handle)
{
	return gatt_discovered_handle_valid(params, start_handle) && end_handle >= start_handle;
}

static void gatt_find_type_rsp(struct bt_conn *conn, int err,
			       const void *pdu, uint16_t length,
			       void *user_data)
{
	const struct bt_att_handle_group *rsp = pdu;
	struct bt_gatt_discover_params *params = user_data;
	uint8_t count;
	uint16_t end_handle = 0U, start_handle;

	LOG_DBG("err %d", err);

	if (err || (length % sizeof(struct bt_att_handle_group) != 0)) {
		goto done;
	}

	count = length / sizeof(struct bt_att_handle_group);

	/* Check the whole response before the first callback, which may send requests */
	for (uint8_t i = 0U; i < count; i++) {
		start_handle = sys_le16_to_cpu(rsp[i].start_handle);
		end_handle = sys_le16_to_cpu(rsp[i].end_handle);

		if (!gatt_discovered_group_valid(params, start_handle, end_handle)) {
			LOG_WRN("Invalid service range 0x%04x-0x%04x", start_handle, end_handle);
			goto done;
		}
	}

	/* Parse attributes found */
	for (uint8_t i = 0U; i < count; i++) {
		struct bt_uuid_16 uuid_svc;
		struct bt_gatt_attr attr;
		struct bt_gatt_service_val value;

		start_handle = sys_le16_to_cpu(rsp[i].start_handle);
		end_handle = sys_le16_to_cpu(rsp[i].end_handle);

		LOG_DBG("start_handle 0x%04x end_handle 0x%04x", start_handle, end_handle);

		uuid_svc.uuid.type = BT_UUID_TYPE_16;
		if (params->type == BT_GATT_DISCOVER_PRIMARY) {
			uuid_svc.val = BT_UUID_GATT_PRIMARY_VAL;
		} else {
			uuid_svc.val = BT_UUID_GATT_SECONDARY_VAL;
		}

		value.end_handle = end_handle;
		value.uuid = params->uuid;

		attr = (struct bt_gatt_attr) {
			.uuid = &uuid_svc.uuid,
			.user_data = &value,
			.handle = start_handle,
		};

		if (params->func(conn, &attr, params) == BT_GATT_ITER_STOP) {
			return;
		}
	}

	gatt_discover_next(conn, end_handle, params);

	return;
done:
	params->func(conn, NULL, params);
}

static int gatt_find_type_encode(struct net_buf *buf, size_t len,
				 void *user_data)
{
	struct bt_gatt_discover_params *params = user_data;
	struct bt_att_find_type_req *req;
	uint16_t uuid_val;

	req = net_buf_add(buf, sizeof(*req));
	req->start_handle = sys_cpu_to_le16(params->start_handle);
	req->end_handle = sys_cpu_to_le16(params->end_handle);

	if (params->type == BT_GATT_DISCOVER_PRIMARY) {
		uuid_val = BT_UUID_GATT_PRIMARY_VAL;
	} else {
		uuid_val = BT_UUID_GATT_SECONDARY_VAL;
	}

	req->type = sys_cpu_to_le16(uuid_val);

	LOG_DBG("uuid %s start_handle 0x%04x end_handle 0x%04x", bt_uuid_str(params->uuid),
		params->start_handle, params->end_handle);

	switch (params->uuid->type) {
	case BT_UUID_TYPE_16:
		net_buf_add_le16(buf, BT_UUID_16(params->uuid)->val);
		break;
	case BT_UUID_TYPE_128:
		net_buf_add_mem(buf, BT_UUID_128(params->uuid)->val, 16);
		break;
	}

	return 0;
}

static int gatt_find_type(struct bt_conn *conn,
			  struct bt_gatt_discover_params *params)
{
	size_t len;

	len = sizeof(struct bt_att_find_type_req);

	switch (params->uuid->type) {
	case BT_UUID_TYPE_16:
		len += BT_UUID_SIZE_16;
		break;
	case BT_UUID_TYPE_128:
		len += BT_UUID_SIZE_128;
		break;
	default:
		LOG_ERR("Unknown UUID type %u", params->uuid->type);
		return -EINVAL;
	}

	return gatt_req_send(conn, gatt_find_type_rsp, params,
			     gatt_find_type_encode, BT_ATT_OP_FIND_TYPE_REQ,
			     len, BT_ATT_CHAN_OPT(params));
}

static void read_included_uuid_cb(struct bt_conn *conn, int err,
				  const void *pdu, uint16_t length,
				  void *user_data)
{
	struct bt_gatt_discover_params *params = user_data;
	struct bt_gatt_include value;
	struct bt_gatt_attr attr;
	uint16_t handle;
	union {
		struct bt_uuid uuid;
		struct bt_uuid_128 u128;
	} u;

	if (length != 16U) {
		LOG_ERR("Invalid data len %u", length);
		params->func(conn, NULL, params);
		return;
	}

	handle = params->_included.attr_handle;
	value.start_handle = params->_included.start_handle;
	value.end_handle = params->_included.end_handle;
	value.uuid = &u.uuid;
	u.uuid.type = BT_UUID_TYPE_128;
	memcpy(u.u128.val, pdu, length);

	LOG_DBG("handle 0x%04x uuid %s start_handle 0x%04x "
	       "end_handle 0x%04x\n", params->_included.attr_handle,
	       bt_uuid_str(&u.uuid), value.start_handle, value.end_handle);

	/* Skip if UUID is set but doesn't match */
	if (params->uuid && bt_uuid_cmp(&u.uuid, params->uuid)) {
		goto next;
	}

	attr = (struct bt_gatt_attr) {
		.uuid = BT_UUID_GATT_INCLUDE,
		.user_data = &value,
		.handle = handle,
	};

	if (params->func(conn, &attr, params) == BT_GATT_ITER_STOP) {
		return;
	}
next:
	gatt_discover_next(conn, params->start_handle, params);

	return;
}

static int read_included_uuid_encode(struct net_buf *buf, size_t len,
				     void *user_data)
{
	struct bt_gatt_discover_params *params = user_data;
	struct bt_att_read_req *req;

	req = net_buf_add(buf, sizeof(*req));
	req->handle = sys_cpu_to_le16(params->_included.start_handle);

	return 0;
}

static int read_included_uuid(struct bt_conn *conn,
			      struct bt_gatt_discover_params *params)
{
	LOG_DBG("handle 0x%04x", params->_included.start_handle);

	return gatt_req_send(conn, read_included_uuid_cb, params,
			     read_included_uuid_encode, BT_ATT_OP_READ_REQ,
			     sizeof(struct bt_att_read_req), BT_ATT_CHAN_OPT(params));
}

static bool gatt_includes_valid(const struct bt_gatt_discover_params *params,
				const struct bt_att_read_type_rsp *rsp, uint16_t length)
{
	const uint8_t *pdu = (const uint8_t *)rsp->data;

	while (length >= rsp->len) {
		const struct bt_att_data *data = (const void *)pdu;
		const struct gatt_incl *incl = (const void *)data->value;
		uint16_t handle = sys_le16_to_cpu(data->handle);
		uint16_t start_handle = sys_le16_to_cpu(incl->start_handle);
		uint16_t end_handle = sys_le16_to_cpu(incl->end_handle);

		if (!gatt_discovered_handle_valid(params, handle) || start_handle == 0U ||
		    end_handle < start_handle) {
			LOG_WRN("Invalid include 0x%04x of range 0x%04x-0x%04x", handle,
				start_handle, end_handle);
			return false;
		}

		length -= rsp->len;
		pdu += rsp->len;
	}

	/* The response must end with a whole record */
	return length == 0U;
}

static uint16_t parse_include(struct bt_conn *conn, const void *pdu,
			   struct bt_gatt_discover_params *params,
			   uint16_t length)
{
	const struct bt_att_read_type_rsp *rsp;
	uint16_t handle = 0U;
	struct bt_gatt_include value;
	union {
		struct bt_uuid uuid;
		struct bt_uuid_16 u16;
		struct bt_uuid_128 u128;
	} u;

	if (length < sizeof(*rsp)) {
		LOG_WRN("Parse err");
		goto done;
	}

	rsp = pdu;

	/* Data can be either in UUID16 or UUID128 */
	switch (rsp->len) {
	case 8: /* UUID16 */
		u.uuid.type = BT_UUID_TYPE_16;
		break;
	case 6: /* UUID128 */
		/* BLUETOOTH SPECIFICATION Version 4.2 [Vol 3, Part G] page 550
		 * To get the included service UUID when the included service
		 * uses a 128-bit UUID, the Read Request is used.
		 */
		u.uuid.type = BT_UUID_TYPE_128;
		break;
	default:
		LOG_ERR("Invalid data len %u", rsp->len);
		goto done;
	}

	/* Check the whole response before the first callback, which may send requests */
	if (!gatt_includes_valid(params, rsp, length - 1U)) {
		goto done;
	}

	/* Parse include found */
	for (length--, pdu = rsp->data; length >= rsp->len;
	     length -= rsp->len, pdu = (const uint8_t *)pdu + rsp->len) {
		struct bt_gatt_attr attr;
		const struct bt_att_data *data = pdu;
		struct gatt_incl *incl = (void *)data->value;

		handle = sys_le16_to_cpu(data->handle);

		/* Convert include data, bt_gatt_incl and gatt_incl
		 * have different formats so the conversion have to be done
		 * field by field.
		 */
		value.start_handle = sys_le16_to_cpu(incl->start_handle);
		value.end_handle = sys_le16_to_cpu(incl->end_handle);

		switch (u.uuid.type) {
		case BT_UUID_TYPE_16:
			value.uuid = &u.uuid;
			u.u16.val = sys_le16_to_cpu(incl->uuid16);
			break;
		case BT_UUID_TYPE_128:
			params->_included.attr_handle = handle;
			params->_included.start_handle = value.start_handle;
			params->_included.end_handle = value.end_handle;

			return read_included_uuid(conn, params);
		}

		LOG_DBG("handle 0x%04x uuid %s start_handle 0x%04x "
		       "end_handle 0x%04x\n", handle, bt_uuid_str(&u.uuid),
		       value.start_handle, value.end_handle);

		/* Skip if UUID is set but doesn't match */
		if (params->uuid && bt_uuid_cmp(&u.uuid, params->uuid)) {
			continue;
		}

		attr = (struct bt_gatt_attr) {
			.uuid = BT_UUID_GATT_INCLUDE,
			.user_data = &value,
			.handle = handle,
		};

		if (params->func(conn, &attr, params) == BT_GATT_ITER_STOP) {
			return 0;
		}
	}

	/* Whole PDU read without error */
	if (length == 0U && handle) {
		return handle;
	}

done:
	params->func(conn, NULL, params);
	return 0;
}

static bool gatt_chrcs_valid(const struct bt_gatt_discover_params *params,
			     const struct bt_att_read_type_rsp *rsp, uint16_t length)
{
	const uint8_t *pdu = (const uint8_t *)rsp->data;

	while (length >= rsp->len) {
		const struct bt_att_data *data = (const void *)pdu;
		const struct gatt_chrc *chrc = (const void *)data->value;
		uint16_t handle = sys_le16_to_cpu(data->handle);
		uint16_t value_handle = sys_le16_to_cpu(chrc->value_handle);

		/* The value may be outside the range, but it follows the declaration */
		if (!gatt_discovered_handle_valid(params, handle) || value_handle <= handle) {
			LOG_WRN("Invalid characteristic 0x%04x with value handle 0x%04x", handle,
				value_handle);
			return false;
		}

		length -= rsp->len;
		pdu += rsp->len;
	}

	/* The response must end with a whole record */
	return length == 0U;
}

static uint16_t parse_characteristic(struct bt_conn *conn, const void *pdu,
				  struct bt_gatt_discover_params *params,
				  uint16_t length)
{
	const struct bt_att_read_type_rsp *rsp;
	uint16_t handle = 0U;
	union {
		struct bt_uuid uuid;
		struct bt_uuid_16 u16;
		struct bt_uuid_128 u128;
	} u;

	if (length < sizeof(*rsp)) {
		LOG_WRN("Parse err");
		goto done;
	}

	rsp = pdu;

	/* Data can be either in UUID16 or UUID128 */
	switch (rsp->len) {
	case 7: /* UUID16 */
		u.uuid.type = BT_UUID_TYPE_16;
		break;
	case 21: /* UUID128 */
		u.uuid.type = BT_UUID_TYPE_128;
		break;
	default:
		LOG_ERR("Invalid data len %u", rsp->len);
		goto done;
	}

	/* Check the whole response before the first callback, which may send requests */
	if (!gatt_chrcs_valid(params, rsp, length - 1U)) {
		goto done;
	}

	/* Parse characteristics found */
	for (length--, pdu = rsp->data; length >= rsp->len;
	     length -= rsp->len, pdu = (const uint8_t *)pdu + rsp->len) {
		struct bt_gatt_attr attr;
		struct bt_gatt_chrc value;
		const struct bt_att_data *data = pdu;
		struct gatt_chrc *chrc = (void *)data->value;

		handle = sys_le16_to_cpu(data->handle);

		switch (u.uuid.type) {
		case BT_UUID_TYPE_16:
			u.u16.val = sys_le16_to_cpu(chrc->uuid16);
			break;
		case BT_UUID_TYPE_128:
			memcpy(u.u128.val, chrc->uuid, sizeof(chrc->uuid));
			break;
		}

		LOG_DBG("handle 0x%04x uuid %s properties 0x%02x", handle, bt_uuid_str(&u.uuid),
			chrc->properties);

		/* Skip if UUID is set but doesn't match */
		if (params->uuid && bt_uuid_cmp(&u.uuid, params->uuid)) {
			continue;
		}

		value = (struct bt_gatt_chrc)BT_GATT_CHRC_INIT(
			&u.uuid, sys_le16_to_cpu(chrc->value_handle),
			chrc->properties);

		attr = (struct bt_gatt_attr) {
			.uuid = BT_UUID_GATT_CHRC,
			.user_data = &value,
			.handle = handle,
		};

		if (params->func(conn, &attr, params) == BT_GATT_ITER_STOP) {
			return 0;
		}
	}

	/* Whole PDU read without error */
	if (length == 0U && handle) {
		return handle;
	}

done:
	params->func(conn, NULL, params);
	return 0;
}

static bool gatt_descs_valid(const struct bt_gatt_discover_params *params,
			     const struct bt_att_read_type_rsp *rsp, uint16_t length)
{
	const uint8_t *pdu = (const uint8_t *)rsp->data;

	while (length >= rsp->len) {
		const struct bt_att_data *data = (const void *)pdu;
		uint16_t handle = sys_le16_to_cpu(data->handle);

		if (!gatt_discovered_handle_valid(params, handle)) {
			LOG_WRN("Invalid descriptor handle 0x%04x", handle);
			return false;
		}

		length -= rsp->len;
		pdu += rsp->len;
	}

	/* The response must end with a whole record */
	return length == 0U;
}

static uint16_t parse_read_std_char_desc(struct bt_conn *conn, const void *pdu,
					 struct bt_gatt_discover_params *params,
					 uint16_t length)
{
	const struct bt_att_read_type_rsp *rsp;
	const struct bt_att_data *data;
	uint16_t handle = 0U;
	uint16_t uuid_val;

	if (params->uuid->type != BT_UUID_TYPE_16) {
		goto done;
	}

	uuid_val = BT_UUID_16(params->uuid)->val;

	if (length < sizeof(*rsp)) {
		LOG_WRN("Parse err");
		goto done;
	}

	rsp = pdu;

	if (rsp->len < sizeof(*data)) {
		LOG_WRN("Invalid data len %u", rsp->len);
		goto done;
	}

	/* Check the whole response before the first callback, which may send requests */
	if (!gatt_descs_valid(params, rsp, length - 1U)) {
		goto done;
	}

	/* Parse characteristics found */
	for (length--, pdu = rsp->data; length >= rsp->len;
	     length -= rsp->len, pdu = (const uint8_t *)pdu + rsp->len) {
		union {
			struct bt_gatt_ccc ccc;
			struct bt_gatt_cpf cpf;
			struct bt_gatt_cep cep;
			struct bt_gatt_scc scc;
		} value;
		struct bt_gatt_attr attr;

		if (length < sizeof(*data)) {
			LOG_WRN("Parse err dat");
			goto done;
		}

		data = pdu;

		handle = sys_le16_to_cpu(data->handle);

		switch (uuid_val) {
		case BT_UUID_GATT_CEP_VAL:
			if (rsp->len < sizeof(*data) + sizeof(uint16_t)) {
				LOG_WRN("Parse err cep");
				goto done;
			}

			value.cep.properties = sys_get_le16(data->value);
			break;
		case BT_UUID_GATT_CCC_VAL:
			if (rsp->len < sizeof(*data) + sizeof(uint16_t)) {
				LOG_WRN("Parse err ccc");
				goto done;
			}

			value.ccc.flags = sys_get_le16(data->value);
			break;
		case BT_UUID_GATT_SCC_VAL:
			if (rsp->len < sizeof(*data) + sizeof(uint16_t)) {
				LOG_WRN("Parse err scc");
				goto done;
			}

			value.scc.flags = sys_get_le16(data->value);
			break;
		case BT_UUID_GATT_CPF_VAL:
		{
			struct gatt_cpf *cpf;

			if (rsp->len < sizeof(*data) + sizeof(*cpf)) {
				LOG_WRN("Parse err cpf");
				goto done;
			}

			cpf = (void *)data->value;

			value.cpf.format = cpf->format;
			value.cpf.exponent = cpf->exponent;
			value.cpf.unit = sys_le16_to_cpu(cpf->unit);
			value.cpf.name_space = cpf->name_space;
			value.cpf.description = sys_le16_to_cpu(cpf->description);
			break;
		}
		default:
			goto done;
		}

		attr = (struct bt_gatt_attr) {
			.uuid = params->uuid,
			.user_data = &value,
			.handle = handle,
		};

		if (params->func(conn, &attr, params) == BT_GATT_ITER_STOP) {
			return 0;
		}
	}

	/* Whole PDU read without error */
	if (length == 0U && handle) {
		return handle;
	}

done:
	params->func(conn, NULL, params);
	return 0;
}

static void gatt_read_type_rsp(struct bt_conn *conn, int err,
			       const void *pdu, uint16_t length,
			       void *user_data)
{
	struct bt_gatt_discover_params *params = user_data;
	uint16_t handle;

	LOG_DBG("err %d", err);

	if (err) {
		params->func(conn, NULL, params);
		return;
	}

	if (params->type == BT_GATT_DISCOVER_INCLUDE) {
		handle = parse_include(conn, pdu, params, length);
	} else if (params->type == BT_GATT_DISCOVER_CHARACTERISTIC) {
		handle = parse_characteristic(conn, pdu, params, length);
	} else {
		handle = parse_read_std_char_desc(conn, pdu, params, length);
	}

	if (!handle) {
		return;
	}

	gatt_discover_next(conn, handle, params);
}

static int gatt_read_type_encode(struct net_buf *buf, size_t len,
				 void *user_data)
{
	struct bt_gatt_discover_params *params = user_data;
	struct bt_att_read_type_req *req;

	req = net_buf_add(buf, sizeof(*req));
	req->start_handle = sys_cpu_to_le16(params->start_handle);
	req->end_handle = sys_cpu_to_le16(params->end_handle);

	switch (params->type) {
	case BT_GATT_DISCOVER_INCLUDE:
		net_buf_add_le16(buf, BT_UUID_GATT_INCLUDE_VAL);
		break;
	case BT_GATT_DISCOVER_CHARACTERISTIC:
		net_buf_add_le16(buf, BT_UUID_GATT_CHRC_VAL);
		break;
	default:
		/* Only 16-bit UUIDs supported */
		net_buf_add_le16(buf, BT_UUID_16(params->uuid)->val);
		break;
	}

	return 0;
}

static int gatt_read_type(struct bt_conn *conn,
			  struct bt_gatt_discover_params *params)
{
	LOG_DBG("start_handle 0x%04x end_handle 0x%04x", params->start_handle, params->end_handle);

	return gatt_req_send(conn, gatt_read_type_rsp, params,
			     gatt_read_type_encode, BT_ATT_OP_READ_TYPE_REQ,
			     sizeof(struct bt_att_read_type_req), BT_ATT_CHAN_OPT(params));
}

static bool gatt_services_valid(const struct bt_gatt_discover_params *params,
				const struct bt_att_read_group_rsp *rsp, uint16_t length)
{
	const uint8_t *pdu = (const uint8_t *)rsp->data;

	while (length >= rsp->len) {
		const struct bt_att_group_data *data = (const void *)pdu;
		uint16_t start_handle = sys_le16_to_cpu(data->start_handle);
		uint16_t end_handle = sys_le16_to_cpu(data->end_handle);

		if (!gatt_discovered_group_valid(params, start_handle, end_handle)) {
			LOG_WRN("Invalid service range 0x%04x-0x%04x", start_handle, end_handle);
			return false;
		}

		length -= rsp->len;
		pdu += rsp->len;
	}

	/* The response must end with a whole record */
	return length == 0U;
}

static uint16_t parse_service(struct bt_conn *conn, const void *pdu,
				  struct bt_gatt_discover_params *params,
				  uint16_t length)
{
	const struct bt_att_read_group_rsp *rsp;
	uint16_t start_handle, end_handle = 0U;
	union {
		struct bt_uuid uuid;
		struct bt_uuid_16 u16;
		struct bt_uuid_128 u128;
	} u;

	if (length < sizeof(*rsp)) {
		LOG_WRN("Parse err");
		goto done;
	}

	rsp = pdu;

	/* Data can be either in UUID16 or UUID128 */
	switch (rsp->len) {
	case 6: /* UUID16 */
		u.uuid.type = BT_UUID_TYPE_16;
		break;
	case 20: /* UUID128 */
		u.uuid.type = BT_UUID_TYPE_128;
		break;
	default:
		LOG_ERR("Invalid data len %u", rsp->len);
		goto done;
	}

	/* Check the whole response before the first callback, which may send requests */
	if (!gatt_services_valid(params, rsp, length - 1U)) {
		goto done;
	}

	/* Parse services found */
	for (length--, pdu = rsp->data; length >= rsp->len;
	     length -= rsp->len, pdu = (const uint8_t *)pdu + rsp->len) {
		struct bt_uuid_16 uuid_svc;
		struct bt_gatt_attr attr = {};
		struct bt_gatt_service_val value;
		const struct bt_att_group_data *data = pdu;

		start_handle = sys_le16_to_cpu(data->start_handle);
		end_handle = sys_le16_to_cpu(data->end_handle);

		switch (u.uuid.type) {
		case BT_UUID_TYPE_16:
			memcpy(&u.u16.val, data->value, sizeof(u.u16.val));
			u.u16.val = sys_le16_to_cpu(u.u16.val);
			break;
		case BT_UUID_TYPE_128:
			memcpy(u.u128.val, data->value, sizeof(u.u128.val));
			break;
		}

		LOG_DBG("start_handle 0x%04x end_handle 0x%04x uuid %s", start_handle, end_handle,
			bt_uuid_str(&u.uuid));

		uuid_svc.uuid.type = BT_UUID_TYPE_16;
		if (params->type == BT_GATT_DISCOVER_PRIMARY) {
			uuid_svc.val = BT_UUID_GATT_PRIMARY_VAL;
		} else {
			uuid_svc.val = BT_UUID_GATT_SECONDARY_VAL;
		}

		value.end_handle = end_handle;
		value.uuid = &u.uuid;

		attr.uuid = &uuid_svc.uuid;
		attr.handle = start_handle;
		attr.user_data = &value;

		if (params->func(conn, &attr, params) == BT_GATT_ITER_STOP) {
			return 0;
		}
	}

	/* Whole PDU read without error */
	if (length == 0U && end_handle) {
		return end_handle;
	}

done:
	params->func(conn, NULL, params);
	return 0;
}

static void gatt_read_group_rsp(struct bt_conn *conn, int err,
				const void *pdu, uint16_t length,
				void *user_data)
{
	struct bt_gatt_discover_params *params = user_data;
	uint16_t handle;

	LOG_DBG("err %d", err);

	if (err) {
		params->func(conn, NULL, params);
		return;
	}

	handle = parse_service(conn, pdu, params, length);
	if (!handle) {
		return;
	}

	gatt_discover_next(conn, handle, params);
}

static int gatt_read_group_encode(struct net_buf *buf, size_t len,
				  void *user_data)
{
	struct bt_gatt_discover_params *params = user_data;
	struct bt_att_read_group_req *req;

	req = net_buf_add(buf, sizeof(*req));
	req->start_handle = sys_cpu_to_le16(params->start_handle);
	req->end_handle = sys_cpu_to_le16(params->end_handle);

	if (params->type == BT_GATT_DISCOVER_PRIMARY) {
		net_buf_add_le16(buf, BT_UUID_GATT_PRIMARY_VAL);
	} else {
		net_buf_add_le16(buf, BT_UUID_GATT_SECONDARY_VAL);
	}

	return 0;
}

static int gatt_read_group(struct bt_conn *conn,
			   struct bt_gatt_discover_params *params)
{
	LOG_DBG("start_handle 0x%04x end_handle 0x%04x", params->start_handle, params->end_handle);

	return gatt_req_send(conn, gatt_read_group_rsp, params,
			     gatt_read_group_encode,
			     BT_ATT_OP_READ_GROUP_REQ,
			     sizeof(struct bt_att_read_group_req),
			     BT_ATT_CHAN_OPT(params));
}

static bool gatt_find_info_valid(const struct bt_gatt_discover_params *params,
				 const struct bt_att_find_info_rsp *rsp, uint16_t length,
				 uint16_t record_len)
{
	const uint8_t *pdu = rsp->info;

	while (length >= record_len) {
		/* Both formats start with the handle */
		const struct bt_att_info_16 *info = (const void *)pdu;
		uint16_t handle = sys_le16_to_cpu(info->handle);

		if (!gatt_discovered_handle_valid(params, handle)) {
			LOG_WRN("Invalid attribute handle 0x%04x", handle);
			return false;
		}

		length -= record_len;
		pdu += record_len;
	}

	/* The response must end with a whole record */
	return length == 0U;
}

static void gatt_find_info_rsp(struct bt_conn *conn, int err,
			       const void *pdu, uint16_t length,
			       void *user_data)
{
	const struct bt_att_find_info_rsp *rsp;
	struct bt_gatt_discover_params *params = user_data;
	uint16_t handle = 0U;
	uint16_t len;
	union {
		const struct bt_att_info_16 *i16;
		const struct bt_att_info_128 *i128;
	} info;
	union {
		struct bt_uuid uuid;
		struct bt_uuid_16 u16;
		struct bt_uuid_128 u128;
	} u;
	int i;
	bool skip = false;

	LOG_DBG("err %d", err);

	if (err) {
		goto done;
	}

	if (length < sizeof(*rsp)) {
		LOG_WRN("Parse err");
		goto done;
	}

	rsp = pdu;

	/* Data can be either in UUID16 or UUID128 */
	switch (rsp->format) {
	case BT_ATT_INFO_16:
		u.uuid.type = BT_UUID_TYPE_16;
		len = sizeof(*info.i16);
		break;
	case BT_ATT_INFO_128:
		u.uuid.type = BT_UUID_TYPE_128;
		len = sizeof(*info.i128);
		break;
	default:
		LOG_ERR("Invalid format %u", rsp->format);
		goto done;
	}

	length--;

	/* Check if there is a least one descriptor in the response */
	if (length < len) {
		goto done;
	}

	/* Check the whole response before the first callback, which may send requests */
	if (!gatt_find_info_valid(params, rsp, length, len)) {
		goto done;
	}

	/* Parse descriptors found */
	for (i = length / len, pdu = rsp->info; i != 0;
	     i--, pdu = (const uint8_t *)pdu + len) {
		struct bt_gatt_attr attr;

		info.i16 = pdu;
		handle = sys_le16_to_cpu(info.i16->handle);

		if (skip) {
			skip = false;
			continue;
		}

		switch (u.uuid.type) {
		case BT_UUID_TYPE_16:
			u.u16.val = sys_le16_to_cpu(info.i16->uuid);
			break;
		case BT_UUID_TYPE_128:
			memcpy(u.u128.val, info.i128->uuid, 16);
			break;
		}

		LOG_DBG("handle 0x%04x uuid %s", handle, bt_uuid_str(&u.uuid));

		/* Skip if UUID is set but doesn't match */
		if (params->uuid && bt_uuid_cmp(&u.uuid, params->uuid)) {
			continue;
		}

		if (params->type == BT_GATT_DISCOVER_DESCRIPTOR) {
			/* Skip attributes that are not considered
			 * descriptors.
			 */
			if (!bt_uuid_cmp(&u.uuid, BT_UUID_GATT_PRIMARY) ||
			    !bt_uuid_cmp(&u.uuid, BT_UUID_GATT_SECONDARY) ||
			    !bt_uuid_cmp(&u.uuid, BT_UUID_GATT_INCLUDE)) {
				continue;
			}

			/* If Characteristic Declaration skip ahead as the next
			 * entry must be its value.
			 */
			if (!bt_uuid_cmp(&u.uuid, BT_UUID_GATT_CHRC)) {
				skip = true;
				continue;
			}
		}

		/* No user_data in this case */
		attr = (struct bt_gatt_attr) {
			.uuid = &u.uuid,
			.handle = handle,
		};

		if (params->func(conn, &attr, params) == BT_GATT_ITER_STOP) {
			return;
		}
	}

	gatt_discover_next(conn, handle, params);

	return;

done:
	params->func(conn, NULL, params);
}

static int gatt_find_info_encode(struct net_buf *buf, size_t len,
				 void *user_data)
{
	struct bt_gatt_discover_params *params = user_data;
	struct bt_att_find_info_req *req;

	req = net_buf_add(buf, sizeof(*req));
	req->start_handle = sys_cpu_to_le16(params->start_handle);
	req->end_handle = sys_cpu_to_le16(params->end_handle);

	return 0;
}

static int gatt_find_info(struct bt_conn *conn,
			  struct bt_gatt_discover_params *params)
{
	LOG_DBG("start_handle 0x%04x end_handle 0x%04x", params->start_handle, params->end_handle);

	return gatt_req_send(conn, gatt_find_info_rsp, params,
			     gatt_find_info_encode, BT_ATT_OP_FIND_INFO_REQ,
			     sizeof(struct bt_att_find_info_req),
			     BT_ATT_CHAN_OPT(params));
}

int bt_gatt_discover(struct bt_conn *conn,
		     struct bt_gatt_discover_params *params)
{
	__ASSERT(conn, "invalid parameters\n");
	__ASSERT(params && params->func, "invalid parameters\n");
	__ASSERT((params->start_handle && params->end_handle),
		 "invalid parameters\n");
	__ASSERT((params->start_handle <= params->end_handle),
		 "invalid parameters\n");

	if (conn->state != BT_CONN_CONNECTED) {
		return -ENOTCONN;
	}

	switch (params->type) {
	case BT_GATT_DISCOVER_PRIMARY:
	case BT_GATT_DISCOVER_SECONDARY:
		if (params->uuid) {
			return gatt_find_type(conn, params);
		}
		return gatt_read_group(conn, params);

	case BT_GATT_DISCOVER_STD_CHAR_DESC:
		if (!(params->uuid && params->uuid->type == BT_UUID_TYPE_16 &&
		      (!bt_uuid_cmp(params->uuid, BT_UUID_GATT_CEP) ||
		       !bt_uuid_cmp(params->uuid, BT_UUID_GATT_CCC) ||
		       !bt_uuid_cmp(params->uuid, BT_UUID_GATT_SCC) ||
		       !bt_uuid_cmp(params->uuid, BT_UUID_GATT_CPF)))) {
			return -EINVAL;
		}
		__fallthrough;
	case BT_GATT_DISCOVER_INCLUDE:
	case BT_GATT_DISCOVER_CHARACTERISTIC:
		return gatt_read_type(conn, params);
	case BT_GATT_DISCOVER_DESCRIPTOR:
		/* Only descriptors can be filtered */
		if (params->uuid &&
		    (!bt_uuid_cmp(params->uuid, BT_UUID_GATT_PRIMARY) ||
		     !bt_uuid_cmp(params->uuid, BT_UUID_GATT_SECONDARY) ||
		     !bt_uuid_cmp(params->uuid, BT_UUID_GATT_INCLUDE) ||
		     !bt_uuid_cmp(params->uuid, BT_UUID_GATT_CHRC))) {
			return -EINVAL;
		}
		__fallthrough;
	case BT_GATT_DISCOVER_ATTRIBUTE:
		return gatt_find_info(conn, params);
	default:
		LOG_DBG("Invalid discovery type: %u", params->type);
	}

	return -EINVAL;
}

static void parse_read_by_uuid(struct bt_conn *conn,
			       struct bt_gatt_read_params *params,
			       const void *pdu, uint16_t length)
{
	const struct bt_att_read_type_rsp *rsp = pdu;

	const uint16_t req_start_handle = params->by_uuid.start_handle;
	const uint16_t req_end_handle = params->by_uuid.end_handle;

	/* Parse values found */
	for (length--, pdu = rsp->data; length;
	     length -= rsp->len, pdu = (const uint8_t *)pdu + rsp->len) {
		const struct bt_att_data *data = pdu;
		uint16_t handle;
		uint16_t len;

		len = MIN(rsp->len, length);
		if (len < sizeof(struct bt_att_data)) {
			LOG_WRN("Bad peer: ATT read-by-uuid rsp: invalid ATTR PDU len %u", len);
			params->func(conn, BT_ATT_ERR_INVALID_PDU, params, NULL, 0);
			return;
		}

		len -= sizeof(struct bt_att_data);

		handle = sys_le16_to_cpu(data->handle);

		/* Handle 0 is invalid */
		if (!handle) {
			LOG_ERR("Invalid handle");
			return;
		}

		LOG_DBG("handle 0x%04x len %u value %u", handle, rsp->len, len);

		if (!IN_RANGE(handle, req_start_handle, req_end_handle)) {
			LOG_WRN("Bad peer: ATT read-by-uuid rsp: "
				"Handle 0x%04x is outside requested range 0x%04x-0x%04x. "
				"Aborting read.",
				handle, req_start_handle, req_end_handle);
			params->func(conn, BT_ATT_ERR_UNLIKELY, params, NULL, 0);
			return;
		}

		/* Update start_handle */
		params->by_uuid.start_handle = handle;

		if (params->func(conn, 0, params, data->value, len) ==
		    BT_GATT_ITER_STOP) {
			return;
		}

		/* Check if long attribute */
		if (rsp->len > length) {
			break;
		}

		/* Stop if it's the last handle to be read */
		if (params->by_uuid.start_handle == params->by_uuid.end_handle) {
			params->func(conn, 0, params, NULL, 0);
			return;
		}

		params->by_uuid.start_handle++;
	}

	/* Continue reading the attributes */
	if (bt_gatt_read(conn, params) < 0) {
		params->func(conn, BT_ATT_ERR_UNLIKELY, params, NULL, 0);
	}
}

static void gatt_read_rsp(struct bt_conn *conn, int err, const void *pdu,
			  uint16_t length, void *user_data)
{
	struct bt_gatt_read_params *params = user_data;

	LOG_DBG("err %d", err);

	if (err || !length) {
		params->func(conn, att_err_from_int(err), params, NULL, 0);
		return;
	}

	if (!params->handle_count) {
		parse_read_by_uuid(conn, params, pdu, length);
		return;
	}

	if (params->func(conn, 0, params, pdu, length) == BT_GATT_ITER_STOP) {
		return;
	}

	/*
	 * Core Spec 4.2, Vol. 3, Part G, 4.8.1
	 * If the Characteristic Value is greater than (ATT_MTU - 1) octets
	 * in length, the Read Long Characteristic Value procedure may be used
	 * if the rest of the Characteristic Value is required.
	 *
	 * Note: Both BT_ATT_OP_READ_RSP and BT_ATT_OP_READ_BLOB_RSP
	 * have an overhead of one octet.
	 */
	if (length < (params->_att_mtu - 1)) {
		params->func(conn, 0, params, NULL, 0);
		return;
	}

	params->single.offset += length;

	/* Continue reading the attribute */
	if (bt_gatt_read(conn, params) < 0) {
		params->func(conn, BT_ATT_ERR_UNLIKELY, params, NULL, 0);
	}
}

static int gatt_read_blob_encode(struct net_buf *buf, size_t len,
				 void *user_data)
{
	struct bt_gatt_read_params *params = user_data;
	struct bt_att_read_blob_req *req;

	req = net_buf_add(buf, sizeof(*req));
	req->handle = sys_cpu_to_le16(params->single.handle);
	req->offset = sys_cpu_to_le16(params->single.offset);

	return 0;
}

static int gatt_read_blob(struct bt_conn *conn,
			  struct bt_gatt_read_params *params)
{
	LOG_DBG("handle 0x%04x offset 0x%04x", params->single.handle, params->single.offset);

	return gatt_req_send(conn, gatt_read_rsp, params,
			     gatt_read_blob_encode, BT_ATT_OP_READ_BLOB_REQ,
			     sizeof(struct bt_att_read_blob_req),
			     BT_ATT_CHAN_OPT(params));
}

static int gatt_read_uuid_encode(struct net_buf *buf, size_t len,
				 void *user_data)
{
	struct bt_gatt_read_params *params = user_data;
	struct bt_att_read_type_req *req;

	req = net_buf_add(buf, sizeof(*req));
	req->start_handle = sys_cpu_to_le16(params->by_uuid.start_handle);
	req->end_handle = sys_cpu_to_le16(params->by_uuid.end_handle);

	if (params->by_uuid.uuid->type == BT_UUID_TYPE_16) {
		net_buf_add_le16(buf, BT_UUID_16(params->by_uuid.uuid)->val);
	} else {
		net_buf_add_mem(buf, BT_UUID_128(params->by_uuid.uuid)->val, 16);
	}

	return 0;
}

static int gatt_read_uuid(struct bt_conn *conn,
			  struct bt_gatt_read_params *params)
{
	LOG_DBG("start_handle 0x%04x end_handle 0x%04x uuid %s", params->by_uuid.start_handle,
		params->by_uuid.end_handle, bt_uuid_str(params->by_uuid.uuid));

	return gatt_req_send(conn, gatt_read_rsp, params,
			     gatt_read_uuid_encode, BT_ATT_OP_READ_TYPE_REQ,
			     sizeof(struct bt_att_read_type_req),
			     BT_ATT_CHAN_OPT(params));
}

#if defined(CONFIG_BT_GATT_READ_MULTIPLE)
static void gatt_read_mult_rsp(struct bt_conn *conn, int err, const void *pdu,
			       uint16_t length, void *user_data)
{
	struct bt_gatt_read_params *params = user_data;

	LOG_DBG("err %d", err);

	if (err || !length) {
		params->func(conn, att_err_from_int(err), params, NULL, 0);
		return;
	}

	params->func(conn, 0, params, pdu, length);

	/* mark read as complete since read multiple is single response */
	params->func(conn, 0, params, NULL, 0);
}

static int gatt_read_mult_encode(struct net_buf *buf, size_t len,
				 void *user_data)
{
	struct bt_gatt_read_params *params = user_data;
	uint8_t i;

	for (i = 0U; i < params->handle_count; i++) {
		net_buf_add_le16(buf, params->multiple.handles[i]);
	}

	return 0;
}

static int gatt_read_mult(struct bt_conn *conn,
			  struct bt_gatt_read_params *params)
{
	LOG_DBG("handle_count %zu", params->handle_count);

	return gatt_req_send(conn, gatt_read_mult_rsp, params,
			     gatt_read_mult_encode, BT_ATT_OP_READ_MULT_REQ,
			     params->handle_count * sizeof(uint16_t),
			     BT_ATT_CHAN_OPT(params));
}

#else
static int gatt_read_mult(struct bt_conn *conn,
			      struct bt_gatt_read_params *params)
{
	return -ENOTSUP;
}
#endif /* CONFIG_BT_GATT_READ_MULTIPLE */

#if defined(CONFIG_BT_GATT_READ_MULT_VAR_LEN)
static void gatt_read_mult_vl_rsp(struct bt_conn *conn, int err,
				  const void *pdu, uint16_t length,
				  void *user_data)
{
	struct bt_gatt_read_params *params = user_data;
	const struct bt_att_read_mult_vl_rsp *rsp;
	struct net_buf_simple buf;

	LOG_DBG("err %d", err);

	if (err || !length) {
		params->func(conn, att_err_from_int(err), params, NULL, 0);
		return;
	}

	net_buf_simple_init_with_data(&buf, (void *)pdu, length);

	while (buf.len >= sizeof(*rsp)) {
		uint16_t len;

		rsp = net_buf_simple_pull_mem(&buf, sizeof(*rsp));
		len = sys_le16_to_cpu(rsp->len);

		/* If a Length Value Tuple is truncated, then the amount of
		 * Attribute Value will be less than the value of the Value
		 * Length field.
		 */
		if (len > buf.len) {
			len = buf.len;
		}

		params->func(conn, 0, params, rsp->value, len);

		net_buf_simple_pull_mem(&buf, len);
	}

	/* mark read as complete since read multiple is single response */
	params->func(conn, 0, params, NULL, 0);
}

static int gatt_read_mult_vl_encode(struct net_buf *buf, size_t len,
				    void *user_data)
{
	struct bt_gatt_read_params *params = user_data;
	uint8_t i;

	for (i = 0U; i < params->handle_count; i++) {
		net_buf_add_le16(buf, params->multiple.handles[i]);
	}

	return 0;
}

static int gatt_read_mult_vl(struct bt_conn *conn,
			     struct bt_gatt_read_params *params)
{
	LOG_DBG("handle_count %zu", params->handle_count);

	return gatt_req_send(conn, gatt_read_mult_vl_rsp, params,
			     gatt_read_mult_vl_encode,
			     BT_ATT_OP_READ_MULT_VL_REQ,
			     params->handle_count * sizeof(uint16_t),
			     BT_ATT_CHAN_OPT(params));
}

#else
static int gatt_read_mult_vl(struct bt_conn *conn,
			     struct bt_gatt_read_params *params)
{
	return -ENOTSUP;
}
#endif /* CONFIG_BT_GATT_READ_MULT_VAR_LEN */

static int gatt_read_encode(struct net_buf *buf, size_t len, void *user_data)
{
	struct bt_gatt_read_params *params = user_data;
	struct bt_att_read_req *req;

	req = net_buf_add(buf, sizeof(*req));
	req->handle = sys_cpu_to_le16(params->single.handle);

	return 0;
}

int bt_gatt_read(struct bt_conn *conn, struct bt_gatt_read_params *params)
{
	__ASSERT(conn, "invalid parameters\n");
	__ASSERT(params && params->func, "invalid parameters\n");

	if (conn->state != BT_CONN_CONNECTED) {
		return -ENOTCONN;
	}

	if (params->handle_count == 0) {
		return gatt_read_uuid(conn, params);
	}

	if (params->handle_count > 1) {
		if (params->multiple.variable) {
			return gatt_read_mult_vl(conn, params);
		} else {
			return gatt_read_mult(conn, params);
		}
	}

	if (params->single.offset) {
		return gatt_read_blob(conn, params);
	}

	LOG_DBG("handle 0x%04x", params->single.handle);

	return gatt_req_send(conn, gatt_read_rsp, params, gatt_read_encode,
			     BT_ATT_OP_READ_REQ, sizeof(struct bt_att_read_req),
			     BT_ATT_CHAN_OPT(params));
}

static void gatt_write_rsp(struct bt_conn *conn, int err, const void *pdu,
			   uint16_t length, void *user_data)
{
	struct bt_gatt_write_params *params = user_data;

	LOG_DBG("err %d", err);

	params->func(conn, att_err_from_int(err), params);
}

int bt_gatt_write_without_response_cb(struct bt_conn *conn, uint16_t handle,
				      const void *data, uint16_t length, bool sign,
				      bt_gatt_complete_func_t func,
				      void *user_data)
{
	struct net_buf *buf;
	struct bt_att_write_cmd *cmd;
	__maybe_unused size_t write;

	__ASSERT(conn, "invalid parameters\n");
	__ASSERT(handle, "invalid parameters\n");

	if (conn->state != BT_CONN_CONNECTED) {
		return -ENOTCONN;
	}

#if defined(CONFIG_BT_SMP)
	if (conn->encrypt) {
		/* Don't need to sign if already encrypted */
		sign = false;
	}
#endif

	if (sign) {
		/* Data signing was removed in Core Specification 6.3 */
		return -ENOTSUP;
	}

	buf = bt_att_create_pdu(conn, BT_ATT_OP_WRITE_CMD, sizeof(*cmd) + length);
	if (!buf) {
		return -ENOMEM;
	}

	cmd = net_buf_add(buf, sizeof(*cmd));
	cmd->handle = sys_cpu_to_le16(handle);

	write = net_buf_append_bytes(buf, length, data, K_NO_WAIT, NULL, NULL);
	__ASSERT(write == length, "Unable to allocate length %u: only %zu written", length, write);

	LOG_DBG("handle 0x%04x length %u", handle, length);

	bt_att_set_tx_meta_data(buf, func, user_data, BT_ATT_CHAN_OPT_NONE);

	return bt_att_send(conn, buf);
}

static int gatt_exec_encode(struct net_buf *buf, size_t len, void *user_data)
{
	struct bt_att_exec_write_req *req;

	req = net_buf_add(buf, sizeof(*req));
	req->flags = BT_ATT_FLAG_EXEC;

	return 0;
}

static int gatt_exec_write(struct bt_conn *conn,
			   struct bt_gatt_write_params *params)
{
	LOG_DBG("");

	return gatt_req_send(conn, gatt_write_rsp, params, gatt_exec_encode,
			     BT_ATT_OP_EXEC_WRITE_REQ,
			     sizeof(struct bt_att_exec_write_req),
			     BT_ATT_CHAN_OPT(params));
}

static int gatt_cancel_encode(struct net_buf *buf, size_t len, void *user_data)
{
	struct bt_att_exec_write_req *req;

	req = net_buf_add(buf, sizeof(*req));
	req->flags = BT_ATT_FLAG_CANCEL;

	return 0;
}

static void gatt_cancel_all_writes_rsp(struct bt_conn *conn, int err, const void *pdu,
				       uint16_t length, void *user_data)
{
	struct bt_gatt_write_params *params = user_data;

	LOG_DBG("err %d", err);

	/* The write was cancelled because the response did not match the request */
	params->func(conn, BT_ATT_ERR_INVALID_PDU, params);
}

static int gatt_cancel_all_writes(struct bt_conn *conn,
			   struct bt_gatt_write_params *params)
{
	LOG_DBG("");

	return gatt_req_send(conn, gatt_cancel_all_writes_rsp, params, gatt_cancel_encode,
			     BT_ATT_OP_EXEC_WRITE_REQ,
			     sizeof(struct bt_att_exec_write_req),
			     BT_ATT_CHAN_OPT(params));
}

static void gatt_prepare_write_rsp(struct bt_conn *conn, int err,
				   const void *pdu, uint16_t length,
				   void *user_data)
{
	struct bt_gatt_write_params *params = user_data;
	const struct bt_att_prepare_write_rsp *rsp;
	size_t len;
	bool data_valid;

	LOG_DBG("err %d", err);

	/* Don't continue in case of error */
	if (err) {
		params->func(conn, att_err_from_int(err), params);
		return;
	}

	if (length < sizeof(*rsp)) {
		LOG_WRN("Parse err");
		goto fail;
	}

	rsp = pdu;

	len = length - sizeof(*rsp);
	if (len > params->length) {
		LOG_ERR("Incorrect length, canceling write");
		if (gatt_cancel_all_writes(conn, params)) {
			goto fail;
		}

		return;
	}

	data_valid = memcmp(params->data, rsp->value, len) == 0;
	if (params->offset != rsp->offset || !data_valid) {
		LOG_ERR("Incorrect offset or data in response, canceling write");
		if (gatt_cancel_all_writes(conn, params)) {
			goto fail;
		}

		return;
	}

	/* Update params */
	params->offset += len;
	params->data = (const uint8_t *)params->data + len;
	params->length -= len;

	/* If there is no more data execute */
	if (!params->length) {
		if (gatt_exec_write(conn, params)) {
			goto fail;
		}

		return;
	}

	/* Write next chunk */
	if (!bt_gatt_write(conn, params)) {
		/* Success */
		return;
	}

fail:
	/* Notify application that the write operation has failed */
	params->func(conn, BT_ATT_ERR_UNLIKELY, params);
}

static int gatt_prepare_write_encode(struct net_buf *buf, size_t len,
				     void *user_data)
{
	struct bt_gatt_write_params *params = user_data;
	struct bt_att_prepare_write_req *req;
	size_t write;

	req = net_buf_add(buf, sizeof(*req));
	req->handle = sys_cpu_to_le16(params->handle);
	req->offset = sys_cpu_to_le16(params->offset);

	write = net_buf_append_bytes(buf, len - sizeof(*req),
				     (uint8_t *)params->data, K_NO_WAIT, NULL,
				     NULL);
	if (write != (len - sizeof(*req))) {
		return -ENOMEM;
	}

	return 0;
}

static int gatt_prepare_write(struct bt_conn *conn,
			      struct bt_gatt_write_params *params)
{
	uint16_t len, req_len;
	uint16_t mtu = bt_att_get_mtu(conn);

	req_len = sizeof(struct bt_att_prepare_write_req);

	/** MTU size is bigger than the ATT_PREPARE_WRITE_REQ header (5 bytes),
	 * unless there's no connection.
	 */
	if (mtu == 0) {
		return -ENOTCONN;
	}

	len = mtu - req_len - 1;
	len = MIN(params->length, len);
	len += req_len;

	return gatt_req_send(conn, gatt_prepare_write_rsp, params,
			     gatt_prepare_write_encode,
			     BT_ATT_OP_PREPARE_WRITE_REQ, len,
			     BT_ATT_CHAN_OPT(params));
}

static int gatt_write_encode(struct net_buf *buf, size_t len, void *user_data)
{
	struct bt_gatt_write_params *params = user_data;
	struct bt_att_write_req *req;
	size_t write;

	req = net_buf_add(buf, sizeof(*req));
	req->handle = sys_cpu_to_le16(params->handle);

	write = net_buf_append_bytes(buf, params->length, params->data,
				     K_NO_WAIT, NULL, NULL);
	if (write != params->length) {
		return -ENOMEM;
	}

	return 0;
}

int bt_gatt_write(struct bt_conn *conn, struct bt_gatt_write_params *params)
{
	size_t len;

	__ASSERT(conn, "invalid parameters\n");
	__ASSERT(params && params->func, "invalid parameters\n");
	__ASSERT(params->handle, "invalid parameters\n");

	if (conn->state != BT_CONN_CONNECTED) {
		return -ENOTCONN;
	}

	len = sizeof(struct bt_att_write_req) + params->length;

	/* Use Prepare Write if offset is set or Long Write is required */
	if (params->offset || len > (bt_att_get_mtu(conn) - 1)) {
		return gatt_prepare_write(conn, params);
	}

	LOG_DBG("handle 0x%04x length %u", params->handle, params->length);

	return gatt_req_send(conn, gatt_write_rsp, params, gatt_write_encode,
			     BT_ATT_OP_WRITE_REQ, len, BT_ATT_CHAN_OPT(params));
}

static void gatt_write_ccc_rsp(struct bt_conn *conn, int err,
			       const void *pdu, uint16_t length,
			       void *user_data)
{
	struct bt_gatt_subscribe_params *params = user_data;
	struct gatt_sub *sub;
	uint8_t att_err;

	LOG_DBG("err %d", err);

	/* bt_gatt_clear() hands the params back with the write still in flight */
	sub = gatt_sub_find_params(conn, params);
	if (sub == NULL) {
		return;
	}

	atomic_clear_bit(params->flags, BT_GATT_SUBSCRIBE_FLAG_WRITE_PENDING);

	/* if write to CCC failed we remove subscription and notify app */
	if (err) {
		sys_snode_t *node, *tmp, *prev;

		att_err = att_err_from_int(err);

		if (params->subscribe) {
			params->subscribe(conn, att_err, params);
		}

		prev = NULL;

		SYS_SLIST_FOR_EACH_NODE_SAFE(&sub->list, node, tmp) {
			if (node == &params->node) {
				gatt_sub_remove(conn, sub, prev, params);
				break;
			}
			prev = node;
		}
	} else {
		if (params->subscribe != NULL) {
			params->subscribe(conn, BT_ATT_ERR_SUCCESS, params);
		}
	}
}

static void gatt_unsub_ccc_rsp(struct bt_conn *conn, int err, const void *pdu, uint16_t length,
			       void *user_data)
{
	struct bt_gatt_subscribe_params *params = user_data;

	LOG_DBG("err %d", err);

	atomic_clear_bit(params->flags, BT_GATT_SUBSCRIBE_FLAG_WRITE_PENDING);

	/* An error there would read as a failed subscription */
	if (err == 0 && params->subscribe != NULL) {
		params->subscribe(conn, BT_ATT_ERR_SUCCESS, params);
	}

	/* bt_gatt_unsubscribe() removed the subscription when it queued the
	 * write, so hand the params back whatever the response was.
	 */
	params->notify(conn, params, NULL, 0);
}

static void gatt_write_ccc_encode(struct net_buf *buf, struct bt_gatt_subscribe_params *params,
				  uint16_t value)
{
	struct bt_att_write_req *write_req;

	write_req = net_buf_add(buf, sizeof(*write_req));
	write_req->handle = sys_cpu_to_le16(params->ccc_handle);
	net_buf_add_le16(buf, value);

	atomic_set_bit(params->flags, BT_GATT_SUBSCRIBE_FLAG_WRITE_PENDING);
}

static int gatt_write_ccc_buf(struct net_buf *buf, size_t len, void *user_data)
{
	struct bt_gatt_subscribe_params *params = user_data;

	gatt_write_ccc_encode(buf, params, params->value);

	return 0;
}

static int gatt_unsub_ccc_buf(struct net_buf *buf, size_t len, void *user_data)
{
	gatt_write_ccc_encode(buf, user_data, 0x0000U);

	return 0;
}

/* ATT teardown may have handed the params back during the waits, which the
 * state of the connection does not tell: an ATT timeout does that before
 * disconnecting. Returns -EALREADY if another subscription to the value came
 * during the waits, which needs the CCC as it is.
 */
static int gatt_unsub_ccc_revalidate(struct bt_conn *conn, void *params)
{
	struct bt_gatt_subscribe_params *sub_params = params;
	struct bt_gatt_subscribe_params *tmp;
	struct gatt_sub *sub;

	sub = gatt_sub_find_params(conn, sub_params);
	if (sub == NULL) {
		return -EINVAL;
	}

	/* A resubscription may have queued a write during the waits, whose
	 * completion could come after the one that hands the params back.
	 */
	if (atomic_test_bit(sub_params->flags, BT_GATT_SUBSCRIBE_FLAG_WRITE_PENDING)) {
		gatt_cancel(conn, params, false);
	}

	SYS_SLIST_FOR_EACH_CONTAINER(&sub->list, tmp, node) {
		if (tmp != sub_params && tmp->value_handle == sub_params->value_handle) {
			return -EALREADY;
		}
	}

	return 0;
}

static int gatt_unsub_ccc(struct bt_conn *conn, struct bt_gatt_subscribe_params *params)
{
	size_t len = sizeof(struct bt_att_write_req) + sizeof(uint16_t);

	LOG_DBG("handle 0x%04x", params->ccc_handle);

	return gatt_req_send_revalidated(conn, gatt_unsub_ccc_rsp, params, gatt_unsub_ccc_buf,
					 BT_ATT_OP_WRITE_REQ, len, BT_ATT_CHAN_OPT(params),
					 gatt_unsub_ccc_revalidate);
}

/* The last other subscription of the peer may have gone during the waits, which
 * frees the slot.
 */
static int gatt_write_ccc_revalidate(struct bt_conn *conn, void *params)
{
	ARG_UNUSED(params);

	return (gatt_sub_add(conn) != NULL) ? 0 : -ENOMEM;
}

static int gatt_write_ccc(struct bt_conn *conn,
			  struct bt_gatt_subscribe_params *params,
			  bt_att_func_t rsp, gatt_req_revalidate_t revalidate)
{
	size_t len = sizeof(struct bt_att_write_req) + sizeof(uint16_t);

	LOG_DBG("handle 0x%04x value 0x%04x", params->ccc_handle, params->value);

	/* The value of the params doesn't matter, this is just so we don't
	 * repeat CCC writes when the AUTO_RESUBSCRIBE quirk is enabled.
	 */
	atomic_set_bit(params->flags, BT_GATT_SUBSCRIBE_FLAG_SENT);

	return gatt_req_send_revalidated(conn, rsp, params, gatt_write_ccc_buf, BT_ATT_OP_WRITE_REQ,
					 len, BT_ATT_CHAN_OPT(params), revalidate);
}

#if defined(CONFIG_BT_GATT_AUTO_DISCOVER_CCC)
/* Ends a subscription that failed before its CCC write in the order that
 * gatt_write_ccc_rsp() uses for a failed write: params->subscribe with the
 * error, then params->notify with NULL data, which hands the parameters back.
 */
static void gatt_ccc_discover_failed(struct bt_conn *conn, struct bt_gatt_subscribe_params *params,
				     uint8_t err)
{
	if (params->subscribe != NULL) {
		params->subscribe(conn, err, params);
	}

	(void)params->notify(conn, params, NULL, 0);
}

static uint8_t gatt_ccc_discover_cb(struct bt_conn *conn,
				    const struct bt_gatt_attr *attr,
				    struct bt_gatt_discover_params *params)
{
	struct bt_gatt_subscribe_params *sub_params = params->sub_params;

	if (!attr) {
		memset(params, 0, sizeof(*params));
		gatt_ccc_discover_failed(conn, sub_params, BT_ATT_ERR_ATTRIBUTE_NOT_FOUND);
		return BT_GATT_ITER_STOP;
	}

	if (params->type == BT_GATT_DISCOVER_DESCRIPTOR) {
		memset(params, 0, sizeof(*params));
		sub_params->ccc_handle = attr->handle;

		if (bt_gatt_subscribe(conn, sub_params) != 0) {
			gatt_ccc_discover_failed(conn, sub_params, BT_ATT_ERR_UNLIKELY);
		}

		return BT_GATT_ITER_STOP;
	}

	return BT_GATT_ITER_CONTINUE;
}

static int gatt_ccc_discover(struct bt_conn *conn,
			     struct bt_gatt_subscribe_params *params)
{
	int err;
	static struct bt_uuid_16 ccc_uuid = BT_UUID_INIT_16(0);

	memcpy(&ccc_uuid, BT_UUID_GATT_CCC, sizeof(ccc_uuid));
	memset(params->disc_params, 0, sizeof(*params->disc_params));

	params->disc_params->sub_params = params;
	params->disc_params->uuid = &ccc_uuid.uuid;
	params->disc_params->type = BT_GATT_DISCOVER_DESCRIPTOR;
	params->disc_params->start_handle = params->value_handle;
	params->disc_params->end_handle = params->end_handle;
	params->disc_params->func = gatt_ccc_discover_cb;
#if defined(CONFIG_BT_EATT)
	params->disc_params->chan_opt = params->chan_opt;
#endif /* CONFIG_BT_EATT */

	err = bt_gatt_discover(conn, params->disc_params);
	if (err) {
		LOG_DBG("CCC Discovery failed (err %d)", err);
		/* Not in progress, so a later subscribe can retry */
		params->disc_params->func = NULL;
		return err;
	}
	return 0;

}
#endif /* CONFIG_BT_GATT_AUTO_DISCOVER_CCC */

static int gatt_subscribe(struct bt_conn *conn, struct bt_gatt_subscribe_params *params)
{
	struct gatt_sub *sub;
	struct bt_gatt_subscribe_params *tmp;
	bool has_subscription = false;

	__ASSERT(conn, "invalid parameters\n");
	__ASSERT(params && params->notify,  "invalid parameters\n");
	__ASSERT(params->value, "invalid parameters\n");

	/* The CCC attribute follows the value attribute, so a value attribute at the last handle
	 * has none, and an automatic CCC discovery can find one only if the end handle is after
	 * the value attribute.
	 */
	if (params->value_handle == BT_ATT_LAST_ATTRIBUTE_HANDLE) {
		return -EINVAL;
	}

#if defined(CONFIG_BT_GATT_AUTO_DISCOVER_CCC)
	if (params->ccc_handle == BT_GATT_AUTO_DISCOVER_CCC_HANDLE &&
	    params->end_handle <= params->value_handle) {
		return -EINVAL;
	}

	__ASSERT(params->ccc_handle ||
		 (params->end_handle && params->disc_params),
		 "invalid parameters\n");
#else
	__ASSERT(params->ccc_handle, "invalid parameters\n");
#endif

	if (conn->state != BT_CONN_CONNECTED) {
		return -ENOTCONN;
	}

	sub = gatt_sub_add(conn);
	if (!sub) {
		return -ENOMEM;
	}

#if defined(CONFIG_BT_GATT_AUTO_DISCOVER_CCC)
	if (params->disc_params != NULL && params->disc_params->func == gatt_ccc_discover_cb) {
		/* Already in progress */
		return -EBUSY;
	}
#endif

	/* Lookup existing subscriptions */
	SYS_SLIST_FOR_EACH_CONTAINER(&sub->list, tmp, node) {
		/* Fail if entry already exists */
		if (tmp == params) {
			gatt_sub_remove(conn, sub, NULL, NULL);
			return -EALREADY;
		}

		/* Check if another subscription exists */
		if (tmp->value_handle == params->value_handle &&
		    tmp->value >= params->value) {
			has_subscription = true;
		}
	}

	/* Skip write if already subscribed */
	if (!has_subscription) {
		int err;

#if defined(CONFIG_BT_GATT_AUTO_DISCOVER_CCC)
		if (params->ccc_handle == BT_GATT_AUTO_DISCOVER_CCC_HANDLE) {
			return gatt_ccc_discover(conn, params);
		}
#endif
		err = gatt_write_ccc(conn, params, gatt_write_ccc_rsp, gatt_write_ccc_revalidate);

		/* Not the slot from before the waits */
		sub = gatt_sub_find(conn);

		if (err) {
			if (sub != NULL) {
				gatt_sub_remove(conn, sub, NULL, NULL);
			}

			return err;
		}
	}

	/*
	 * Add subscription before write complete as some implementation were
	 * reported to send notification before reply to CCC write.
	 */
	sys_slist_prepend(&sub->list, &params->node);

	return 0;
}

int bt_gatt_subscribe(struct bt_conn *conn,
		      struct bt_gatt_subscribe_params *params)
{
	int err;

	/* The RX workqueue uses the subscriptions without a lock and completes
	 * the CCC write there: keep a preemptible caller cooperative until the
	 * subscriptions match the queued write.
	 */
	k_sched_lock();
	err = gatt_subscribe(conn, params);
	k_sched_unlock();

	return err;
}

int bt_gatt_resubscribe(uint8_t id, const bt_addr_le_t *peer,
			     struct bt_gatt_subscribe_params *params)
{
	struct gatt_sub *sub;
	struct bt_gatt_subscribe_params *tmp;

	__ASSERT(params && params->notify,  "invalid parameters\n");
	__ASSERT(params->value, "invalid parameters\n");
	__ASSERT(params->ccc_handle, "invalid parameters\n");

	/* The RX workqueue uses the subscriptions without a lock: stay cooperative */
	k_sched_lock();

	sub = gatt_sub_add_by_addr(id, peer);
	if (!sub) {
		k_sched_unlock();
		return -ENOMEM;
	}

	/* Lookup existing subscriptions */
	SYS_SLIST_FOR_EACH_CONTAINER(&sub->list, tmp, node) {
		/* Fail if entry already exists */
		if (tmp == params) {
			gatt_sub_remove(NULL, sub, NULL, NULL);
			k_sched_unlock();
			return -EALREADY;
		}
	}

	sys_slist_prepend(&sub->list, &params->node);

	k_sched_unlock();

	return 0;
}

static int gatt_unsubscribe(struct bt_conn *conn, struct bt_gatt_subscribe_params *params,
			    bool *completed)
{
	struct gatt_sub *sub;
	struct bt_gatt_subscribe_params *tmp;
	bool has_subscription = false;

	__ASSERT(conn, "invalid parameters\n");
	__ASSERT(params, "invalid parameters\n");

	if (conn->state != BT_CONN_CONNECTED) {
		return -ENOTCONN;
	}

	sub = gatt_sub_find_params(conn, params);
	if (sub == NULL) {
		return -EINVAL;
	}

	/* Cancel any in-flight CCC write silently: its completion shares this
	 * params and must not run once we unsubscribe. gatt_cancel() drops the
	 * request without invoking it, so clear WRITE_PENDING in its place.
	 */
	if (atomic_test_bit(params->flags, BT_GATT_SUBSCRIBE_FLAG_WRITE_PENDING)) {
		gatt_cancel(conn, params, false);

		/* The write may have failed during the wait for the host lock,
		 * or the connection gone, either of which hands the params back.
		 */
		sub = gatt_sub_find_params(conn, params);
		if (sub == NULL) {
			return -EINVAL;
		}

		atomic_clear_bit(params->flags, BT_GATT_SUBSCRIBE_FLAG_WRITE_PENDING);
	}

	/* Check if there still remains any other subscription */
	SYS_SLIST_FOR_EACH_CONTAINER(&sub->list, tmp, node) {
		if (tmp != params && tmp->value_handle == params->value_handle) {
			has_subscription = true;
		}
	}

	if (!has_subscription) {
		int err;

		err = gatt_unsub_ccc(conn, params);
		if (err == -EALREADY) {
			has_subscription = true;
		} else if (err != 0) {
			return err;
		} else {
			params->value = 0x0000;
		}

		/* A clear during the waits can move the params to another slot */
		sub = gatt_sub_find_params(conn, params);
	}

	sub_iter_skip(params);
	sys_slist_find_and_remove(&sub->list, &params->node);

	if (gatt_sub_is_empty(sub)) {
		gatt_sub_free(sub);
	}

	*completed = has_subscription;

	return 0;
}

int bt_gatt_unsubscribe(struct bt_conn *conn,
			struct bt_gatt_subscribe_params *params)
{
	bool completed = false;
	int err;

	/* The RX workqueue uses the subscriptions without a lock: stay cooperative */
	k_sched_lock();
	err = gatt_unsubscribe(conn, params, &completed);
	k_sched_unlock();

	if (completed) {
		/* Notify with NULL data to complete unsubscribe */
		params->notify(conn, params, NULL, 0);
	}

	return err;
}

void bt_gatt_cancel(struct bt_conn *conn, void *params)
{
	gatt_cancel(conn, params, true);
}

#if defined(CONFIG_BT_GATT_AUTO_RESUBSCRIBE)
static void gatt_resub_ccc_rsp(struct bt_conn *conn, int err,
			       const void *pdu, uint16_t length,
			       void *user_data)
{
	LOG_DBG("err %d", err);

	if (err == -ECONNRESET) {
		/* The resubscriptions are implicit, thus in the case of ACL
		 * disconnection during the CCC value ATT Write, there is no
		 * need to notify the application.
		 */
		return;
	}

	gatt_write_ccc_rsp(conn, err, pdu, length, user_data);
}

/* ATT teardown or an unsubscription may have handed the params back during the
 * waits. The state of the connection does not tell: an ATT timeout does that
 * before disconnecting.
 */
static int gatt_sub_linked_revalidate(struct bt_conn *conn, void *params)
{
	return (gatt_sub_find_params(conn, params) != NULL) ? 0 : -EINVAL;
}

static int gatt_resub_ccc(struct bt_conn *conn,
			  struct bt_gatt_subscribe_params *params)
{
	return gatt_write_ccc(conn, params, gatt_resub_ccc_rsp, gatt_sub_linked_revalidate);
}

static void add_subscriptions(struct bt_conn *conn)
{
	struct gatt_sub *sub;
	struct bt_gatt_subscribe_params *params;

	if (!gatt_conn_bonded(conn)) {
		return;
	}

	sub = gatt_sub_find(conn);
	if (!sub) {
		return;
	}

	/* Lookup existing subscriptions */
	for (params = SYS_SLIST_PEEK_HEAD_CONTAINER(&sub->list, params, node); params != NULL;
	     params = sub_iter_next) {
		sub_iter_next = SYS_SLIST_PEEK_NEXT_CONTAINER(params, node);

		if (!atomic_test_bit(params->flags,
				     BT_GATT_SUBSCRIBE_FLAG_SENT) &&
		    !atomic_test_bit(params->flags,
				     BT_GATT_SUBSCRIBE_FLAG_NO_RESUB)) {
			int err;

			/* Force write to CCC to workaround devices that don't
			 * track it properly.
			 */
			err = gatt_resub_ccc(conn, params);
			if (err < 0) {
				LOG_WRN("conn %p params %p resub failed (err %d)",
					(void *)conn, params, err);
			}
		}
	}
}
#endif	/* CONFIG_BT_GATT_AUTO_RESUBSCRIBE */

#if defined(CONFIG_BT_GATT_AUTO_UPDATE_MTU)
static void gatt_exchange_mtu_func(struct bt_conn *conn, uint8_t err,
				   struct bt_gatt_exchange_params *params)
{
	if (err) {
		LOG_WRN("conn %p err 0x%02x", conn, err);
	}
}

static struct bt_gatt_exchange_params gatt_exchange_params = {
	.func = gatt_exchange_mtu_func,
};
#endif /* CONFIG_BT_GATT_AUTO_UPDATE_MTU */
#endif /* CONFIG_BT_GATT_CLIENT */

#if defined(CONFIG_BT_SETTINGS_CCC_STORE_MAX)
#define CCC_STORE_MAX CONFIG_BT_SETTINGS_CCC_STORE_MAX
#else /* defined(CONFIG_BT_SETTINGS_CCC_STORE_MAX) */
#define CCC_STORE_MAX 0
#endif /* defined(CONFIG_BT_SETTINGS_CCC_STORE_MAX) */

static struct bt_gatt_ccc_cfg *ccc_find_cfg(struct bt_gatt_ccc_managed_user_data *ccc,
					    const bt_addr_le_t *addr,
					    uint8_t id)
{
	for (size_t i = 0; i < ARRAY_SIZE(ccc->cfg); i++) {
		if (id == ccc->cfg[i].id &&
		    bt_addr_le_eq(&ccc->cfg[i].peer, addr)) {
			return &ccc->cfg[i];
		}
	}

	return NULL;
}

struct addr_with_id {
	const bt_addr_le_t *addr;
	uint8_t id;
};

struct ccc_load {
	struct addr_with_id addr_with_id;
	struct ccc_store *entry;
	size_t count;
};

static void ccc_clear(struct bt_gatt_ccc_managed_user_data *ccc,
		      const bt_addr_le_t *addr,
		      uint8_t id)
{
	struct bt_gatt_ccc_cfg *cfg;

	cfg = ccc_find_cfg(ccc, addr, id);
	if (!cfg) {
		LOG_DBG("Unable to clear CCC: cfg not found");
		return;
	}

	clear_ccc_cfg(cfg);
}

static uint8_t ccc_load(const struct bt_gatt_attr *attr, uint16_t handle,
			void *user_data)
{
	struct ccc_load *load = user_data;
	struct bt_gatt_ccc_managed_user_data *ccc;
	struct bt_gatt_ccc_cfg *cfg;

	if (!is_host_managed_ccc(attr)) {
		return BT_GATT_ITER_CONTINUE;
	}

	ccc = attr->user_data;

	/* Clear if value was invalidated */
	if (!load->entry) {
		ccc_clear(ccc, load->addr_with_id.addr, load->addr_with_id.id);
		return BT_GATT_ITER_CONTINUE;
	} else if (!load->count) {
		return BT_GATT_ITER_STOP;
	}

	/* Skip if value is not for the given attribute */
	if (load->entry->handle != handle) {
		/* If attribute handle is bigger then it means
		 * the attribute no longer exists and cannot
		 * be restored.
		 */
		if (load->entry->handle < handle) {
			LOG_DBG("Unable to restore CCC: handle 0x%04x cannot be"
			       " found",  load->entry->handle);
			goto next;
		}
		return BT_GATT_ITER_CONTINUE;
	}

	LOG_DBG("Restoring CCC: handle 0x%04x value 0x%04x", load->entry->handle,
		load->entry->value);

	cfg = ccc_find_cfg(ccc, load->addr_with_id.addr, load->addr_with_id.id);
	if (!cfg) {
		cfg = ccc_find_cfg(ccc, BT_ADDR_LE_ANY, 0);
		if (!cfg) {
			LOG_DBG("Unable to restore CCC: no cfg left");
			goto next;
		}
		bt_addr_le_copy(&cfg->peer, load->addr_with_id.addr);
		cfg->id = load->addr_with_id.id;
	}

	cfg->value = load->entry->value;

next:
	load->entry++;
	load->count--;

	return load->count ? BT_GATT_ITER_CONTINUE : BT_GATT_ITER_STOP;
}

static int ccc_set(const char *name, size_t len_rd, settings_read_cb read_cb,
		   void *cb_arg)
{
	if (IS_ENABLED(CONFIG_BT_SETTINGS)) {
		struct ccc_store ccc_store[CCC_STORE_MAX];
		struct ccc_load load;
		bt_addr_le_t addr;
		ssize_t len;
		int err;
		const char *next;

		settings_name_next(name, &next);

		if (!name) {
			LOG_ERR("Insufficient number of arguments");
			return -EINVAL;
		} else if (!next) {
			load.addr_with_id.id = BT_ID_DEFAULT;
		} else {
			unsigned long next_id = strtoul(next, NULL, 10);

			if (next_id >= CONFIG_BT_ID_MAX) {
				LOG_ERR("Invalid local identity %lu", next_id);
				return -EINVAL;
			}

			load.addr_with_id.id = (uint8_t)next_id;
		}

		err = bt_settings_decode_key(name, &addr);
		if (err) {
			LOG_ERR("Unable to decode address %s", name);
			return -EINVAL;
		}

		load.addr_with_id.addr = &addr;

		if (len_rd) {
			len = read_cb(cb_arg, ccc_store, sizeof(ccc_store));

			if (len < 0) {
				LOG_ERR("Failed to decode value (err %zd)", len);
				return len;
			}

			load.entry = ccc_store;
			load.count = len / sizeof(*ccc_store);

			for (size_t i = 0; i < load.count; i++) {
				LOG_DBG("Read CCC: handle 0x%04x value 0x%04x", ccc_store[i].handle,
					ccc_store[i].value);
			}
		} else {
			load.entry = NULL;
			load.count = 0;
		}

		bt_gatt_foreach_attr(0x0001, 0xffff, ccc_load, &load);

		LOG_DBG("Restored CCC for id:%" PRIu8 " addr:%s", load.addr_with_id.id,
			bt_addr_le_str(load.addr_with_id.addr));
	}

	return 0;
}

#ifdef CONFIG_BT_SETTINGS
static int ccc_set_cb(const char *name, size_t len_rd, settings_read_cb read_cb,
		      void *cb_arg)
{
	if (IS_ENABLED(CONFIG_BT_SETTINGS_CCC_LAZY_LOADING)) {
		/* Only load CCCs on demand */
		return 0;
	}

	return ccc_set(name, len_rd, read_cb, cb_arg);
}

BT_SETTINGS_DEFINE(ccc, "ccc", ccc_set_cb, NULL);
#endif /* CONFIG_BT_SETTINGS */

static int ccc_set_direct(const char *key, size_t len, settings_read_cb read_cb,
			  void *cb_arg, void *param)
{
	if (IS_ENABLED(CONFIG_BT_SETTINGS)) {
		const char *name;

		LOG_DBG("key: %s", (const char *)param);

		/* Only "bt/ccc" settings should ever come here */
		if (!settings_name_steq((const char *)param, "bt/ccc", &name)) {
			LOG_ERR("Invalid key");
			return -EINVAL;
		}

		return ccc_set(name, len, read_cb, cb_arg);
	}
	return 0;
}

void bt_gatt_connected(struct bt_conn *conn)
{
	struct conn_data data;

	LOG_DBG("conn %p", conn);

	data.conn = conn;
	data.sec = BT_SECURITY_L1;
	data.encrypted = false;

	/* Load CCC settings from backend if bonded. The other connection of a
	 * dual-mode peer has loaded them already, and may have changed them.
	 */
	if (IS_ENABLED(CONFIG_BT_SETTINGS_CCC_LAZY_LOADING) && gatt_conn_bonded(conn) &&
	    !gatt_peer_other_conn(conn)) {
		char key[BT_SETTINGS_KEY_MAX];

		if (conn->id) {
			char id_str[4];

			u8_to_dec(id_str, sizeof(id_str), conn->id);
			bt_settings_encode_key(key, sizeof(key), "ccc", gatt_conn_dst(conn),
					       id_str);
		} else {
			bt_settings_encode_key(key, sizeof(key), "ccc", gatt_conn_dst(conn), NULL);
		}

		settings_load_subtree_direct(key, ccc_set_direct, (void *)key);
	}

	bt_gatt_foreach_attr(0x0001, 0xffff, update_ccc, &data);

	/* BLUETOOTH CORE SPECIFICATION Version 5.1 | Vol 3, Part C page 2192:
	 *
	 * 10.3.1.1 Handling of GATT indications and notifications
	 *
	 * A client “requests” a server to send indications and notifications
	 * by appropriately configuring the server via a Client Characteristic
	 * Configuration Descriptor. Since the configuration is persistent
	 * across a disconnection and reconnection, security requirements must
	 * be checked against the configuration upon a reconnection before
	 * sending indications or notifications. When a server reconnects to a
	 * client to send an indication or notification for which security is
	 * required, the server shall initiate or request encryption with the
	 * client prior to sending an indication or notification. If the client
	 * does not have an LTK indicating that the client has lost the bond,
	 * enabling encryption will fail.
	 */
	if (IS_ENABLED(CONFIG_BT_SMP) &&
	    (conn->role == BT_HCI_ROLE_CENTRAL ||
	     IS_ENABLED(CONFIG_BT_GATT_AUTO_SEC_REQ)) &&
	    bt_conn_get_security(conn) < data.sec) {
		int err = bt_conn_set_security(conn, data.sec);

		if (err) {
			LOG_WRN("Failed to set security for bonded peer (%d)", err);
		}
	}

#if defined(CONFIG_BT_GATT_AUTO_UPDATE_MTU)
	if (bt_conn_is_le(conn)) {
		int err;

		err = bt_gatt_exchange_mtu(conn, &gatt_exchange_params);
		if (err != 0) {
			LOG_WRN("MTU Exchange failed (err %d)", err);
		}
	}
#endif /* CONFIG_BT_GATT_AUTO_UPDATE_MTU */

	/* The ATT bearer over BR/EDR connects on an encrypted link only, so the
	 * encryption change was before the bearer could be used (resubscription,
	 * Service Changed for a change-unaware peer), or there was none at all.
	 */
	if (IS_ENABLED(CONFIG_BT_ATT_BR) && bt_conn_is_br(conn)) {
		bt_gatt_encrypt_change(conn);
	}
}

void bt_gatt_att_max_mtu_changed(struct bt_conn *conn, uint16_t tx, uint16_t rx)
{
	struct bt_gatt_cb *cb, *tmp;

	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&callback_list, cb, tmp, node) {
		if (cb->att_mtu_updated) {
			cb->att_mtu_updated(conn, tx, rx);
		}
	}
}

void bt_gatt_execute_write_ended(struct bt_conn *conn,
				 enum bt_gatt_execute_write_outcome outcome, uint8_t att_err)
{
	struct bt_gatt_cb *cb, *tmp;

	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&callback_list, cb, tmp, node) {
		if (cb->execute_write_ended != NULL) {
			cb->execute_write_ended(conn, outcome, att_err);
		}
	}
}

/* Central Address Resolution characteristic value (Core 6.3, Vol 3, Part C,
 * 12.4).
 */
#define CENTRAL_ADDR_RES_SUPP 0x01

static uint8_t gatt_central_addr_res_rsp(struct bt_conn *conn, uint8_t err,
					 struct bt_gatt_read_params *params,
					 const void *data, uint16_t length)
{
	enum bt_le_addr_res_support support = BT_LE_ADDR_RES_SUPPORT_UNKNOWN;
	struct bt_keys *keys = bt_keys_find_addr(conn->id, &conn->le.dst);
	struct bt_conn_auth_info_cb *listener, *next;
	bool supported = false;
	bool known = false;

	if (err == 0 && data != NULL && length == sizeof(uint8_t)) {
		known = true;
		supported = (((const uint8_t *)data)[0] == CENTRAL_ADDR_RES_SUPP);
	} else if (err == BT_ATT_ERR_ATTRIBUTE_NOT_FOUND) {
		/* An absent characteristic means address resolution is not
		 * supported (Core 6.3, Vol 3, Part C, 12.4).
		 */
		known = true;
	}

	/* Any other error, or a malformed value, leaves the support unknown,
	 * to be read again on the next connection.
	 *
	 * A read started before re-pairing may finish during key distribution.
	 * Do not update or persist the working key record in that case.
	 */
	if (known && keys != NULL && keys->keys != 0U &&
	    conn->state == BT_CONN_CONNECTED &&
	    !bt_smp_pairing_in_progress(conn)) {
		keys->flags |= BT_KEYS_CENTRAL_ADDR_RES_KNOWN;
		if (supported) {
			keys->flags |= BT_KEYS_CENTRAL_ADDR_RES_SUPPORT;
		}

		LOG_DBG("Peer %sable to resolve the target address of directed advertising",
			supported ? "" : "un");

		bt_keys_store(keys);

		support = supported ? BT_LE_ADDR_RES_SUPPORT_YES : BT_LE_ADDR_RES_SUPPORT_NO;
	}

	params->func = NULL;

	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&bt_auth_info_cbs, listener, next, node) {
		if (listener->addr_res_support_read != NULL) {
			listener->addr_res_support_read(conn, support);
		}
	}

	return BT_GATT_ITER_STOP;
}

static void gatt_read_central_addr_res(struct bt_conn *conn)
{
	static struct bt_gatt_read_params central_addr_res_params[CONFIG_BT_MAX_CONN];
	struct bt_gatt_read_params *params = &central_addr_res_params[bt_conn_index(conn)];
	struct bt_keys *keys;
	int err;

	if (!IS_ENABLED(CONFIG_BT_GATT_AUTO_READ_CENTRAL_ADDR_RES)) {
		return;
	}

	/* The characteristic and the check are LE-specific, and the address
	 * lookups below use the LE part of the connection object.
	 */
	if (conn->type != BT_CONN_TYPE_LE) {
		return;
	}

	if (conn->role != BT_HCI_ROLE_PERIPHERAL) {
		return;
	}

	if (!bt_le_bond_exists(conn->id, &conn->le.dst)) {
		return;
	}

	keys = bt_keys_find_addr(conn->id, &conn->le.dst);
	if (keys == NULL || (keys->flags & BT_KEYS_CENTRAL_ADDR_RES_KNOWN) != 0) {
		return;
	}

	if (params->func != NULL) {
		/* Read already in progress */
		return;
	}

	*params = (struct bt_gatt_read_params){
		.func = gatt_central_addr_res_rsp,
		.by_uuid.uuid = BT_UUID_CENTRAL_ADDR_RES,
		.by_uuid.start_handle = BT_ATT_FIRST_ATTRIBUTE_HANDLE,
		.by_uuid.end_handle = BT_ATT_LAST_ATTRIBUTE_HANDLE,
	};

	err = bt_gatt_read(conn, params);
	if (err != 0) {
		LOG_WRN("Unable to read Central Address Resolution (err %d)", err);
		params->func = NULL;
	}
}

static void central_addr_res_pairing_complete(struct bt_conn *conn, bool bonded)
{
	if (bonded) {
		gatt_read_central_addr_res(conn);
	}
}
void bt_gatt_encrypt_change(struct bt_conn *conn)
{
	struct conn_data data;

	LOG_DBG("conn %p", conn);

	/* A BR/EDR link is encrypted before the ATT bearer connects (Core v6.2
	 * Vol 3 Part G 5.1.2), this is called again from bt_gatt_connected().
	 */
	if (IS_ENABLED(CONFIG_BT_ATT_BR) && bt_conn_is_br(conn) &&
	    !bt_att_br_chan_connected(conn)) {
		return;
	}

	data.conn = conn;
	data.sec = BT_SECURITY_L1;
	data.encrypted = bt_conn_get_security(conn) >= BT_SECURITY_L2;

#if defined(CONFIG_BT_GATT_AUTO_RESUBSCRIBE)
	add_subscriptions(conn);
#endif	/* CONFIG_BT_GATT_AUTO_RESUBSCRIBE */

	/* Covers bonds that were created before the support was tracked. During
	 * pairing the key record can still be under the peer's RPA, and a store
	 * there leaves a second record, so a bond created by the pairing is read
	 * from central_addr_res_pairing_complete() instead.
	 */
	if (IS_ENABLED(CONFIG_BT_GATT_AUTO_READ_CENTRAL_ADDR_RES) &&
	    !bt_smp_pairing_in_progress(conn)) {
		gatt_read_central_addr_res(conn);
	}

	/* This also sends the full range to a change-unaware peer with no range
	 * saved, on this connection only
	 */
	bt_gatt_foreach_attr(0x0001, 0xffff, update_ccc, &data);
}

bool bt_gatt_change_aware(struct bt_conn *conn, bool req)
{
#if defined(CONFIG_BT_GATT_CACHING)
	struct gatt_cf_cfg *cfg;

	cfg = find_cf_cfg(conn);
	if (!cfg || !CF_ROBUST_CACHING(cfg)) {
		return true;
	}

	if (atomic_test_bit(cfg->flags, CF_CHANGE_AWARE)) {
		return true;
	}

	/* BLUETOOTH CORE SPECIFICATION Version 5.1 | Vol 3, Part G page 2350:
	 * If a change-unaware client sends an ATT command, the server shall
	 * ignore it.
	 */
	if (!req) {
		return false;
	}

	/* BLUETOOTH CORE SPECIFICATION Version 5.3 | Vol 3, Part G page 1475:
	 * 2.5.2.1 Robust Caching
	 * A change-unaware connected client becomes change-aware when it reads
	 * the Database Hash characteristic and then the server receives another
	 * ATT request from the client.
	 */
	if (atomic_test_and_clear_bit(cfg->flags, CF_DB_HASH_READ)) {
		bt_att_clear_out_of_sync_sent(conn);
		set_change_aware(cfg, true);
		return true;
	}

	/* BLUETOOTH CORE SPECIFICATION Version 5.3 | Vol 3, Part G page 1476:
	 * 2.5.2.1 Robust Caching
	 * ... a change-unaware connected client using exactly one ATT bearer
	 * becomes change-aware when ...
	 * The server sends the client a response with the Error Code parameter
	 * set to Database Out Of Sync (0x12) and then the server receives
	 * another ATT request from the client.
	 */
	if (bt_att_fixed_chan_only(conn) && bt_att_out_of_sync_sent_on_fixed(conn)) {
		atomic_clear_bit(cfg->flags, CF_DB_HASH_READ);
		bt_att_clear_out_of_sync_sent(conn);
		set_change_aware(cfg, true);
		return true;
	}

	return false;
#else
	return true;
#endif
}

static struct gatt_cf_cfg *find_cf_cfg_by_addr(uint8_t id,
					       const bt_addr_le_t *addr)
{
	if (IS_ENABLED(CONFIG_BT_GATT_CACHING)) {
		int i;

		for (i = 0; i < ARRAY_SIZE(cf_cfg); i++) {
			if (id == cf_cfg[i].id &&
			    bt_addr_le_eq(addr, &cf_cfg[i].peer)) {
				return &cf_cfg[i];
			}
		}
	}

	return NULL;
}

#if defined(CONFIG_BT_SETTINGS)

struct ccc_save {
	struct addr_with_id addr_with_id;
	struct ccc_store store[CCC_STORE_MAX];
	size_t count;
};

static uint8_t ccc_save(const struct bt_gatt_attr *attr, uint16_t handle,
			void *user_data)
{
	struct ccc_save *save = user_data;
	struct bt_gatt_ccc_managed_user_data *ccc;
	struct bt_gatt_ccc_cfg *cfg;

	if (!is_host_managed_ccc(attr)) {
		return BT_GATT_ITER_CONTINUE;
	}

	ccc = attr->user_data;

	/* Check if there is a cfg for the peer */
	cfg = ccc_find_cfg(ccc, save->addr_with_id.addr, save->addr_with_id.id);
	if (!cfg) {
		return BT_GATT_ITER_CONTINUE;
	}

	LOG_DBG("Storing CCCs handle 0x%04x value 0x%04x", handle, cfg->value);

	if (save->count >= CCC_STORE_MAX) {
		LOG_ERR("Too many Client Characteristic Configuration. "
				"See CONFIG_BT_SETTINGS_CCC_STORE_MAX\n");
		return BT_GATT_ITER_STOP;
	}

	save->store[save->count].handle = handle;
	save->store[save->count].value = cfg->value;
	save->count++;

	return BT_GATT_ITER_CONTINUE;
}

static int gatt_store_ccc(uint8_t id, const bt_addr_le_t *addr)
{
	struct ccc_save save;
	size_t len;
	char *str;
	int err;

	save.addr_with_id.addr = addr;
	save.addr_with_id.id = id;
	save.count = 0;

	bt_gatt_foreach_attr(0x0001, 0xffff, ccc_save, &save);

	if (save.count) {
		str = (char *)save.store;
		len = save.count * sizeof(*save.store);
	} else {
		/* No entries to encode, just clear */
		str = NULL;
		len = 0;
	}

	err = bt_settings_store_ccc(id, addr, str, len);
	if (err) {
		LOG_ERR("Failed to store CCCs (err %d)", err);
		return err;
	}

	LOG_DBG("Stored CCCs for %s", bt_addr_le_str(addr));
	if (len) {
		for (size_t i = 0; i < save.count; i++) {
			LOG_DBG("  CCC: handle 0x%04x value 0x%04x", save.store[i].handle,
				save.store[i].value);
		}
	} else {
		LOG_DBG("  CCC: NULL");
	}

	return 0;
}

#if defined(CONFIG_BT_GATT_SERVICE_CHANGED)
static int sc_set(const char *name, size_t len_rd, settings_read_cb read_cb,
		  void *cb_arg)
{
	struct gatt_sc_cfg *cfg;
	uint8_t id;
	bt_addr_le_t addr;
	ssize_t len;
	int err;
	const char *next;

	if (!name) {
		LOG_ERR("Insufficient number of arguments");
		return -EINVAL;
	}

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

	cfg = find_sc_cfg(id, &addr);
	if (!cfg && len_rd) {
		/* Find and initialize a free sc_cfg entry */
		cfg = find_sc_cfg(BT_ID_DEFAULT, BT_ADDR_LE_ANY);
		if (!cfg) {
			LOG_ERR("Unable to restore SC: no cfg left");
			return -ENOMEM;
		}

		cfg->id = id;
		bt_addr_le_copy(&cfg->peer, &addr);
	}

	if (len_rd) {
		len = read_cb(cb_arg, &cfg->data, sizeof(cfg->data));
		if (len < 0) {
			LOG_ERR("Failed to decode value (err %zd)", len);
			return len;
		}

		LOG_DBG("Read SC: len %zd", len);

		LOG_DBG("Restored SC for %s", bt_addr_le_str(&addr));
	} else if (cfg) {
		/* Clear configuration */
		memset(cfg, 0, sizeof(*cfg));

		LOG_DBG("Removed SC for %s", bt_addr_le_str(&addr));
	}

	return 0;
}

static int sc_commit(void)
{
	atomic_set_bit(gatt_sc.flags, SC_LOAD);

	/* The bonds are loaded only once the host is ready, see bt_enable() */
	if (bt_is_ready()) {
		atomic_clear_bit(gatt_sc.flags, SC_WAIT_SETTINGS);
	}

	if (atomic_test_bit(gatt_sc.flags, SC_RANGE_CHANGED) && sc_can_send()) {
		/* Schedule SC indication since the range has changed */
		sc_work_submit(SC_TIMEOUT);
	}

	return 0;
}

BT_SETTINGS_DEFINE(sc, "sc", sc_set, sc_commit);
#endif /* CONFIG_BT_GATT_SERVICE_CHANGED */

#if defined(CONFIG_BT_GATT_CACHING)
static int cf_set(const char *name, size_t len_rd, settings_read_cb read_cb,
		  void *cb_arg)
{
	struct gatt_cf_cfg *cfg;
	bt_addr_le_t addr;
	const char *next;
	bool is_reload;
	ssize_t len;
	int err;
	uint8_t id;

	if (!name) {
		LOG_ERR("Insufficient number of arguments");
		return -EINVAL;
	}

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

	cfg = find_cf_cfg_by_addr(id, &addr);

	/* On a later load, the change-aware state the host holds for a peer is
	 * current: the stored one can lag behind it, for example until the work
	 * item (db_hash.work) stores it after a database change.
	 */
	is_reload = (cfg != NULL) && atomic_test_bit(gatt_sc.flags, DB_HASH_LOAD_PROC);

	if (!cfg) {
		cfg = find_cf_cfg(NULL);
		if (!cfg) {
			LOG_ERR("Unable to restore CF: no cfg left");
			return -ENOMEM;
		}

		cfg->id = id;
		bt_addr_le_copy(&cfg->peer, &addr);
	}

	if (len_rd) {
		char dst[CF_NUM_BYTES + CF_FLAGS_STORE_LEN];

		len = read_cb(cb_arg, dst, sizeof(dst));
		if (len < 0) {
			LOG_ERR("Failed to decode value (err %zd)", len);
			return len;
		}

		memcpy(cfg->data, dst, sizeof(cfg->data));
		LOG_DBG("Read CF: len %zd", len);

		if (len != sizeof(dst)) {
			LOG_WRN("Change-aware status not found in settings, "
				"defaulting peer status to change-unaware");
			set_change_aware(cfg, false);
		} else {
			/* change-aware byte is present in NVS */
			uint8_t change_aware = dst[sizeof(cfg->data)];

			if (change_aware & ~BIT(CF_CHANGE_AWARE)) {
				LOG_WRN("Read back bad change-aware value: 0x%x, "
					"defaulting peer status to change-unaware",
					change_aware);
				set_change_aware(cfg, false);
			} else if (!is_reload) {
				set_change_aware_no_store(cfg, change_aware);
			} else {
				/* The state in RAM is current */
			}
		}
	} else {
		clear_cf_cfg(cfg);
	}

	LOG_DBG("Restored CF for %s", bt_addr_le_str(&addr));

	return 0;
}

BT_SETTINGS_DEFINE(cf, "cf", cf_set, NULL);

static int db_hash_set(const char *name, size_t len_rd,
		       settings_read_cb read_cb, void *cb_arg)
{
	ssize_t len;

	len = read_cb(cb_arg, db_hash.stored_hash, sizeof(db_hash.stored_hash));
	if (len < 0) {
		LOG_ERR("Failed to decode value (err %zd)", len);
		return len;
	}

	LOG_HEXDUMP_DBG(db_hash.stored_hash, sizeof(db_hash.stored_hash), "Stored Hash: ");

	return 0;
}

static int db_hash_commit(void)
{
	/* Before GATT is initialized the database walk does not see the static
	 * services yet. The "bt/" settings are loaded again after bt_enable(),
	 * see commit_settings().
	 */
	if (!atomic_test_bit(gatt_flags, GATT_INITIALIZED)) {
		return 0;
	}

	/* The stored hash was compared on an earlier load. Storing a hash that
	 * changed since then is left to the work item (db_hash.work) that the
	 * change scheduled, as on the first load.
	 */
	if (atomic_test_bit(gatt_sc.flags, DB_HASH_LOAD_PROC)) {
		return 0;
	}

	atomic_set_bit(gatt_sc.flags, DB_HASH_LOAD);

	/* Calculate the hash and compare it against the value loaded from
	 * flash. Do it from the current context to avoid any potential race
	 * conditions.
	 */
	do_db_hash();

	return 0;
}

BT_SETTINGS_DEFINE(hash, "hash", db_hash_set, db_hash_commit);
#endif /*CONFIG_BT_GATT_CACHING */
#endif /* CONFIG_BT_SETTINGS */

static uint8_t remove_peer_from_attr(const struct bt_gatt_attr *attr,
				     uint16_t handle, void *user_data)
{
	const struct addr_with_id *addr_with_id = user_data;
	struct bt_gatt_ccc_managed_user_data *ccc;
	struct bt_gatt_ccc_cfg *cfg;

	if (!is_host_managed_ccc(attr)) {
		return BT_GATT_ITER_CONTINUE;
	}

	ccc = attr->user_data;

	/* Check if there is a cfg for the peer */
	cfg = ccc_find_cfg(ccc, addr_with_id->addr, addr_with_id->id);
	if (cfg) {
		memset(cfg, 0, sizeof(*cfg));
	}

	return BT_GATT_ITER_CONTINUE;
}

static int bt_gatt_clear_ccc(uint8_t id, const bt_addr_le_t *addr)
{
	struct addr_with_id addr_with_id = {
		.addr = addr,
		.id = id,
	};

	bt_gatt_foreach_attr(0x0001, 0xffff, remove_peer_from_attr,
			     &addr_with_id);

	if (IS_ENABLED(CONFIG_BT_SETTINGS)) {
		return bt_settings_delete_ccc(id, addr);
	}

	return 0;
}

static int bt_gatt_clear_cf(uint8_t id, const bt_addr_le_t *addr)
{
	struct gatt_cf_cfg *cfg;

	cfg = find_cf_cfg_by_addr(id, addr);
	if (cfg) {
		clear_cf_cfg(cfg);
	}

	if (IS_ENABLED(CONFIG_BT_SETTINGS)) {
		return bt_settings_delete_cf(id, addr);
	}

	return 0;

}


static struct gatt_sub *find_gatt_sub(uint8_t id, const bt_addr_le_t *addr)
{
	for (int i = 0; i < ARRAY_SIZE(subscriptions); i++) {
		struct gatt_sub *sub = &subscriptions[i];

		if (id == sub->id &&
		    bt_addr_le_eq(addr, &sub->peer)) {
			return sub;
		}
	}

	return NULL;
}

static void bt_gatt_clear_subscriptions(uint8_t id, const bt_addr_le_t *addr)
{
	struct bt_gatt_subscribe_params *params;
	struct bt_conn *conn;
	struct gatt_sub *sub;
	sys_snode_t *node;
	sys_slist_t list;

	/* The RX workqueue uses the subscriptions without a lock: stay cooperative */
	k_sched_lock();

	sub = find_gatt_sub(id, addr);
	if (!sub) {
		k_sched_unlock();
		return;
	}

	SYS_SLIST_FOR_EACH_CONTAINER(&sub->list, params, node) {
		sub_iter_skip(params);
		params->value = 0U;
	}

	/* The callbacks may subscribe again, and block */
	sys_slist_init(&list);
	sys_slist_merge_slist(&list, &sub->list);
	gatt_sub_remove(NULL, sub, NULL, NULL);

	k_sched_unlock();

	conn = bt_conn_lookup_addr_le(id, addr);

	for (node = sys_slist_get(&list); node != NULL; node = sys_slist_get(&list)) {
		params = CONTAINER_OF(node, struct bt_gatt_subscribe_params, node);

		if (atomic_test_and_clear_bit(params->flags,
					      BT_GATT_SUBSCRIBE_FLAG_WRITE_PENDING)) {
			/* On a connection that stays up, a security error would have the pending
			 * write encoded from the params again
			 */
			if (conn != NULL && conn->state == BT_CONN_CONNECTED) {
				gatt_cancel(conn, params, false);
			}
		}

		params->notify(NULL, params, NULL, 0);
	}

	if (conn != NULL) {
		bt_conn_unref(conn);
	}
}

void bt_gatt_le_bond_deleted(uint8_t id, const bt_addr_le_t *addr)
{
#if defined(CONFIG_BT_ATT_BR)
	/* The BR/EDR bond of a dual-mode peer uses the same state */
	if (gatt_br_bond_exists(id, addr)) {
		return;
	}
#endif /* CONFIG_BT_ATT_BR */

	(void)bt_gatt_clear(id, addr);
}

int bt_gatt_clear(uint8_t id, const bt_addr_le_t *addr)
{
	int err;

	err = bt_gatt_clear_ccc(id, addr);
	if (err < 0) {
		return err;
	}

	if (IS_ENABLED(CONFIG_BT_GATT_SERVICE_CHANGED)) {
		err = bt_gatt_clear_sc(id, addr);
		if (err < 0) {
			return err;
		}
	}

	if (IS_ENABLED(CONFIG_BT_GATT_CACHING)) {
		err = bt_gatt_clear_cf(id, addr);
		if (err < 0) {
			return err;
		}
	}

	if (IS_ENABLED(CONFIG_BT_GATT_CLIENT)) {
		bt_gatt_clear_subscriptions(id, addr);
	}

	return 0;
}

void bt_gatt_disconnected(struct bt_conn *conn)
{
	LOG_DBG("conn %p", conn);

#if defined(CONFIG_BT_GATT_CACHING)
	/* ATT completes every queued indication before this */
	__ASSERT(sc_conn[bt_conn_index(conn)].count == 0U,
		 "Service Changed indications not completed");
#endif /* CONFIG_BT_GATT_CACHING */

	bt_gatt_foreach_attr(0x0001, 0xffff, disconnected_cb, conn);

#if defined(CONFIG_BT_GATT_NOTIFY_MULTIPLE)
	/* Clear pending notifications */
	cleanup_notify(conn);
#endif /* CONFIG_BT_GATT_NOTIFY_MULTIPLE */

	if (IS_ENABLED(CONFIG_BT_SETTINGS)) {
		gatt_store_ccc_cf(conn->id, gatt_conn_dst(conn));
	}

	/* Make sure to clear the CCC entry when using lazy loading, unless the
	 * other connection of a dual-mode peer still uses it
	 */
	if (IS_ENABLED(CONFIG_BT_SETTINGS_CCC_LAZY_LOADING) && gatt_conn_bonded(conn) &&
	    !gatt_peer_other_conn(conn)) {
		struct addr_with_id addr_with_id = {
			.addr = gatt_conn_dst(conn),
			.id = conn->id,
		};
		bt_gatt_foreach_attr(0x0001, 0xffff,
				     remove_peer_from_attr,
				     &addr_with_id);
	}

	/* The subscriptions and the Client Features are keyed by the peer as
	 * well, so the other connection of a dual-mode peer keeps them
	 */
	if (gatt_peer_other_conn(conn)) {
		return;
	}

#if defined(CONFIG_BT_GATT_CLIENT)
	remove_subscriptions(conn);
#endif /* CONFIG_BT_GATT_CLIENT */

#if defined(CONFIG_BT_GATT_CACHING)
	remove_cf_cfg(conn);
#endif
}

void bt_gatt_req_set_mtu(struct bt_att_req *req, uint16_t mtu)
{
	IF_ENABLED(CONFIG_BT_GATT_CLIENT, ({
		if (req->func == gatt_read_rsp) {
			struct bt_gatt_read_params *params = req->user_data;

			__ASSERT_NO_MSG(params);
			params->_att_mtu = mtu;
			return;
		}
	}));

	/* Otherwise: This request type does not have an `_att_mtu`
	 * params field or any other method to get this value, so we can
	 * just drop it here. Feel free to add this capability to other
	 * request types if needed.
	 */
}

/* Descriptor of application-specific authorization callbacks that are used
 * with the CONFIG_BT_GATT_AUTHORIZATION_CUSTOM Kconfig enabled.
 */
static const struct bt_gatt_authorization_cb *authorization_cb;

bool bt_gatt_attr_read_authorize(struct bt_conn *conn, const struct bt_gatt_attr *attr)
{
	if (!IS_ENABLED(CONFIG_BT_GATT_AUTHORIZATION_CUSTOM)) {
		return true;
	}

	if (!authorization_cb || !authorization_cb->read_authorize) {
		return true;
	}

	return authorization_cb->read_authorize(conn, attr);
}

bool bt_gatt_attr_write_authorize(struct bt_conn *conn, const struct bt_gatt_attr *attr)
{
	if (!IS_ENABLED(CONFIG_BT_GATT_AUTHORIZATION_CUSTOM)) {
		return true;
	}

	if (!authorization_cb || !authorization_cb->write_authorize) {
		return true;
	}

	return authorization_cb->write_authorize(conn, attr);
}

int bt_gatt_authorization_cb_register(const struct bt_gatt_authorization_cb *cb)
{
	if (!IS_ENABLED(CONFIG_BT_GATT_AUTHORIZATION_CUSTOM)) {
		return -ENOSYS;
	}

	if (!cb) {
		authorization_cb = NULL;
		return 0;
	}

	if (authorization_cb) {
		return -EALREADY;
	}

	authorization_cb = cb;

	return 0;
}
