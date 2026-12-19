/*  Bluetooth Scan Delegator */

/*
 * Copyright (c) 2019 Bose Corporation
 * Copyright (c) 2021-2023 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/types.h>

#include <zephyr/autoconf.h>
#include <zephyr/bluetooth/addr.h>
#include <zephyr/bluetooth/att.h>
#include <zephyr/bluetooth/audio/audio.h>
#include <zephyr/bluetooth/audio/bap.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gap.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/hci_types.h>
#include <zephyr/bluetooth/iso.h>
#include <zephyr/bluetooth/l2cap.h>
#include <zephyr/bluetooth/buf.h>
#include <zephyr/bluetooth/uuid.h>
#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net_buf.h>
#include <zephyr/settings/settings.h>
#include <zephyr/sys/__assert.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>
#include <zephyr/sys/util_macro.h>
#include <zephyr/toolchain.h>

LOG_MODULE_REGISTER(bt_bap_scan_delegator, CONFIG_BT_BAP_SCAN_DELEGATOR_LOG_LEVEL);

#if !defined(CONFIG_ARCH_POSIX) && defined(CONFIG_BT_BAP_SCAN_DELEGATOR_LOG_LEVEL_DBG) &&          \
	defined(CONFIG_LOG) && !defined(CONFIG_LOG_MODE_DEFERRED)
#warning Logging when non-deferred log mode is selected is not fully supported. \
	 Use the CONFIG_LOG_MODE_DEFERRED Kconfig option when this feature is enabled.
#endif

#include "common/bt_str.h"

#include "audio_internal.h"
#include "bap_internal.h"
#include "common/bt_settings_commit.h"

#define PAST_TIMEOUT              K_SECONDS(10)

#define SCAN_DELEGATOR_BUF_SEM_TIMEOUT K_MSEC(CONFIG_BT_BAP_SCAN_DELEGATOR_BUF_TIMEOUT)
NET_BUF_SIMPLE_DEFINE_STATIC(read_buf, BT_ATT_MAX_ATTRIBUTE_LEN);

struct bass_recv_state_flags {
	bool updated: 1;
};

struct bass_client {
	bt_addr_le_t addr;
	uint8_t id;

	struct bass_recv_state_flags flags;
};

struct bass_recv_state_internal {
	const struct bt_gatt_attr *attr;

	/* `active` determines whether the `state` field and related values related to
	 * that are valid, but not the mutex, clients or notify_work
	 */
	bool active;
	uint8_t index;
	/* Determines whether the remote has requested a PA sync request and app has accepted */
	bool pa_sync_requested;
	struct bt_bap_scan_delegator_recv_state state;
	uint8_t broadcast_code[BT_ISO_BROADCAST_CODE_SIZE];

	/** Requested BIS sync bitfield for each subgroup */
	uint32_t requested_bis_sync[CONFIG_BT_BAP_BASS_MAX_SUBGROUPS];

	/* Mutex (reentrant Locking) ensure multiple threads to safely access receive state data */
	struct k_mutex mutex;
	struct bass_client clients[CONFIG_BT_MAX_PAIRED];

	struct k_work_delayable notify_work;
};

struct bt_bap_scan_delegator_inst {
	uint8_t next_src_id;
	struct bass_recv_state_internal recv_states
		[CONFIG_BT_BAP_SCAN_DELEGATOR_RECV_STATE_COUNT];
};

enum scan_delegator_flag {
	SCAN_DELEGATOR_FLAG_REGISTERED,
	SCAN_DELEGATOR_FLAG_UNREGISTERING,

	SCAN_DELEGATOR_FLAG_NUM,
};

static ATOMIC_DEFINE(scan_delegator_flags, SCAN_DELEGATOR_FLAG_NUM);

static struct bt_bap_scan_delegator_inst scan_delegator;
static struct bt_bap_scan_delegator_cb *scan_delegator_cbs;

static void set_receive_state_changed(struct bass_recv_state_internal *internal_state)
{
	bool schedule_work = false;

	ARRAY_FOR_EACH_PTR(internal_state->clients, client) {
		/* Check for `BT_ADDR_LE_NONE` to determine if the client has been initialized */
		if (!bt_addr_le_eq(&client->addr, BT_ADDR_LE_NONE)) {
			struct bt_conn *conn;

			client->flags.updated = true;

			if (schedule_work) {
				continue;
			}

			/* Only schedule work if there is a connected device that is
			 * subscribed to changes
			 */

			conn = bt_conn_lookup_addr_le(client->id, &client->addr);
			if (conn != NULL) {
				struct bt_conn_info conn_info;
				__maybe_unused int err;

				err = bt_conn_get_info(conn, &conn_info);
				__ASSERT_NO_MSG(err == 0);

				if (conn_info.state == BT_CONN_STATE_CONNECTED &&
				    bt_gatt_is_subscribed(conn, internal_state->attr,
							  BT_GATT_CCC_NOTIFY)) {
					schedule_work = true;
				}

				bt_conn_unref(conn);
			}
		}
	}

	if (schedule_work) {
		__maybe_unused int err;

		/* We may schedule the same work multiple times, but that is OK as scheduling the
		 * same work multiple times is a no-op
		 */
		err = k_work_schedule(&internal_state->notify_work, K_NO_WAIT);
		__ASSERT(err >= 0, "Failed to schedule work: %d", err);
	}
}

/**
 * @brief Returns whether a value's bits is a subset of another value's bits
 *
 * @param a The subset to check
 * @param b The bits to check against
 *
 * @return True if @p a is a bitwise subset of @p b
 */
static bool bits_subset_of(uint32_t a, uint32_t b)
{
	return (((a) & (~(b))) == 0);
}

static bool bis_syncs_unique_or_no_pref(uint32_t requested_bis_syncs,
					uint32_t aggregated_bis_syncs)
{
	if (requested_bis_syncs == 0U || aggregated_bis_syncs == 0U) {
		return true;
	}

	if (requested_bis_syncs == BT_BAP_BIS_SYNC_NO_PREF &&
	    aggregated_bis_syncs == BT_BAP_BIS_SYNC_NO_PREF) {
		return true;
	}

	return (requested_bis_syncs & aggregated_bis_syncs) == 0U;
}

static bool valid_bis_sync_request(uint32_t requested_bis_syncs, uint32_t aggregated_bis_syncs)
{
	/* Verify that the request BIS sync indexes are unique or no preference */
	if (!bis_syncs_unique_or_no_pref(requested_bis_syncs, aggregated_bis_syncs)) {
		LOG_DBG("Duplicate BIS index 0x%08x (aggregated 0x%08X)", requested_bis_syncs,
			aggregated_bis_syncs);
		return false;
	}

	if (requested_bis_syncs != BT_BAP_BIS_SYNC_NO_PREF &&
	    aggregated_bis_syncs == BT_BAP_BIS_SYNC_NO_PREF) {
		LOG_DBG("Invalid BIS index 0x%08X mixing BT_BAP_BIS_SYNC_NO_PREF and specific BIS",
			requested_bis_syncs);
		return false;
	}

	if (!valid_bis_syncs(requested_bis_syncs)) {
		LOG_DBG("Invalid BIS sync: 0x%08X", requested_bis_syncs);
		return false;
	}

	return true;
}

static void bt_debug_dump_recv_state(struct bass_recv_state_internal *internal_state)
{
	__maybe_unused int err;

	err = k_mutex_lock(&internal_state->mutex, SCAN_DELEGATOR_BUF_SEM_TIMEOUT);
	__ASSERT(err == 0, "Failed to lock mutex: %d", err);

	if (internal_state->active) {
		const struct bt_bap_scan_delegator_recv_state *state = &internal_state->state;
		const bool is_bad_code = state->encrypt_state == BT_BAP_BIG_ENC_STATE_BAD_CODE;

		LOG_DBG("Receive State[%d]: src ID %u, addr %s, adv_sid %u, broadcast_id 0x%06X, "
			"pa_sync_state %u, encrypt state %u%s%s, num_subgroups %u",
			internal_state->index, state->src_id, bt_addr_le_str(&state->addr),
			state->adv_sid, state->broadcast_id, state->pa_sync_state,
			state->encrypt_state, is_bad_code ? ", bad code" : "",
			is_bad_code ? bt_hex(state->bad_code, sizeof(state->bad_code)) : "",
			state->num_subgroups);

		for (uint8_t i = 0U; i < state->num_subgroups; i++) {
			const struct bt_bap_bass_subgroup *subgroup = &state->subgroups[i];

			LOG_DBG("\tSubgroup[%u]: BIS sync %u (requested %u), metadata_len %zu, "
				"metadata: %s",
				i, subgroup->bis_sync, internal_state->requested_bis_sync[i],
				subgroup->metadata_len,
				bt_hex(subgroup->metadata, subgroup->metadata_len));
		}
	} else {
		LOG_DBG("Inactive receive state");
	}

	err = k_mutex_unlock(&internal_state->mutex);
	__ASSERT(err == 0, "Failed to unlock mutex: %d", err);
}

static void net_buf_put_recv_state(const struct bass_recv_state_internal *internal_state)
{
	const struct bt_bap_scan_delegator_recv_state *state = &internal_state->state;

	net_buf_simple_reset(&read_buf);

	__ASSERT(internal_state, "NULL receive state");

	if (!internal_state->active) {
		/* Notify empty */

		return;
	}

	(void)net_buf_simple_add_u8(&read_buf, state->src_id);
	(void)net_buf_simple_add_u8(&read_buf, state->addr.type);
	(void)net_buf_simple_add_mem(&read_buf, &state->addr.a,
				     sizeof(state->addr.a));
	(void)net_buf_simple_add_u8(&read_buf, state->adv_sid);
	(void)net_buf_simple_add_le24(&read_buf, state->broadcast_id);
	(void)net_buf_simple_add_u8(&read_buf, state->pa_sync_state);
	(void)net_buf_simple_add_u8(&read_buf, state->encrypt_state);
	if (state->encrypt_state == BT_BAP_BIG_ENC_STATE_BAD_CODE) {
		(void)net_buf_simple_add_mem(&read_buf, &state->bad_code,
					     sizeof(state->bad_code));
	}
	(void)net_buf_simple_add_u8(&read_buf, state->num_subgroups);
	for (int i = 0; i < state->num_subgroups; i++) {
		const struct bt_bap_bass_subgroup *subgroup = &state->subgroups[i];

		(void)net_buf_simple_add_le32(&read_buf, subgroup->bis_sync);
		(void)net_buf_simple_add_u8(&read_buf, subgroup->metadata_len);
		(void)net_buf_simple_add_mem(&read_buf, subgroup->metadata,
					     subgroup->metadata_len);
	}
}

static void receive_state_updated(struct bt_conn *conn,
				  struct bass_recv_state_internal *internal_state)
{
	if (IS_ENABLED(CONFIG_BT_BAP_SCAN_DELEGATOR_LOG_LEVEL_DBG)) {
		bt_debug_dump_recv_state(internal_state);
	}

	if (scan_delegator_cbs != NULL && scan_delegator_cbs->recv_state_updated != NULL) {
		scan_delegator_cbs->recv_state_updated(conn, &internal_state->state);
	}
}

static void notify_work_handler(struct k_work *work)
{
	struct bass_recv_state_internal *internal_state = CONTAINER_OF(
		k_work_delayable_from_work(work), struct bass_recv_state_internal, notify_work);
	__maybe_unused int err;

	if (atomic_test_bit(scan_delegator_flags, SCAN_DELEGATOR_FLAG_UNREGISTERING) ||
	    !atomic_test_bit(scan_delegator_flags, SCAN_DELEGATOR_FLAG_REGISTERED)) {
		LOG_DBG("Skipping work handler due to service not active");
		return;
	}

	err = k_mutex_lock(&internal_state->mutex, SCAN_DELEGATOR_BUF_SEM_TIMEOUT);
	__ASSERT(err == 0, "Failed to lock mutex: %d", err);

	net_buf_put_recv_state(internal_state);

	ARRAY_FOR_EACH_PTR(internal_state->clients, client) {
		struct bt_conn_info conn_info;
		struct bt_conn *conn;

		if (!client->flags.updated) {
			continue;
		}

		__ASSERT(!bt_addr_le_eq(&client->addr, BT_ADDR_LE_NONE),
			 "Unexpected NONE address for state %p", internal_state);

		conn = bt_conn_lookup_addr_le(client->id, &client->addr);
		if (conn == NULL) {
			/* Not connected */
			continue;
		}

		err = bt_conn_get_info(conn, &conn_info);
		__ASSERT_NO_MSG(err == 0);

		if (conn_info.state == BT_CONN_STATE_CONNECTED &&
		    bt_gatt_is_subscribed(conn, internal_state->attr, BT_GATT_CCC_NOTIFY)) {
			const int max_ntf_size =
				bt_att_get_max_notify_size(conn, BT_ATT_CHAN_OPT_NONE);
			uint16_t ntf_size;

			if (max_ntf_size < 0) {
				__ASSERT(max_ntf_size != -EINVAL, "Unexpected -EINVAL");
				LOG_DBG("Failed to get max notification size: %d", max_ntf_size);
				bt_conn_unref(conn);
				continue;
			}

			ntf_size = MIN(max_ntf_size, read_buf.len);

			if (ntf_size < read_buf.len) {
				LOG_DBG("Sending truncated notification (%u/%u)", ntf_size,
					read_buf.len);
			}

			LOG_DBG("Sending bytes %u for %p", ntf_size, (void *)conn);
			err = bt_gatt_notify_uuid(conn, BT_UUID_BASS_RECV_STATE,
						  internal_state->attr, read_buf.data, ntf_size);
			if (err == 0) {
				client->flags.updated = false;
			} else {
				LOG_DBG("Could not notify receive state: %d", err);
				err = k_work_reschedule(&internal_state->notify_work,
							K_USEC(conn_info.le.interval_us));
				__ASSERT(err >= 0, "Failed to reschedule work: %d", err);
			}
		}

		bt_conn_unref(conn);
	}

	err = k_mutex_unlock(&internal_state->mutex);
	__ASSERT(err == 0, "Failed to unlock mutex: %d", err);
}

static void bis_sync_request_updated(struct bt_conn *conn,
				     const struct bass_recv_state_internal *internal_state)
{
	if (scan_delegator_cbs != NULL &&
	    scan_delegator_cbs->bis_sync_req != NULL) {
		scan_delegator_cbs->bis_sync_req(conn, &internal_state->state,
						 internal_state->requested_bis_sync);
	} else {
		LOG_WRN("bis_sync_req callback is missing");
	}
}

static struct bass_client *get_bass_client(struct bass_recv_state_internal *internal_state,
					   uint8_t id, const bt_addr_le_t *addr)
{
	ARRAY_FOR_EACH_PTR(internal_state->clients, client) {
		if (client->id == id && bt_addr_le_eq(&client->addr, addr)) {
			return client;
		}
	}

	return NULL;
}

static struct bass_client *get_bass_client_by_conn(struct bass_recv_state_internal *internal_state,
						   struct bt_conn *conn)
{
	struct bt_conn_info conn_info;
	__maybe_unused int err;

	err = bt_conn_get_info(conn, &conn_info);
	__ASSERT_NO_MSG(err == 0);

	return get_bass_client(internal_state, conn_info.id, conn_info.le.dst);
}

static void add_addr_to_client_list(struct bass_recv_state_internal *internal_state, uint8_t id,
				    const bt_addr_le_t *addr)
{
	__maybe_unused bool added = false;
	__maybe_unused int err;

	err = k_mutex_lock(&internal_state->mutex, SCAN_DELEGATOR_BUF_SEM_TIMEOUT);
	__ASSERT(err == 0, "Failed to lock mutex: %d", err);

	__ASSERT(get_bass_client(internal_state, id, addr) == NULL,
		 "Attempted to add duplicate address %s for state %p", bt_addr_le_str(addr),
		 internal_state);

	ARRAY_FOR_EACH_PTR(internal_state->clients, client) {
		if (bt_addr_le_eq(&client->addr, BT_ADDR_LE_NONE)) {
			bt_addr_le_copy(&client->addr, addr);
			client->id = id;
			added = true;

			LOG_DBG("Added addr %s to state %p", bt_addr_le_str(addr), internal_state);

			break;
		}
	}

	__ASSERT(added, "Could not add addr %s to client for state %p", bt_addr_le_str(addr),
		 internal_state);

	err = k_mutex_unlock(&internal_state->mutex);
	__ASSERT(err == 0, "Failed to unlock mutex: %d", err);
}

static void add_conn_to_client_list(const struct bt_conn *conn)
{
	struct bt_conn_info conn_info;
	__maybe_unused int err;

	err = bt_conn_get_info(conn, &conn_info);
	__ASSERT_NO_MSG(err == 0);

	ARRAY_FOR_EACH_PTR(scan_delegator.recv_states, internal_state) {
		add_addr_to_client_list(internal_state, conn_info.id, conn_info.le.dst);
	}
}

static void clear_bass_client(struct bass_client *client)
{
	bt_addr_le_copy(&client->addr, BT_ADDR_LE_NONE);
	client->id = 0x00U;
	client->flags = (struct bass_recv_state_flags){0};
}

static void rem_conn_from_client_list(const struct bt_conn *conn)
{
	struct bt_conn_info conn_info;
	__maybe_unused int err;

	err = bt_conn_get_info(conn, &conn_info);
	__ASSERT_NO_MSG(err == 0);

	ARRAY_FOR_EACH_PTR(scan_delegator.recv_states, internal_state) {
		struct bass_client *client;

		err = k_mutex_lock(&internal_state->mutex, SCAN_DELEGATOR_BUF_SEM_TIMEOUT);
		__ASSERT(err == 0, "Failed to lock mutex: %d", err);

		/* Client may be NULL if a device disconnects before security changed */
		client = get_bass_client(internal_state, conn_info.id, conn_info.le.dst);
		if (client != NULL) {
			clear_bass_client(client);
		}

		err = k_mutex_unlock(&internal_state->mutex);
		__ASSERT(err == 0, "Failed to unlock mutex: %d", err);
	}
}

#if defined(CONFIG_BT_SETTINGS)

static void settings_foreach_bond_cb(const struct bt_bond_info *info, void *data)
{
	uint8_t id = (uint8_t)POINTER_TO_UINT(data);

	ARRAY_FOR_EACH_PTR(scan_delegator.recv_states, internal_state) {
		const struct bass_client *client;
		__maybe_unused int err;

		err = k_mutex_lock(&internal_state->mutex, SCAN_DELEGATOR_BUF_SEM_TIMEOUT);
		__ASSERT(err == 0, "Failed to lock mutex: %d", err);

		/* Client may be non-NULL if settings were loaded after a connection or if settings
		 * were loaded multiple times
		 */
		client = get_bass_client(internal_state, id, &info->addr);
		if (client == NULL) {
			add_addr_to_client_list(internal_state, id, &info->addr);
		}

		err = k_mutex_unlock(&internal_state->mutex);
		__ASSERT(err == 0, "Failed to unlock mutex: %d", err);
	}
}

static int scan_delegator_settings_commit(void)
{
	size_t count;

	/* We cannot call BT APIs before it has been enabled */
	if (!bt_is_ready()) {
		return 0;
	}

	bt_id_get(NULL, &count);
	__ASSERT(count > 0U && count < UINT8_MAX, "Failed to get valid IDs (%zu)", count);

	for (uint8_t id = 0U; id < count; id++) {
		bt_foreach_bond(id, settings_foreach_bond_cb, UINT_TO_POINTER(id));
	}

	LOG_DBG("Restored Scan Delegator client list from bonded devices");

	/* TODO: Store and restore flags from settings */

	return 0;
}

/* Register settings handler with commit priority, BT_SETTINGS_CPRIO_2,
 * to ensure settings_commit() runs after BT keys settings are loaded.
 * Priority is reduced to ensure existing bonds are loaded first.
 */
SETTINGS_STATIC_HANDLER_DEFINE_WITH_CPRIO(bt_bap_scan_delegator, "bt/bap_scan_delegator", NULL,
					  NULL, scan_delegator_settings_commit, NULL,
					  BT_SETTINGS_CPRIO_2);
#endif /* CONFIG_BT_SETTINGS */

static void security_changed_cb(struct bt_conn *conn, bt_security_t level,
				enum bt_security_err security_err)
{
	struct bt_conn_info conn_info;
	__maybe_unused int err;

	if (!bt_conn_is_type(conn, BT_CONN_TYPE_LE)) {
		return;
	}

	/* If there doesn't exist a bond, then this function is a no-op: We either add the bonded
	 * address or trigger notification work for bonded devices
	 */

	if (!atomic_test_bit(scan_delegator_flags, SCAN_DELEGATOR_FLAG_REGISTERED)) {
		/* Not yet registered, ignore callback */
		return;
	}

	err = bt_conn_get_info(conn, &conn_info);
	__ASSERT_NO_MSG(err == 0);

	const bool bonded = bt_le_bond_exists(conn_info.id, conn_info.le.dst);

	LOG_DBG("%s security changed err %d level %d (%sbonded)", bt_addr_le_str(conn_info.le.dst),
		security_err, level, bonded ? "" : "not ");

	if (security_err != BT_SECURITY_ERR_SUCCESS || level < BT_SECURITY_L2 || !bonded) {
		return;
	}

	ARRAY_FOR_EACH_PTR(scan_delegator.recv_states, internal_state) {

		err = k_mutex_lock(&internal_state->mutex, SCAN_DELEGATOR_BUF_SEM_TIMEOUT);
		__ASSERT(err == 0, "Failed to lock mutex: %d", err);

		/* If a bonded client reconnects, we shall send a notification to it if the BRS is
		 * non-empty, regardless of whether there are any changes.
		 * The internal_state->active indicate if it is non-empty, and we trigger a
		 * notification by setting the flags.updated
		 */
		if (internal_state->active) {
			struct bass_client *client;

			client = get_bass_client_by_conn(internal_state, conn);
			if (client != NULL) {
				client->flags.updated = true;
				err = k_work_schedule(&internal_state->notify_work, K_NO_WAIT);
				__ASSERT(err >= 0, "Failed to schedule work: %d", err);
			}
		}

		err = k_mutex_unlock(&internal_state->mutex);
		__ASSERT(err == 0, "Failed to unlock mutex: %d", err);
	}
}

static void disconnected_cb(struct bt_conn *conn, uint8_t reason)
{
	struct bt_conn_info conn_info;
	__maybe_unused int err;

	if (!bt_conn_is_type(conn, BT_CONN_TYPE_LE)) {
		return;
	}

	if (!atomic_test_bit(scan_delegator_flags, SCAN_DELEGATOR_FLAG_REGISTERED)) {
		/* Not yet registered, ignore callback */
		return;
	}

	err = bt_conn_get_info(conn, &conn_info);
	__ASSERT_NO_MSG(err == 0);

	const bool bonded = bt_le_bond_exists(conn_info.id, conn_info.le.dst);

	LOG_DBG("Disconnected: %s (reason %u)", bt_addr_le_str(conn_info.le.dst), reason);

	if (!bonded) {
		rem_conn_from_client_list(conn);
	}
}

BT_CONN_CB_DEFINE(conn_callbacks) = {
	.security_changed = security_changed_cb,
	.disconnected = disconnected_cb,
};

static void pairing_complete_cb(struct bt_conn *conn, bool bonded)
{
	struct bass_recv_state_internal *internal_state = &scan_delegator.recv_states[0];
	__maybe_unused int err;

	if (!bt_conn_is_type(conn, BT_CONN_TYPE_LE)) {
		return;
	}

	LOG_DBG("%s paired (%sbonded)", bt_conn_dst_str(conn), bonded ? "" : "not ");

	err = k_mutex_lock(&internal_state->mutex, SCAN_DELEGATOR_BUF_SEM_TIMEOUT);
	__ASSERT(err == 0, "Failed to lock mutex: %d", err);

	/* We can just search the first state, as the address is always added and removed from all
	 * states
	 */
	if (get_bass_client_by_conn(internal_state, conn) == NULL) {
		/* This will add the address to all internal states */
		add_conn_to_client_list(conn);
	}

	err = k_mutex_unlock(&internal_state->mutex);
	__ASSERT(err == 0, "Failed to unlock mutex: %d", err);
}

static void bond_deleted_cb(uint8_t id, const bt_addr_le_t *addr)
{
	ARRAY_FOR_EACH_PTR(scan_delegator.recv_states, internal_state) {
		struct bass_client *client;
		__maybe_unused int err;

		err = k_mutex_lock(&internal_state->mutex, SCAN_DELEGATOR_BUF_SEM_TIMEOUT);
		__ASSERT(err == 0, "Failed to lock mutex: %d", err);

		client = get_bass_client(internal_state, id, addr);
		__ASSERT(client != NULL,
			 "Could not get client from bond with id 0x%02X and addr %s", id,
			 bt_addr_le_str(addr));

		clear_bass_client(client);

		err = k_mutex_unlock(&internal_state->mutex);
		__ASSERT(err == 0, "Failed to unlock mutex: %d", err);
	}
}

static uint8_t next_src_id(void)
{
	uint8_t next_src_id;
	bool unique = false;

	while (!unique) {
		next_src_id = scan_delegator.next_src_id++;
		unique = true;
		for (size_t i = 0U; i < ARRAY_SIZE(scan_delegator.recv_states); i++) {
			if (scan_delegator.recv_states[i].active &&
			    scan_delegator.recv_states[i].state.src_id == next_src_id) {
				unique = false;
				break;
			}
		}
	}

	return next_src_id;
}

static struct bass_recv_state_internal *bass_lookup_src_id(uint8_t src_id)
{
	for (size_t i = 0U; i < ARRAY_SIZE(scan_delegator.recv_states); i++) {
		if (scan_delegator.recv_states[i].active &&
		    scan_delegator.recv_states[i].state.src_id == src_id) {
			return &scan_delegator.recv_states[i];
		}
	}

	return NULL;
}

/* BAP 6.5.4 states that the combined Source_Address_Type, Source_Adv_SID, and Broadcast_ID fields
 * are what makes a receive state unique.
 */
static struct bass_recv_state_internal *bass_lookup_state(uint8_t addr_type, uint8_t adv_sid,
							  uint32_t broadcast_id)
{
	struct bass_recv_state_internal *res = NULL;

	ARRAY_FOR_EACH_PTR(scan_delegator.recv_states, recv_state_internal) {
		__maybe_unused int err;

		if (!recv_state_internal->active) {
			continue;
		}

		err = k_mutex_lock(&recv_state_internal->mutex, SCAN_DELEGATOR_BUF_SEM_TIMEOUT);
		__ASSERT(err == 0, "Failed to lock mutex: %d", err);

		if (recv_state_internal->state.addr.type == addr_type &&
		    recv_state_internal->state.adv_sid == adv_sid &&
		    recv_state_internal->state.broadcast_id == broadcast_id) {
			res = recv_state_internal;
		}

		err = k_mutex_unlock(&recv_state_internal->mutex);
		__ASSERT(err == 0, "Failed to unlock mutex: %d", err);

		if (res != NULL) {
			break;
		}
	}

	return res;
}

static struct bass_recv_state_internal *get_free_recv_state(void)
{
	for (size_t i = 0U; i < ARRAY_SIZE(scan_delegator.recv_states); i++) {
		struct bass_recv_state_internal *free_internal_state =
			&scan_delegator.recv_states[i];

		if (!free_internal_state->active) {
			return free_internal_state;
		}
	}

	return NULL;
}

static void free_recv_state(struct bass_recv_state_internal *state)
{
	state->active = false;
	state->pa_sync_requested = false;
	(void)memset(&state->state, 0, sizeof(state->state));
	(void)memset(state->broadcast_code, 0, sizeof(state->broadcast_code));
	(void)memset(state->requested_bis_sync, 0, sizeof(state->requested_bis_sync));
}

static bool supports_past(struct bt_conn *conn, uint8_t pa_sync_val)
{
	if (IS_ENABLED(CONFIG_BT_PER_ADV_SYNC_TRANSFER_RECEIVER)) {
		struct bt_le_local_features local_features;
		struct bt_conn_remote_info remote_info;
		int err;

		err = bt_le_get_local_features(&local_features);
		if (err != 0) {
			LOG_DBG("Failed to get local features: %d", err);
			return false;
		}

		err = bt_conn_get_remote_info(conn, &remote_info);
		if (err != 0) {
			LOG_DBG("Failed to get remote info: %d", err);
			return false;
		}

		LOG_DBG("%p remote %s PAST, local %s PAST (req %u)", (void *)conn,
			BT_FEAT_LE_PAST_SEND(remote_info.le.features) ? "supports"
								      : "does not support",
			BT_FEAT_LE_PAST_RECV(local_features.features) ? "supports"
								      : "does not support",
			pa_sync_val);

		return pa_sync_val == BT_BAP_BASS_PA_REQ_SYNC_PAST &&
		       BT_FEAT_LE_PAST_SEND(remote_info.le.features) &&
		       BT_FEAT_LE_PAST_RECV(local_features.features);
	} else {
		return false;
	}
}

static int pa_sync_request(struct bt_conn *conn,
			   const struct bt_bap_scan_delegator_recv_state *state,
			   uint8_t pa_sync_val, uint16_t pa_interval)
{
	int err = -EACCES;

	if (scan_delegator_cbs != NULL &&
	    scan_delegator_cbs->pa_sync_req != NULL) {
		const bool past_supported = supports_past(conn, pa_sync_val);

		err = scan_delegator_cbs->pa_sync_req(conn, state,
						      past_supported,
						      pa_interval);
	} else {
		LOG_WRN("pa_sync_req callback is missing, rejecting PA sync request");
	}

	return err;
}

static int pa_sync_term_request(struct bt_conn *conn,
				const struct bt_bap_scan_delegator_recv_state *state)
{
	int err = -EACCES;

	if (scan_delegator_cbs != NULL &&
	    scan_delegator_cbs->pa_sync_req != NULL) {
		err = scan_delegator_cbs->pa_sync_term_req(conn, state);
	} else {
		LOG_WRN("pa_sync_term_req callback is missing, rejecting PA sync term request");
	}

	return err;
}

static int scan_delegator_add_src(struct bt_conn *conn,
				     struct net_buf_simple *buf)
{
	struct bass_recv_state_internal *internal_state = NULL;
	struct bt_bap_scan_delegator_recv_state *state;
	bt_addr_le_t *addr;
	uint8_t pa_sync;
	uint16_t pa_interval;
	uint32_t aggregated_bis_syncs = 0U;
	uint32_t broadcast_id;
	bool bis_sync_requested;
	uint16_t total_len;
	struct bt_bap_bass_cp_add_src *add_src;
	uint8_t adv_sid;
	int err;

	/* subtract 1 as the opcode has already been pulled */
	if (buf->len < sizeof(struct bt_bap_bass_cp_add_src) - 1) {
		LOG_DBG("Invalid length %u", buf->size);
		return BT_GATT_ERR(BT_ATT_ERR_WRITE_REQ_REJECTED);
	}

	add_src = (void *)(buf->data - 1);
	total_len = sizeof(struct bt_bap_bass_cp_add_src) - 1;
	for (int i = 0; i < add_src->num_subgroups; i++) {
		struct bt_bap_bass_cp_subgroup *subgroup;
		uint16_t index = total_len;

		total_len += sizeof(struct bt_bap_bass_cp_subgroup);
		if (total_len > buf->len) {
			LOG_DBG("Invalid length %u", buf->len);

			return BT_GATT_ERR(BT_ATT_ERR_WRITE_REQ_REJECTED);
		}

		subgroup = (void *)&buf->data[index];
		total_len += subgroup->metadata_len;
		if (total_len > buf->len) {
			LOG_DBG("Invalid length %u", buf->len);

			return BT_GATT_ERR(BT_ATT_ERR_WRITE_REQ_REJECTED);
		}
	}

	if (total_len != buf->len) {
		LOG_DBG("Invalid length %u", buf->len);

		return BT_GATT_ERR(BT_ATT_ERR_WRITE_REQ_REJECTED);
	}

	addr = net_buf_simple_pull_mem(buf, sizeof(*addr));
	if (addr->type > BT_ADDR_LE_RANDOM) {
		LOG_DBG("Invalid address type %u", addr->type);
		return BT_GATT_ERR(BT_ATT_ERR_VALUE_NOT_ALLOWED);
	}

	adv_sid = net_buf_simple_pull_u8(buf);
	if (adv_sid > BT_GAP_SID_MAX) {
		LOG_DBG("Invalid adv SID %u", adv_sid);
		return BT_GATT_ERR(BT_ATT_ERR_VALUE_NOT_ALLOWED);
	}

	broadcast_id = net_buf_simple_pull_le24(buf);

	internal_state = bass_lookup_state(addr->type, adv_sid, broadcast_id);
	if (internal_state != NULL) {
		LOG_DBG("Adding addr type=0x%02X adv_sid=0x%02X and broadcast_id=0x%06X would "
			"result in duplication",
			addr->type, adv_sid, broadcast_id);

		return BT_GATT_ERR(BT_ATT_ERR_WRITE_REQ_REJECTED);
	}

	internal_state = get_free_recv_state();
	if (internal_state == NULL) {
		LOG_DBG("Could not get free receive state");

		return BT_GATT_ERR(BT_ATT_ERR_INSUFFICIENT_RESOURCES);
	}

	err = k_mutex_lock(&internal_state->mutex, SCAN_DELEGATOR_BUF_SEM_TIMEOUT);
	__ASSERT(err == 0, "Failed to lock mutex: %d", err);

	state = &internal_state->state;

	state->src_id = next_src_id();
	bt_addr_le_copy(&state->addr, addr);
	state->adv_sid = adv_sid;
	state->broadcast_id = broadcast_id;

	pa_sync = net_buf_simple_pull_u8(buf);
	if (pa_sync > BT_BAP_BASS_PA_REQ_SYNC) {
		err = k_mutex_unlock(&internal_state->mutex);
		__ASSERT(err == 0, "Failed to unlock mutex: %d", err);

		LOG_DBG("Invalid PA sync value %u", pa_sync);
		return BT_GATT_ERR(BT_ATT_ERR_VALUE_NOT_ALLOWED);
	}

	pa_interval = net_buf_simple_pull_le16(buf);

	state->num_subgroups = net_buf_simple_pull_u8(buf);
	if (state->num_subgroups > CONFIG_BT_BAP_BASS_MAX_SUBGROUPS) {
		err = k_mutex_unlock(&internal_state->mutex);
		__ASSERT(err == 0, "Failed to unlock mutex: %d", err);

		LOG_WRN("Too many subgroups %u/%u", state->num_subgroups,
			CONFIG_BT_BAP_BASS_MAX_SUBGROUPS);
		return BT_GATT_ERR(BT_ATT_ERR_INSUFFICIENT_RESOURCES);
	}

	bis_sync_requested = false;
	for (int i = 0; i < state->num_subgroups; i++) {
		struct bt_bap_bass_subgroup *subgroup = &state->subgroups[i];
		uint8_t *metadata;

		internal_state->requested_bis_sync[i] = net_buf_simple_pull_le32(buf);

		if (internal_state->requested_bis_sync[i] &&
		    pa_sync == BT_BAP_BASS_PA_REQ_NO_SYNC) {
			err = k_mutex_unlock(&internal_state->mutex);
			__ASSERT(err == 0, "Failed to unlock mutex: %d", err);

			LOG_DBG("Cannot sync to BIS without PA");
			return BT_GATT_ERR(BT_ATT_ERR_VALUE_NOT_ALLOWED);
		}

		if (internal_state->requested_bis_sync[i] != 0U) {
			bis_sync_requested = true;
		}

		if (!valid_bis_sync_request(internal_state->requested_bis_sync[i],
					    aggregated_bis_syncs)) {
			err = k_mutex_unlock(&internal_state->mutex);
			__ASSERT(err == 0, "Failed to unlock mutex: %d", err);

			LOG_DBG("Invalid BIS Sync request[%d]", i);
			return BT_GATT_ERR(BT_ATT_ERR_VALUE_NOT_ALLOWED);
		}

		aggregated_bis_syncs |= internal_state->requested_bis_sync[i];

		subgroup->metadata_len = net_buf_simple_pull_u8(buf);

		if (subgroup->metadata_len > CONFIG_BT_AUDIO_CODEC_CFG_MAX_METADATA_SIZE) {
			err = k_mutex_unlock(&internal_state->mutex);
			__ASSERT(err == 0, "Failed to unlock mutex: %d", err);

			LOG_WRN("Metadata too long %u/%u", subgroup->metadata_len,
				CONFIG_BT_AUDIO_CODEC_CFG_MAX_METADATA_SIZE);
			return BT_GATT_ERR(BT_ATT_ERR_INSUFFICIENT_RESOURCES);
		}

		metadata = net_buf_simple_pull_mem(buf, subgroup->metadata_len);
		(void)memcpy(subgroup->metadata, metadata,
			     subgroup->metadata_len);
	}

	if (scan_delegator_cbs != NULL && scan_delegator_cbs->add_source != NULL) {
		/* Unlock mutex to avoid potential deadlock on app callback */
		err = k_mutex_unlock(&internal_state->mutex);
		__ASSERT(err == 0, "Failed to unlock mutex: %d", err);

		err = scan_delegator_cbs->add_source(conn, state);
		if (err != 0) {
			err = k_mutex_lock(&internal_state->mutex, SCAN_DELEGATOR_BUF_SEM_TIMEOUT);
			__ASSERT(err == 0, "Failed to lock mutex: %d", err);

			(void)memset(state, 0, sizeof(*state));
			internal_state->active = false;

			err = k_mutex_unlock(&internal_state->mutex);
			__ASSERT(err == 0, "Failed to unlock mutex: %d", err);

			LOG_DBG("add_source callback rejected: 0x%02x", err);
			return BT_GATT_ERR(BT_ATT_ERR_WRITE_REQ_REJECTED);
		}

		err = k_mutex_lock(&internal_state->mutex, SCAN_DELEGATOR_BUF_SEM_TIMEOUT);
		__ASSERT(err == 0, "Failed to lock mutex: %d", err);
	}

	/* The active flag shall be set before any application callbacks, so that any calls for the
	 * receive state can be processed
	 */
	internal_state->active = true;

	if (pa_sync != BT_BAP_BASS_PA_REQ_NO_SYNC) {
		/* Unlock mutex to avoid potential deadlock on app callback */
		err = k_mutex_unlock(&internal_state->mutex);
		__ASSERT(err == 0, "Failed to unlock mutex: %d", err);

		err = pa_sync_request(conn, state, pa_sync, pa_interval);
		if (err != 0) {
			err = k_mutex_lock(&internal_state->mutex, SCAN_DELEGATOR_BUF_SEM_TIMEOUT);
			__ASSERT(err == 0, "Failed to lock mutex: %d", err);

			free_recv_state(internal_state);

			err = k_mutex_unlock(&internal_state->mutex);
			__ASSERT(err == 0, "Failed to unlock mutex: %d", err);

			LOG_DBG("PA sync %u from %p was rejected with reason %d", pa_sync,
				(void *)conn, err);

			return BT_GATT_ERR(BT_ATT_ERR_WRITE_REQ_REJECTED);
		}

		err = k_mutex_lock(&internal_state->mutex, SCAN_DELEGATOR_BUF_SEM_TIMEOUT);
		__ASSERT(err == 0, "Failed to lock mutex: %d", err);

		internal_state->pa_sync_requested = true;
	}

	set_receive_state_changed(internal_state);

	err = k_mutex_unlock(&internal_state->mutex);
	__ASSERT(err == 0, "Failed to unlock mutex: %d", err);

	LOG_DBG("New source added");

	/* app callback */
	receive_state_updated(conn, internal_state);

	if (bis_sync_requested) {
		bis_sync_request_updated(conn, internal_state);
	}

	return 0;
}

static int scan_delegator_mod_src(struct bt_conn *conn,
				  struct net_buf_simple *buf)
{
	uint32_t requested_bis_sync[CONFIG_BT_BAP_BASS_MAX_SUBGROUPS] = {};
	struct bt_bap_scan_delegator_recv_state backup_state;
	bool backup_pa_sync_requested;
	struct bass_recv_state_internal *internal_state;
	struct bt_bap_scan_delegator_recv_state *state;
	uint8_t src_id;
	bool state_changed = false;
	uint16_t pa_interval;
	uint8_t num_subgroups;
	struct bt_bap_bass_subgroup
		subgroups[CONFIG_BT_BAP_BASS_MAX_SUBGROUPS] = { 0 };
	uint8_t pa_sync;
	uint32_t aggregated_bis_syncs = 0U;
	bool bis_sync_change_requested;
	uint16_t total_len;
	struct bt_bap_bass_cp_mod_src *mod_src;
	int err;

	/* subtract 1 as the opcode has already been pulled */
	if (buf->len < sizeof(struct bt_bap_bass_cp_mod_src) - 1) {
		LOG_DBG("Invalid length %u", buf->len);

		return BT_GATT_ERR(BT_ATT_ERR_WRITE_REQ_REJECTED);
	}

	mod_src = (void *)(buf->data - 1);
	total_len = sizeof(struct bt_bap_bass_cp_mod_src) - 1;
	for (int i = 0; i < mod_src->num_subgroups; i++) {
		struct bt_bap_bass_cp_subgroup *subgroup;
		uint16_t index = total_len;

		total_len += sizeof(struct bt_bap_bass_cp_subgroup);
		if (total_len > buf->len) {
			LOG_DBG("Invalid length %u", buf->len);

			return BT_GATT_ERR(BT_ATT_ERR_WRITE_REQ_REJECTED);
		}

		subgroup = (void *)&buf->data[index];
		total_len += subgroup->metadata_len;
		if (total_len > buf->len) {
			LOG_DBG("Invalid length %u", buf->len);

			return BT_GATT_ERR(BT_ATT_ERR_WRITE_REQ_REJECTED);
		}
	}

	if (total_len != buf->len) {
		LOG_DBG("Invalid length %u", buf->len);

		return BT_GATT_ERR(BT_ATT_ERR_WRITE_REQ_REJECTED);
	}

	src_id = net_buf_simple_pull_u8(buf);
	internal_state = bass_lookup_src_id(src_id);

	LOG_DBG("src_id %u", src_id);

	if (internal_state == NULL) {
		LOG_DBG("Could not find state by src id %u", src_id);

		return BT_GATT_ERR(BT_BAP_BASS_ERR_INVALID_SRC_ID);
	}

	pa_sync = net_buf_simple_pull_u8(buf);
	if (pa_sync > BT_BAP_BASS_PA_REQ_SYNC) {
		LOG_DBG("Invalid PA sync value %u", pa_sync);

		return BT_GATT_ERR(BT_ATT_ERR_VALUE_NOT_ALLOWED);
	}

	pa_interval = net_buf_simple_pull_le16(buf);

	num_subgroups = net_buf_simple_pull_u8(buf);
	if (num_subgroups > CONFIG_BT_BAP_BASS_MAX_SUBGROUPS) {
		LOG_WRN("Too many subgroups %u/%u", num_subgroups,
			CONFIG_BT_BAP_BASS_MAX_SUBGROUPS);
		return BT_GATT_ERR(BT_ATT_ERR_INSUFFICIENT_RESOURCES);
	}

	err = k_mutex_lock(&internal_state->mutex, SCAN_DELEGATOR_BUF_SEM_TIMEOUT);
	__ASSERT(err == 0, "Failed to lock mutex: %d", err);

	bis_sync_change_requested = false;
	for (int i = 0; i < num_subgroups; i++) {
		struct bt_bap_bass_subgroup *subgroup = &subgroups[i];
		uint8_t *metadata;

		requested_bis_sync[i] = net_buf_simple_pull_le32(buf);

		if (requested_bis_sync[i] != 0U && pa_sync == BT_BAP_BASS_PA_REQ_NO_SYNC) {
			err = k_mutex_unlock(&internal_state->mutex);
			__ASSERT(err == 0, "Failed to unlock mutex: %d", err);

			LOG_DBG("Cannot sync to BIS without PA");
			return BT_GATT_ERR(BT_ATT_ERR_VALUE_NOT_ALLOWED);
		}

		if (!valid_bis_sync_request(requested_bis_sync[i], aggregated_bis_syncs)) {
			err = k_mutex_unlock(&internal_state->mutex);
			__ASSERT(err == 0, "Failed to unlock mutex: %d", err);

			LOG_DBG("Invalid BIS Sync request[%d]", i);
			return BT_GATT_ERR(BT_ATT_ERR_VALUE_NOT_ALLOWED);
		}
		aggregated_bis_syncs |= requested_bis_sync[i];

		/* If the BIS sync request is different than what was previously was requested, or
		 * different than what we are current synced to, we set bis_sync_change_requested to
		 * let the application know that the state may need a change
		 */
		if (requested_bis_sync[i] == BT_BAP_BIS_SYNC_NO_PREF ||
		    internal_state->requested_bis_sync[i] != requested_bis_sync[i] ||
		    internal_state->state.subgroups[i].bis_sync != requested_bis_sync[i]) {
			bis_sync_change_requested = true;
		}

		subgroup->metadata_len = net_buf_simple_pull_u8(buf);

		if (subgroup->metadata_len > CONFIG_BT_AUDIO_CODEC_CFG_MAX_METADATA_SIZE) {
			err = k_mutex_unlock(&internal_state->mutex);
			__ASSERT(err == 0, "Failed to unlock mutex: %d", err);

			LOG_WRN("Metadata too long %u/%u", subgroup->metadata_len,
				CONFIG_BT_AUDIO_CODEC_CFG_MAX_METADATA_SIZE);
			return BT_GATT_ERR(BT_ATT_ERR_INSUFFICIENT_RESOURCES);
		}

		metadata = net_buf_simple_pull_mem(buf, subgroup->metadata_len);

		(void)memcpy(subgroup->metadata, metadata,
			     subgroup->metadata_len);
	}

	/* All input has been validated; update receive state and check for changes */
	state = &internal_state->state;

	/* Store backup in case upper layers rejects */
	(void)memcpy(&backup_state, state, sizeof(backup_state));
	backup_pa_sync_requested = internal_state->pa_sync_requested;

	/* BAP_v1.0.1, 3.1.1.4: If the server has synchronized to a BIS and the server has
	 * detected that the BIS is encrypted, and if the server does not have an encryption
	 * key to decrypt the BIS, the server shall write a value of 0x01 (Broadcast_Code
	 * required) to the BIG_Encryption field. If the client requests to sync to a BIS again
	 * after a previous sync attempt failed due to a bad broadcast code, we shall therefore
	 * request the broadcast code again instead of leaving the receive state at Bad_Code.
	 */
	if (aggregated_bis_syncs != 0U && state->encrypt_state == BT_BAP_BIG_ENC_STATE_BAD_CODE) {
		state->encrypt_state = BT_BAP_BIG_ENC_STATE_BCODE_REQ;
		state_changed = true;
	}

	if (state->num_subgroups != num_subgroups) {
		state->num_subgroups = num_subgroups;
		state_changed = true;
	}

	for (int i = 0; i < num_subgroups; i++) {
		const bool metadata_len_changed =
			subgroups[i].metadata_len != state->subgroups[i].metadata_len;

		if (metadata_len_changed) {
			state->subgroups[i].metadata_len = subgroups[i].metadata_len;
			state_changed = true;
		}

		if (metadata_len_changed ||
		    memcmp(subgroups[i].metadata, state->subgroups[i].metadata,
			   sizeof(subgroups[i].metadata)) != 0) {

			if (state->subgroups[i].metadata_len == 0U) {
				memset(state->subgroups[i].metadata, 0,
				       state->subgroups[i].metadata_len);
			} else {
				(void)memcpy(state->subgroups[i].metadata, subgroups[i].metadata,
					     state->subgroups[i].metadata_len);
			}

			state_changed = true;
		}
	}

	if (scan_delegator_cbs != NULL && scan_delegator_cbs->modify_source != NULL) {
		/* Unlock mutex to avoid potential deadlock on app callback */
		err = k_mutex_unlock(&internal_state->mutex);
		__ASSERT(err == 0, "Failed to unlock mutex: %d", err);

		err = scan_delegator_cbs->modify_source(conn, state);
		if (err != 0) {
			err = k_mutex_lock(&internal_state->mutex, SCAN_DELEGATOR_BUF_SEM_TIMEOUT);
			__ASSERT(err == 0, "Failed to lock mutex: %d", err);

			/* Restore backup */
			(void)memcpy(state, &backup_state, sizeof(backup_state));

			err = k_mutex_unlock(&internal_state->mutex);
			__ASSERT(err == 0, "Failed to unlock mutex: %d", err);

			LOG_DBG("Modify Source rejected with reason 0x%02x", err);

			return BT_GATT_ERR(BT_ATT_ERR_WRITE_REQ_REJECTED);
		}

		err = k_mutex_lock(&internal_state->mutex, SCAN_DELEGATOR_BUF_SEM_TIMEOUT);
		__ASSERT(err == 0, "Failed to lock mutex: %d", err);
	}

	/* Only send the sync request to upper layers if it is requested, and
	 * we have not already sent the request to the application and if we are not already synced
	 */
	if (pa_sync != BT_BAP_BASS_PA_REQ_NO_SYNC && !internal_state->pa_sync_requested &&
	    state->pa_sync_state != BT_BAP_PA_STATE_SYNCED) {
		const uint8_t pa_sync_state = state->pa_sync_state;

		/* Unlock mutex to avoid potential deadlock on app callback */
		err = k_mutex_unlock(&internal_state->mutex);
		__ASSERT(err == 0, "Failed to unlock mutex: %d", err);

		err = pa_sync_request(conn, state, pa_sync, pa_interval);
		if (err != 0) {
			err = k_mutex_lock(&internal_state->mutex, SCAN_DELEGATOR_BUF_SEM_TIMEOUT);
			__ASSERT(err == 0, "Failed to lock mutex: %d", err);

			/* Restore backup */
			(void)memcpy(state, &backup_state, sizeof(backup_state));
			internal_state->pa_sync_requested = backup_pa_sync_requested;

			err = k_mutex_unlock(&internal_state->mutex);
			__ASSERT(err == 0, "Failed to unlock mutex: %d", err);

			LOG_DBG("PA sync %u from %p was rejected with reason %d", pa_sync,
				(void *)conn, err);

			return BT_GATT_ERR(BT_ATT_ERR_WRITE_REQ_REJECTED);
		} else if (pa_sync_state != state->pa_sync_state) {
			/* Temporary work around if the state is changed when pa_sync_request is
			 * called. See https://github.com/zephyrproject-rtos/zephyr/issues/79308 for
			 * more information about this issue.
			 */
			state_changed = true;
		}

		err = k_mutex_lock(&internal_state->mutex, SCAN_DELEGATOR_BUF_SEM_TIMEOUT);
		__ASSERT(err == 0, "Failed to lock mutex: %d", err);

		internal_state->pa_sync_requested = true;
	} else if (pa_sync == BT_BAP_BASS_PA_REQ_NO_SYNC &&
		   (internal_state->pa_sync_requested ||
		    state->pa_sync_state == BT_BAP_PA_STATE_INFO_REQ ||
		    state->pa_sync_state == BT_BAP_PA_STATE_SYNCED)) {
		/* Only send sync term request if we have received a sync request, or if the state
		 * reflects a pending PAST or active sync
		 */

		/* Unlock mutex to avoid potential deadlock on app callback */
		err = k_mutex_unlock(&internal_state->mutex);
		__ASSERT(err == 0, "Failed to unlock mutex: %d", err);

		/* Terminate PA sync */
		err = pa_sync_term_request(conn, &internal_state->state);
		if (err != 0) {
			LOG_DBG("PA sync term from %p was rejected with reason %d", (void *)conn,
				err);

			err = k_mutex_lock(&internal_state->mutex, SCAN_DELEGATOR_BUF_SEM_TIMEOUT);
			__ASSERT(err == 0, "Failed to lock mutex: %d", err);

			/* Restore backup */
			(void)memcpy(state, &backup_state, sizeof(backup_state));
			internal_state->pa_sync_requested = backup_pa_sync_requested;

			err = k_mutex_unlock(&internal_state->mutex);
			__ASSERT(err == 0, "Failed to unlock mutex: %d", err);

			return BT_GATT_ERR(BT_ATT_ERR_WRITE_REQ_REJECTED);
		}

		state_changed = true;

		err = k_mutex_lock(&internal_state->mutex, SCAN_DELEGATOR_BUF_SEM_TIMEOUT);
		__ASSERT(err == 0, "Failed to lock mutex: %d", err);

		internal_state->pa_sync_requested = false;
	}

	/* Store requested_bis_sync after everything has been validated */
	(void)memcpy(internal_state->requested_bis_sync, requested_bis_sync,
		     sizeof(requested_bis_sync));

	err = k_mutex_unlock(&internal_state->mutex);
	__ASSERT(err == 0, "Failed to unlock mutex: %d", err);

	/* Notify if changed */
	if (state_changed) {
		LOG_DBG("Source modified");

		err = k_mutex_lock(&internal_state->mutex, SCAN_DELEGATOR_BUF_SEM_TIMEOUT);
		__ASSERT(err == 0, "Failed to lock mutex: %d", err);

		set_receive_state_changed(internal_state);

		err = k_mutex_unlock(&internal_state->mutex);
		__ASSERT(err == 0, "Failed to unlock mutex: %d", err);
	}

	if (state_changed) {
		/* app callback */
		receive_state_updated(conn, internal_state);
	}

	if (bis_sync_change_requested) {
		bis_sync_request_updated(conn, internal_state);
	}

	return 0;
}

static int scan_delegator_broadcast_code(struct bt_conn *conn,
					 struct net_buf_simple *buf)
{
	struct bass_recv_state_internal *internal_state;
	uint8_t src_id;
	const uint8_t *broadcast_code;

	/* subtract 1 as the opcode has already been pulled */
	if (buf->len != sizeof(struct bt_bap_bass_cp_broadcase_code) - 1) {
		LOG_DBG("Invalid length %u", buf->size);
		return BT_GATT_ERR(BT_ATT_ERR_WRITE_REQ_REJECTED);
	}

	src_id = net_buf_simple_pull_u8(buf);
	internal_state = bass_lookup_src_id(src_id);

	if (internal_state == NULL) {
		LOG_DBG("Could not find state by src id %u", src_id);
		return BT_GATT_ERR(BT_BAP_BASS_ERR_INVALID_SRC_ID);
	}

	broadcast_code = net_buf_simple_pull_mem(buf, sizeof(internal_state->broadcast_code));

	(void)memcpy(internal_state->broadcast_code, broadcast_code,
		     sizeof(internal_state->broadcast_code));

	LOG_DBG("Index %u: broadcast code added: %s", internal_state->index,
		bt_hex(internal_state->broadcast_code, sizeof(internal_state->broadcast_code)));

	if (scan_delegator_cbs != NULL &&
	    scan_delegator_cbs->broadcast_code != NULL) {
		scan_delegator_cbs->broadcast_code(conn, &internal_state->state,
						   broadcast_code);
	}

	return 0;
}

static int scan_delegator_rem_src(struct bt_conn *conn,
				  struct net_buf_simple *buf)
{
	struct bass_recv_state_internal *internal_state;
	struct bt_bap_scan_delegator_recv_state *state;
	uint8_t src_id;
	int err;

	/* subtract 1 as the opcode has already been pulled */
	if (buf->len != sizeof(struct bt_bap_bass_cp_rem_src) - 1) {
		LOG_DBG("Invalid length %u", buf->size);
		return BT_GATT_ERR(BT_ATT_ERR_WRITE_REQ_REJECTED);
	}

	src_id = net_buf_simple_pull_u8(buf);
	internal_state = bass_lookup_src_id(src_id);

	if (internal_state == NULL) {
		LOG_DBG("Could not find state by src id %u", src_id);
		return BT_GATT_ERR(BT_BAP_BASS_ERR_INVALID_SRC_ID);
	}

	err = k_mutex_lock(&internal_state->mutex, SCAN_DELEGATOR_BUF_SEM_TIMEOUT);
	__ASSERT(err == 0, "Failed to lock mutex: %d", err);

	state = &internal_state->state;

	if (internal_state->pa_sync_requested ||
	    state->pa_sync_state == BT_BAP_PA_STATE_INFO_REQ ||
	    state->pa_sync_state == BT_BAP_PA_STATE_SYNCED) {
		LOG_DBG("Cannot remove source ID 0x%02x while PA is syncing or synced",
			state->src_id);
		err = k_mutex_unlock(&internal_state->mutex);
		__ASSERT(err == 0, "Failed to unlock mutex: %d", err);

		LOG_DBG("Cannot remove source ID 0x%02x while PA is synced", src_id);
		/* We shouldn't return a success here, but the Test Spec requires it at the moment,
		 * Errata to fix this: https://bluetooth.atlassian.net/browse/ES-28445
		 */
		return BT_GATT_ERR(BT_ATT_ERR_SUCCESS);
	}

	for (uint8_t i = 0U; i < state->num_subgroups; i++) {
		if (internal_state->requested_bis_sync[i] != 0U &&
		    internal_state->state.subgroups[i].bis_sync != 0U) {
			LOG_DBG("Cannot remove source ID 0x%02x while BIS for subgroup[%u] is "
				"synced or syncing (0x%08X - 0x%08X)",
				state->src_id, i, internal_state->requested_bis_sync[i],
				internal_state->state.subgroups[i].bis_sync);
			err = k_mutex_unlock(&internal_state->mutex);
			__ASSERT(err == 0, "Failed to unlock mutex: %d", err);

			LOG_DBG("Cannot remove source ID 0x%02x while BIS is synced", src_id);
			/* We shouldn't return a success here, but the Test Spec requires it at the
			 * moment, Errata to fix this:
			 * https://bluetooth.atlassian.net/browse/ES-28445
			 */
			return BT_GATT_ERR(BT_ATT_ERR_SUCCESS);
		}
	}

	/* If conn == NULL then it's a local operation and we do not need to ask the application */
	if (conn != NULL && scan_delegator_cbs != NULL &&
	    scan_delegator_cbs->remove_source != NULL) {
		/* Unlock mutex to avoid potential deadlock on app callback */
		err = k_mutex_unlock(&internal_state->mutex);
		__ASSERT(err == 0, "Failed to unlock mutex: %d", err);

		err = scan_delegator_cbs->remove_source(conn, src_id);
		if (err != 0) {
			LOG_DBG("Remove Source rejected with reason 0x%02x", err);

			return BT_GATT_ERR(BT_ATT_ERR_WRITE_REQ_REJECTED);
		}

		err = k_mutex_lock(&internal_state->mutex, SCAN_DELEGATOR_BUF_SEM_TIMEOUT);
		__ASSERT(err == 0, "Failed to lock mutex: %d", err);
	}

	free_recv_state(internal_state);

	set_receive_state_changed(internal_state);

	err = k_mutex_unlock(&internal_state->mutex);
	__ASSERT(err == 0, "Failed to unlock mutex: %d", err);

	LOG_DBG("Removed source with ID 0x%02x", src_id);

	/* app callback */
	receive_state_updated(conn, internal_state);

	return BT_GATT_ERR(BT_ATT_ERR_SUCCESS);
}

static ssize_t write_control_point(struct bt_conn *conn,
				   const struct bt_gatt_attr *attr,
				   const void *data, uint16_t len,
				   uint16_t offset, uint8_t flags)
{
	struct net_buf_simple buf;
	uint8_t opcode;
	int err;

	ARG_UNUSED(attr);
	ARG_UNUSED(flags);

	if (offset != 0) {
		return BT_GATT_ERR(BT_ATT_ERR_INVALID_OFFSET);
	} else if (len == 0) {
		return BT_GATT_ERR(BT_ATT_ERR_WRITE_REQ_REJECTED);
	}

	net_buf_simple_init_with_data(&buf, (void *)data, len);

	opcode = net_buf_simple_pull_u8(&buf);

	if (!BT_BAP_BASS_VALID_OPCODE(opcode)) {
		return BT_GATT_ERR(BT_BAP_BASS_ERR_OPCODE_NOT_SUPPORTED);
	}

	LOG_HEXDUMP_DBG(data, len, "Data");

	switch (opcode) {
	case BT_BAP_BASS_OP_SCAN_STOP:
		LOG_DBG("Assistant stopping scanning");

		if (buf.len != 0) {
			LOG_DBG("Invalid length %u", buf.size);
			return BT_GATT_ERR(BT_ATT_ERR_WRITE_REQ_REJECTED);
		}

		if (scan_delegator_cbs != NULL && scan_delegator_cbs->scanning_state != NULL) {
			scan_delegator_cbs->scanning_state(conn, false);
		}

		break;
	case BT_BAP_BASS_OP_SCAN_START:
		LOG_DBG("Assistant starting scanning");

		if (buf.len != 0) {
			return BT_GATT_ERR(BT_ATT_ERR_WRITE_REQ_REJECTED);
		}

		if (scan_delegator_cbs != NULL && scan_delegator_cbs->scanning_state != NULL) {
			scan_delegator_cbs->scanning_state(conn, true);
		}

		break;
	case BT_BAP_BASS_OP_ADD_SRC:
		LOG_DBG("Assistant adding source");

		err = scan_delegator_add_src(conn, &buf);
		if (err != 0) {
			LOG_DBG("Could not add source %d", err);
			return err;
		}

		break;
	case BT_BAP_BASS_OP_MOD_SRC:
		LOG_DBG("Assistant modifying source");

		err = scan_delegator_mod_src(conn, &buf);
		if (err != 0) {
			LOG_DBG("Could not modify source %d", err);
			return err;
		}

		break;
	case BT_BAP_BASS_OP_BROADCAST_CODE:
		LOG_DBG("Assistant setting broadcast code");

		err = scan_delegator_broadcast_code(conn, &buf);
		if (err != 0) {
			LOG_DBG("Could not set broadcast code");
			return err;
		}

		break;
	case BT_BAP_BASS_OP_REM_SRC:
		LOG_DBG("Assistant removing source");

		err = scan_delegator_rem_src(conn, &buf);
		if (err != 0) {
			LOG_DBG("Could not remove source %d", err);
			return err;
		}

		break;
	default:
		break;
	}

	return len;
}

static void recv_state_cfg_changed(const struct bt_gatt_attr *attr,
				   uint16_t value)
{
	ARG_UNUSED(attr);

	LOG_DBG("value 0x%04x", value);
}

static ssize_t read_recv_state(struct bt_conn *conn,
			       const struct bt_gatt_attr *attr, void *buf,
			       uint16_t len, uint16_t offset)
{
	uint8_t idx = POINTER_TO_UINT(BT_AUDIO_CHRC_USER_DATA(attr));
	struct bass_recv_state_internal *internal_state = &scan_delegator.recv_states[idx];
	__maybe_unused int err;
	ssize_t ret_val;

	if (IS_ENABLED(CONFIG_BT_BAP_SCAN_DELEGATOR_LOG_LEVEL_DBG)) {
		bt_debug_dump_recv_state(internal_state);
	}

	err = k_mutex_lock(&internal_state->mutex, SCAN_DELEGATOR_BUF_SEM_TIMEOUT);
	__ASSERT(err == 0, "Failed to lock mutex: %d", err);

	if (internal_state->active) {
		net_buf_put_recv_state(internal_state);

		ret_val = bt_gatt_attr_read(conn, attr, buf, len, offset, read_buf.data,
					    read_buf.len);

		err = k_mutex_unlock(&internal_state->mutex);
		__ASSERT(err == 0, "Failed to unlock mutex: %d", err);
	} else {
		err = k_mutex_unlock(&internal_state->mutex);
		__ASSERT(err == 0, "Failed to unlock mutex: %d", err);

		ret_val = bt_gatt_attr_read(conn, attr, buf, len, offset, NULL, 0);
	}

	return ret_val;
}

#define RECEIVE_STATE_CHARACTERISTIC(idx) \
	BT_AUDIO_CHRC(BT_UUID_BASS_RECV_STATE, \
		      BT_GATT_CHRC_READ | BT_GATT_CHRC_NOTIFY,\
		      BT_GATT_PERM_READ_ENCRYPT, \
		      read_recv_state, NULL, UINT_TO_POINTER(idx)), \
	BT_AUDIO_CCC(recv_state_cfg_changed)

static struct bt_gatt_attr attr_bass_svc[] = {
	BT_GATT_PRIMARY_SERVICE(BT_UUID_BASS),
	BT_AUDIO_CHRC(BT_UUID_BASS_CONTROL_POINT,
		      BT_GATT_CHRC_WRITE_WITHOUT_RESP | BT_GATT_CHRC_WRITE,
		      BT_GATT_PERM_WRITE_ENCRYPT,
		      NULL, write_control_point, NULL),
	RECEIVE_STATE_CHARACTERISTIC(0),
#if CONFIG_BT_BAP_SCAN_DELEGATOR_RECV_STATE_COUNT > 1
	RECEIVE_STATE_CHARACTERISTIC(1),
#if CONFIG_BT_BAP_SCAN_DELEGATOR_RECV_STATE_COUNT > 2
	RECEIVE_STATE_CHARACTERISTIC(2)
#endif /* CONFIG_BT_BAP_SCAN_DELEGATOR_RECV_STATE_COUNT > 2 */
#endif /* CONFIG_BT_BAP_SCAN_DELEGATOR_RECV_STATE_COUNT > 1 */
};

static struct bt_gatt_service bass_svc = BT_GATT_SERVICE(attr_bass_svc);

static int bass_register(void)
{
	int err;

	err = bt_gatt_service_register(&bass_svc);
	if (err != 0) {
		LOG_DBG("Failed to register BASS service (err %d)", err);
		return err;
	}

	LOG_DBG("BASS service registered");

	return 0;
}

static int bass_unregister(void)
{
	int err;

	err = bt_gatt_service_unregister(&bass_svc);
	if (err != 0) {
		LOG_DBG("Failed to unregister BASS service (err %d)", err);
		return err;
	}

	LOG_DBG("BASS service unregistered");

	return 0;
}


/****************************** PUBLIC API ******************************/
int bt_bap_scan_delegator_register(struct bt_bap_scan_delegator_cb *cb)
{
	int err;

	if (atomic_test_and_set_bit(scan_delegator_flags, SCAN_DELEGATOR_FLAG_REGISTERED)) {
		LOG_DBG("Scan delegator already registered");
		return -EALREADY;
	}

	err = bass_register();
	if (err != 0) {
		atomic_clear_bit(scan_delegator_flags, SCAN_DELEGATOR_FLAG_REGISTERED);
		return err;
	}

	scan_delegator_cbs = cb;

	return 0;
}

int bt_bap_scan_delegator_unregister(void)
{
	int err;

	if (atomic_test_and_set_bit(scan_delegator_flags, SCAN_DELEGATOR_FLAG_UNREGISTERING)) {
		LOG_DBG("Scan delegator already unregistering");
		return -EALREADY;
	}

	if (!atomic_test_bit(scan_delegator_flags, SCAN_DELEGATOR_FLAG_REGISTERED)) {
		LOG_DBG("Scan delegator not yet registered");
		atomic_clear_bit(scan_delegator_flags, SCAN_DELEGATOR_FLAG_UNREGISTERING);

		return -EAGAIN;
	}

	/* Cancel all pending work before unregistering the service */
	ARRAY_FOR_EACH_PTR(scan_delegator.recv_states, internal_state) {
		struct k_work_sync sync;

		/* Cancel k_work before taking the mutex to ensure that the work can be finished */
		(void)k_work_cancel_delayable_sync(&internal_state->notify_work, &sync);
	}

	err = bass_unregister();
	if (err != 0) {
		atomic_clear_bit(scan_delegator_flags, SCAN_DELEGATOR_FLAG_UNREGISTERING);

		/* Restart the work cancelled above, which only notifies the clients that have an
		 * update pending
		 */
		ARRAY_FOR_EACH_PTR(scan_delegator.recv_states, internal_state) {
			__maybe_unused int work_err;

			work_err = k_work_schedule(&internal_state->notify_work, K_NO_WAIT);
			__ASSERT(work_err >= 0, "Failed to schedule work: %d", work_err);
		}

		return err;
	}

	scan_delegator_cbs = NULL;

	ARRAY_FOR_EACH_PTR(scan_delegator.recv_states, internal_state) {
		err = k_mutex_lock(&internal_state->mutex, SCAN_DELEGATOR_BUF_SEM_TIMEOUT);
		__ASSERT(err == 0, "Failed to lock mutex: %d", err);

		ARRAY_FOR_EACH_PTR(internal_state->clients, client) {
			/* clear flags but keep address and ID as they should persist and only be
			 * updated when bonds are changed
			 */
			client->flags = (struct bass_recv_state_flags){0};
		}
		free_recv_state(internal_state);

		err = k_mutex_unlock(&internal_state->mutex);
		__ASSERT(err == 0, "Failed to unlock mutex: %d", err);
	}

	atomic_clear_bit(scan_delegator_flags, SCAN_DELEGATOR_FLAG_REGISTERED);
	atomic_clear_bit(scan_delegator_flags, SCAN_DELEGATOR_FLAG_UNREGISTERING);

	return 0;
}

int bt_bap_scan_delegator_set_pa_state(uint8_t src_id,
				       enum bt_bap_pa_state pa_state)
{
	struct bass_recv_state_internal *internal_state = bass_lookup_src_id(src_id);
	struct bt_bap_scan_delegator_recv_state *recv_state;
	bool state_changed = false;
	__maybe_unused int err;

	if (internal_state == NULL) {
		LOG_DBG("Could not find recv_state by src_id %u", src_id);
		return -EINVAL;
	}

	err = k_mutex_lock(&internal_state->mutex, SCAN_DELEGATOR_BUF_SEM_TIMEOUT);
	__ASSERT(err == 0, "Failed to lock mutex: %d", err);

	recv_state = &internal_state->state;
	/* We consider the PA sync request handled when this function is called. This will allow for
	 * following requests to sync, if not already synced, to trigger the callback again.
	 */
	internal_state->pa_sync_requested = false;

	if (recv_state->pa_sync_state != pa_state) {
		recv_state->pa_sync_state = pa_state;
		set_receive_state_changed(internal_state);
		state_changed = true;
	}

	err = k_mutex_unlock(&internal_state->mutex);
	__ASSERT(err == 0, "Failed to unlock mutex: %d", err);

	if (state_changed) {
		/* app callback */
		receive_state_updated(NULL, internal_state);
	}

	return 0;
}

int bt_bap_scan_delegator_set_bis_sync_state(
	uint8_t src_id,
	uint32_t bis_synced[CONFIG_BT_BAP_BASS_MAX_SUBGROUPS])
{
	struct bass_recv_state_internal *internal_state = bass_lookup_src_id(src_id);
	uint32_t big_sync_bitfield;
	__maybe_unused int err;
	bool notify = false;

	if (internal_state == NULL) {
		LOG_DBG("Could not find recv_state by src_id %u", src_id);
		return -EINVAL;
	}

	err = k_mutex_lock(&internal_state->mutex, SCAN_DELEGATOR_BUF_SEM_TIMEOUT);
	__ASSERT(err == 0, "Failed to lock mutex: %d", err);

	/* Verify state for all subgroups before assigning any data */
	big_sync_bitfield = 0U;
	for (uint8_t i = 0U; i < internal_state->state.num_subgroups; i++) {
		if (i >= CONFIG_BT_BAP_BASS_MAX_SUBGROUPS) {
			break;
		}

		if (bis_synced[i] == BT_BAP_BIS_SYNC_FAILED) {
			big_sync_bitfield = BT_BAP_BIS_SYNC_FAILED;
			if (big_sync_bitfield != BT_BAP_BIS_SYNC_FAILED) {
				LOG_DBG("Subgroup[%u]: Invalid combination of "
					"0x%08X and BT_BAP_BIS_SYNC_FAILED (0x%08X)",
					i, big_sync_bitfield, BT_BAP_BIS_SYNC_FAILED);
				return -EINVAL;
			}
		} else {
			if (big_sync_bitfield == BT_BAP_BIS_SYNC_FAILED) {
				LOG_DBG("Subgroup[%u]: Invalid combination of "
					"BT_BAP_BIS_SYNC_FAILED (0x%08X) and 0x%08X",
					i, BT_BAP_BIS_SYNC_FAILED, bis_synced[i]);
				return -EINVAL;
			}
			big_sync_bitfield |= bis_synced[i];

			if (!bits_subset_of(bis_synced[i], internal_state->requested_bis_sync[i])) {
				err = k_mutex_unlock(&internal_state->mutex);
				__ASSERT(err == 0, "Failed to unlock mutex: %d", err);

				LOG_DBG("Subgroup[%u] invalid bis_sync value 0x%08X for 0x%08X", i,
					bis_synced[i], internal_state->requested_bis_sync[i]);
				return -EINVAL;
			}
		}
	}

	if (internal_state->state.pa_sync_state != BT_BAP_PA_STATE_SYNCED &&
	    big_sync_bitfield != 0U && big_sync_bitfield != BT_BAP_BIS_SYNC_FAILED) {
		err = k_mutex_unlock(&internal_state->mutex);
		__ASSERT(err == 0, "Failed to unlock mutex: %d", err);

		LOG_DBG("PA for src_id %u isn't synced, cannot be BIG synced", src_id);
		return -EINVAL;
	}

	for (uint8_t i = 0U; i < internal_state->state.num_subgroups; i++) {
		struct bt_bap_bass_subgroup *subgroup =
			&internal_state->state.subgroups[i];

		if (i >= CONFIG_BT_BAP_BASS_MAX_SUBGROUPS) {
			break;
		}

		if (bis_synced[i] != subgroup->bis_sync) {
			notify = true;
			subgroup->bis_sync = bis_synced[i];
		}
	}

	if (internal_state->state.encrypt_state == BT_BAP_BIG_ENC_STATE_BAD_CODE) {
		(void)memset(internal_state->state.bad_code, 0xFF,
			     sizeof(internal_state->state.bad_code));
	}

	if (notify) {
		set_receive_state_changed(internal_state);
	}

	err = k_mutex_unlock(&internal_state->mutex);
	__ASSERT(err == 0, "Failed to unlock mutex: %d", err);

	LOG_DBG("Source ID 0x%02x synced", src_id);

	if (notify) {
		/* app callback */
		receive_state_updated(NULL, internal_state);
	}

	return 0;
}

static bool valid_bt_bap_scan_delegator_add_src_param(
	const struct bt_bap_scan_delegator_add_src_param *param)
{
	uint32_t aggregated_bis_syncs = 0U;

	if (param->broadcast_id > BT_AUDIO_BROADCAST_ID_MAX) {
		LOG_DBG("Invalid broadcast_id: %u", param->broadcast_id);

		return false;
	}

	if (param->addr.type > BT_ADDR_LE_RANDOM) {
		LOG_DBG("param->addr.type %u is invalid", param->addr.type);
		return false;
	}

	if (param->sid > BT_GAP_SID_MAX) {
		LOG_DBG("param->sid %d is invalid", param->sid);
		return false;
	}

	if (param->num_subgroups > CONFIG_BT_BAP_BASS_MAX_SUBGROUPS) {
		LOG_WRN("Too many subgroups %u/%u",
			param->num_subgroups,
			CONFIG_BT_BAP_BASS_MAX_SUBGROUPS);

		return false;
	}

	if (!IN_RANGE(param->pa_state, BT_BAP_PA_STATE_NOT_SYNCED, BT_BAP_PA_STATE_NO_PAST)) {
		LOG_DBG("Invalid PA state: %d", param->pa_state);

		return false;
	}

	for (uint8_t i = 0U; i < param->num_subgroups; i++) {
		const struct bt_bap_bass_subgroup *subgroup = &param->subgroups[i];

		if (!bis_syncs_unique_or_no_pref(subgroup->bis_sync,
						 aggregated_bis_syncs)) {
			LOG_DBG("Invalid BIS sync: %u", subgroup->bis_sync);

			return false;
		}

		aggregated_bis_syncs |= subgroup->bis_sync;

		if (subgroup->metadata_len > CONFIG_BT_AUDIO_CODEC_CFG_MAX_METADATA_SIZE) {
			LOG_DBG("subgroup[%u]: Invalid metadata_len: %u",
				i, subgroup->metadata_len);

			return false;
		}
	}

	return true;
}

int bt_bap_scan_delegator_add_src(const struct bt_bap_scan_delegator_add_src_param *param)
{
	struct bass_recv_state_internal *internal_state = NULL;
	struct bt_bap_scan_delegator_recv_state *state;
	__maybe_unused int err;

	if (atomic_test_bit(scan_delegator_flags, SCAN_DELEGATOR_FLAG_UNREGISTERING) ||
	    !atomic_test_bit(scan_delegator_flags, SCAN_DELEGATOR_FLAG_REGISTERED)) {
		LOG_DBG("Scan delegator not available");
		return -EAGAIN;
	}

	if (!valid_bt_bap_scan_delegator_add_src_param(param)) {
		return -EINVAL;
	}

	internal_state = bass_lookup_state(param->addr.type, param->sid, param->broadcast_id);
	if (internal_state != NULL) {
		LOG_DBG("Adding addr.type=0x%02X adv_sid=0x%02X and broadcast_id=0x%06X would "
			"result in duplication",
			param->addr.type, param->sid, param->broadcast_id);

		return -EALREADY;
	}

	internal_state = get_free_recv_state();
	if (internal_state == NULL) {
		LOG_DBG("Could not get free receive state");

		return -ENOMEM;
	}

	err = k_mutex_lock(&internal_state->mutex, SCAN_DELEGATOR_BUF_SEM_TIMEOUT);
	__ASSERT(err == 0, "Failed to lock mutex: %d", err);

	state = &internal_state->state;

	state->src_id = next_src_id();
	bt_addr_le_copy(&state->addr, &param->addr);
	state->adv_sid = param->sid;
	state->broadcast_id = param->broadcast_id;
	state->pa_sync_state = param->pa_state;
	state->encrypt_state = param->encrypt_state;
	state->num_subgroups = param->num_subgroups;

	if (state->num_subgroups > 0U) {
		(void)memcpy(state->subgroups, param->subgroups,
			     sizeof(state->subgroups));
	} else {
		(void)memset(state->subgroups, 0, sizeof(state->subgroups));
	}

	internal_state->active = true;

	/* Set all requested_bis_sync to BT_BAP_BIS_SYNC_NO_PREF, as no
	 * Broadcast Assistant has set any requests yet
	 */
	for (size_t i = 0U; i < ARRAY_SIZE(internal_state->requested_bis_sync); i++) {
		internal_state->requested_bis_sync[i] = BT_BAP_BIS_SYNC_NO_PREF;
	}

	set_receive_state_changed(internal_state);

	err = k_mutex_unlock(&internal_state->mutex);
	__ASSERT(err == 0, "Failed to unlock mutex: %d", err);

	LOG_DBG("New source added");

	/* app callback */
	receive_state_updated(NULL, internal_state);

	return state->src_id;
}

static bool valid_bt_bap_scan_delegator_mod_src_param(
	const struct bt_bap_scan_delegator_mod_src_param *param)
{
	uint32_t aggregated_bis_syncs = 0U;

	if (param->broadcast_id > BT_AUDIO_BROADCAST_ID_MAX) {
		LOG_DBG("Invalid broadcast_id: %u", param->broadcast_id);

		return false;
	}

	if (param->num_subgroups > CONFIG_BT_BAP_BASS_MAX_SUBGROUPS) {
		LOG_WRN("Too many subgroups %u/%u",
			param->num_subgroups,
			CONFIG_BT_BAP_BASS_MAX_SUBGROUPS);

		return false;
	}

	for (uint8_t i = 0U; i < param->num_subgroups; i++) {
		const struct bt_bap_bass_subgroup *subgroup = &param->subgroups[i];

		if (subgroup->bis_sync != BT_BAP_BIS_SYNC_FAILED &&
		    !bis_syncs_unique_or_no_pref(subgroup->bis_sync, aggregated_bis_syncs)) {
			LOG_DBG("Invalid BIS sync: %u", subgroup->bis_sync);

			return false;
		}

		aggregated_bis_syncs |= subgroup->bis_sync;

		if (subgroup->metadata_len > CONFIG_BT_AUDIO_CODEC_CFG_MAX_METADATA_SIZE) {
			LOG_DBG("subgroup[%u]: Invalid metadata_len: %u",
				i, subgroup->metadata_len);

			return false;
		}
	}

	return true;
}

int bt_bap_scan_delegator_mod_src(const struct bt_bap_scan_delegator_mod_src_param *param)
{
	struct bass_recv_state_internal *internal_state = NULL;
	struct bt_bap_scan_delegator_recv_state *state;
	bool state_changed = false;
	__maybe_unused int err;

	if (!valid_bt_bap_scan_delegator_mod_src_param(param)) {
		return -EINVAL;
	}

	internal_state = bass_lookup_src_id(param->src_id);
	if (internal_state == NULL) {
		LOG_DBG("Could not find receive state with src_id %u", param->src_id);

		return -ENOENT;
	}

	err = k_mutex_lock(&internal_state->mutex, SCAN_DELEGATOR_BUF_SEM_TIMEOUT);
	__ASSERT(err == 0, "Failed to lock mutex: %d", err);

	state = &internal_state->state;

	if (state->broadcast_id != param->broadcast_id) {
		state->broadcast_id = param->broadcast_id;
		state_changed = true;
	}

	if (state->num_subgroups != param->num_subgroups) {
		state->num_subgroups = param->num_subgroups;
		state_changed = true;
	}

	if (state->encrypt_state != param->encrypt_state) {
		state->encrypt_state = param->encrypt_state;

		if (state->encrypt_state == BT_BAP_BIG_ENC_STATE_BAD_CODE) {
			(void)memset(state->bad_code, 0xFF, sizeof(internal_state->state.bad_code));
		}

		state_changed = true;
	}

	/* Verify that the BIS sync values is acceptable for the receive state */
	for (uint8_t i = 0U; i < state->num_subgroups; i++) {
		const uint32_t bis_sync = param->subgroups[i].bis_sync;
		const uint32_t bis_sync_requested = internal_state->requested_bis_sync[i];

		if (bis_sync != BT_BAP_BIS_SYNC_FAILED &&
		    !bits_subset_of(bis_sync, bis_sync_requested)) {
			err = k_mutex_unlock(&internal_state->mutex);
			__ASSERT(err == 0, "Failed to unlock mutex: %d", err);

			LOG_DBG("Subgroup[%d] invalid bis_sync value 0x%08X for 0x%08X", i,
				bis_sync, bis_sync_requested);
			return -EINVAL;
		}
	}

	for (uint8_t i = 0U; i < state->num_subgroups; i++) {
		const struct bt_bap_bass_subgroup *param_subgroup = &param->subgroups[i];
		struct bt_bap_bass_subgroup *subgroup = &state->subgroups[i];

		if (subgroup->bis_sync != param_subgroup->bis_sync) {
			subgroup->bis_sync = param_subgroup->bis_sync;
			state_changed = true;
		}

		if (subgroup->metadata_len != param_subgroup->metadata_len) {
			subgroup->metadata_len = param_subgroup->metadata_len;
			state_changed = true;
		}

		if (subgroup->metadata_len != param_subgroup->metadata_len ||
		    memcmp(subgroup->metadata, param_subgroup->metadata,
			   param_subgroup->metadata_len) != 0) {
			(void)memcpy(subgroup->metadata,
				     param_subgroup->metadata,
				     param_subgroup->metadata_len);
			subgroup->metadata_len = param_subgroup->metadata_len;
			state_changed = true;
		}
	}

	if (state_changed) {
		set_receive_state_changed(internal_state);
	}

	err = k_mutex_unlock(&internal_state->mutex);
	__ASSERT(err == 0, "Failed to unlock mutex: %d", err);

	if (state_changed) {
		LOG_DBG("Source modified");

		/* app callback */
		receive_state_updated(NULL, internal_state);
	}

	return 0;
}

int bt_bap_scan_delegator_rem_src(uint8_t src_id)
{
	struct net_buf_simple buf;

	net_buf_simple_init_with_data(&buf, (void *)&src_id, sizeof(src_id));

	if (scan_delegator_rem_src(NULL, &buf) == 0) {
		return 0;
	} else {
		return -EINVAL;
	}
}

void bt_bap_scan_delegator_foreach_state(bt_bap_scan_delegator_state_func_t func, void *user_data)
{
	for (size_t i = 0U; i < ARRAY_SIZE(scan_delegator.recv_states); i++) {
		if (scan_delegator.recv_states[i].active) {
			bool stop;

			stop = func(&scan_delegator.recv_states[i].state, user_data);
			if (stop) {
				return;
			}
		}
	}
}

struct scan_delegator_state_find_state_param {
	const struct bt_bap_scan_delegator_recv_state *recv_state;
	bt_bap_scan_delegator_state_func_t func;
	void *user_data;
};

static bool
scan_delegator_state_find_state_cb(const struct bt_bap_scan_delegator_recv_state *recv_state,
				   void *user_data)
{
	struct scan_delegator_state_find_state_param *param = user_data;
	bool found;

	found = param->func(recv_state, param->user_data);
	if (found) {
		param->recv_state = recv_state;

		return true;
	}

	return false;
}

const struct bt_bap_scan_delegator_recv_state *
bt_bap_scan_delegator_find_state(bt_bap_scan_delegator_state_func_t func, void *user_data)
{
	struct scan_delegator_state_find_state_param param = {
		.recv_state = NULL,
		.func = func,
		.user_data = user_data,
	};

	bt_bap_scan_delegator_foreach_state(scan_delegator_state_find_state_cb, &param);

	return param.recv_state;
}

const struct bt_bap_scan_delegator_recv_state *bt_bap_scan_delegator_lookup_src_id(uint8_t src_id)
{
	const struct bass_recv_state_internal *internal_state = bass_lookup_src_id(src_id);

	if (internal_state != NULL) {
		return &internal_state->state;
	}

	return NULL;
}

static int scan_delegator_init(void)
{
	static struct bt_conn_auth_info_cb auth_callbacks = {
		.pairing_complete = pairing_complete_cb,
		.bond_deleted = bond_deleted_cb,
	};
	__maybe_unused int err;

	ARRAY_FOR_EACH(scan_delegator.recv_states, idx) {
		struct bass_recv_state_internal *internal_state = &scan_delegator.recv_states[idx];

		/* Store the pointer to the first characteristic in each receive state */
		internal_state->index = idx;
		/* Every 3rd attribute is a new receive state, starting from attrs[3] */
		internal_state->attr = &bass_svc.attrs[(idx + 1U) * 3U];

		err = k_mutex_init(&internal_state->mutex);
		__ASSERT(err == 0, "Failed to initialize mutex: %d", err);

		k_work_init_delayable(&internal_state->notify_work, notify_work_handler);

		ARRAY_FOR_EACH_PTR(internal_state->clients, client) {
			bt_addr_le_copy(&client->addr, BT_ADDR_LE_NONE);
		}

		err = k_mutex_init(&internal_state->mutex);
		__ASSERT(err == 0, "Failed to initialize mutex");
	}

	err = bt_conn_auth_info_cb_register(&auth_callbacks);
	__ASSERT(err == 0, "Failed to register auth_callbacks: %d", err);

	return 0;
}

SYS_INIT(scan_delegator_init, APPLICATION, 0);
