/*
 * Copyright (c) 2021-2026 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include <zephyr/autoconf.h>
#include <zephyr/bluetooth/assigned_numbers.h>
#include <zephyr/bluetooth/att.h>
#include <zephyr/bluetooth/audio/audio.h>
#include <zephyr/bluetooth/audio/bap.h>
#include <zephyr/bluetooth/addr.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/gap.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/hci.h>
#include <zephyr/bluetooth/hci_types.h>
#include <zephyr/bluetooth/iso.h>
#include <zephyr/bluetooth/uuid.h>
#include <zephyr/kernel.h>
#include <zephyr/net_buf.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>
#include <zephyr/sys/util_macro.h>
#include <zephyr/toolchain.h>

#include "../../../../../subsys/bluetooth/host/hci_core.h"
#include "common.h"
#include "bap_common.h"
#include "bstests.h"
#include <zephyr/syscalls/kernel.h>

LOG_MODULE_REGISTER(bap_broadcast_assistant_test);

#ifdef CONFIG_BT_BAP_BROADCAST_ASSISTANT

extern enum bst_result_t bst_result;

/* BASS variables */
static volatile uint32_t g_broadcast_id;
static volatile uint8_t g_recv_state_count;
static struct bt_bap_scan_delegator_recv_state recv_state;
CREATE_FLAG(flag_discovery_complete);
CREATE_FLAG(flag_write_complete);
CREATE_FLAG(flag_cb_called);
CREATE_FLAG(flag_broadcaster_found);
CREATE_FLAG(flag_pa_synced);
CREATE_FLAG(flag_pa_terminated);
CREATE_FLAG(flag_mtu_exchanged);
CREATE_FLAG(flag_recv_state_read);
CREATE_FLAG(flag_recv_state_updated);
CREATE_FLAG(flag_recv_state_updated_with_bis_sync);
CREATE_FLAG(flag_recv_state_removed);
CREATE_FLAG(flag_broadcast_code_requested);
CREATE_FLAG(flag_incorrect_broadcast_code);
CREATE_FLAG(flag_remove_source_cb_called);
CREATE_FLAG(flag_remove_source_rejected);

/* Broadcaster variables */
static bt_addr_le_t g_broadcaster_addr;
static struct bt_le_scan_recv_info g_broadcaster_info;
static struct bt_le_per_adv_sync *g_pa_sync;

static uint8_t metadata[] = {BT_AUDIO_CODEC_DATA(BT_AUDIO_METADATA_TYPE_VENDOR, LONG_META)};

static const char *phy2str(uint8_t phy)
{
	switch (phy) {
	case 0: return "No packets";
	case BT_GAP_LE_PHY_1M: return "LE 1M";
	case BT_GAP_LE_PHY_2M: return "LE 2M";
	case BT_GAP_LE_PHY_CODED: return "LE Coded";
	default: return "Unknown";
	}
}

static void bap_broadcast_assistant_discover_cb(struct bt_conn *conn, int err,
				    uint8_t recv_state_count)
{
	ARG_UNUSED(conn);

	if (err != 0) {
		FAIL("BASS discover failed (%d)\n", err);
		return;
	}

	if (recv_state_count == 0U) {
		FAIL("No receive states found\n");
		return;
	}

	LOG_INF("BASS discover done with %u recv states", recv_state_count);

	g_recv_state_count = recv_state_count;
	SET_FLAG(flag_discovery_complete);
}

static void bap_broadcast_assistant_scan_cb(const struct bt_le_scan_recv_info *info,
				uint32_t broadcast_id)
{
	LOG_DBG("Scan Recv: [DEVICE]: %s, broadcast_id 0x%06X, "
		"interval (ms) %u), SID 0x%x, RSSI %i",
		bt_addr_le_str(info->addr), broadcast_id, info->interval * 5 / 4,
		info->sid, info->rssi);

	(void)memcpy(&g_broadcaster_info, info, sizeof(g_broadcaster_info));
	bt_addr_le_copy(&g_broadcaster_addr, info->addr);
	g_broadcast_id = broadcast_id;
	SET_FLAG(flag_broadcaster_found);
}

static bool metadata_entry(struct bt_data *data, void *user_data)
{
	char metadata[CONFIG_BT_AUDIO_CODEC_CFG_MAX_METADATA_SIZE] = {0};

	ARG_UNUSED(user_data);

	(void)bin2hex(data->data, data->data_len, metadata, sizeof(metadata));

	LOG_DBG("\t\tMetadata length %u, type %u, data: %s",
		data->data_len, data->type, metadata);

	return true;
}

static void bap_broadcast_assistant_recv_state_cb(
	struct bt_conn *conn, int err,
	const struct bt_bap_scan_delegator_recv_state *state)
{
	char bad_code[BT_ISO_BROADCAST_CODE_SIZE * 2 + 1];

	if (err != 0) {
		FAIL("BASS recv state read failed (%d)\n", err);
		return;
	}

	SET_FLAG(flag_recv_state_read);

	if (state == NULL) {
		/* Empty receive state */
		return;
	}

	(void)bin2hex(state->bad_code, BT_ISO_BROADCAST_CODE_SIZE, bad_code, sizeof(bad_code));
	LOG_DBG("BASS recv state: src_id %u, addr %s, sid %u, sync_state %u, encrypt_state %u%s%s",
		state->src_id, bt_addr_le_str(&state->addr), state->adv_sid, state->pa_sync_state,
		state->encrypt_state,
		state->encrypt_state == BT_BAP_BIG_ENC_STATE_BAD_CODE ? ", bad code: " : "",
		state->encrypt_state == BT_BAP_BIG_ENC_STATE_BAD_CODE ? bad_code : "");

	if (state->encrypt_state == BT_BAP_BIG_ENC_STATE_BCODE_REQ) {
		SET_FLAG(flag_broadcast_code_requested);
	} else if (state->encrypt_state == BT_BAP_BIG_ENC_STATE_BAD_CODE) {
		SET_FLAG(flag_incorrect_broadcast_code);
		if (memcmp(state->bad_code, BAD_BROADCAST_CODE, BT_ISO_BROADCAST_CODE_SIZE) !=
		    0) {
			FAIL("Bad code is not what we sent\n");
			return;
		}

		for (uint8_t i = 0U; i < state->num_subgroups; i++) {
			const struct bt_bap_bass_subgroup *subgroup = &state->subgroups[i];

			if (subgroup->bis_sync != 0U) {
				FAIL("Invalid BIS sync value 0x%08X for bad broadcast code\n",
				     subgroup->bis_sync);
				return;
			}
		}
	}

	for (uint8_t i = 0U; i < state->num_subgroups; i++) {
		const struct bt_bap_bass_subgroup *subgroup = &state->subgroups[i];
		struct net_buf_simple buf;

		LOG_DBG("\t[%d]: BIS sync %u, metadata_len %u",
			i, subgroup->bis_sync, subgroup->metadata_len);

		net_buf_simple_init_with_data(&buf, (void *)subgroup->metadata,
					      subgroup->metadata_len);
		bt_data_parse(&buf, metadata_entry, NULL);

		if (subgroup->bis_sync != 0) {
			SET_FLAG(flag_recv_state_updated_with_bis_sync);
		}
	}

#if defined(CONFIG_BT_PER_ADV_SYNC_TRANSFER_SENDER)
	if (state->pa_sync_state == BT_BAP_PA_STATE_INFO_REQ) {
		LOG_INF("Sending PAST %p to %p", g_pa_sync, conn);
		err = bt_le_per_adv_sync_transfer(g_pa_sync, conn,
						  BT_UUID_BASS_VAL);
		if (err != 0) {
			FAIL("Could not transfer periodic adv sync: %d\n", err);
			return;
		}
	}
#endif /* CONFIG_BT_PER_ADV_SYNC_TRANSFER_SENDER */

	memcpy(&recv_state, state, sizeof(recv_state));
	SET_FLAG(flag_cb_called);
	SET_FLAG(flag_recv_state_updated);
}

static void bap_broadcast_assistant_recv_state_removed_cb(struct bt_conn *conn, uint8_t src_id)
{
	ARG_UNUSED(conn);

	LOG_INF("BASS recv state %u removed", src_id);
	SET_FLAG(flag_cb_called);

	SET_FLAG(flag_recv_state_removed);
}

static void bap_broadcast_assistant_scan_start_cb(struct bt_conn *conn, int err)
{
	ARG_UNUSED(conn);

	if (err != 0) {
		FAIL("BASS scan start failed (%d)\n", err);
		return;
	}

	LOG_INF("BASS scan start successful");
	SET_FLAG(flag_write_complete);
}

static void bap_broadcast_assistant_scan_stop_cb(struct bt_conn *conn, int err)
{
	ARG_UNUSED(conn);

	if (err != 0) {
		FAIL("BASS scan stop failed (%d)\n", err);
		return;
	}

	LOG_INF("BASS scan stop successful");
	SET_FLAG(flag_write_complete);
}

static void bap_broadcast_assistant_add_src_cb(struct bt_conn *conn, int err)
{
	ARG_UNUSED(conn);

	if (err != 0) {
		FAIL("BASS add source failed (%d)\n", err);
		return;
	}

	LOG_INF("BASS add source successful");
	SET_FLAG(flag_write_complete);
}

static void bap_broadcast_assistant_mod_src_cb(struct bt_conn *conn, int err)
{
	ARG_UNUSED(conn);

	if (err != 0) {
		FAIL("BASS modify source failed (%d)\n", err);
		return;
	}

	LOG_INF("BASS modify source successful");
	SET_FLAG(flag_write_complete);
}

static void bap_broadcast_assistant_broadcast_code_cb(struct bt_conn *conn, int err)
{
	ARG_UNUSED(conn);

	if (err != 0) {
		FAIL("BASS broadcast code failed (%d)\n", err);
		return;
	}

	LOG_INF("BASS broadcast code successful");
	SET_FLAG(flag_write_complete);
}

static void bap_broadcast_assistant_rem_src_cb(struct bt_conn *conn, int err)
{
	ARG_UNUSED(conn);

	SET_FLAG(flag_remove_source_cb_called);

	if (err != 0) {
		if (err == BT_ATT_ERR_WRITE_REQ_REJECTED) {
			SET_FLAG(flag_remove_source_rejected);
			LOG_INF("Remove source rejected (expected): err=%d", err);
			return;
		}

		FAIL("BASS remove source failed (err %d)\n", err);
		return;
	}

	LOG_INF("BASS remove source successful");
	SET_FLAG(flag_write_complete);
}

static struct bt_bap_broadcast_assistant_cb broadcast_assistant_cbs = {
	.discover = bap_broadcast_assistant_discover_cb,
	.scan = bap_broadcast_assistant_scan_cb,
	.recv_state = bap_broadcast_assistant_recv_state_cb,
	.recv_state_removed = bap_broadcast_assistant_recv_state_removed_cb,
	.scan_start = bap_broadcast_assistant_scan_start_cb,
	.scan_stop = bap_broadcast_assistant_scan_stop_cb,
	.add_src = bap_broadcast_assistant_add_src_cb,
	.mod_src = bap_broadcast_assistant_mod_src_cb,
	.broadcast_code = bap_broadcast_assistant_broadcast_code_cb,
	.rem_src = bap_broadcast_assistant_rem_src_cb,
};

static void att_mtu_updated(struct bt_conn *conn, uint16_t tx, uint16_t rx)
{
	ARG_UNUSED(conn);
	ARG_UNUSED(tx);
	ARG_UNUSED(rx);

	SET_FLAG(flag_mtu_exchanged);
}

static struct bt_gatt_cb gatt_callbacks = {
	.att_mtu_updated = att_mtu_updated,
};

static void sync_cb(struct bt_le_per_adv_sync *sync,
		    struct bt_le_per_adv_sync_synced_info *info)
{
	LOG_INF("PER_ADV_SYNC[%u]: [DEVICE]: %s synced, "
		"Interval 0x%04x (%u ms), PHY %s",
		bt_le_per_adv_sync_get_index(sync), bt_addr_le_str(info->addr), info->interval,
		info->interval * 5 / 4, phy2str(info->phy));

	SET_FLAG(flag_pa_synced);
}

static void term_cb(struct bt_le_per_adv_sync *sync,
		    const struct bt_le_per_adv_sync_term_info *info)
{
	LOG_INF("PER_ADV_SYNC[%u]: [DEVICE]: %s sync terminated",
		bt_le_per_adv_sync_get_index(sync), bt_addr_le_str(info->addr));

	SET_FLAG(flag_pa_terminated);
}

static struct bt_le_per_adv_sync_cb sync_callbacks = {
	.synced = sync_cb,
	.term = term_cb,
};

static void test_exchange_mtu(void)
{
	WAIT_FOR_FLAG(flag_mtu_exchanged);
	LOG_INF("MTU exchanged");
}

static void update_conn_params(void)
{
	/* When we are the broadcast assistant we do not know the PA interval or ISO interval, so
	 * set the connection parameters to something that is unlike to be a multiple of either to
	 * avoid issues with e.g. PAST.
	 * 45 fits nicely as it is not a multiple of neither BT_BAP_ADV_PARAM_BROADCAST_FAST or
	 * BT_BAP_ADV_PARAM_BROADCAST_SLOW, nor 7.5 ms or 10 ms for ISO
	 */
	int err;

	UNSET_FLAG(flag_conn_updated);
	err = bt_conn_le_param_update(default_conn,
				      BT_LE_CONN_PARAM(BT_GAP_MS_TO_CONN_INTERVAL(35),
						       BT_GAP_MS_TO_CONN_INTERVAL(35), 0,
						       BT_GAP_MS_TO_CONN_TIMEOUT(4000)));
	if (err != 0) {
		FAIL("Failed to update connection parameters %d\n", err);
		return;
	}

	WAIT_FOR_FLAG(flag_conn_updated);
}

static void test_bass_discover(void)
{
	int err;

	LOG_INF("Discovering BASS");
	UNSET_FLAG(flag_discovery_complete);
	err = bt_bap_broadcast_assistant_discover(default_conn);
	if (err != 0) {
		FAIL("Failed to discover BASS %d\n", err);
		return;
	}

	WAIT_FOR_FLAG(flag_discovery_complete);

	/* Verify that we can discover again */
	UNSET_FLAG(flag_discovery_complete);
	err = bt_bap_broadcast_assistant_discover(default_conn);
	if (err != 0) {
		FAIL("Failed to discover BASS for the second time: %d\n", err);
		return;
	}

	WAIT_FOR_FLAG(flag_discovery_complete);
	LOG_INF("Discovery complete");
}

static void test_bass_read_receive_states(void)
{
	for (uint8_t i = 0U; i < g_recv_state_count; i++) {
		int err;

		UNSET_FLAG(flag_recv_state_read);
		err = bt_bap_broadcast_assistant_read_recv_state(default_conn, i);
		if (err != 0) {
			FAIL("Failed to read receive state with idx %u: %d\n",
			     i, err);
			return;
		}

		WAIT_FOR_FLAG(flag_recv_state_read);
	}

	LOG_INF("Receive state read complete");
}

static void test_bass_scan_start(void)
{
	int err;

	LOG_INF("Starting scan");
	UNSET_FLAG(flag_write_complete);
	err = bt_bap_broadcast_assistant_scan_start(default_conn, true);
	if (err != 0) {
		FAIL("Could not write scan start to BASS (err %d)\n", err);
		return;
	}

	WAIT_FOR_FLAG(flag_write_complete);
	WAIT_FOR_FLAG(flag_broadcaster_found);
	LOG_INF("Scan started");
}

static void test_bass_scan_stop(void)
{
	int err;

	LOG_INF("Stopping scan");
	UNSET_FLAG(flag_write_complete);
	err = bt_bap_broadcast_assistant_scan_stop(default_conn);
	if (err != 0) {
		FAIL("Could not write scan stop to BASS (err %d)\n", err);
		return;
	}

	WAIT_FOR_FLAG(flag_write_complete);
	LOG_INF("Scan stopped");
}

static void test_bass_create_pa_sync(void)
{
	int err;
	struct bt_le_per_adv_sync_param sync_create_param = { 0 };

	LOG_INF("Creating Periodic Advertising Sync...");
	bt_addr_le_copy(&sync_create_param.addr, &g_broadcaster_addr);
	sync_create_param.sid = g_broadcaster_info.sid;
	sync_create_param.timeout = 0xa;
	err = bt_le_per_adv_sync_create(&sync_create_param, &g_pa_sync);
	if (err != 0) {
		FAIL("Could not create PA syncs (err %d)\n", err);
		return;
	}

	WAIT_FOR_FLAG(flag_pa_synced);
	LOG_INF("PA synced");
}

static void test_bass_add_source(void)
{
	int err;
	struct bt_bap_broadcast_assistant_add_src_param add_src_param = { 0 };
	struct bt_bap_bass_subgroup subgroup = { 0 };

	LOG_INF("Adding source");
	UNSET_FLAG(flag_write_complete);
	UNSET_FLAG(flag_cb_called);
	bt_addr_le_copy(&add_src_param.addr, &g_broadcaster_addr);
	add_src_param.adv_sid = g_broadcaster_info.sid;
	add_src_param.num_subgroups = 1U;
	add_src_param.pa_interval = g_broadcaster_info.interval;
	add_src_param.pa_sync = false;
	add_src_param.broadcast_id = g_broadcast_id;
	add_src_param.subgroups = &subgroup;
	subgroup.bis_sync = 0;
	subgroup.metadata_len = 0;
	err = bt_bap_broadcast_assistant_add_src(default_conn, &add_src_param);
	if (err != 0) {
		FAIL("Could not add source (err %d)\n", err);
		return;
	}

	WAIT_FOR_FLAG(flag_recv_state_updated);

	if (!bt_addr_le_eq(&recv_state.addr, &add_src_param.addr)) {
		FAIL("Unexpected bt_addr_le_str(&recv_state.addr) %s != %s\n",
		     bt_addr_le_str(&recv_state.addr), bt_addr_le_str(&add_src_param.addr));
		return;
	}

	if (recv_state.adv_sid != add_src_param.adv_sid) {
		FAIL("Unexpected SID: %u\n", recv_state.adv_sid);
		return;
	}

	if (recv_state.pa_sync_state != BT_BAP_PA_STATE_NOT_SYNCED) {
		FAIL("Unexpected PA sync state: %d\n", recv_state.pa_sync_state);
		return;
	}

	if (recv_state.encrypt_state != BT_BAP_BIG_ENC_STATE_NO_ENC) {
		FAIL("Unexpected BIG encryption state: %d\n", recv_state.pa_sync_state);
		return;
	}

	if (recv_state.broadcast_id != add_src_param.broadcast_id) {
		FAIL("Unexpected broadcast ID: 0x%06X != 0x%06X\n", recv_state.broadcast_id,
		     add_src_param.broadcast_id);
		return;
	}

	if (recv_state.num_subgroups != add_src_param.num_subgroups) {
		FAIL("Unexpected number of subgroups: %u\n", recv_state.num_subgroups);
		return;
	}

	WAIT_FOR_FLAG(flag_cb_called);
	WAIT_FOR_FLAG(flag_write_complete);

	LOG_INF("Source added");
}

static void test_bass_mod_source(bool pa_sync, uint32_t bis_sync)
{
	int err;
	struct bt_bap_broadcast_assistant_mod_src_param mod_src_param = { 0 };
	struct bt_bap_bass_subgroup subgroup = {0};
	uint32_t remote_bis_sync;

	LOG_INF("Modify source");
	UNSET_FLAG(flag_cb_called);
	UNSET_FLAG(flag_write_complete);
	UNSET_FLAG(flag_recv_state_updated);
	mod_src_param.src_id = recv_state.src_id;
	mod_src_param.num_subgroups = 1U;
	mod_src_param.pa_sync = pa_sync;
	mod_src_param.subgroups = &subgroup;
	mod_src_param.pa_interval = g_broadcaster_info.interval;
	subgroup.bis_sync = bis_sync;

	/* Leave metadata as is */
	subgroup.metadata_len = recv_state.subgroups[0].metadata_len;
	memcpy(subgroup.metadata, recv_state.subgroups[0].metadata, sizeof(metadata));

	err = bt_bap_broadcast_assistant_mod_src(default_conn, &mod_src_param);
	if (err != 0) {
		FAIL("Could not modify source (err %d)\n", err);
		return;
	}

	if (recv_state.pa_sync_state == BT_BAP_PA_STATE_NOT_SYNCED) {
		LOG_INF("Source modified, waiting for server to PA sync");

		WAIT_FOR_AND_CLEAR_FLAG(flag_recv_state_updated);
	}

	if (recv_state.pa_sync_state == BT_BAP_PA_STATE_INFO_REQ) {
		/* Wait for PAST to finish and then a new receive state */
		LOG_INF("Waiting for PAST sync");
		WAIT_FOR_AND_CLEAR_FLAG(flag_recv_state_updated);
	}

	if (pa_sync) {
		if (recv_state.pa_sync_state != BT_BAP_PA_STATE_SYNCED) {
			FAIL("Unexpected PA sync state: %d\n", recv_state.pa_sync_state);
			return;
		}

		if (recv_state.encrypt_state != BT_BAP_BIG_ENC_STATE_NO_ENC) {
			FAIL("Unexpected BIG encryption state: %d\n", recv_state.pa_sync_state);
			return;
		}
	}

	if (recv_state.num_subgroups != mod_src_param.num_subgroups) {
		FAIL("Unexpected number of subgroups: %u\n", recv_state.num_subgroups);
		return;
	}

	/* Wait for another notification that updates the metadata of the subgroups */
	if (recv_state.subgroups[0].metadata_len == 0U) {
		LOG_INF("Waiting for another receive state update with metadata");
		WAIT_FOR_AND_CLEAR_FLAG(flag_recv_state_updated);
	}

	if (bis_sync != 0) {
		remote_bis_sync = recv_state.subgroups[0].bis_sync;
		LOG_INF("Waiting for BIS sync");

		if (remote_bis_sync == 0U &&
		    recv_state.encrypt_state == BT_BAP_BIG_ENC_STATE_NO_ENC) {
			/* Wait for another notification, which will either request a
			 * broadcast code for encrypted broadcasts, or have the BIS sync
			 * values set
			 */
			LOG_INF("Waiting for another receive state update with BIS sync");
			WAIT_FOR_AND_CLEAR_FLAG(flag_recv_state_updated);
			remote_bis_sync = recv_state.subgroups[0].bis_sync;
		}

		if (recv_state.encrypt_state == BT_BAP_BIG_ENC_STATE_BCODE_REQ) {
			LOG_INF("Remote is requesting broadcast code");
			if (remote_bis_sync != 0U) {
				FAIL("Unexpected BIS sync value: %u", remote_bis_sync);
				return;
			}
		} else if (recv_state.encrypt_state == BT_BAP_BIG_ENC_STATE_BAD_CODE) {
			LOG_INF("Remote responded with bad code");
			if (remote_bis_sync != 0U) {
				FAIL("Unexpected BIS sync value: %u", remote_bis_sync);
				return;
			}
		} else {
			WAIT_FOR_FLAG(flag_recv_state_updated_with_bis_sync);
			if (remote_bis_sync != subgroup.bis_sync) {
				FAIL("Unexpected BIS sync value: %u != %u\n", remote_bis_sync,
				     subgroup.bis_sync);
				return;
			}
		}
	}

	WAIT_FOR_FLAG(flag_cb_called);
	WAIT_FOR_FLAG(flag_write_complete);
	LOG_INF("Source modified");
}

static void test_bass_mod_source_long_meta(void)
{
	int err;
	struct bt_bap_broadcast_assistant_mod_src_param mod_src_param = { 0 };
	struct bt_bap_bass_subgroup subgroup = { 0 };
	uint32_t remote_bis_sync;

	LOG_INF("Long write");
	UNSET_FLAG(flag_cb_called);
	UNSET_FLAG(flag_write_complete);
	UNSET_FLAG(flag_recv_state_updated);
	mod_src_param.src_id = recv_state.src_id;
	mod_src_param.num_subgroups = 1U;
	mod_src_param.pa_sync = true;
	mod_src_param.subgroups = &subgroup;
	mod_src_param.pa_interval = g_broadcaster_info.interval;
	subgroup.bis_sync = recv_state.subgroups[0].bis_sync;

	subgroup.metadata_len = sizeof(metadata);
	memcpy(subgroup.metadata, metadata, sizeof(metadata));
	err = bt_bap_broadcast_assistant_mod_src(default_conn, &mod_src_param);
	if (err != 0) {
		FAIL("Could not modify source (err %d)\n", err);
		return;
	}
	LOG_INF("Source modified, waiting for receive state");

	WAIT_FOR_FLAG(flag_recv_state_updated);

	remote_bis_sync = recv_state.subgroups[0].bis_sync;
	if (recv_state.pa_sync_state != BT_BAP_PA_STATE_SYNCED) {
		FAIL("Unexpected PA sync state: %d\n", recv_state.pa_sync_state);
		return;
	}

	if (recv_state.encrypt_state != BT_BAP_BIG_ENC_STATE_NO_ENC) {
		FAIL("Unexpected BIG encryption state: %d\n", recv_state.pa_sync_state);
		return;
	}

	if (recv_state.num_subgroups != mod_src_param.num_subgroups) {
		FAIL("Unexpected number of subgroups: %u\n", recv_state.num_subgroups);
		return;
	}

	if (remote_bis_sync != 0U && remote_bis_sync != subgroup.bis_sync) {
		FAIL("Unexpected BIS sync value: %u\n", remote_bis_sync);
		return;
	}

	if (memcmp(recv_state.subgroups[0].metadata, subgroup.metadata, subgroup.metadata_len) !=
	    0) {
		FAIL("Unexpected metadata (len %u / %u)\n", recv_state.subgroups[0].metadata_len,
		     subgroup.metadata_len);
		return;
	}

	WAIT_FOR_FLAG(flag_cb_called);
	WAIT_FOR_FLAG(flag_write_complete);
	LOG_INF("Source modified with long meta");
}

static void test_bass_broadcast_code(const uint8_t broadcast_code[BT_ISO_BROADCAST_CODE_SIZE])
{
	int err;

	LOG_INF("Adding broadcast code");
	UNSET_FLAG(flag_write_complete);

	do {
		err = bt_bap_broadcast_assistant_set_broadcast_code(default_conn, recv_state.src_id,
								    broadcast_code);
		if (err == -EBUSY) {
			k_sleep(BAP_RETRY_WAIT);
		} else if (err != 0) {
			FAIL("Could not add broadcast code (err %d)\n", err);
			return;
		}
	} while (err == -EBUSY);

	WAIT_FOR_FLAG(flag_write_complete);
	LOG_INF("Broadcast code added");
}

/* Request BIS sync again after the server reported a bad broadcast code, without providing a
 * new broadcast code first. The server shall request the broadcast code again rather than
 * staying in the Bad_Code state, after which the correct code completes the sync.
 */
static void test_bass_retry_after_bad_code(void)
{
	struct bt_bap_broadcast_assistant_mod_src_param mod_src_param = { 0 };
	struct bt_bap_bass_subgroup subgroup = { 0 };
	int err;

	LOG_INF("Modifying source to retry streaming after bad broadcast code");
	UNSET_FLAG(flag_broadcast_code_requested);
	UNSET_FLAG(flag_incorrect_broadcast_code);
	UNSET_FLAG(flag_recv_state_updated_with_bis_sync);

	mod_src_param.src_id = recv_state.src_id;
	mod_src_param.num_subgroups = 1U;
	mod_src_param.pa_sync = true;
	mod_src_param.subgroups = &subgroup;
	mod_src_param.pa_interval = g_broadcaster_info.interval;
	subgroup.bis_sync = BT_ISO_BIS_INDEX_BIT(1U);
	subgroup.metadata_len = recv_state.subgroups[0].metadata_len;
	(void)memcpy(subgroup.metadata, recv_state.subgroups[0].metadata, sizeof(metadata));

	err = bt_bap_broadcast_assistant_mod_src(default_conn, &mod_src_param);
	if (err != 0) {
		FAIL("Could not modify source (err %d)\n", err);
		return;
	}

	LOG_INF("Waiting for the broadcast code to be requested again");
	WAIT_FOR_FLAG(flag_broadcast_code_requested);

	test_bass_broadcast_code(BROADCAST_CODE);

	LOG_INF("Waiting for receive state with BIS sync");
	WAIT_FOR_FLAG(flag_recv_state_updated_with_bis_sync);
}

static void test_bass_remove_source(void)
{
	int err;

	LOG_INF("Removing source");
	UNSET_FLAG(flag_cb_called);
	UNSET_FLAG(flag_write_complete);
	UNSET_FLAG(flag_remove_source_cb_called);
	UNSET_FLAG(flag_remove_source_rejected);

	err = bt_bap_broadcast_assistant_rem_src(default_conn, recv_state.src_id);
	if (err != 0) {
		FAIL("Could not remove source (err %d)\n", err);
		return;
	}

	/* Wait for the remove callback to be invoked */
	WAIT_FOR_FLAG(flag_remove_source_cb_called);

	if (TEST_FLAG(flag_remove_source_rejected)) {
		LOG_INF("Remove source was rejected as expected");
		return;
	}

	WAIT_FOR_FLAG(flag_cb_called);
	WAIT_FOR_FLAG(flag_write_complete);
	LOG_INF("Source removed");
}

static int common_init(bool bondable)
{
	int err;

	err = bt_enable(NULL);

	if (err != 0) {
		FAIL("Bluetooth enable failed (err %d)\n", err);
		return err;
	}

	bt_gatt_cb_register(&gatt_callbacks);
	bt_bap_broadcast_assistant_register_cb(&broadcast_assistant_cbs);
	bt_le_per_adv_sync_cb_register(&sync_callbacks);
	bt_le_scan_cb_register(&common_scan_cb);
	bt_set_bondable(bondable);

	LOG_INF("Starting scan");
	err = bt_le_scan_start(BT_LE_SCAN_PASSIVE, NULL);
	if (err != 0) {
		FAIL("Scanning failed to start (err %d)\n", err);
		return err;
	}

	LOG_INF("Scanning successfully started");

	WAIT_FOR_FLAG(flag_connected);

	update_conn_params();

	test_exchange_mtu();

	update_security(default_conn);

	test_bass_discover();
	test_bass_read_receive_states();

	return 0;
}

static int common_deinit(void)
{
	int err;

	bt_le_scan_cb_unregister(&common_scan_cb);

	err = bt_bap_broadcast_assistant_unregister_cb(&broadcast_assistant_cbs);
	if (err != 0) {
		FAIL("Bluetooth enable failed (err %d)\n", err);
		return err;
	}

	err = bt_gatt_cb_unregister(&gatt_callbacks);
	if (err != 0) {
		FAIL("Failed to unregister GATT callbacks (err %d)\n", err);
		return err;
	}

	return 0;
}

static void test_main_client_sync(void)
{
	int err;

	err = common_init(true);
	if (err != 0) {
		FAIL("Bluetooth enable failed (err %d)\n", err);
		return;
	}

	test_bass_scan_start();
	test_bass_scan_stop();
	test_bass_create_pa_sync();
	test_bass_add_source();
	test_bass_mod_source(true, 0);
	test_bass_mod_source_long_meta();
	test_bass_mod_source(true, BT_ISO_BIS_INDEX_BIT(1U) | BT_ISO_BIS_INDEX_BIT(2U));
	test_bass_broadcast_code(BROADCAST_CODE);

	LOG_INF("Waiting for receive state with BIS sync");
	WAIT_FOR_FLAG(flag_recv_state_updated_with_bis_sync);

	test_bass_mod_source(false, 0);
	test_bass_remove_source();

	err = common_deinit();
	if (err != 0) {
		FAIL("Failed to deinitialize resources (err %d)\n", err);
		return;
	}

	PASS("BAP Broadcast Assistant Client Sync Passed\n");
}

static void test_main_client_sync_incorrect_code(void)
{
	int err;

	err = common_init(true);
	if (err != 0) {
		FAIL("Bluetooth enable failed (err %d)\n", err);
		return;
	}

	test_bass_scan_start();
	test_bass_scan_stop();
	test_bass_create_pa_sync();
	test_bass_add_source();
	test_bass_mod_source(true, BT_ISO_BIS_INDEX_BIT(1U));
	WAIT_FOR_FLAG(flag_broadcast_code_requested);
	if (recv_state.subgroups[0].metadata_len == 0U) {
		FAIL("Metadata lost when the broadcast code was requested\n");
		return;
	}

	test_bass_broadcast_code(INCORRECT_BROADCAST_CODE);
	WAIT_FOR_FLAG(flag_incorrect_broadcast_code);

	test_bass_retry_after_bad_code();

	test_bass_mod_source(false, 0);
	test_bass_remove_source();

	err = common_deinit();
	if (err != 0) {
		FAIL("Failed to deinitialize resources (err %d)\n", err);
		return;
	}

	PASS("BAP Broadcast Assistant Client Sync Passed\n");
}

static void test_main_server_sync_client_rem(void)
{
	int err;

	err = common_init(true);
	if (err != 0) {
		FAIL("Bluetooth enable failed (err %d)\n", err);
		return;
	}

	WAIT_FOR_FLAG(flag_recv_state_updated);

	test_bass_broadcast_code(BROADCAST_CODE);

	LOG_INF("Waiting for receive state with BIS sync");
	WAIT_FOR_FLAG(flag_recv_state_updated_with_bis_sync);

	LOG_INF("Attempting to remove source for the first time");
	test_bass_mod_source(false, 0);
	test_bass_remove_source();

	WAIT_FOR_FLAG(flag_remove_source_rejected);
	LOG_INF("First remove source attempt was rejected as expected");

	test_bass_remove_source();

	err = common_deinit();
	if (err != 0) {
		FAIL("Failed to deinitialize resources (err %d)\n", err);
		return;
	}

	PASS("BAP Broadcast Assistant Server Sync Passed\n");
}

static void test_main_server_sync_server_rem(void)
{
	int err;

	err = common_init(true);
	if (err != 0) {
		FAIL("Bluetooth enable failed (err %d)\n", err);
		return;
	}

	WAIT_FOR_FLAG(flag_recv_state_updated);

	test_bass_broadcast_code(BROADCAST_CODE);

	LOG_INF("Waiting for receive state with BIS sync");
	WAIT_FOR_FLAG(flag_recv_state_updated_with_bis_sync);

	WAIT_FOR_FLAG(flag_recv_state_removed);

	err = common_deinit();
	if (err != 0) {
		FAIL("Failed to deinitialize resources (err %d)\n", err);
		return;
	}

	PASS("BAP Broadcast Assistant Server Sync Passed\n");
}

static void discover_retry_discover_cb(struct bt_conn *conn, int err, uint8_t recv_state_count)
{
	static bool retried;
	int retry_err;

	LOG_INF("BASS discover done with %u recv states", recv_state_count);

	if (err != 0) {
		FAIL("Unexpected discovery result (err %d)\n", err);
		return;
	}

	if (retried) {
		SET_FLAG(flag_discovery_complete);
		return;
	}

	retried = true;

	retry_err = bt_bap_broadcast_assistant_discover(conn);
	if (retry_err != 0) {
		FAIL("Could not retry discovery (err %d)\n", retry_err);
		return;
	}
}

static void test_main_discover_retry(void)
{
	static struct bt_bap_broadcast_assistant_cb cb = {
		.discover = discover_retry_discover_cb,
		.recv_state_removed = bap_broadcast_assistant_recv_state_removed_cb,
	};
	int err;

	err = bt_enable(NULL);
	if (err != 0) {
		FAIL("Bluetooth enable failed (err %d)\n", err);
		return;
	}

	err = bt_bap_broadcast_assistant_register_cb(&cb);
	if (err != 0) {
		FAIL("Could not register callbacks (err %d)\n", err);
		return;
	}

	err = bt_le_scan_cb_register(&common_scan_cb);
	if (err != 0) {
		FAIL("Could not register scan callbacks (err %d)\n", err);
		return;
	}

	err = bt_le_scan_start(BT_LE_SCAN_PASSIVE, NULL);
	if (err != 0) {
		FAIL("Scanning failed to start (err %d)\n", err);
		return;
	}

	WAIT_FOR_FLAG(flag_connected);

	update_security(default_conn);

	err = bt_bap_broadcast_assistant_discover(default_conn);
	if (err != 0) {
		FAIL("Discovery failed to start (err %d)\n", err);
		return;
	}

	WAIT_FOR_FLAG(flag_discovery_complete);

	backchannel_sync_send_all(); /* trigger notification on server */

	/* Only arrives through the subscription made by the retried discovery */
	WAIT_FOR_FLAG(flag_recv_state_removed);

	PASS("Discovery retry passed\n");
}

static void test_main_notify_bonded(void)
{
	int err;

	err = common_init(true);
	if (err != 0) {
		FAIL("Bluetooth enable failed (err %d)\n", err);
		return;
	}

	/* Disconnect to trigger receive state change */
	err = bt_conn_disconnect(default_conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
	if (err != 0) {
		FAIL("Scanning failed to start (err %d)\n", err);
		return;
	}

	WAIT_FOR_UNSET_FLAG(flag_connected);
	UNSET_FLAG(flag_recv_state_updated); /* ensure that flag is unset when we reconnect */

	/* Restart scan to reconnect */
	printk("Starting scan\n");
	err = bt_le_scan_start(BT_LE_SCAN_PASSIVE, NULL);
	if (err != 0) {
		FAIL("Scanning failed to start (err %d)\n", err);
		return;
	}
	printk("Scanning successfully started\n");

	WAIT_FOR_FLAG(flag_connected);
	err = bt_conn_set_security(default_conn, BT_SECURITY_L2);
	if (err != 0) {
		FAIL("Scanning failed to start (err %d)\n", err);
		return;
	}

	/* Expect a receive state notification */
	WAIT_FOR_FLAG(flag_recv_state_updated);

	/* Disconnect to trigger test end */
	err = bt_conn_disconnect(default_conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
	if (err != 0) {
		FAIL("Scanning failed to start (err %d)\n", err);
		return;
	}

	err = common_deinit();
	if (err != 0) {
		FAIL("Failed to deinitialize resources (err %d)\n", err);
		return;
	}

	PASS("%s\n", __func__);
}

static void test_main_notify_not_bonded(void)
{
	int err;

	err = common_init(false);
	if (err != 0) {
		FAIL("Bluetooth enable failed (err %d)\n", err);
		return;
	}

	/* Disconnect to trigger receive state change */
	err = bt_conn_disconnect(default_conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
	if (err != 0) {
		FAIL("Scanning failed to start (err %d)\n", err);
		return;
	}

	WAIT_FOR_UNSET_FLAG(flag_connected);
	UNSET_FLAG(flag_recv_state_updated); /* ensure that flag is unset when we reconnect */

	/* Restart scan to reconnect */
	printk("Starting scan\n");
	err = bt_le_scan_start(BT_LE_SCAN_PASSIVE, NULL);
	if (err != 0) {
		FAIL("Scanning failed to start (err %d)\n", err);
		return;
	}
	printk("Scanning successfully started\n");

	WAIT_FOR_FLAG(flag_connected);
	err = bt_conn_set_security(default_conn, BT_SECURITY_L2);
	if (err != 0) {
		FAIL("Scanning failed to start (err %d)\n", err);
		return;
	}

	/* Do not expect a receive state notification */
	(void)k_sleep(K_SECONDS(1));
	if (TEST_FLAG(flag_recv_state_updated)) {
		FAIL("Received receive state notification for not bonded device\n");
		return;
	}

	/* Disconnect to trigger test end */
	err = bt_conn_disconnect(default_conn, BT_HCI_ERR_REMOTE_USER_TERM_CONN);
	if (err != 0) {
		FAIL("Scanning failed to start (err %d)\n", err);
		return;
	}

	err = common_deinit();
	if (err != 0) {
		FAIL("Failed to deinitialize resources (err %d)\n", err);
		return;
	}

	PASS("%s\n", __func__);
}

static const struct bst_test_instance test_bass[] = {
	{
		.test_id = "bap_broadcast_assistant_client_sync",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = test_main_client_sync,
	},
	{
		.test_id = "bap_broadcast_assistant_client_sync_incorrect_code",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = test_main_client_sync_incorrect_code,
	},
	{
		.test_id = "bap_broadcast_assistant_server_sync_client_rem",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = test_main_server_sync_client_rem,
	},
	{
		.test_id = "bap_broadcast_assistant_server_sync_server_rem",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = test_main_server_sync_server_rem,
	},
	{
		.test_id = "bap_broadcast_assistant_discover_retry",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = test_main_discover_retry,
	},
	{
		.test_id = "bap_broadcast_assistant_notify_bonded",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = test_main_notify_bonded,
	},
	{
		.test_id = "bap_broadcast_assistant_notify_not_bonded",
		.test_pre_init_f = test_init,
		.test_tick_f = test_tick,
		.test_main_f = test_main_notify_not_bonded,
	},
	BSTEST_END_MARKER,
};

struct bst_test_list *test_bap_broadcast_assistant_install(struct bst_test_list *tests)
{
	return bst_add_tests(tests, test_bass);
}

#else

struct bst_test_list *test_bap_broadcast_assistant_install(struct bst_test_list *tests)
{
	return tests;
}

#endif /* CONFIG_BT_BAP_BROADCAST_ASSISTANT */
