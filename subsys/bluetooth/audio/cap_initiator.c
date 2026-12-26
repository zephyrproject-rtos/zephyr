/*
 * Copyright (c) 2022-2025 Nordic Semiconductor ASA
 * Copyright 2025 NXP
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
#include <zephyr/bluetooth/assigned_numbers.h>
#include <zephyr/bluetooth/audio/ascs.h>
#include <zephyr/bluetooth/audio/audio.h>
#include <zephyr/bluetooth/audio/bap.h>
#include <zephyr/bluetooth/audio/cap.h>
#include <zephyr/bluetooth/audio/ccid.h>
#include <zephyr/bluetooth/audio/csip.h>
#include <zephyr/bluetooth/audio/tbs.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/data.h>
#include <zephyr/bluetooth/gap.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/hci_types.h>
#include <zephyr/bluetooth/iso.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net_buf.h>
#include <zephyr/sys/__assert.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/util.h>
#include <zephyr/sys/util_macro.h>
#include <zephyr/toolchain.h>

#include "bap_endpoint.h"
#include "cap_internal.h"
#include "csip_internal.h"

LOG_MODULE_REGISTER(bt_cap_initiator, CONFIG_BT_CAP_INITIATOR_LOG_LEVEL);

#include "common/bt_str.h"

static const struct bt_cap_initiator_cb *cap_cb;

int bt_cap_initiator_register_cb(const struct bt_cap_initiator_cb *cb)
{
	if (cb == NULL) {
		LOG_DBG("cb is NULL");
		return -EINVAL;
	}

	if (cap_cb != NULL) {
		LOG_DBG("callbacks already registered");
		return -EALREADY;
	}

	cap_cb = cb;

	return 0;
}

int bt_cap_initiator_unregister_cb(const struct bt_cap_initiator_cb *cb)
{
	if (cb == NULL) {
		LOG_DBG("cb is NULL");
		return -EINVAL;
	}

	if (cap_cb != cb) {
		LOG_DBG("cb is not registered");
		return -EINVAL;
	}

	cap_cb = NULL;

	return 0;
}

struct valid_metadata_param {
	bool stream_context_found;
	bool valid;
};

static bool data_func_cb(struct bt_data *data, void *user_data)
{
	struct valid_metadata_param *metadata_param = (struct valid_metadata_param *)user_data;

	LOG_DBG("type %u len %u data %s", data->type, data->data_len,
		bt_hex(data->data, data->data_len));

	if (data->type == BT_AUDIO_METADATA_TYPE_STREAM_CONTEXT) {
		if (data->data_len != 2) { /* Stream context size */
			return false;
		}

		metadata_param->stream_context_found = true;
	} else if (IS_ENABLED(CONFIG_BT_CONN) && data->type == BT_AUDIO_METADATA_TYPE_CCID_LIST) {
		/* If the application supplies a CCID list, we verify that the CCIDs exist on our
		 * device
		 * This is guarded by CONFIG_BT_CONN as without that we do not have a GATT DB to
		 * check.
		 */
		for (uint8_t i = 0U; i < data->data_len; i++) {
			const uint8_t ccid = data->data[i];
			if (bt_ccid_find_attr(ccid) == NULL) {
				LOG_DBG("Unknown characteristic for CCID 0x%02X", ccid);
				metadata_param->valid = false;

				return false;
			}
		}
	}

	return true;
}

static bool cap_initiator_valid_metadata(const uint8_t meta[], size_t meta_len)
{
	struct valid_metadata_param metadata_param = {
		.stream_context_found = false,
		.valid = true,
	};
	int err;

	LOG_DBG("meta %p len %zu", (void *)meta, meta_len);

	err = bt_audio_data_parse(meta, meta_len, data_func_cb, &metadata_param);
	if (err != 0 && err != -ECANCELED) {
		return false;
	}

	if (!metadata_param.stream_context_found) {
		LOG_DBG("No streaming context supplied");
	}

	return metadata_param.stream_context_found && metadata_param.valid;
}

#if defined(CONFIG_BT_BAP_BROADCAST_SOURCE)
static struct bt_cap_broadcast_source broadcast_sources[CONFIG_BT_BAP_BROADCAST_SRC_COUNT];

bool bt_cap_initiator_broadcast_audio_start_valid_param(
	const struct bt_cap_initiator_broadcast_create_param *param)
{
	if (param == NULL) {
		LOG_DBG("param is NULL");
		return false;
	}

	if (param->subgroup_params == NULL) {
		LOG_DBG("subgroup_params is NULL");
		return false;
	}

	if (param->subgroup_count == 0U) {
		LOG_DBG("subgroup_count is 0");
		return false;
	}

	for (size_t i = 0U; i < param->subgroup_count; i++) {
		const struct bt_cap_initiator_broadcast_subgroup_param *subgroup_param;
		const struct bt_audio_codec_cfg *codec_cfg;
		bool valid_metadata;

		subgroup_param = &param->subgroup_params[i];
		codec_cfg = subgroup_param->codec_cfg;

		/* Streaming Audio Context shall be present in CAP */

		if (codec_cfg == NULL) {
			LOG_DBG("subgroup[%zu]->codec_cfg is NULL", i);
			return false;
		}

		valid_metadata = cap_initiator_valid_metadata(codec_cfg->meta, codec_cfg->meta_len);

		if (!valid_metadata) {
			LOG_DBG("Invalid metadata supplied for subgroup[%zu]", i);
			return false;
		}
	}

	return true;
}

static void cap_initiator_broadcast_to_bap_broadcast_param(
	const struct bt_cap_initiator_broadcast_create_param *cap_param,
	struct bt_bap_broadcast_source_param *bap_param,
	struct bt_bap_broadcast_source_subgroup_param
		bap_subgroup_params[CONFIG_BT_BAP_BROADCAST_SRC_SUBGROUP_COUNT],
	struct bt_bap_broadcast_source_stream_param
		bap_stream_params[CONFIG_BT_BAP_BROADCAST_SRC_STREAM_COUNT])
{
	size_t stream_cnt = 0U;

	bap_param->params_count = cap_param->subgroup_count;
	bap_param->params = bap_subgroup_params;
	bap_param->qos = cap_param->qos;
	bap_param->packing = cap_param->packing;
	bap_param->encryption = cap_param->encryption;
	if (bap_param->encryption) {
		memcpy(bap_param->broadcast_code, cap_param->broadcast_code,
		       BT_ISO_BROADCAST_CODE_SIZE);
	} else {
		memset(bap_param->broadcast_code, 0, BT_ISO_BROADCAST_CODE_SIZE);
	}
#if defined(CONFIG_BT_ISO_TEST_PARAMS)
	bap_param->irc = cap_param->irc;
	bap_param->pto = cap_param->pto;
	bap_param->iso_interval = cap_param->iso_interval;
#endif /* CONFIG_BT_ISO_TEST_PARAMS */

	for (size_t i = 0U; i < bap_param->params_count; i++) {
		const struct bt_cap_initiator_broadcast_subgroup_param *cap_subgroup_param =
			&cap_param->subgroup_params[i];
		struct bt_bap_broadcast_source_subgroup_param *bap_subgroup_param =
			&bap_param->params[i];

		bap_subgroup_param->codec_cfg = cap_subgroup_param->codec_cfg;
		bap_subgroup_param->params_count = cap_subgroup_param->stream_count;
		bap_subgroup_param->params = &bap_stream_params[stream_cnt];

		for (size_t j = 0U; j < bap_subgroup_param->params_count; j++, stream_cnt++) {
			const struct bt_cap_initiator_broadcast_stream_param *cap_stream_param =
				&cap_subgroup_param->stream_params[j];
			struct bt_bap_broadcast_source_stream_param *bap_stream_param =
				&bap_subgroup_param->params[j];

			bap_stream_param->stream = &cap_stream_param->stream->bap_stream;
			bap_stream_param->data_len = cap_stream_param->data_len;
			/* We do not need to copy the data, as that is the same type of struct, so
			 * we can just point to the CAP parameter data
			 */
			bap_stream_param->data = cap_stream_param->data;
		}
	}
}

int bt_cap_initiator_broadcast_audio_create(
	const struct bt_cap_initiator_broadcast_create_param *param,
	struct bt_cap_broadcast_source **broadcast_source)
{
	struct bt_bap_broadcast_source_subgroup_param
		bap_subgroup_params[CONFIG_BT_BAP_BROADCAST_SRC_SUBGROUP_COUNT];
	struct bt_bap_broadcast_source_stream_param
		bap_stream_params[CONFIG_BT_BAP_BROADCAST_SRC_STREAM_COUNT];
	struct bt_bap_broadcast_source_param bap_create_param = {0};
	int err;

	if (broadcast_source == NULL) {
		LOG_DBG("source is NULL");
		return -EINVAL;
	}

	if (!bt_cap_initiator_broadcast_audio_start_valid_param(param)) {
		return -EINVAL;
	}

	*broadcast_source = NULL;
	for (size_t i = 0U; i < ARRAY_SIZE(broadcast_sources); i++) {
		if (broadcast_sources[i].bap_broadcast == NULL) {
			*broadcast_source = &broadcast_sources[i];
			break;
		}
	}

	if (*broadcast_source == NULL) {
		LOG_DBG("Failed to allocate a new broadcast source");
		return -ENOMEM;
	}

	cap_initiator_broadcast_to_bap_broadcast_param(param, &bap_create_param,
						       bap_subgroup_params, bap_stream_params);

	err = bt_bap_broadcast_source_create(&bap_create_param,
					     &(*broadcast_source)->bap_broadcast);
	if (err != 0) {
		/* Return known errors */
		if (err == -EINVAL || err == -ENOMEM) {
			return err;
		}

		LOG_DBG("Unexpected error from bt_bap_broadcast_source_create: %d", err);

		return -ENOEXEC;
	}

	return 0;
}

static struct bt_cap_broadcast_source *get_cap_broadcast_source_by_bap_broadcast_source(
	const struct bt_bap_broadcast_source *bap_broadcast_source)
{
	for (size_t i = 0U; i < ARRAY_SIZE(broadcast_sources); i++) {
		if (broadcast_sources[i].bap_broadcast == bap_broadcast_source) {
			return &broadcast_sources[i];
		}
	}

	return NULL;
}

static void broadcast_source_started_cb(struct bt_bap_broadcast_source *bap_broadcast_source)
{
	struct bt_cap_broadcast_source *source =
		get_cap_broadcast_source_by_bap_broadcast_source(bap_broadcast_source);

	if (source == NULL) {
		/* Not one of ours */
		return;
	}

	if (IS_ENABLED(CONFIG_BT_CAP_HANDOVER) &&
	    bt_cap_handover_is_handover_broadcast_source(source)) {
		bt_cap_handover_unicast_to_broadcast_reception_start();
		return;
	}

	if (cap_cb != NULL && cap_cb->broadcast_started != NULL) {
		cap_cb->broadcast_started(source);
	}
}

static void broadcast_source_stopped_cb(struct bt_bap_broadcast_source *bap_broadcast_source,
					uint8_t reason)
{
	struct bt_cap_broadcast_source *source =
		get_cap_broadcast_source_by_bap_broadcast_source(bap_broadcast_source);

	if (source == NULL) {
		/* Not one of ours */
		return;
	}

	if (IS_ENABLED(CONFIG_BT_CAP_HANDOVER) &&
	    bt_cap_handover_is_handover_broadcast_source(source)) {
		bt_cap_handover_broadcast_source_stopped(reason);
		return;
	}

	if (cap_cb && cap_cb->broadcast_stopped) {
		cap_cb->broadcast_stopped(source, reason);
	}
}

int bt_cap_initiator_broadcast_audio_start(struct bt_cap_broadcast_source *broadcast_source,
					   struct bt_le_ext_adv *adv)
{
	static bool broadcast_source_cbs_registered;

	if (adv == NULL) {
		LOG_DBG("adv is NULL");
		return -EINVAL;
	}

	if (broadcast_source == NULL) {
		LOG_DBG("broadcast_source is NULL");
		return -EINVAL;
	}

	if (!broadcast_source_cbs_registered) {
		static struct bt_bap_broadcast_source_cb broadcast_source_cb = {
			.started = broadcast_source_started_cb,
			.stopped = broadcast_source_stopped_cb,
		};
		const int err = bt_bap_broadcast_source_register_cb(&broadcast_source_cb);

		if (err != 0) {
			__ASSERT(false, "Failed to register BAP broadcast source callbacks: %d",
				 err);
		}

		broadcast_source_cbs_registered = true;
	}

	return bt_bap_broadcast_source_start(broadcast_source->bap_broadcast, adv);
}

int bt_cap_initiator_broadcast_audio_update(struct bt_cap_broadcast_source *broadcast_source,
					    const uint8_t meta[], size_t meta_len)
{
	if (broadcast_source == NULL) {
		LOG_DBG("broadcast_source is NULL");
		return -EINVAL;
	}

	if (meta == NULL) {
		LOG_DBG("meta is NULL");
		return -EINVAL;
	}

	if (!cap_initiator_valid_metadata(meta, meta_len)) {
		LOG_DBG("Invalid metadata");
		return -EINVAL;
	}

	return bt_bap_broadcast_source_update_metadata(broadcast_source->bap_broadcast, meta,
						       meta_len);
}

int bt_cap_initiator_broadcast_audio_stop(struct bt_cap_broadcast_source *broadcast_source)
{
	if (broadcast_source == NULL) {
		LOG_DBG("broadcast_source is NULL");
		return -EINVAL;
	}

	return bt_bap_broadcast_source_stop(broadcast_source->bap_broadcast);
}

int bt_cap_initiator_broadcast_audio_delete(struct bt_cap_broadcast_source *broadcast_source)
{
	int err;

	if (broadcast_source == NULL) {
		LOG_DBG("broadcast_source is NULL");
		return -EINVAL;
	}

	err = bt_bap_broadcast_source_delete(broadcast_source->bap_broadcast);
	if (err == 0) {
		broadcast_source->bap_broadcast = NULL;
	}

	return err;
}

int bt_cap_initiator_broadcast_get_base(struct bt_cap_broadcast_source *broadcast_source,
					struct net_buf_simple *base_buf)
{
	if (broadcast_source == NULL) {
		LOG_DBG("broadcast_source is NULL");
		return -EINVAL;
	}

	return bt_bap_broadcast_source_get_base(broadcast_source->bap_broadcast, base_buf);
}

struct cap_broadcast_source_foreach_stream_data {
	bt_cap_initiator_broadcast_foreach_stream_func_t func;
	void *user_data;
};

static bool cap_broadcast_source_foreach_stream_cb(struct bt_bap_stream *bap_stream,
						   void *user_data)
{
	struct cap_broadcast_source_foreach_stream_data *data = user_data;

	/* Since we are iterating on a CAP broadcast source, we can assume that all streams are CAP
	 * streams
	 */
	return data->func(CONTAINER_OF(bap_stream, struct bt_cap_stream, bap_stream),
			  data->user_data);
}

int bt_cap_initiator_broadcast_foreach_stream(struct bt_cap_broadcast_source *broadcast_source,
					      bt_cap_initiator_broadcast_foreach_stream_func_t func,
					      void *user_data)
{
	struct cap_broadcast_source_foreach_stream_data data = {
		.func = func,
		.user_data = user_data,
	};

	if (broadcast_source == NULL) {
		LOG_DBG("source is NULL");
		return -EINVAL;
	}

	if (func == NULL) {
		LOG_DBG("func is NULL");
		return -EINVAL;
	}

	return bt_bap_broadcast_source_foreach_stream(
		broadcast_source->bap_broadcast, cap_broadcast_source_foreach_stream_cb, &data);
}

#endif /* CONFIG_BT_BAP_BROADCAST_SOURCE */

#if defined(CONFIG_BT_BAP_UNICAST_CLIENT)
static struct bt_cap_unicast_group unicast_groups[CONFIG_BT_BAP_UNICAST_CLIENT_GROUP_COUNT];

enum bt_bap_ep_state bt_cap_initiator_stream_get_state(const struct bt_bap_stream *bap_stream)
{
	struct bt_bap_ep_info ep_info;
	int err;

	if (bap_stream->ep == NULL) {
		return BT_BAP_EP_STATE_IDLE;
	}

	err = bt_bap_ep_get_info(bap_stream->ep, &ep_info);
	if (err != 0) {
		LOG_DBG("Failed to get endpoint info %p: %d", bap_stream, err);

		return BT_BAP_EP_STATE_IDLE;
	}

	return ep_info.state;
}

bool bt_cap_initiator_stream_is_in_state(const struct bt_bap_stream *bap_stream,
					 enum bt_bap_ep_state state)
{
	return bt_cap_initiator_stream_get_state(bap_stream) == state;
}

static bool stream_is_dir(const struct bt_bap_stream *bap_stream, enum bt_audio_dir dir)
{
	struct bt_bap_ep_info ep_info;
	int err;

	if (bap_stream->conn == NULL) {
		return false;
	}

	err = bt_bap_ep_get_info(bap_stream->ep, &ep_info);
	if (err != 0) {
		LOG_DBG("Failed to get endpoint info %p: %d", bap_stream, err);

		return false;
	}

	return ep_info.dir == dir;
}

static enum bt_iso_state bap_stream_get_iso_state(const struct bt_bap_stream *bap_stream)
{
	struct bt_bap_ep_info ep_info;
	int err;

	if (bap_stream->ep == NULL) {
		return BT_ISO_STATE_DISCONNECTED;
	}

	err = bt_bap_ep_get_info(bap_stream->ep, &ep_info);
	if (err != 0) {
		LOG_DBG("Failed to get endpoint info %p: %d", bap_stream, err);

		return BT_ISO_STATE_DISCONNECTED;
	}

	if (ep_info.iso_chan == NULL) {
		return BT_ISO_STATE_DISCONNECTED;
	}

	return ep_info.iso_chan->state;
}

static bool iso_is_in_state(const struct bt_cap_stream *cap_stream, enum bt_iso_state state)
{
	const struct bt_bap_stream *bap_stream = &cap_stream->bap_stream;

	return bap_stream_get_iso_state(bap_stream) == state;
}

static void set_cap_stream_in_progress(struct bt_cap_common_proc *active_proc,
				       struct bt_cap_stream *cap_stream, bool value)
{
	for (size_t i = 0U; i < active_proc->proc_cnt; i++) {
		if (cap_stream == active_proc->proc_param.initiator[i].stream) {
			active_proc->proc_param.initiator[i].in_progress = value;
			return;
		}
	}

	__ASSERT(false, "CAP stream %p not in active_proc", cap_stream);
}

/**
 * @brief Gets the next stream for the active procedure.
 *
 * Returns NULL if all streams are in the right state for the current step
 */
static struct bt_cap_initiator_proc_param *
get_proc_param_by_cap_stream(struct bt_cap_common_proc *active_proc,
			     const struct bt_cap_stream *cap_stream)
{
	for (size_t i = 0U; i < active_proc->proc_cnt; i++) {
		if (active_proc->proc_param.initiator[i].stream == cap_stream) {
			return &active_proc->proc_param.initiator[i];
		}
	}

	return NULL;
}

/**
 * @brief Compare two @ref bt_audio_codec_cfg and return whether they are equal, excluding metadata
 *
 * Since metadata is set at a different point in time than the actual codec configuration, it cannot
 * be checked at the same time.
 *
 * @param a The first codec config to compare with
 * @param b The second codec config to compare with
 *
 * @retval true @p a and @p b points to the same memory or all fields are identical.
 * @retval false Either @p a or @p b is NULL or any of the fields are not identical.
 */
static bool codec_cfg_and_data_eq(const struct bt_audio_codec_cfg *a,
				  const struct bt_audio_codec_cfg *b)
{
	if (a == NULL || b == NULL) {
		return false;
	}

	if (a == b) {
		return true;
	}

	/* Values like path_id, ctlr_transcode, target_latency and target_phy are local only, but
	 * the only way to update them in BAP is to perform a new codec configuration, so we need to
	 * consider them here too.
	 */
	return a->path_id == b->path_id && a->ctlr_transcode == b->ctlr_transcode &&
	       a->target_latency == b->target_latency && a->target_phy == b->target_phy &&
	       a->id == b->id && a->cid == b->cid && a->vid == b->vid &&
	       util_eq(a->data, a->data_len, b->data, b->data_len);
}

static bool qos_cfg_negotiated_eq(const struct bt_bap_qos_cfg *a, const struct bt_bap_qos_cfg *b)
{
	if (a == NULL || b == NULL) {
		return false;
	}

	/* ASE QoS status does not contain the CIS test parameters (Max_PDU, BN and NSE) */
	return a->interval == b->interval && a->framing == b->framing && a->phy == b->phy &&
	       a->sdu == b->sdu && a->rtn == b->rtn && a->latency == b->latency && a->pd == b->pd;
}

static void update_proc_done_cnt(struct bt_cap_common_proc *active_proc)
{
	const enum bt_cap_common_subproc_type subproc_type = active_proc->subproc_type;
	const enum bt_cap_common_proc_type proc_type = active_proc->proc_type;
	size_t proc_done_cnt = 0U;

	if (proc_type == BT_CAP_COMMON_PROC_TYPE_START) {
		/* To support state changes by the server, we cannot rely simply on the number of
		 * BAP procedures we have initiated. For the start and stop CAP procedures we use
		 * the states to determine how far we are.
		 */
		for (size_t i = 0U; i < active_proc->proc_cnt; i++) {
			struct bt_cap_initiator_proc_param *proc_param;
			struct bt_cap_stream *cap_stream;
			struct bt_bap_stream *bap_stream;
			enum bt_bap_ep_state state;

			proc_param = &active_proc->proc_param.initiator[i];

			if (proc_param->in_progress) {
				continue;
			}

			cap_stream = proc_param->stream;
			bap_stream = &cap_stream->bap_stream;

			state = bt_cap_initiator_stream_get_state(bap_stream);

			switch (subproc_type) {
			case BT_CAP_COMMON_SUBPROC_TYPE_CODEC_CONFIG:
				if (state > BT_BAP_EP_STATE_IDLE &&
				    codec_cfg_and_data_eq(bap_stream->codec_cfg,
							  proc_param->start.codec_cfg)) {
					proc_done_cnt++;
				}
				break;
			case BT_CAP_COMMON_SUBPROC_TYPE_QOS_CONFIG:
				if (state > BT_BAP_EP_STATE_CODEC_CONFIGURED) {
					struct bt_bap_qos_cfg qos;
					__maybe_unused int err;

					err = bt_bap_unicast_client_qos_from_group(bap_stream,
										   &qos);
					/* May only happen if the stream is modified by another
					 * thread, in which case everything else may be broken...
					 */
					__ASSERT(err == 0, "Failed to get QoS from stream %p: %d",
						 bap_stream, err);
					if (qos_cfg_negotiated_eq(bap_stream->qos, &qos)) {
						proc_done_cnt++;
					}
				} else if (state < BT_BAP_EP_STATE_CODEC_CONFIGURED) {
					/* Unexpected state - Abort */
					LOG_DBG("Unexpected state change");

					bt_cap_common_abort_proc(bap_stream->conn, -EBADMSG);
				}
				break;
			case BT_CAP_COMMON_SUBPROC_TYPE_ENABLE:
				if (state > BT_BAP_EP_STATE_QOS_CONFIGURED &&
				    util_eq(bap_stream->codec_cfg->meta,
					    bap_stream->codec_cfg->meta_len,
					    proc_param->start.codec_cfg->meta,
					    proc_param->start.codec_cfg->meta_len)) {
					proc_done_cnt++;
				} else if (state < BT_BAP_EP_STATE_QOS_CONFIGURED) {
					/* Unexpected state - Abort */
					LOG_DBG("Unexpected state change");

					bt_cap_common_abort_proc(bap_stream->conn, -EBADMSG);
				}
				break;
			case BT_CAP_COMMON_SUBPROC_TYPE_CONNECT:
				if (state < BT_BAP_EP_STATE_ENABLING) {
					/* Unexpected state - Abort */
					LOG_DBG("Unexpected state change");

					bt_cap_common_abort_proc(bap_stream->conn, -EBADMSG);
				} else if (proc_param->start.connected) {
					proc_done_cnt++;
				}
				break;
			case BT_CAP_COMMON_SUBPROC_TYPE_START:
				if (state > BT_BAP_EP_STATE_ENABLING) {
					proc_done_cnt++;
				} else if (state < BT_BAP_EP_STATE_ENABLING ||
					   !iso_is_in_state(cap_stream, BT_ISO_STATE_CONNECTED)) {
					/* Unexpected state - Abort */
					LOG_DBG("Unexpected state change");

					bt_cap_common_abort_proc(bap_stream->conn, -EBADMSG);
				}
				break;
			default:
				__ASSERT(false, "Invalid subproc %d for %d", subproc_type,
					 proc_type);
			}
		}
	} else if (proc_type == BT_CAP_COMMON_PROC_TYPE_STOP) {
		/* To support state changes by the server, we cannot rely simply on the number of
		 * BAP procedures we have initiated. For the start and stop CAP procedures we use
		 * the states to determine how far we are.
		 */
		for (size_t i = 0U; i < active_proc->proc_cnt; i++) {
			struct bt_cap_initiator_proc_param *proc_param;
			struct bt_cap_stream *cap_stream;
			struct bt_bap_stream *bap_stream;
			enum bt_bap_ep_state state;

			proc_param = &active_proc->proc_param.initiator[i];
			cap_stream = proc_param->stream;
			bap_stream = &cap_stream->bap_stream;

			state = bt_cap_initiator_stream_get_state(bap_stream);

			switch (subproc_type) {
			case BT_CAP_COMMON_SUBPROC_TYPE_DISABLE:
				if (state == BT_BAP_EP_STATE_QOS_CONFIGURED ||
				    state == BT_BAP_EP_STATE_DISABLING) {
					proc_done_cnt++;
				}
				break;
			case BT_CAP_COMMON_SUBPROC_TYPE_STOP:
				if (state == BT_BAP_EP_STATE_QOS_CONFIGURED) {
					proc_done_cnt++;
				}
				break;
			case BT_CAP_COMMON_SUBPROC_TYPE_RELEASE:
				if (proc_param->stop.completed) {
					proc_done_cnt++;
				}
				break;
			default:
				__ASSERT(false, "Invalid subproc %d for %d", subproc_type,
					 proc_type);
			}
		}
	} else if (proc_type == BT_CAP_COMMON_PROC_TYPE_UPDATE) {
		/* For metadata we cannot check the states for all streams, as it does not trigger a
		 * state change
		 */
		struct bt_cap_initiator_proc_param *proc_param;
		struct bt_cap_stream *cap_stream;
		struct bt_bap_stream *bap_stream;
		enum bt_bap_ep_state state;

		proc_param = &active_proc->proc_param.initiator[active_proc->proc_done_cnt];
		cap_stream = proc_param->stream;
		bap_stream = &cap_stream->bap_stream;

		state = bt_cap_initiator_stream_get_state(bap_stream);

		switch (subproc_type) {
		case BT_CAP_COMMON_SUBPROC_TYPE_META_UPDATE:
			if (state == BT_BAP_EP_STATE_ENABLING ||
			    state == BT_BAP_EP_STATE_STREAMING) {
				if (util_eq(bap_stream->codec_cfg->meta,
					    bap_stream->codec_cfg->meta_len,
					    proc_param->meta_update.meta,
					    proc_param->meta_update.meta_len)) {
					proc_done_cnt = active_proc->proc_done_cnt + 1U;
				}
			} else {
				/* Unexpected state - Abort */
				LOG_DBG("Unexpected state change");

				bt_cap_common_abort_proc(bap_stream->conn, -EBADMSG);
			}
			break;
		default:
			__ASSERT(false, "Invalid subproc %d for %d", subproc_type, proc_type);
		}
	}

	active_proc->proc_done_cnt = proc_done_cnt;

	LOG_DBG("proc %d subproc %d: %zu/%zu", proc_type, subproc_type, active_proc->proc_done_cnt,
		active_proc->proc_cnt);
}

/**
 * @brief Gets the next stream for the active procedure.
 *
 * Returns NULL if all streams are in the right state for the current step
 */
static struct bt_cap_initiator_proc_param *
get_next_proc_param(struct bt_cap_common_proc *active_proc)
{
	const enum bt_cap_common_subproc_type subproc_type = active_proc->subproc_type;

	for (size_t i = 0U; i < active_proc->proc_cnt; i++) {
		struct bt_cap_initiator_proc_param *proc_param;
		struct bt_cap_stream *cap_stream;
		struct bt_bap_stream *bap_stream;
		enum bt_bap_ep_state state;

		proc_param = &active_proc->proc_param.initiator[i];

		if (proc_param->in_progress) {
			continue;
		}

		cap_stream = proc_param->stream;
		bap_stream = &cap_stream->bap_stream;
		state = bt_cap_initiator_stream_get_state(bap_stream);

		switch (subproc_type) {
		case BT_CAP_COMMON_SUBPROC_TYPE_CODEC_CONFIG:
			__ASSERT_NO_MSG(active_proc->proc_type == BT_CAP_COMMON_PROC_TYPE_START);

			if (state == BT_BAP_EP_STATE_IDLE) {
				return proc_param;
			}

			if (state == BT_BAP_EP_STATE_CODEC_CONFIGURED &&
			    bap_stream->codec_cfg != NULL &&
			    !codec_cfg_and_data_eq(bap_stream->codec_cfg,
						   proc_param->start.codec_cfg)) {
				return proc_param;
			}
			break;
		case BT_CAP_COMMON_SUBPROC_TYPE_QOS_CONFIG:
			__ASSERT_NO_MSG(active_proc->proc_type == BT_CAP_COMMON_PROC_TYPE_START);

			if (state == BT_BAP_EP_STATE_CODEC_CONFIGURED) {
				return proc_param;
			}

			if (state == BT_BAP_EP_STATE_QOS_CONFIGURED && bap_stream->qos != NULL) {
				struct bt_bap_qos_cfg qos;
				__maybe_unused int err;

				err = bt_bap_unicast_client_qos_from_group(bap_stream, &qos);
				/* May only happen if the stream is modified by another thread, in
				 * which case everything else may be broken...
				 */
				__ASSERT(err == 0, "Failed to get QoS from stream %p: %d",
					 bap_stream, err);
				if (!qos_cfg_negotiated_eq(bap_stream->qos, &qos)) {
					return proc_param;
				}
			}
			break;
		case BT_CAP_COMMON_SUBPROC_TYPE_ENABLE:
			__ASSERT_NO_MSG(active_proc->proc_type == BT_CAP_COMMON_PROC_TYPE_START);

			if (state == BT_BAP_EP_STATE_QOS_CONFIGURED) {
				return proc_param;
			}

			if (state == BT_BAP_EP_STATE_ENABLING && bap_stream->codec_cfg != NULL &&
			    !util_eq(bap_stream->codec_cfg->meta, bap_stream->codec_cfg->meta_len,
				     proc_param->start.codec_cfg->meta,
				     proc_param->start.codec_cfg->meta_len)) {
				return proc_param;
			}
			break;
		case BT_CAP_COMMON_SUBPROC_TYPE_CONNECT:
			__ASSERT_NO_MSG(active_proc->proc_type == BT_CAP_COMMON_PROC_TYPE_START);

			if (state == BT_BAP_EP_STATE_ENABLING && !proc_param->start.connected) {
				return proc_param;
			}
			break;
		case BT_CAP_COMMON_SUBPROC_TYPE_START:
			__ASSERT_NO_MSG(active_proc->proc_type == BT_CAP_COMMON_PROC_TYPE_START);

			if (state == BT_BAP_EP_STATE_ENABLING && !proc_param->start.started) {
				return proc_param;
			}
			break;
		case BT_CAP_COMMON_SUBPROC_TYPE_META_UPDATE:
			__ASSERT_NO_MSG(active_proc->proc_type == BT_CAP_COMMON_PROC_TYPE_UPDATE);

			if ((state == BT_BAP_EP_STATE_ENABLING ||
			     state == BT_BAP_EP_STATE_STREAMING) &&
			    !util_eq(bap_stream->codec_cfg->meta, bap_stream->codec_cfg->meta_len,
				     proc_param->meta_update.meta,
				     proc_param->meta_update.meta_len)) {
				return proc_param;
			}
			break;
		case BT_CAP_COMMON_SUBPROC_TYPE_DISABLE:
			__ASSERT_NO_MSG(active_proc->proc_type == BT_CAP_COMMON_PROC_TYPE_STOP);

			if (state == BT_BAP_EP_STATE_ENABLING ||
			    state == BT_BAP_EP_STATE_STREAMING) {
				return proc_param;
			}
			break;
		case BT_CAP_COMMON_SUBPROC_TYPE_STOP:
			__ASSERT_NO_MSG(active_proc->proc_type == BT_CAP_COMMON_PROC_TYPE_STOP);

			if (state == BT_BAP_EP_STATE_DISABLING) {
				return proc_param;
			}
			break;
		case BT_CAP_COMMON_SUBPROC_TYPE_RELEASE:
			__ASSERT_NO_MSG(active_proc->proc_type == BT_CAP_COMMON_PROC_TYPE_STOP);

			if (proc_param->stop.release && !proc_param->stop.completed) {
				return proc_param;
			}
			break;
		default:
			break;
		}
	}

	return NULL;
}

static void
bt_cap_initiator_discover_complete(struct bt_conn *conn, int err,
				   const struct bt_csip_set_coordinator_set_member *member,
				   const struct bt_csip_set_coordinator_csis_inst *csis_inst)
{
	if (cap_cb && cap_cb->unicast_discovery_complete) {
		cap_cb->unicast_discovery_complete(conn, err, member, csis_inst);
	}
}

int bt_cap_initiator_unicast_discover(struct bt_conn *conn)
{
	if (conn == NULL) {
		LOG_DBG("NULL conn");
		return -EINVAL;
	}

	return bt_cap_common_discover(conn, bt_cap_initiator_discover_complete);
}

/** Validates that the stream parameter does not contain invalid values  */
static bool valid_unicast_group_stream_param(const struct bt_cap_unicast_group_stream_param *param)
{
	if (param->stream == NULL) {
		LOG_DBG("param->stream is NULL");
		return false;
	}

	/* Remaining values will be validated by BAP */

	return true;
}

static bool
valid_group_stream_pair_param(const struct bt_cap_unicast_group_stream_pair_param *pair_param)
{
	if (pair_param->rx_param != NULL &&
	    !valid_unicast_group_stream_param(pair_param->rx_param)) {
		return false;
	}

	if (pair_param->tx_param != NULL &&
	    !valid_unicast_group_stream_param(pair_param->tx_param)) {
		return false;
	}

	return true;
}

bool bt_cap_initiator_valid_unicast_group_param(const struct bt_cap_unicast_group_param *param)
{
	if (param == NULL) {
		LOG_DBG("param is NULL");
		return false;
	}

	if (param->params_count > CONFIG_BT_BAP_UNICAST_CLIENT_GROUP_CIS_COUNT) {
		LOG_DBG("Too many streams provided: %u/%u", param->params_count,
			UNICAST_GROUP_CIS_CNT);
		return false;
	}

	for (size_t i = 0U; i < param->params_count; i++) {
		if (!valid_group_stream_pair_param(&param->params[i])) {
			return false;
		}
	}

	return true;
}

struct cap_to_bap_unicast_params {
	struct bt_bap_unicast_group_stream_param
		stream_params[CONFIG_BT_BAP_UNICAST_CLIENT_GROUP_CIS_COUNT * 2U];
	struct bt_bap_unicast_group_stream_pair_param
		pair_params[CONFIG_BT_BAP_UNICAST_CLIENT_GROUP_CIS_COUNT];
	struct bt_bap_unicast_group_param group_param;
};

static void cap_to_bap_unicast_group_pair_param(
	const struct bt_cap_unicast_group_stream_pair_param pair_params[],
	struct cap_to_bap_unicast_params *bap_params)
{
	size_t stream_param_idx = 0U;

	for (size_t i = 0U; i < bap_params->group_param.params_count; i++) {
		const struct bt_cap_unicast_group_stream_pair_param *pair_param = &pair_params[i];
		struct bt_bap_unicast_group_stream_pair_param *bap_pair_param =
			&bap_params->pair_params[i];
		struct bt_bap_unicast_group_stream_param *bap_stream_param;

		if (pair_param->rx_param != NULL) {
			bap_stream_param = &bap_params->stream_params[stream_param_idx];
			stream_param_idx++;

			bap_stream_param->stream = &pair_param->rx_param->stream->bap_stream;
			bap_stream_param->qos = pair_param->rx_param->qos_cfg;

			bap_pair_param->rx_param = bap_stream_param;
		} else {
			bap_pair_param->rx_param = NULL;
		}

		if (pair_param->tx_param != NULL) {
			bap_stream_param = &bap_params->stream_params[stream_param_idx];
			stream_param_idx++;

			bap_stream_param->stream = &pair_param->tx_param->stream->bap_stream;
			bap_stream_param->qos = pair_param->tx_param->qos_cfg;

			bap_pair_param->tx_param = bap_stream_param;
		} else {
			bap_pair_param->tx_param = NULL;
		}
	}
}

static void cap_to_bap_unicast_group_param(const struct bt_cap_unicast_group_param *param,
					   struct cap_to_bap_unicast_params *bap_params)
{
	bap_params->group_param.params_count = param->params_count;
	bap_params->group_param.packing = param->packing;
	bap_params->group_param.sca = param->sca;
#if defined(CONFIG_BT_ISO_TEST_PARAMS)
	bap_params->group_param.c_to_p_ft = param->c_to_p_ft;
	bap_params->group_param.p_to_c_ft = param->p_to_c_ft;
	bap_params->group_param.iso_interval = param->iso_interval;
#endif /* CONFIG_BT_ISO_TEST_PARAMS */
	bap_params->group_param.params = bap_params->pair_params;

	cap_to_bap_unicast_group_pair_param(param->params, bap_params);
}

int bt_cap_unicast_group_create(const struct bt_cap_unicast_group_param *param,
				struct bt_cap_unicast_group **out_unicast_group)
{
	struct bt_cap_unicast_group *unicast_group = NULL;
	struct cap_to_bap_unicast_params bap_param = {0};
	int err;

	static K_MUTEX_DEFINE(list_mutex);

	if (out_unicast_group == NULL) {
		LOG_DBG("out_unicast_group is NULL");
		return -EINVAL;
	}

	if (!bt_cap_initiator_valid_unicast_group_param(param)) {
		return -EINVAL;
	}

	*out_unicast_group = NULL;

	(void)k_mutex_lock(&list_mutex, K_FOREVER);
	for (size_t i = 0U; i < ARRAY_SIZE(unicast_groups); i++) {
		if (unicast_groups[i].bap_unicast_group == NULL) {
			unicast_group = &unicast_groups[i];
			break;
		}
	}

	if (unicast_group == NULL) {
		LOG_DBG("Could not allocate more unicast groups");
		(void)k_mutex_unlock(&list_mutex);
		return -ENOMEM;
	}

	/* Populate the BAP group params based on the CAP params (mostly just a copy) */
	cap_to_bap_unicast_group_param(param, &bap_param);

	err = bt_bap_unicast_group_create(&bap_param.group_param,
					  &unicast_group->bap_unicast_group);
	if (err != 0) {
		LOG_DBG("Failed to create unicast group: %d", err);
	} else {
		*out_unicast_group = unicast_group;
	}
	(void)k_mutex_unlock(&list_mutex);

	return err;
}

int bt_cap_unicast_group_reconfig(struct bt_cap_unicast_group *unicast_group,
				  const struct bt_cap_unicast_group_param *param)
{
	struct cap_to_bap_unicast_params bap_param = {0};

	if (unicast_group == NULL) {
		LOG_DBG("unicast_group is NULL");
		return -EINVAL;
	}

	if (!bt_cap_initiator_valid_unicast_group_param(param)) {
		return -EINVAL;
	}

	/* Populate the BAP group params based on the CAP params (mostly just a copy) */
	cap_to_bap_unicast_group_param(param, &bap_param);

	return bt_bap_unicast_group_reconfig(unicast_group->bap_unicast_group,
					     &bap_param.group_param);
}

int bt_cap_unicast_group_add_streams(struct bt_cap_unicast_group *unicast_group,
				     const struct bt_cap_unicast_group_stream_pair_param params[],
				     size_t num_param)
{
	struct cap_to_bap_unicast_params bap_param = {.group_param.params_count = num_param};

	if (unicast_group == NULL) {
		LOG_DBG("unicast_group is NULL");
		return -EINVAL;
	}

	if (params == NULL) {
		LOG_DBG("params is NULL");
		return -EINVAL;
	}

	if (num_param == 0U) {
		LOG_DBG("num_param is 0");
		return -EINVAL;
	}

	for (size_t i = 0U; i < num_param; i++) {
		if (!valid_group_stream_pair_param(&params[i])) {
			return -EINVAL;
		}
	}

	cap_to_bap_unicast_group_pair_param(params, &bap_param);

	return bt_bap_unicast_group_add_streams(unicast_group->bap_unicast_group,
						bap_param.pair_params, num_param);
}

int bt_cap_unicast_group_delete(struct bt_cap_unicast_group *unicast_group)
{
	int err;

	if (unicast_group == NULL) {
		LOG_DBG("unicast_group is NULL");
		return -EINVAL;
	}

	err = bt_bap_unicast_group_delete(unicast_group->bap_unicast_group);
	if (err == 0) {
		unicast_group->bap_unicast_group = NULL;
	}

	return err;
}

struct cap_unicast_group_foreach_stream_data {
	bt_cap_unicast_group_foreach_stream_func_t func;
	void *user_data;
};

static bool bap_unicast_group_foreach_stream_cb(struct bt_bap_stream *bap_stream, void *user_data)
{
	struct cap_unicast_group_foreach_stream_data *data = user_data;

	/* Since we are iterating on a CAP unicast group, we can assume that all streams are CAP
	 * streams
	 */
	return data->func(CONTAINER_OF(bap_stream, struct bt_cap_stream, bap_stream),
			  data->user_data);
}

int bt_cap_unicast_group_foreach_stream(struct bt_cap_unicast_group *unicast_group,
					bt_cap_unicast_group_foreach_stream_func_t func,
					void *user_data)
{
	struct cap_unicast_group_foreach_stream_data data = {
		.func = func,
		.user_data = user_data,
	};

	if (unicast_group == NULL) {
		LOG_DBG("unicast_group is NULL");
		return -EINVAL;
	}

	if (func == NULL) {
		LOG_DBG("func is NULL");
		return -EINVAL;
	}

	return bt_bap_unicast_group_foreach_stream(unicast_group->bap_unicast_group,
						   bap_unicast_group_foreach_stream_cb, &data);
}

int bt_cap_unicast_group_get_info(const struct bt_cap_unicast_group *unicast_group,
				  struct bt_cap_unicast_group_info *info)
{
	if (unicast_group == NULL) {
		LOG_DBG("unicast_group is NULL");
		return -EINVAL;
	}

	if (info == NULL) {
		LOG_DBG("info is NULL");
		return -EINVAL;
	}

	info->unicast_group = unicast_group->bap_unicast_group;

	return 0;
}

bool bt_cap_initiator_valid_unicast_audio_start_param(
	const struct bt_cap_unicast_audio_start_param *param)
{
	/* Group can either be a unicast group or a broadcast source (in the case of handover) */
	void *group = NULL;

	if (param == NULL) {
		LOG_DBG("param is NULL");
		return false;
	}

	if (param->count == 0) {
		LOG_DBG("Invalid param->count: %u", param->count);
		return false;
	}

	if (param->stream_params == NULL) {
		LOG_DBG("param->stream_params is NULL");
		return false;
	}

	if (param->count > CONFIG_BT_BAP_UNICAST_CLIENT_GROUP_CIS_COUNT) {
		LOG_DBG("param->count (%zu) is larger than "
			"CONFIG_BT_BAP_UNICAST_CLIENT_GROUP_CIS_COUNT (%d)",
			param->count, CONFIG_BT_BAP_UNICAST_CLIENT_GROUP_CIS_COUNT);
		return false;
	}

	for (size_t i = 0U; i < param->count; i++) {
		const struct bt_cap_unicast_audio_start_stream_param *stream_param =
			&param->stream_params[i];
		const union bt_cap_set_member *member = &stream_param->member;
		const struct bt_cap_stream *cap_stream = stream_param->stream;
		const struct bt_audio_codec_cfg *codec_cfg = stream_param->codec_cfg;
		const struct bt_bap_ep *ep = stream_param->ep;
		const struct bt_bap_stream *bap_stream;
		const struct bt_conn *member_conn =
			bt_cap_common_get_member_conn(param->type, member);
		struct bt_conn *ep_conn;

		if (member == NULL) {
			LOG_DBG("param->members[%zu] is NULL", i);
			return false;
		}

		if (member_conn == NULL) {
			LOG_DBG("Invalid param->members[%zu]", i);
			return false;
		}

		if (stream_param->codec_cfg == NULL) {
			LOG_DBG("param->stream_params[%zu].codec_cfg  is NULL", i);
			return false;
		}

		if (!cap_initiator_valid_metadata(codec_cfg->meta, codec_cfg->meta_len)) {
			LOG_DBG("param->stream_params[%zu].codec_cfg  is invalid", i);
			return false;
		}

		if (ep == NULL) {
			LOG_DBG("param->stream_params[%zu].ep is NULL", i);
			return false;
		}

		ep_conn = bt_bap_ep_get_conn(ep);
		if (ep_conn == NULL) {
			LOG_DBG("param->stream_params[%zu].ep is invalid", i);
			return false;
		}
		if (ep_conn != member_conn) {
			LOG_DBG("param->stream_params[%zu].ep conn %p does not match "
				"param->members[%zu] %p",
				i, ep_conn, i, member_conn);
			bt_conn_unref(ep_conn);

			return false;
		}
		bt_conn_unref(ep_conn);

		if (cap_stream == NULL) {
			LOG_DBG("param->streams[%zu] is NULL", i);
			return false;
		}

		bap_stream = &cap_stream->bap_stream;

		if (bap_stream->group == NULL) {
			LOG_DBG("param->streams[%zu] (%p) is not in a unicast group", i,
				bap_stream);
			return false;
		}

		/* Use the group of the first stream for comparison */
		if (group == NULL) {
			group = bap_stream->group;
		} else {
			if (bap_stream->group != group) {
				LOG_DBG("param->streams[%zu] (%p) is not in this group %p", i,
					group, bap_stream);
				return false;
			}
		}

		for (size_t j = 0U; j < i; j++) {
			if (param->stream_params[j].stream == cap_stream) {
				LOG_DBG("param->stream_params[%zu] (%p) is "
					"duplicated by "
					"param->stream_params[%zu] (%p)",
					j, param->stream_params[j].stream, i, cap_stream);
				return false;
			}
		}
	}

	return true;
}

static bool
cap_initiator_unicast_subproc_complete_and_continue(const struct bt_cap_common_proc *active_proc)
{
	LOG_DBG("subproc %d for proc %d completed (%sinitiated)", active_proc->subproc_type,
		active_proc->proc_type, !active_proc->subproc_initiated ? "not " : "");

	if (!active_proc->subproc_initiated) {
		/* The subprocedure was skipped as all streams were already in the requested state,
		 * so we do not notify the application
		 */
		return true;
	}

	if (IS_ENABLED(CONFIG_BT_CAP_HANDOVER) && bt_cap_common_active_proc_is_handover()) {
		/* The procedure was not started by the application, so we do not notify the
		 * application about the subprocedures
		 */
		return true;
	}

	if (cap_cb == NULL) {
		return true;
	}

	switch (active_proc->subproc_type) {
	case BT_CAP_COMMON_SUBPROC_TYPE_CODEC_CONFIG:
		if (cap_cb->unicast_start_codec_configured != NULL) {
			cap_cb->unicast_start_codec_configured();
		}
		break;
	case BT_CAP_COMMON_SUBPROC_TYPE_QOS_CONFIG:
		if (cap_cb->unicast_start_qos_configured != NULL) {
			cap_cb->unicast_start_qos_configured();
		}
		break;
	case BT_CAP_COMMON_SUBPROC_TYPE_ENABLE:
		if (cap_cb->unicast_start_enabled != NULL) {
			cap_cb->unicast_start_enabled();
		}
		break;
	case BT_CAP_COMMON_SUBPROC_TYPE_CONNECT:
		if (cap_cb->unicast_start_connected != NULL) {
			cap_cb->unicast_start_connected();
		}
		break;
	case BT_CAP_COMMON_SUBPROC_TYPE_START:
		if (cap_cb->unicast_start_started != NULL) {
			cap_cb->unicast_start_started();
		}
		break;
	case BT_CAP_COMMON_SUBPROC_TYPE_DISABLE:
		if (cap_cb->unicast_stop_disabled != NULL) {
			cap_cb->unicast_stop_disabled();
		}
		break;
	case BT_CAP_COMMON_SUBPROC_TYPE_STOP:
		if (cap_cb->unicast_stop_stopped != NULL) {
			cap_cb->unicast_stop_stopped();
		}
		break;
	case BT_CAP_COMMON_SUBPROC_TYPE_RELEASE:
		if (cap_cb->unicast_stop_released != NULL) {
			cap_cb->unicast_stop_released();
		}
		break;
	default:
		__ASSERT(false, "Unexpected subproc %d for proc %d", active_proc->subproc_type,
			 active_proc->proc_type);
		break;
	}

	if (bt_cap_common_proc_is_aborted()) {
		__ASSERT(bt_cap_common_initiator_proc_ready_to_complete(),
			 "CAP procedure is aborted but not all subprocs were handled after "
			 "subproc_complete: %u != %u",
			 active_proc->proc_done_cnt, active_proc->proc_cnt);

		return false;
	}

	return true;
}

void cap_initiator_unicast_audio_proc_complete(struct bt_cap_common_proc *active_proc)
{
	enum bt_cap_common_proc_type proc_type;
	struct bt_conn *failed_conn;
	int err;

	failed_conn = active_proc->failed_conn;
	err = active_proc->err;
	proc_type = active_proc->proc_type;

	if (IS_ENABLED(CONFIG_BT_CAP_HANDOVER) && bt_cap_common_active_proc_is_handover()) {
		/* Clear initiator parameters. Normally this is done just before the
		 * application callbacks with bt_cap_common_clear_proc, but
		 * since that is not happening here, we clear them manually. They
		 * need to be cleared as the call to the CAP APIs does not clear old
		 * data, and we need to reset everything before calling
		 * cap_initiator_unicast_audio_start
		 */
		memset(active_proc->proc_param.initiator, 0,
		       sizeof(active_proc->proc_param.initiator));

		bt_cap_handover_unicast_proc_complete(active_proc);

		return;
	}

	bt_cap_common_clear_proc(active_proc);

	if (cap_cb == NULL) {
		return;
	}

	switch (proc_type) {
	case BT_CAP_COMMON_PROC_TYPE_START:
		if (cap_cb->unicast_start_complete != NULL) {
			cap_cb->unicast_start_complete(err, failed_conn);
		}
		break;
	case BT_CAP_COMMON_PROC_TYPE_UPDATE:
		if (cap_cb->unicast_update_complete != NULL) {
			cap_cb->unicast_update_complete(err, failed_conn);
		}
		break;
	case BT_CAP_COMMON_PROC_TYPE_STOP:
		if (cap_cb->unicast_stop_complete != NULL) {
			cap_cb->unicast_stop_complete(err, failed_conn);
		}
		break;
	case BT_CAP_COMMON_PROC_TYPE_NONE:
	default:
		__ASSERT(false, "Invalid proc_type: %u", proc_type);
	}
}

void bt_cap_initiator_cp_cb(struct bt_cap_stream *cap_stream, enum bt_bap_ascs_rsp_code rsp_code,
			    enum bt_bap_ascs_reason reason)
{
	struct bt_cap_common_proc *active_proc = bt_cap_common_get_active_proc();

	if (!bt_cap_common_stream_in_active_proc(cap_stream)) {
		/* State change happened outside of a procedure; ignore */
		bt_cap_common_unlock_proc();

		return;
	}

	LOG_DBG("cap_stream %p", cap_stream);

	set_cap_stream_in_progress(active_proc, cap_stream, false);

	if (rsp_code != BT_BAP_ASCS_RSP_CODE_SUCCESS) {
		/* In the case that the control point write is rejected, we will not get a ASE state
		 * change notification. This is considered an error that shall abort the current
		 * procedure.
		 * In the case of success we use the notification to determine the proc_done_cnt.
		 */
		active_proc->proc_done_cnt++;

		LOG_DBG("Control point operation on stream %p failed with %d and reason %d",
			cap_stream, rsp_code, reason);

		/* Control point operation failed or was rejected by the peer - Abort */
		bt_cap_common_abort_proc(cap_stream->bap_stream.conn, -EACCES);

		if (bt_cap_common_proc_is_aborted()) {
			if (bt_cap_common_initiator_proc_ready_to_complete()) {
				cap_initiator_unicast_audio_proc_complete(active_proc);
			} else {
				bt_cap_common_unlock_proc();
			}

			return;
		}
	}

	bt_cap_common_unlock_proc();
}

static int
cap_initiator_unicast_audio_configure(struct bt_cap_common_proc *active_proc,
				      const struct bt_cap_unicast_audio_start_param *param)
{
	struct bt_cap_initiator_proc_param *proc_param;
	const struct bt_audio_codec_cfg *codec_cfg;
	struct bt_bap_stream *bap_stream;
	struct bt_bap_ep *ep;
	struct bt_conn *conn;
	int err;
	/** TODO: If this is a CSIP set, then the order of the procedures may
	 * not match the order in the parameters, and the CSIP ordered access
	 * procedure should be used.
	 */

	for (size_t i = 0U; i < param->count; i++) {
		struct bt_cap_unicast_audio_start_stream_param *stream_param =
			&param->stream_params[i];
		union bt_cap_set_member *member = &stream_param->member;
		struct bt_cap_stream *cap_stream = stream_param->stream;

		conn = bt_cap_common_get_member_conn(param->type, member);

		/* Ensure that ops are registered before any procedures are started */
		bt_cap_stream_ops_register_bap(cap_stream);

		/* Store the necessary parameters as we cannot assume that the supplied parameters
		 * are kept valid
		 */
		active_proc->proc_param.initiator[i].stream = cap_stream;
		active_proc->proc_param.initiator[i].start.ep = stream_param->ep;
		active_proc->proc_param.initiator[i].start.conn = conn;
		active_proc->proc_param.initiator[i].start.codec_cfg = stream_param->codec_cfg;
	}

	/* Store the information about the active procedure so that we can
	 * continue the procedure after each step
	 */
	bt_cap_common_set_proc(BT_CAP_COMMON_PROC_TYPE_START, param->count);
	bt_cap_common_set_subproc(BT_CAP_COMMON_SUBPROC_TYPE_CODEC_CONFIG);

	proc_param = get_next_proc_param(active_proc);
	if (proc_param == NULL) {
		/* If proc_param is NULL then this step is a no-op and we can skip to the next step
		 */
		bt_cap_initiator_codec_configured(active_proc->proc_param.initiator[0].stream);

		return 0;
	}

	bap_stream = &proc_param->stream->bap_stream;
	codec_cfg = proc_param->start.codec_cfg;
	conn = proc_param->start.conn;
	ep = proc_param->start.ep;
	active_proc->proc_initiated_cnt++;
	proc_param->in_progress = true;

	active_proc->subproc_initiated = true;
	if (bap_stream->conn == NULL) {
		/* Since BAP operations may require a write long or a read long on the notification,
		 * we cannot assume that we can do multiple streams at once, thus do it one at a
		 * time.
		 * TODO: We should always be able to do one per ACL, so there is room for
		 * optimization. This applies to all BAP calls in this file.
		 */
		err = bt_bap_stream_config(conn, bap_stream, ep, codec_cfg);
	} else {
		err = bt_bap_stream_reconfig(bap_stream, codec_cfg);
	}
	if (err != 0) {
		LOG_DBG("Failed to config stream %p: %d", proc_param->stream, err);
	}

	return err;
}

int cap_initiator_unicast_audio_start(struct bt_cap_common_proc *active_proc,
				      const struct bt_cap_unicast_audio_start_param *param)
{
	bool all_streaming = true;

	for (size_t i = 0U; i < param->count; i++) {
		const struct bt_bap_stream *bap_stream =
			&param->stream_params[i].stream->bap_stream;

		if (!bt_cap_initiator_stream_is_in_state(bap_stream, BT_BAP_EP_STATE_STREAMING)) {
			all_streaming = false;
		}
	}

	if (all_streaming) {
		LOG_DBG("All streams are already in the streaming state");

		return -EALREADY;
	}

	return cap_initiator_unicast_audio_configure(active_proc, param);
}

int bt_cap_initiator_unicast_audio_start(const struct bt_cap_unicast_audio_start_param *param)
{
	struct bt_cap_common_proc *active_proc;
	int err;

	if (!bt_cap_initiator_valid_unicast_audio_start_param(param)) {
		return -EINVAL;
	}

	active_proc = bt_cap_common_get_active_proc();

	if (bt_cap_common_test_and_set_proc_active()) {
		bt_cap_common_unlock_proc();

		LOG_DBG("A CAP procedure is already in progress");

		return -EBUSY;
	}

	err = cap_initiator_unicast_audio_start(active_proc, param);
	if (err != 0) {
		bt_cap_common_clear_proc(active_proc);
	} else {
		bt_cap_common_unlock_proc();
	}

	return err;
}

void bt_cap_initiator_codec_configured(struct bt_cap_stream *cap_stream)
{
	struct bt_conn
		*conns[MIN(CONFIG_BT_MAX_CONN, CONFIG_BT_BAP_UNICAST_CLIENT_GROUP_CIS_COUNT)];
	struct bt_cap_common_proc *active_proc = bt_cap_common_get_active_proc();
	struct bt_cap_initiator_proc_param *proc_param;
	struct bt_bap_unicast_group *unicast_group;

	if (!bt_cap_common_stream_in_active_proc(cap_stream)) {
		/* State change happened outside of a procedure; ignore */
		bt_cap_common_unlock_proc();

		return;
	}

	LOG_DBG("cap_stream %p", cap_stream);

	if (bt_cap_common_subproc_is_type(BT_CAP_COMMON_SUBPROC_TYPE_RELEASE)) {
		/* When releasing a stream, it may go into the codec configured state if
		 * the unicast server caches the configuration - We treat it as a release
		 */
		bt_cap_initiator_released(cap_stream);

		bt_cap_common_unlock_proc();
		return;
	} else if (!bt_cap_common_subproc_is_type(BT_CAP_COMMON_SUBPROC_TYPE_CODEC_CONFIG)) {
		/* Unexpected callback - Abort */
		LOG_DBG("Unexpected state change");

		bt_cap_common_abort_proc(cap_stream->bap_stream.conn, -EBADMSG);
	} else {
		update_proc_done_cnt(active_proc);

		LOG_DBG("Stream %p configured (%zu/%zu streams done)", cap_stream,
			active_proc->proc_done_cnt, active_proc->proc_cnt);
	}

	if (bt_cap_common_proc_is_aborted()) {
		if (bt_cap_common_proc_all_handled()) {
			cap_initiator_unicast_audio_proc_complete(active_proc);
		} else {
			bt_cap_common_unlock_proc();
		}

		return;
	}

	if (!bt_cap_common_proc_is_done()) {
		const struct bt_audio_codec_cfg *codec_cfg;
		struct bt_cap_stream *next_cap_stream;
		struct bt_bap_stream *next_bap_stream;
		struct bt_conn *conn;
		struct bt_bap_ep *ep;
		int err;

		proc_param = get_next_proc_param(active_proc);
		__ASSERT(proc_param != NULL, "proc is not done, but could not get next proc_param");
		next_cap_stream = proc_param->stream;
		conn = proc_param->start.conn;
		ep = proc_param->start.ep;
		codec_cfg = proc_param->start.codec_cfg;
		next_bap_stream = &next_cap_stream->bap_stream;
		active_proc->proc_initiated_cnt++;
		proc_param->in_progress = true;
		active_proc->subproc_initiated = true;

		if (next_bap_stream->conn == NULL) {
			err = bt_bap_stream_config(conn, next_bap_stream, ep, codec_cfg);
		} else {
			err = bt_bap_stream_reconfig(next_bap_stream, codec_cfg);
		}

		if (err != 0) {
			LOG_DBG("Failed to config stream %p: %d", next_cap_stream, err);

			bt_cap_common_abort_proc(conn, err);
			cap_initiator_unicast_audio_proc_complete(active_proc);
		} else {
			bt_cap_common_unlock_proc();
		}

		return;
	}

	/* The QoS Configure procedure works on a set of connections and a
	 * unicast group, so we generate a list of unique connection pointers
	 * for the procedure
	 */
	(void)memset(conns, 0, sizeof(conns));
	for (size_t i = 0U; i < active_proc->proc_cnt; i++) {
		struct bt_conn *stream_conn =
			active_proc->proc_param.initiator[i].stream->bap_stream.conn;
		struct bt_conn **free_conn = NULL;
		bool already_added = false;

		for (size_t j = 0U; j < ARRAY_SIZE(conns); j++) {
			if (stream_conn == conns[j]) {
				already_added = true;
				break;
			} else if (conns[j] == NULL && free_conn == NULL) {
				free_conn = &conns[j];
			}
		}

		if (already_added) {
			continue;
		}

		if (free_conn != NULL) {
			*free_conn = stream_conn;
		} else {
			__ASSERT(false, "[%zu]: No free conns", i);
			bt_cap_common_unlock_proc();
			return;
		}
	}

	if (!cap_initiator_unicast_subproc_complete_and_continue(active_proc)) {
		cap_initiator_unicast_audio_proc_complete(active_proc);

		return;
	}

	/* All streams in the procedure share the same unicast group, so we just
	 * use the reference from the first stream
	 */
	bt_cap_common_set_subproc(BT_CAP_COMMON_SUBPROC_TYPE_QOS_CONFIG);
	proc_param = get_next_proc_param(active_proc);
	if (proc_param == NULL) {
		bt_cap_common_unlock_proc();
		/* If proc_param is NULL then this step is a no-op and we can skip to the next step
		 */
		bt_cap_initiator_qos_configured(active_proc->proc_param.initiator[0].stream);

		return;
	}

	unicast_group = (struct bt_bap_unicast_group *)proc_param->stream->bap_stream.group;

	for (size_t i = 0U; i < ARRAY_SIZE(conns); i++) {
		int err;

		/* When conns[i] is NULL, we have QoS Configured all unique connections */
		if (conns[i] == NULL) {
			break;
		}

		for (size_t j = 0U; j < active_proc->proc_cnt; j++) {
			proc_param = &active_proc->proc_param.initiator[j];
			if (proc_param->stream->bap_stream.conn == conns[i]) {
				active_proc->proc_initiated_cnt++;
				proc_param->in_progress = false;
				break;
			}
		}

		proc_param->in_progress = true;
		active_proc->subproc_initiated = true;

		err = bt_bap_stream_qos(conns[i], unicast_group);
		if (err != 0) {
			LOG_DBG("Failed to set stream QoS for conn %p and group %p: %d",
				(void *)conns[i], unicast_group, err);

			/* End or mark procedure as aborted.
			 * If we have sent any requests over air, we will abort
			 * once all sent requests has completed
			 */
			bt_cap_common_abort_proc(conns[i], err);
			if (i == 0U) {
				cap_initiator_unicast_audio_proc_complete(active_proc);

				return;
			}

			break;
		}
	}

	bt_cap_common_unlock_proc();
}

void bt_cap_initiator_qos_configured(struct bt_cap_stream *cap_stream)
{
	struct bt_cap_common_proc *active_proc = bt_cap_common_get_active_proc();

	if (!bt_cap_common_stream_in_active_proc(cap_stream)) {
		/* State change happened outside of a procedure; ignore */
		bt_cap_common_unlock_proc();

		return;
	}

	LOG_DBG("cap_stream %p", cap_stream);

	if (!(bt_cap_common_proc_is_type(BT_CAP_COMMON_PROC_TYPE_START) &&
	      bt_cap_common_subproc_is_type(BT_CAP_COMMON_SUBPROC_TYPE_QOS_CONFIG)) &&
	    !(bt_cap_common_proc_is_type(BT_CAP_COMMON_PROC_TYPE_STOP))) {
		/* Unexpected callback - Abort */
		LOG_DBG("Unexpected state change");

		bt_cap_common_abort_proc(cap_stream->bap_stream.conn, -EBADMSG);
	} else {
		update_proc_done_cnt(active_proc);

		LOG_DBG("Stream %p QoS configured (%zu/%zu streams done)", cap_stream,
			active_proc->proc_done_cnt, active_proc->proc_cnt);
	}

	if (bt_cap_common_proc_is_aborted()) {
		if (bt_cap_common_proc_all_handled()) {
			cap_initiator_unicast_audio_proc_complete(active_proc);
		} else {
			bt_cap_common_unlock_proc();
		}

		return;
	}

	if (bt_cap_common_proc_is_type(BT_CAP_COMMON_PROC_TYPE_START)) {
		struct bt_cap_initiator_proc_param *proc_param;
		const struct bt_audio_codec_cfg *codec_cfg;
		struct bt_cap_stream *next_cap_stream;
		struct bt_bap_stream *bap_stream;
		int err;

		if (!bt_cap_common_proc_is_done()) {
			/* Not yet finished, wait for all */
			bt_cap_common_unlock_proc();

			return;
		}

		if (!cap_initiator_unicast_subproc_complete_and_continue(active_proc)) {
			cap_initiator_unicast_audio_proc_complete(active_proc);

			return;
		}

		bt_cap_common_set_subproc(BT_CAP_COMMON_SUBPROC_TYPE_ENABLE);
		proc_param = get_next_proc_param(active_proc);
		if (proc_param == NULL) {
			bt_cap_common_unlock_proc();

			/* If proc_param is NULL then this step is a no-op and we can skip to the
			 * next step
			 */
			bt_cap_initiator_enabled(active_proc->proc_param.initiator[0].stream);

			return;
		}

		next_cap_stream = proc_param->stream;
		bap_stream = &next_cap_stream->bap_stream;
		active_proc->proc_initiated_cnt++;
		proc_param->in_progress = true;
		active_proc->subproc_initiated = true;

		codec_cfg = proc_param->start.codec_cfg;

		err = bt_bap_stream_enable(bap_stream, codec_cfg->meta, codec_cfg->meta_len);
		if (err != 0) {
			LOG_DBG("Failed to enable stream %p: %d", next_cap_stream, err);

			bt_cap_common_abort_proc(bap_stream->conn, err);
			cap_initiator_unicast_audio_proc_complete(active_proc);

			return;
		}
	} else if (bt_cap_common_subproc_is_type(BT_CAP_COMMON_SUBPROC_TYPE_RELEASE)) {
		struct bt_cap_initiator_proc_param *proc_param;
		struct bt_cap_stream *next_cap_stream;
		struct bt_bap_stream *next_bap_stream;
		int err;

		proc_param = get_next_proc_param(active_proc);
		__ASSERT(proc_param != NULL, "proc is not done, but could not get next proc_param");

		next_cap_stream = proc_param->stream;
		next_bap_stream = &next_cap_stream->bap_stream;
		active_proc->proc_initiated_cnt++;
		proc_param->in_progress = true;
		active_proc->subproc_initiated = true;

		err = bt_bap_stream_release(next_bap_stream);
		if (err != 0) {
			LOG_DBG("Failed to release stream %p: %d", next_cap_stream, err);

			bt_cap_common_abort_proc(next_bap_stream->conn, err);
			cap_initiator_unicast_audio_proc_complete(active_proc);

			return;
		}
	}

	bt_cap_common_unlock_proc();
}

void bt_cap_initiator_enabled(struct bt_cap_stream *cap_stream)
{
	struct bt_cap_common_proc *active_proc = bt_cap_common_get_active_proc();
	struct bt_cap_initiator_proc_param *proc_param;
	struct bt_bap_stream *bap_stream;
	int err;

	if (!bt_cap_common_stream_in_active_proc(cap_stream)) {
		/* State change happened outside of a procedure; ignore */
		bt_cap_common_unlock_proc();

		return;
	}

	LOG_DBG("cap_stream %p", cap_stream);

	if (!bt_cap_common_subproc_is_type(BT_CAP_COMMON_SUBPROC_TYPE_ENABLE)) {
		/* Unexpected callback - Abort */
		LOG_DBG("Unexpected state change");

		bt_cap_common_abort_proc(cap_stream->bap_stream.conn, -EBADMSG);
	} else {
		update_proc_done_cnt(active_proc);

		LOG_DBG("Stream %p enabled (%zu/%zu streams done)", cap_stream,
			active_proc->proc_done_cnt, active_proc->proc_cnt);
	}

	if (bt_cap_common_proc_is_aborted()) {
		if (bt_cap_common_proc_all_handled()) {
			cap_initiator_unicast_audio_proc_complete(active_proc);
		} else {
			bt_cap_common_unlock_proc();
		}

		return;
	}

	if (!bt_cap_common_proc_is_done()) {
		const struct bt_audio_codec_cfg *codec_cfg;
		struct bt_cap_stream *next_cap_stream;
		struct bt_bap_stream *next_bap_stream;

		proc_param = get_next_proc_param(active_proc);
		__ASSERT(proc_param != NULL, "proc is not done, but could not get next proc_param");
		next_cap_stream = proc_param->stream;
		next_bap_stream = &next_cap_stream->bap_stream;

		active_proc->proc_initiated_cnt++;

		proc_param->in_progress = true;
		codec_cfg = proc_param->start.codec_cfg;
		active_proc->subproc_initiated = true;

		err = bt_bap_stream_enable(next_bap_stream, codec_cfg->meta, codec_cfg->meta_len);
		if (err != 0) {
			LOG_DBG("Failed to enable stream %p: %d", next_cap_stream, err);

			bt_cap_common_abort_proc(next_bap_stream->conn, err);
			cap_initiator_unicast_audio_proc_complete(active_proc);
		} else {
			bt_cap_common_unlock_proc();
		}

		return;
	}

	if (!cap_initiator_unicast_subproc_complete_and_continue(active_proc)) {
		cap_initiator_unicast_audio_proc_complete(active_proc);

		return;
	}

	bt_cap_common_set_subproc(BT_CAP_COMMON_SUBPROC_TYPE_CONNECT);
	proc_param = get_next_proc_param(active_proc);
	if (proc_param == NULL) {
		bt_cap_common_unlock_proc();

		/* If proc_param is NULL then this step is a no-op and we can skip to the next step
		 */
		bt_cap_initiator_connected(active_proc->proc_param.initiator[0].stream);

		return;
	}

	bap_stream = &proc_param->stream->bap_stream;
	proc_param->in_progress = true;
	active_proc->subproc_initiated = true;

	err = bt_bap_stream_connect(bap_stream);
	if (err == -EALREADY) {
		/* If the stream is already connected we can just call the callback directly
		 * NOTE: It's important that we do not do any additional functionality after
		 * calling this
		 */
		proc_param->in_progress = false;
		bt_cap_initiator_connected(proc_param->stream);

		bt_cap_common_unlock_proc();
	} else if (err != 0) {
		LOG_DBG("Failed to connect stream %p: %d", proc_param->stream, err);

		/* End and mark procedure as aborted.
		 * If we have sent any requests over air, we will abort
		 * once all sent requests has completed
		 */
		bt_cap_common_abort_proc(bap_stream->conn, err);
		cap_initiator_unicast_audio_proc_complete(active_proc);
	} else {
		bt_cap_common_unlock_proc();
	}
}

static bool all_streams_streaming(const struct bt_cap_common_proc *active_proc)
{
	for (size_t i = 0U; i < active_proc->proc_cnt; i++) {
		if (!bt_cap_initiator_stream_is_in_state(
			    &active_proc->proc_param.initiator[i].stream->bap_stream,
			    BT_BAP_EP_STATE_STREAMING)) {
			return false;
		}
	}

	return true;
}

void bt_cap_initiator_connected(struct bt_cap_stream *cap_stream)
{
	struct bt_cap_common_proc *active_proc = bt_cap_common_get_active_proc();
	struct bt_cap_initiator_proc_param *proc_param;
	struct bt_bap_stream *bap_stream;
	int err;

	if (!bt_cap_common_stream_in_active_proc(cap_stream)) {
		/* State change happened outside of a procedure; ignore */
		bt_cap_common_unlock_proc();

		return;
	}

	LOG_DBG("cap_stream %p", cap_stream);

	set_cap_stream_in_progress(active_proc, cap_stream, false);

	if (!bt_cap_common_subproc_is_type(BT_CAP_COMMON_SUBPROC_TYPE_CONNECT)) {
		/* Unexpected callback - Abort */
		LOG_DBG("Unexpected state change");

		bt_cap_common_abort_proc(cap_stream->bap_stream.conn, -EBADMSG);
	} else {
		proc_param = get_proc_param_by_cap_stream(active_proc, cap_stream);
		__ASSERT_NO_MSG(proc_param != NULL);

		/* Sets connected before update_proc_done_cnt as that is the only way to can track
		 * the CIS state change
		 */
		proc_param->start.connected = true;
		update_proc_done_cnt(active_proc);

		LOG_DBG("Stream %p connected (%zu/%zu streams done)", cap_stream,
			active_proc->proc_done_cnt, active_proc->proc_cnt);
	}

	if (bt_cap_common_proc_is_aborted()) {
		if (bt_cap_common_proc_all_handled()) {
			cap_initiator_unicast_audio_proc_complete(active_proc);
		} else {
			bt_cap_common_unlock_proc();
		}

		return;
	}

	if (!bt_cap_common_proc_is_done()) {
		struct bt_cap_stream *next_cap_stream;
		struct bt_bap_stream *next_bap_stream;

		proc_param = get_next_proc_param(active_proc);
		if (proc_param != NULL) {
			next_cap_stream = proc_param->stream;
			next_bap_stream = &next_cap_stream->bap_stream;

			active_proc->proc_initiated_cnt++;
			proc_param->in_progress = true;
			active_proc->subproc_initiated = true;

			err = bt_bap_stream_connect(next_bap_stream);
			if (err == 0 || err == -EALREADY) {
				if (err == -EALREADY) {
					proc_param->in_progress = false;
				}
				/* Pending connected - wait for connected callback */
			} else if (err != 0) {
				LOG_DBG("Failed to connect stream %p: %d", next_cap_stream, err);

				bt_cap_common_abort_proc(next_bap_stream->conn, err);
				cap_initiator_unicast_audio_proc_complete(active_proc);

				return;
			}
		} /* else pending connection - wait for connected callback */

		bt_cap_common_unlock_proc();

		return;
	}

	if (!cap_initiator_unicast_subproc_complete_and_continue(active_proc)) {
		cap_initiator_unicast_audio_proc_complete(active_proc);

		return;
	}

	/* All streams connected - Start sending the receiver start ready for all source
	 * ASEs. For sink ASEs it is the responsibility of the unicast server to do the
	 * receiver start ready operation. If there are no source ASEs then we just wait.
	 */
	bt_cap_common_set_subproc(BT_CAP_COMMON_SUBPROC_TYPE_START);
	proc_param = get_next_proc_param(active_proc);
	if (proc_param == NULL) {
		/* Check if all streams are in the streaming state, and if so, then
		 * complete, otherwise fail. The CIS connect event may come after the ASE
		 * state if we are doing Sink streams only
		 * If CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK is not enabled, we always treat this as
		 * an error
		 */

		if (IS_ENABLED(CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK) &&
		    all_streams_streaming(active_proc)) {
			/* In the case of sink streams only, we treat this as we would treat source
			 * streams, except that we will go directly to the started step here
			 */
			active_proc->subproc_initiated = true;
			bt_cap_common_unlock_proc();
			bt_cap_initiator_started(active_proc->proc_param.initiator[0].stream);
		} else {
			LOG_WRN("proc is not done, but could not get next proc_param");

			bt_cap_common_abort_proc(NULL, -ESRCH);
			cap_initiator_unicast_audio_proc_complete(active_proc);
		}

		return;
	}

	bap_stream = &proc_param->stream->bap_stream;
	if (stream_is_dir(bap_stream, BT_AUDIO_DIR_SOURCE)) {
		active_proc->proc_initiated_cnt++;
		proc_param->in_progress = true;
		proc_param->start.started = true;
		active_proc->subproc_initiated = true;

		err = bt_bap_stream_start(bap_stream);
		if (err != 0) {
			LOG_DBG("Failed to start stream %p: %d", proc_param->stream, err);

			bt_cap_common_abort_proc(bap_stream->conn, err);
			cap_initiator_unicast_audio_proc_complete(active_proc);

			return;
		}

		if (!bt_cap_common_proc_is_active()) {
			/* bt_bap_stream_start() invoked the ASCS response callback
			 * synchronously and a nested call already completed the
			 * procedure. That only released its own nested lock; this
			 * frame's own recursive lock is still held and must still be
			 * released, but active_proc itself is no longer valid to touch.
			 */
			bt_cap_common_unlock_proc();

			return;
		}
	} else {
		/* May happen if remaining streams are sink only. Mark subproc_initiated to treat
		 * this similar to sources and then just wait for notification from server
		 */
		active_proc->subproc_initiated = true;
	}

	bt_cap_common_unlock_proc();
}

void bt_cap_initiator_started(struct bt_cap_stream *cap_stream)
{
	struct bt_cap_common_proc *active_proc = bt_cap_common_get_active_proc();

	LOG_DBG("cap_stream %p", cap_stream);

	if (!bt_cap_common_stream_in_active_proc(cap_stream)) {
		/* State change happened outside of a procedure; ignore */
		bt_cap_common_unlock_proc();

		return;
	}

	/* Streams may go into the streaming state while we are connecting or starting them */
	if (bt_cap_common_subproc_is_type(BT_CAP_COMMON_SUBPROC_TYPE_CONNECT)) {
		/* If we are still connecting the streams, we terminate early as to not perform any
		 * start operations until all streams are connected
		 */
		bt_cap_common_unlock_proc();

		return;
	} else if (!bt_cap_common_subproc_is_type(BT_CAP_COMMON_SUBPROC_TYPE_START)) {
		/* Unexpected callback - Abort */
		LOG_DBG("Unexpected state change");

		bt_cap_common_abort_proc(cap_stream->bap_stream.conn, -EBADMSG);
	} else {
		update_proc_done_cnt(active_proc);

		LOG_DBG("Stream %p started (%zu/%zu streams done)", cap_stream,
			active_proc->proc_done_cnt, active_proc->proc_cnt);
	}

	if (bt_cap_common_proc_is_aborted()) {
		if (bt_cap_common_initiator_proc_ready_to_complete()) {
			cap_initiator_unicast_audio_proc_complete(active_proc);
		} else {
			bt_cap_common_unlock_proc();
		}

		return;
	}

	if (!bt_cap_common_proc_is_done()) {
		struct bt_cap_initiator_proc_param *proc_param;
		struct bt_cap_stream *next_cap_stream;
		struct bt_bap_stream *next_bap_stream;

		proc_param = get_next_proc_param(active_proc);
		if (proc_param == NULL) {
			/* If proc_param is NULL then this step is a no-op.
			 * May happen if we have sink streams only, mark subproc_initiated to treat
			 * this similar to sources and then just wait for notification from server
			 */
			active_proc->subproc_initiated = true;

			bt_cap_common_unlock_proc();

			return;
		}

		next_cap_stream = proc_param->stream;
		next_bap_stream = &next_cap_stream->bap_stream;

		if (stream_is_dir(next_bap_stream, BT_AUDIO_DIR_SOURCE)) {
			int err;

			active_proc->proc_initiated_cnt++;
			proc_param->in_progress = true;
			proc_param->start.started = true;
			active_proc->subproc_initiated = true;

			err = bt_bap_stream_start(next_bap_stream);
			if (err != 0) {
				LOG_DBG("Failed to start stream %p: %d", next_cap_stream, err);

				/* End and mark procedure as aborted.
				 * If we have sent any requests over air, we will abort
				 * once all sent requests has completed
				 */
				bt_cap_common_abort_proc(next_bap_stream->conn, err);
				cap_initiator_unicast_audio_proc_complete(active_proc);

				return;
			}

			if (!bt_cap_common_proc_is_active()) {
				/* bt_bap_stream_start() invoked the ASCS response callback
				 * synchronously and a nested call already completed the
				 * procedure. That only released its own nested lock; this
				 * frame's own recursive lock is still held and must still
				 * be released, but active_proc itself is no longer valid
				 * to touch.
				 */
				bt_cap_common_unlock_proc();

				return;
			}
		}

		bt_cap_common_unlock_proc();

		/* Return to await for response from server */
		return;
	}

	(void)cap_initiator_unicast_subproc_complete_and_continue(active_proc);

	cap_initiator_unicast_audio_proc_complete(active_proc);
}

static bool can_update_metadata(const struct bt_bap_stream *bap_stream)
{
	return bt_cap_initiator_stream_is_in_state(bap_stream, BT_BAP_EP_STATE_ENABLING) ||
	       bt_cap_initiator_stream_is_in_state(bap_stream, BT_BAP_EP_STATE_STREAMING);
}

static bool valid_unicast_audio_update_param(const struct bt_cap_unicast_audio_update_param *param)
{
	struct bt_bap_unicast_group *unicast_group = NULL;

	if (param == NULL) {
		LOG_DBG("param is NULL");
		return false;
	}

	if (param->count == 0) {
		LOG_DBG("Invalid param->count: %u", param->count);
		return false;
	}

	if (param->stream_params == NULL) {
		LOG_DBG("param->stream_params is NULL");
		return false;
	}

	if (param->count > CONFIG_BT_BAP_UNICAST_CLIENT_GROUP_CIS_COUNT) {
		LOG_DBG("param->count (%zu) is larger than "
			"CONFIG_BT_BAP_UNICAST_CLIENT_GROUP_CIS_COUNT (%d)",
			param->count, CONFIG_BT_BAP_UNICAST_CLIENT_GROUP_CIS_COUNT);
		return false;
	}

	for (size_t i = 0U; i < param->count; i++) {
		const struct bt_cap_unicast_audio_update_stream_param *stream_param =
			&param->stream_params[i];
		const struct bt_cap_stream *cap_stream = stream_param->stream;
		const struct bt_bap_stream *bap_stream;
		struct bt_conn *conn;

		if (cap_stream == NULL) {
			LOG_DBG("param->stream_params[%zu] is NULL", i);
			return false;
		}

		bap_stream = &cap_stream->bap_stream;
		conn = bap_stream->conn;
		if (conn == NULL) {
			LOG_DBG("param->stream_params[%zu].stream->bap_stream.conn is NULL", i);

			return false;
		}

		if (bap_stream->group == NULL) {
			LOG_DBG("param->stream_params[%zu] is not in a unicast group", i);
			return false;
		}

		/* Use the group of the first stream for comparison */
		if (unicast_group == NULL) {
			unicast_group = bap_stream->group;
		} else {
			if (bap_stream->group != unicast_group) {
				LOG_DBG("param->stream_params[%zu] is not in this group %p", i,
					unicast_group);
				return false;
			}
		}

		if (!can_update_metadata(bap_stream)) {
			LOG_DBG("param->stream_params[%zu].stream is not in right state to be "
				"updated",
				i);

			return false;
		}

		if (!cap_initiator_valid_metadata(stream_param->meta, stream_param->meta_len)) {
			LOG_DBG("param->stream_params[%zu] invalid metadata", i);

			return false;
		}

		for (size_t j = 0U; j < i; j++) {
			if (param->stream_params[j].stream == cap_stream) {
				LOG_DBG("param->stream_params[%zu] (%p) is "
					"duplicated by "
					"param->stream_params[%zu] (%p)",
					j, param->stream_params[j].stream, i, cap_stream);
				return false;
			}
		}
	}

	return true;
}

int bt_cap_initiator_unicast_audio_update(const struct bt_cap_unicast_audio_update_param *param)
{
	struct bt_cap_initiator_proc_param *proc_param;
	struct bt_cap_common_proc *active_proc;
	struct bt_bap_stream *bap_stream;
	bool metadata_is_set = true;
	const uint8_t *meta;
	size_t meta_len;
	int err;

	if (!valid_unicast_audio_update_param(param)) {
		return -EINVAL;
	}

	for (size_t i = 0U; i < param->count; i++) {
		const struct bt_cap_unicast_audio_update_stream_param *stream_param =
			&param->stream_params[i];
		const struct bt_cap_stream *cap_stream = stream_param->stream;

		if (!util_eq(cap_stream->bap_stream.codec_cfg->meta,
			     cap_stream->bap_stream.codec_cfg->meta_len, stream_param->meta,
			     stream_param->meta_len)) {

			metadata_is_set = false;
			break;
		}

		LOG_DBG("param->stream_params[%zu].meta is already set for stream %p", i,
			cap_stream);
	}

	if (metadata_is_set) {
		return -EALREADY;
	}

	active_proc = bt_cap_common_get_active_proc();

	if (bt_cap_common_test_and_set_proc_active()) {
		bt_cap_common_unlock_proc();

		LOG_DBG("A CAP procedure is already in progress");

		return -EBUSY;
	}

	for (size_t i = 0U; i < param->count; i++) {
		const struct bt_cap_unicast_audio_update_stream_param *stream_param =
			&param->stream_params[i];
		struct bt_cap_stream *cap_stream = stream_param->stream;

		/* Ensure that ops are registered before any procedures are started */
		bt_cap_stream_ops_register_bap(cap_stream);

		active_proc->proc_param.initiator[i].stream = cap_stream;
		active_proc->proc_param.initiator[i].meta_update.meta_len = stream_param->meta_len;
		memcpy(&active_proc->proc_param.initiator[i].meta_update.meta, stream_param->meta,
		       stream_param->meta_len);
	}

	bt_cap_common_set_proc(BT_CAP_COMMON_PROC_TYPE_UPDATE, param->count);
	bt_cap_common_set_subproc(BT_CAP_COMMON_SUBPROC_TYPE_META_UPDATE);

	proc_param = get_next_proc_param(active_proc);
	__ASSERT(proc_param != NULL, "proc is not done, but could not get next proc_param");

	bap_stream = &proc_param->stream->bap_stream;
	meta_len = proc_param->meta_update.meta_len;
	meta = proc_param->meta_update.meta;
	active_proc->proc_initiated_cnt++;
	proc_param->in_progress = true;

	err = bt_bap_stream_metadata(bap_stream, meta, meta_len);
	if (err != 0) {
		LOG_DBG("Failed to update metadata for stream %p: %d", proc_param->stream, err);

		bt_cap_common_clear_proc(active_proc);
	} else {
		bt_cap_common_unlock_proc();
	}

	return err;
}

int bt_cap_initiator_unicast_audio_cancel(void)
{
	struct bt_cap_common_proc *active_proc = bt_cap_common_get_active_proc();

	if (!bt_cap_common_proc_is_active() && !bt_cap_common_proc_is_aborted()) {
		bt_cap_common_unlock_proc();

		LOG_DBG("No CAP procedure is in progress");

		return -EALREADY;
	}

	if ((IS_ENABLED(CONFIG_BT_CAP_HANDOVER) && bt_cap_common_active_proc_is_handover()) ||
	    !bt_cap_common_active_proc_is_initiator()) {
		bt_cap_common_unlock_proc();

		LOG_DBG("No CAP initiator procedure is in progress");

		return -EOPNOTSUPP;
	}

	bt_cap_common_abort_proc(NULL, -ECANCELED);

	if (bt_cap_common_get_active_proc_mutex_lock_count(active_proc) == 1U) {
		/* Since this may be called in a CAP callback, check if we hold the only mutex lock,
		 * and if we do, then we complete it, else
		 * cap_initiator_unicast_subproc_complete_and_continue is responsible for handling
		 * that
		 */
		cap_initiator_unicast_audio_proc_complete(active_proc);
	} else {
		bt_cap_common_unlock_proc();
	}

	return 0;
}

void bt_cap_initiator_metadata_updated(struct bt_cap_stream *cap_stream)
{
	struct bt_cap_common_proc *active_proc = bt_cap_common_get_active_proc();

	if (!bt_cap_common_stream_in_active_proc(cap_stream)) {
		/* State change happened outside of a procedure; ignore */
		bt_cap_common_unlock_proc();

		return;
	}

	if (!bt_cap_common_subproc_is_type(BT_CAP_COMMON_SUBPROC_TYPE_META_UPDATE)) {
		/* Unexpected callback - Abort */
		LOG_DBG("Unexpected state change");

		bt_cap_common_abort_proc(cap_stream->bap_stream.conn, -EBADMSG);
	} else {
		update_proc_done_cnt(active_proc);

		LOG_DBG("Stream %p QoS metadata updated (%zu/%zu streams done)", cap_stream,
			active_proc->proc_done_cnt, active_proc->proc_cnt);
	}

	if (bt_cap_common_proc_is_aborted()) {
		if (bt_cap_common_proc_all_handled()) {
			cap_initiator_unicast_audio_proc_complete(active_proc);
		} else {
			bt_cap_common_unlock_proc();
		}

		return;
	}

	if (!bt_cap_common_proc_is_done()) {
		const size_t proc_done_cnt = active_proc->proc_done_cnt;
		struct bt_cap_initiator_proc_param *proc_param;
		struct bt_cap_stream *next_cap_stream;
		struct bt_bap_stream *bap_stream;
		const uint8_t *meta;
		size_t meta_len;
		int err;

		proc_param = &active_proc->proc_param.initiator[proc_done_cnt];
		meta_len = proc_param->meta_update.meta_len;
		meta = proc_param->meta_update.meta;
		next_cap_stream = proc_param->stream;
		bap_stream = &next_cap_stream->bap_stream;
		active_proc->proc_initiated_cnt++;
		proc_param->in_progress = true;

		err = bt_bap_stream_metadata(bap_stream, meta, meta_len);
		if (err != 0) {
			LOG_DBG("Failed to update metadata for stream %p: %d", next_cap_stream,
				err);

			bt_cap_common_abort_proc(bap_stream->conn, err);
			cap_initiator_unicast_audio_proc_complete(active_proc);
		} else {
			bt_cap_common_unlock_proc();
		}
	} else {
		cap_initiator_unicast_audio_proc_complete(active_proc);
	}
}

static bool can_release_stream(const struct bt_bap_stream *bap_stream)
{
	enum bt_bap_ep_state state;

	if (bap_stream->conn == NULL) {
		return false;
	}

	state = bt_cap_initiator_stream_get_state(bap_stream);

	/* We cannot release idle endpoints. */
	return state != BT_BAP_EP_STATE_IDLE;
}

static bool can_disable_stream(const struct bt_bap_stream *bap_stream)
{
	enum bt_bap_ep_state state;

	if (bap_stream->conn == NULL) {
		return false;
	}

	state = bt_cap_initiator_stream_get_state(bap_stream);

	return state == BT_BAP_EP_STATE_STREAMING || state == BT_BAP_EP_STATE_ENABLING;
}

static bool can_stop_stream(const struct bt_bap_stream *bap_stream)
{
	enum bt_iso_state iso_state;

	if (bap_stream->conn == NULL) {
		return false;
	}

	if (stream_is_dir(bap_stream, BT_AUDIO_DIR_SINK)) {
		return false;
	}

	iso_state = bap_stream_get_iso_state(bap_stream);
	if (iso_state != BT_ISO_STATE_CONNECTED && iso_state != BT_ISO_STATE_CONNECTING) {
		return false;
	}

	return bt_cap_initiator_stream_is_in_state(bap_stream, BT_BAP_EP_STATE_DISABLING);
}

bool bt_cap_initiator_valid_unicast_audio_stop_param(
	const struct bt_cap_unicast_audio_stop_param *param)
{
	struct bt_bap_unicast_group *unicast_group = NULL;

	if (param == NULL) {
		LOG_DBG("param is NULL");
		return false;
	}

	if (param->count == 0) {
		LOG_DBG("Invalid param->count: %u", param->count);
		return false;
	}

	if (param->streams == NULL) {
		LOG_DBG("param->streams is NULL");
		return false;
	}

	if (param->count > CONFIG_BT_BAP_UNICAST_CLIENT_GROUP_CIS_COUNT) {
		LOG_DBG("param->count (%zu) is larger than "
			"CONFIG_BT_BAP_UNICAST_CLIENT_GROUP_CIS_COUNT (%d)",
			param->count, CONFIG_BT_BAP_UNICAST_CLIENT_GROUP_CIS_COUNT);
		return false;
	}

	for (size_t i = 0U; i < param->count; i++) {
		const struct bt_cap_stream *cap_stream = param->streams[i];
		const struct bt_bap_stream *bap_stream;
		struct bt_conn *conn;

		if (cap_stream == NULL) {
			LOG_DBG("param->streams[%zu] is NULL", i);
			return false;
		}

		bap_stream = &cap_stream->bap_stream;
		conn = bap_stream->conn;
		if (conn == NULL) {
			LOG_DBG("param->streams[%zu]->bap_stream.conn is NULL", i);

			return false;
		}

		if (param->type == BT_CAP_SET_TYPE_CSIP) {
			struct bt_cap_common_client *client = bt_cap_common_get_client_by_acl(conn);

			if (client->csis_inst == NULL) {
				LOG_DBG("param->streams[%zu]->bap_stream.conn not part of a "
					"coordinated set",
					i);

				return false;
			}
		}

		if (bap_stream->group == NULL) {
			LOG_DBG("param->streams[%zu] is not in a unicast group", i);
			return false;
		}

		/* Use the group of the first stream for comparison */
		if (unicast_group == NULL) {
			unicast_group = bap_stream->group;
		} else {
			if (bap_stream->group != unicast_group) {
				LOG_DBG("param->streams[%zu] is not in this group %p", i,
					unicast_group);
				return false;
			}
		}

		for (size_t j = 0U; j < i; j++) {
			if (param->streams[j] == cap_stream) {
				LOG_DBG("param->stream_params[%zu] (%p) is "
					"duplicated by "
					"param->stream_params[%zu] (%p)",
					j, param->streams[j], i, cap_stream);
				return false;
			}
		}
	}

	return true;
}

int cap_initiator_unicast_audio_stop(struct bt_cap_common_proc *active_proc,
				     const struct bt_cap_unicast_audio_stop_param *param)
{
	bool can_release = false;
	bool can_disable = false;
	bool can_stop = false;
	int err;

	for (size_t i = 0U; i < param->count; i++) {
		struct bt_cap_stream *cap_stream = param->streams[i];
		struct bt_bap_stream *bap_stream = &cap_stream->bap_stream;

		/* Ensure that ops are registered before any procedures are started */
		bt_cap_stream_ops_register_bap(cap_stream);

		active_proc->proc_param.initiator[i].stream = cap_stream;
		active_proc->proc_param.initiator[i].stop.release = param->release;
		active_proc->proc_param.initiator[i].stop.completed = false;

		if (!can_disable && can_disable_stream(bap_stream)) {
			can_disable = true;
		}

		if (!can_stop && can_stop_stream(bap_stream)) {
			can_stop = true;
		}

		if (!can_release && param->release && can_release_stream(bap_stream)) {
			can_release = true;
		}
	}

	if (!can_disable && !can_stop && !can_release) {
		LOG_DBG("Cannot %s any streams", !can_disable ? "disable"
						 : !can_stop  ? "stop"
							      : "release");

		return -EALREADY;
	}

	bt_cap_common_set_proc(BT_CAP_COMMON_PROC_TYPE_STOP, param->count);
	/** TODO: If this is a CSIP set, then the order of the procedures may
	 * not match the order in the parameters, and the CSIP ordered access
	 * procedure should be used.
	 */

	if (can_disable) {
		struct bt_cap_initiator_proc_param *proc_param;
		struct bt_bap_stream *bap_stream;

		bt_cap_common_set_subproc(BT_CAP_COMMON_SUBPROC_TYPE_DISABLE);

		proc_param = get_next_proc_param(active_proc);
		__ASSERT(proc_param != NULL,
			 "proc is not started, but could not get next proc_param");
		bap_stream = &proc_param->stream->bap_stream;
		active_proc->proc_initiated_cnt++;
		proc_param->in_progress = true;
		active_proc->subproc_initiated = true;

		err = bt_bap_stream_disable(bap_stream);
		if (err != 0) {
			LOG_DBG("Failed to disable bap_stream %p: %d", proc_param->stream, err);
		}
	} else if (can_stop) {
		struct bt_cap_initiator_proc_param *proc_param;
		struct bt_bap_stream *bap_stream;

		bt_cap_common_set_subproc(BT_CAP_COMMON_SUBPROC_TYPE_STOP);

		proc_param = get_next_proc_param(active_proc);
		__ASSERT(proc_param != NULL,
			 "proc is not started, but could not get next proc_param");
		bap_stream = &proc_param->stream->bap_stream;
		active_proc->proc_initiated_cnt++;
		proc_param->in_progress = true;
		active_proc->subproc_initiated = true;

		err = bt_bap_stream_stop(bap_stream);
		if (err != 0) {
			LOG_DBG("Failed to stop bap_stream %p: %d", proc_param->stream, err);
		}
	} else {
		struct bt_cap_initiator_proc_param *proc_param;
		struct bt_bap_stream *bap_stream;

		bt_cap_common_set_subproc(BT_CAP_COMMON_SUBPROC_TYPE_RELEASE);

		proc_param = get_next_proc_param(active_proc);
		__ASSERT(proc_param != NULL,
			 "proc is not started, but could not get next proc_param");
		bap_stream = &proc_param->stream->bap_stream;
		active_proc->proc_initiated_cnt++;
		proc_param->in_progress = true;
		active_proc->subproc_initiated = true;

		err = bt_bap_stream_release(bap_stream);
		if (err != 0) {
			LOG_DBG("Failed to release bap_stream %p: %d", proc_param->stream, err);
		}
	}

	return err;
}

int bt_cap_initiator_unicast_audio_stop(const struct bt_cap_unicast_audio_stop_param *param)
{
	struct bt_cap_common_proc *active_proc;
	int err;

	if (!bt_cap_initiator_valid_unicast_audio_stop_param(param)) {
		return -EINVAL;
	}

	active_proc = bt_cap_common_get_active_proc();

	if (bt_cap_common_test_and_set_proc_active()) {
		bt_cap_common_unlock_proc();

		LOG_DBG("A CAP procedure is already in progress");

		return -EBUSY;
	}

	err = cap_initiator_unicast_audio_stop(active_proc, param);
	if (err != 0) {
		bt_cap_common_clear_proc(active_proc);
	} else {
		bt_cap_common_unlock_proc();
	}

	return err;
}

void bt_cap_initiator_disabled(struct bt_cap_stream *cap_stream)
{
	struct bt_cap_common_proc *active_proc = bt_cap_common_get_active_proc();

	if (!bt_cap_common_stream_in_active_proc(cap_stream)) {
		/* State change happened outside of a procedure; ignore */
		bt_cap_common_unlock_proc();

		return;
	}

	if (!bt_cap_common_subproc_is_type(BT_CAP_COMMON_SUBPROC_TYPE_DISABLE)) {
		/* Unexpected callback - Abort */
		LOG_DBG("Unexpected state change");

		bt_cap_common_abort_proc(cap_stream->bap_stream.conn, -EBADMSG);
	} else {
		update_proc_done_cnt(active_proc);

		LOG_DBG("Stream %p disabled (%zu/%zu streams done)", cap_stream,
			active_proc->proc_done_cnt, active_proc->proc_cnt);
	}

	if (bt_cap_common_proc_is_aborted()) {
		if (bt_cap_common_proc_all_handled()) {
			cap_initiator_unicast_audio_proc_complete(active_proc);
		} else {
			bt_cap_common_unlock_proc();
		}

		return;
	}

	if (!bt_cap_common_proc_is_done()) {
		struct bt_cap_initiator_proc_param *proc_param;
		struct bt_cap_stream *next_cap_stream;
		struct bt_bap_stream *next_bap_stream;
		int err;

		proc_param = get_next_proc_param(active_proc);
		__ASSERT(proc_param != NULL, "proc is not done, but could not get next proc_param");
		next_cap_stream = proc_param->stream;
		next_bap_stream = &next_cap_stream->bap_stream;
		active_proc->proc_initiated_cnt++;
		proc_param->in_progress = true;
		active_proc->subproc_initiated = true;

		err = bt_bap_stream_disable(next_bap_stream);
		if (err != 0) {
			LOG_DBG("Failed to disable stream %p: %d", next_cap_stream, err);

			bt_cap_common_abort_proc(next_bap_stream->conn, err);
			cap_initiator_unicast_audio_proc_complete(active_proc);

			return;
		}
	} else {
		struct bt_cap_initiator_proc_param *proc_param;
		struct bt_cap_stream *next_cap_stream;
		struct bt_bap_stream *next_bap_stream;
		int err;

		if (!cap_initiator_unicast_subproc_complete_and_continue(active_proc)) {
			cap_initiator_unicast_audio_proc_complete(active_proc);

			return;
		}

		bt_cap_common_set_subproc(BT_CAP_COMMON_SUBPROC_TYPE_STOP);

		proc_param = get_next_proc_param(active_proc);
		if (proc_param == NULL) {
			/* If proc_param is NULL then this step is a no-op.
			 * May happen if we have sink streams only, mark subproc_initiated to treat
			 * this similar to sources.
			 * BAP will call ops->stopped for the sink stream after this
			 */
			active_proc->subproc_initiated = true;

			bt_cap_common_unlock_proc();

			return;
		}

		next_cap_stream = proc_param->stream;
		next_bap_stream = &next_cap_stream->bap_stream;
		active_proc->proc_initiated_cnt++;
		proc_param->in_progress = true;
		active_proc->subproc_initiated = true;

		err = bt_bap_stream_stop(next_bap_stream);
		if (err != 0) {
			LOG_DBG("Failed to stop stream %p: %d", next_cap_stream, err);

			bt_cap_common_abort_proc(next_bap_stream->conn, err);
			cap_initiator_unicast_audio_proc_complete(active_proc);

			return;
		} else {
			/* else wait for server notification*/
		}
	}

	bt_cap_common_unlock_proc();
}

void bt_cap_initiator_stopped(struct bt_cap_stream *cap_stream)
{
	struct bt_cap_common_proc *active_proc = bt_cap_common_get_active_proc();

	if (!bt_cap_common_stream_in_active_proc(cap_stream)) {
		/* State change happened outside of a procedure; ignore */
		bt_cap_common_unlock_proc();

		return;
	}

	if (!bt_cap_common_proc_is_type(BT_CAP_COMMON_PROC_TYPE_STOP)) {
		/* Unexpected callback - Abort */
		LOG_DBG("Unexpected state change");

		bt_cap_common_abort_proc(cap_stream->bap_stream.conn, -EBADMSG);
	} else {
		if (bt_cap_common_subproc_is_type(BT_CAP_COMMON_SUBPROC_TYPE_STOP)) {
			update_proc_done_cnt(active_proc);

			LOG_DBG("Stream %p stopped (%zu/%zu streams done)", cap_stream,
				active_proc->proc_done_cnt, active_proc->proc_cnt);
		} else {
			/* We are still doing disable - Wait for those to be done, as stopped may
			 * also be called when we are disabling sink ASEs
			 */
			bt_cap_common_unlock_proc();

			return;
		}
	}

	if (bt_cap_common_proc_is_aborted()) {
		if (bt_cap_common_proc_all_handled()) {
			cap_initiator_unicast_audio_proc_complete(active_proc);
		} else {
			bt_cap_common_unlock_proc();
		}

		return;
	}

	if (!bt_cap_common_proc_is_done()) {
		struct bt_cap_initiator_proc_param *proc_param;
		struct bt_cap_stream *next_cap_stream;
		struct bt_bap_stream *next_bap_stream;
		int err;

		proc_param = get_next_proc_param(active_proc);
		if (proc_param == NULL) {
			/* If proc_param is NULL then this step is a no-op.
			 * May happen if we have sink streams only, mark subproc_initiated to treat
			 * this similar to sources.
			 * BAP will call ops->qos_configured for the sink stream after this
			 */
			active_proc->subproc_initiated = true;

			bt_cap_common_unlock_proc();

			return;
		}

		next_cap_stream = proc_param->stream;
		next_bap_stream = &next_cap_stream->bap_stream;

		active_proc->proc_initiated_cnt++;
		proc_param->in_progress = true;
		active_proc->subproc_initiated = true;

		err = bt_bap_stream_stop(next_bap_stream);
		if (err != 0) {
			LOG_DBG("Failed to stop stream %p: %d", next_cap_stream, err);

			bt_cap_common_abort_proc(next_bap_stream->conn, err);
			cap_initiator_unicast_audio_proc_complete(active_proc);

			return;
		} /* else wait for server notification*/
	} else {
		/* We are done stopping streams now - We mark the next subproc. If
		 * get_next_proc_param returns a NULL value it means that we are complete done. If
		 * it returns a non-NULL value, it means that we need to start releasing streams.
		 * However, since the QoS Configured state is better suited to trigger this, we
		 * simply wait until bt_cap_initiator_qos_configured is called.
		 */
		struct bt_cap_initiator_proc_param *proc_param;

		if (!cap_initiator_unicast_subproc_complete_and_continue(active_proc)) {
			cap_initiator_unicast_audio_proc_complete(active_proc);

			return;
		}

		bt_cap_common_set_subproc(BT_CAP_COMMON_SUBPROC_TYPE_RELEASE);

		proc_param = get_next_proc_param(active_proc);
		if (proc_param == NULL) {
			/* If proc_param is NULL then this step is a no-op and we can finish the
			 * procedure
			 */
			cap_initiator_unicast_audio_proc_complete(active_proc);

			return;
		} /* wait for bt_cap_initiator_qos_configured */
	}

	bt_cap_common_unlock_proc();
}

void bt_cap_initiator_released(struct bt_cap_stream *cap_stream)
{
	struct bt_cap_common_proc *active_proc = bt_cap_common_get_active_proc();

	if (!bt_cap_common_stream_in_active_proc(cap_stream)) {
		/* State change happened outside of a procedure; ignore */
		bt_cap_common_unlock_proc();

		return;
	}

	if (!bt_cap_common_subproc_is_type(BT_CAP_COMMON_SUBPROC_TYPE_RELEASE)) {
		/* Unexpected callback - Abort */
		LOG_DBG("Unexpected state change");

		bt_cap_common_abort_proc(cap_stream->bap_stream.conn, -EBADMSG);
	} else {
		/* Mark released as completed */
		for (size_t i = 0U; i < active_proc->proc_cnt; i++) {
			if (active_proc->proc_param.initiator[i].stream == cap_stream) {
				active_proc->proc_param.initiator[i].stop.completed = true;
				break;
			}
		}

		update_proc_done_cnt(active_proc);

		LOG_DBG("Stream %p released (%zu/%zu streams done)", cap_stream,
			active_proc->proc_done_cnt, active_proc->proc_cnt);
	}

	if (bt_cap_common_proc_is_aborted()) {
		if (bt_cap_common_proc_all_handled()) {
			cap_initiator_unicast_audio_proc_complete(active_proc);
		} else {
			bt_cap_common_unlock_proc();
		}

		return;
	}

	if (!bt_cap_common_proc_is_done()) {
		struct bt_cap_initiator_proc_param *proc_param;
		struct bt_cap_stream *next_cap_stream;
		struct bt_bap_stream *next_bap_stream;
		int err;

		proc_param = get_next_proc_param(active_proc);
		__ASSERT(proc_param != NULL, "proc is not done, but could not get next proc_param");
		next_cap_stream = proc_param->stream;
		next_bap_stream = &next_cap_stream->bap_stream;
		active_proc->proc_initiated_cnt++;
		proc_param->in_progress = true;
		active_proc->subproc_initiated = true;

		err = bt_bap_stream_release(next_bap_stream);
		if (err != 0) {
			LOG_DBG("Failed to release stream %p: %d", next_cap_stream, err);

			bt_cap_common_abort_proc(next_bap_stream->conn, err);
			cap_initiator_unicast_audio_proc_complete(active_proc);
		} else {
			bt_cap_common_unlock_proc();
		}
	} else {

		(void)cap_initiator_unicast_subproc_complete_and_continue(active_proc);
		cap_initiator_unicast_audio_proc_complete(active_proc);
	}
}

#endif /* CONFIG_BT_BAP_UNICAST_CLIENT */
