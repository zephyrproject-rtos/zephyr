/** @file
 * @brief Advance Audio Distribution Profile.
 */

/*
 * Copyright (c) 2015-2016 Intel Corporation
 * Copyright 2021,2024-2025 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/kernel.h>
#include <string.h>
#include <errno.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>
#include <zephyr/sys/printk.h>

#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/l2cap.h>
#include <zephyr/bluetooth/classic/avdtp.h>
#include <zephyr/bluetooth/classic/a2dp_codec_sbc.h>
#include <zephyr/bluetooth/classic/a2dp.h>

#include <common/assert.h>

#define A2DP_SBC_PAYLOAD_TYPE (0x60U)

#define A2DP_AVDTP(_avdtp) CONTAINER_OF(_avdtp, struct bt_a2dp, session)
#define DISCOVER_REQ(_req) CONTAINER_OF(_req, struct bt_avdtp_discover_params, req)
#define DISCOVER_PARAM(_discover_param)                                                            \
	CONTAINER_OF(_discover_param, struct bt_a2dp, discover_param)
#define GET_CAP_REQ(_req) CONTAINER_OF(_req, struct bt_avdtp_get_capabilities_params, req)
#define GET_CAP_PARAM(_get_cap_param)                                                              \
	CONTAINER_OF(_get_cap_param, struct bt_a2dp, get_capabilities_param)
#define SET_CONF_REQ(_req) CONTAINER_OF(_req, struct bt_avdtp_set_configuration_params, req)
#define SET_CONF_PARAM(_set_conf_param)                                                            \
	CONTAINER_OF(_set_conf_param, struct bt_a2dp, set_config_param)
#define CTRL_REQ(_req)          CONTAINER_OF(_req, struct bt_avdtp_ctrl_params, req)
#define CTRL_PARAM(_ctrl_param) CONTAINER_OF(_ctrl_param, struct bt_a2dp, ctrl_param)
#define DELAY_REPORT_REQ(_req)  CONTAINER_OF(_req, struct bt_avdtp_delay_report_params, req)

#include <host/hci_core.h>
#include <host/conn_internal.h>
#include <host/l2cap_internal.h>
#include "avdtp_internal.h"

#define LOG_LEVEL CONFIG_BT_A2DP_LOG_LEVEL
#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(bt_a2dp);

#define A2DP_NO_SPACE (-1)

enum bt_a2dp_internal_state {
	INTERNAL_STATE_IDLE = 0,
	INTERNAL_STATE_AVDTP_CONNECTED,
};

struct bt_a2dp {
	struct bt_avdtp session;
	struct bt_avdtp_discover_params discover_param;
	struct bt_a2dp_discover_param *discover_cb_param;
	struct bt_avdtp_get_capabilities_params get_capabilities_param;
	struct bt_avdtp_set_configuration_params set_config_param;
	struct bt_avdtp_ctrl_params ctrl_param;
	struct bt_avdtp_delay_report_params delay_report_param;
	uint8_t get_cap_index;
	enum bt_a2dp_internal_state a2dp_state;
	uint8_t peer_seps_count;
	/* Includes A2DP error cleanup after an AVDTP submission returns. */
	unsigned int active_calls;
	bool initializing;
};

static struct bt_a2dp_cb *a2dp_cb;
/* Connections */
static struct bt_a2dp connection[CONFIG_BT_MAX_CONN];
static K_MUTEX_DEFINE(a2dp_lock);

static int bt_a2dp_get_sep_caps(struct bt_a2dp *a2dp);

static int a2dp_call_get(struct bt_a2dp *a2dp)
{
	int err = 0;

	k_mutex_lock(&a2dp_lock, K_FOREVER);
	if (a2dp->initializing || a2dp->session.br_chan.chan.conn == NULL) {
		err = -ENOTCONN;
	} else {
		a2dp->active_calls++;
	}
	k_mutex_unlock(&a2dp_lock);

	return err;
}

static void a2dp_call_put(struct bt_a2dp *a2dp)
{
	k_mutex_lock(&a2dp_lock, K_FOREVER);
	__ASSERT_NO_MSG(a2dp->active_calls != 0);
	a2dp->active_calls--;
	k_mutex_unlock(&a2dp_lock);
}

static void a2dp_init_complete_locked(struct bt_a2dp *a2dp)
{
	if (a2dp->initializing) {
		__ASSERT_NO_MSG(a2dp->active_calls != 0);
		a2dp->active_calls--;
		a2dp->initializing = false;
	}
}

static struct bt_a2dp *a2dp_get_connection(struct bt_conn *conn, bool incoming)
{
	struct bt_a2dp *a2dp;
	size_t index;

	index = (size_t)bt_conn_index(conn);
	__ASSERT(index < ARRAY_SIZE(connection), "Conn index is out of bounds");

	a2dp = &connection[index];

	k_mutex_lock(&a2dp_lock, K_FOREVER);
	if (a2dp->initializing) {
		k_mutex_unlock(&a2dp_lock);
		return NULL;
	}

	if (a2dp->session.br_chan.chan.conn == NULL) {
		/* The session release work submitted when the previous
		 * connection was disconnected may still be pending. Wiping
		 * a queued work item would corrupt the work queue, so
		 * reject the object reuse until the work has completed.
		 */
		if (a2dp->active_calls != 0 || k_work_busy_get(&a2dp->session._release_work) != 0) {
			k_mutex_unlock(&a2dp_lock);
			return NULL;
		}

		/* Clean the memory area before returning */
		(void)memset(a2dp, 0, sizeof(struct bt_a2dp));
		a2dp->initializing = true;
		/* Released by the signalling connected/disconnected callback. */
		a2dp->active_calls++;
	} else if (incoming && a2dp->session.current_sep == NULL) {
		k_mutex_unlock(&a2dp_lock);
		return NULL;
	}
	if (!incoming) {
		/* The connect call may outlive either signalling callback. */
		a2dp->active_calls++;
	}
	k_mutex_unlock(&a2dp_lock);

	return a2dp;
}

/* The AVDTP L2CAP signal channel established */
static void a2dp_connected(struct bt_avdtp *session)
{
	struct bt_a2dp *a2dp = A2DP_AVDTP(session);

	k_mutex_lock(&a2dp_lock, K_FOREVER);
	a2dp_init_complete_locked(a2dp);
	a2dp->a2dp_state = INTERNAL_STATE_AVDTP_CONNECTED;
	k_mutex_unlock(&a2dp_lock);

	/* notify a2dp app the connection. */
	if ((a2dp_cb != NULL) && (a2dp_cb->connected != NULL)) {
		a2dp_cb->connected(a2dp, 0);
	}
}

/* The AVDTP L2CAP signal channel released */
static void a2dp_disconnected(struct bt_avdtp *session)
{
	struct bt_a2dp *a2dp = A2DP_AVDTP(session);

	/* notify a2dp app the disconnection. */
	if ((a2dp_cb != NULL) && (a2dp_cb->disconnected != NULL)) {
		a2dp_cb->disconnected(a2dp);
	}

	k_mutex_lock(&a2dp_lock, K_FOREVER);
	a2dp_init_complete_locked(a2dp);
	k_mutex_unlock(&a2dp_lock);
}

/* avdtp alloc buf from upper layer */
static struct net_buf *a2dp_alloc_buf(struct bt_avdtp *session)
{
	return NULL;
}

static int a2dp_discovery_ind(struct bt_avdtp *session, uint8_t *errcode)
{
	*errcode = 0;
	return 0;
}

static int a2dp_get_capabilities_ind(struct bt_avdtp *session, struct bt_avdtp_sep *sep,
				     struct net_buf *rsp_buf, bool get_all_caps, uint8_t *errcode)
{
	/* The Reporting, Recovery, Content Protection, Header Compression and Multiplexing
	 * are not supported.
	 */
	struct bt_a2dp_ep *ep;
	struct bt_avdtp_generic_service_cap *cap;
	struct bt_avdtp_media_codec_capabilities *media_cap;

	__ASSERT(sep, "Invalid sep");
	*errcode = 0;

	if (net_buf_tailroom(rsp_buf) < sizeof(*cap)) {
		goto set_err_and_return;
	}

	/* Service Category: Media Transport */
	cap = net_buf_add(rsp_buf, sizeof(*cap));

	cap->service_category = BT_AVDTP_SERVICE_MEDIA_TRANSPORT;
	cap->losc = 0;

	ep = CONTAINER_OF(sep, struct bt_a2dp_ep, sep);

	if (net_buf_tailroom(rsp_buf) < ep->codec_cap->len + sizeof(*cap) + sizeof(*media_cap)) {
		goto set_err_and_return;
	}

	/* Service Category: Media Codec */
	cap = net_buf_add(rsp_buf, sizeof(*cap));
	cap->service_category = BT_AVDTP_SERVICE_MEDIA_CODEC;
	cap->losc = ep->codec_cap->len + sizeof(*media_cap);

	media_cap = net_buf_add(rsp_buf, sizeof(*media_cap));
	media_cap->media_type = AVDTP_SEP_MEDIA_TYPE_PREP(sep->sep_info.media_type);
	media_cap->media_code_type = ep->codec_type;
	/* Codec Info Element */
	net_buf_add_mem(rsp_buf, &ep->codec_cap->codec_ie[0], ep->codec_cap->len);

	if (get_all_caps && ep->delay_report) {
		if (net_buf_tailroom(rsp_buf) < sizeof(*cap)) {
			goto set_err_and_return;
		}

		/* Service Category: Delay Report */
		cap = net_buf_add(rsp_buf, sizeof(*cap));

		cap->service_category = BT_AVDTP_SERVICE_DELAY_REPORTING;
		cap->losc = 0;
	}

	return 0;

set_err_and_return:
	*errcode = BT_AVDTP_INVALID_CAPABILITIES;
	return -ENOMEM;
}

#define IS_BIT_DUPLICATED(val) (((val) & ((val)-1)) != 0)
#define BT_A2DP_SBC_SAMP_FREQ_INVALID(val)                                                         \
	((BT_A2DP_SBC_SAMP_FREQ(val) == 0) || (IS_BIT_DUPLICATED(BT_A2DP_SBC_SAMP_FREQ(val))))
#define BT_A2DP_SBC_CHAN_MODE_INVALID(val)                                                         \
	((BT_A2DP_SBC_CHAN_MODE(val) == 0) || (IS_BIT_DUPLICATED(BT_A2DP_SBC_CHAN_MODE(val))))
#define BT_A2DP_SBC_BLK_LEN_INVALID(val)                                                           \
	((BT_A2DP_SBC_BLK_LEN(val) == 0) || (IS_BIT_DUPLICATED(BT_A2DP_SBC_BLK_LEN(val))))
#define BT_A2DP_SBC_SUB_BAND_INVALID(val)                                                          \
	((BT_A2DP_SBC_SUB_BAND(val) == 0) || (IS_BIT_DUPLICATED(BT_A2DP_SBC_SUB_BAND(val))))
#define BT_A2DP_SBC_ALLOC_MTHD_INVALID(val)                                                        \
	((BT_A2DP_SBC_ALLOC_MTHD(val) == 0) || (IS_BIT_DUPLICATED(BT_A2DP_SBC_ALLOC_MTHD(val))))
#define BT_A2DP_SBC_MIN_BITPOOL_VALUE_INVALID(val)                                                 \
	(val->min_bitpool < BT_A2DP_SBC_MIN_BITPOOL_VALUE ||                                       \
	 val->min_bitpool > BT_A2DP_SBC_MAX_BITPOOL_VALUE)
#define BT_A2DP_SBC_MAX_BITPOOL_VALUE_INVALID(val)                                                 \
	(val->max_bitpool < BT_A2DP_SBC_MIN_BITPOOL_VALUE ||                                       \
	 val->max_bitpool > BT_A2DP_SBC_MAX_BITPOOL_VALUE)

#define BT_A2DP_SBC_SAMP_FREQ_NOT_SUPPORT(set, cap)                                                \
	((BT_A2DP_SBC_SAMP_FREQ(set) & BT_A2DP_SBC_SAMP_FREQ(cap)) == 0)
#define BT_A2DP_SBC_CHAN_MODE_NOT_SUPPORT(set, cap)                                                \
	((BT_A2DP_SBC_CHAN_MODE(set) & BT_A2DP_SBC_CHAN_MODE(cap)) == 0)
#define BT_A2DP_SBC_SUB_BAND_NOT_SUPPORT(set, cap)                                                 \
	((BT_A2DP_SBC_SUB_BAND(set) & BT_A2DP_SBC_SUB_BAND(cap)) == 0)
#define BT_A2DP_SBC_ALLOC_MTHD_NOT_SUPPORT(set, cap)                                               \
	((BT_A2DP_SBC_ALLOC_MTHD(set) & BT_A2DP_SBC_ALLOC_MTHD(cap)) == 0)
#define BT_A2DP_SBC_MIN_BITPOOL_VALUE_NOT_SUPPORT(set, cap) (set->min_bitpool < cap->min_bitpool)
#define BT_A2DP_SBC_MAX_BITPOOL_VALUE_NOT_SUPPORT(set, cap) (set->max_bitpool > cap->max_bitpool)

static uint8_t a2dp_sbc_check_config_param(struct bt_a2dp_codec_sbc_params *set,
				       struct bt_a2dp_codec_sbc_params *cap)
{
	if (BT_A2DP_SBC_SAMP_FREQ_INVALID(set)) {
		return BT_A2DP_INVALID_SAMPLING_FREQUENCY;
	}

	if (BT_A2DP_SBC_SAMP_FREQ_NOT_SUPPORT(set, cap)) {
		return BT_A2DP_NOT_SUPPORTED_SAMPLING_FREQUENCY;
	}

	if (BT_A2DP_SBC_CHAN_MODE_INVALID(set)) {
		return BT_A2DP_INVALID_CHANNEL_MODE;
	}

	if (BT_A2DP_SBC_CHAN_MODE_NOT_SUPPORT(set, cap)) {
		return BT_A2DP_NOT_SUPPORTED_CHANNEL_MODE;
	}

	if (BT_A2DP_SBC_BLK_LEN_INVALID(set)) {
		return BT_A2DP_INVALID_BLOCK_LENGTH;
	}

	if (BT_A2DP_SBC_SUB_BAND_INVALID(set)) {
		return BT_A2DP_INVALID_SUBBANDS;
	}

	if (BT_A2DP_SBC_SUB_BAND_NOT_SUPPORT(set, cap)) {
		return BT_A2DP_NOT_SUPPORTED_SUBBANDS;
	}

	if (BT_A2DP_SBC_ALLOC_MTHD_INVALID(set)) {
		return BT_A2DP_INVALID_ALLOCATION_METHOD;
	}

	if (BT_A2DP_SBC_ALLOC_MTHD_NOT_SUPPORT(set, cap)) {
		return BT_A2DP_NOT_SUPPORTED_ALLOCATION_METHOD;
	}

	if (BT_A2DP_SBC_MIN_BITPOOL_VALUE_INVALID(set)) {
		return BT_A2DP_INVALID_MINIMUM_BITPOOL_VALUE;
	}

	if (BT_A2DP_SBC_MIN_BITPOOL_VALUE_NOT_SUPPORT(set, cap)) {
		return BT_A2DP_NOT_SUPPORTED_MINIMUM_BITPOOL_VALUE;
	}

	if (BT_A2DP_SBC_MAX_BITPOOL_VALUE_INVALID(set)) {
		return BT_A2DP_INVALID_MAXIMUM_BITPOOL_VALUE;
	}

	if (BT_A2DP_SBC_MAX_BITPOOL_VALUE_NOT_SUPPORT(set, cap)) {
		return BT_A2DP_NOT_SUPPORTED_MAXIMUM_BITPOOL_VALUE;
	}

	return 0;
}

static uint8_t a2dp_check_codec_type(struct bt_a2dp_ep *local_ep, uint8_t codec_type)
{
	if (codec_type != BT_A2DP_SBC && codec_type != BT_A2DP_MPEG1 &&
	    codec_type != BT_A2DP_MPEG2 && codec_type != BT_A2DP_MPEGD &&
	    codec_type != BT_A2DP_ATRAC && codec_type != BT_A2DP_VENDOR) {
		return BT_A2DP_INVALID_CODEC_TYPE;
	}

	if (codec_type != local_ep->codec_type) {
		return BT_A2DP_NOT_SUPPORTED_CODEC_TYPE;
	}

	return 0;
}

static int a2dp_process_config_ind(struct bt_avdtp *session, struct bt_avdtp_sep *sep,
				   uint8_t int_seid, struct net_buf *buf, uint8_t *errcode,
				   bool reconfig)
{
	struct bt_a2dp *a2dp = A2DP_AVDTP(session);
	struct bt_a2dp_ep *ep;
	struct bt_a2dp_stream *stream = NULL;
	struct bt_a2dp_stream_ops *ops;
	uint8_t codec_type;
	uint8_t *codec_info_element;
	uint16_t codec_info_element_len;
	struct bt_a2dp_codec_cfg cfg;
	struct bt_a2dp_codec_ie codec_config;
	uint8_t rsp_err_code;
	int err;
	bool delay_report;

	*errcode = 0;

	__ASSERT(sep, "Invalid sep");

	ep = CONTAINER_OF(sep, struct bt_a2dp_ep, sep);

	/* parse the configuration */
	err = bt_avdtp_parse_capability_codec(buf, &codec_type, &codec_info_element,
					      &codec_info_element_len, &delay_report);
	if (err) {
		*errcode = BT_AVDTP_BAD_ACP_SEID;
		return -EINVAL;
	}

	*errcode = a2dp_check_codec_type(ep, codec_type);
	if (*errcode != 0) {
		return -EINVAL;
	}

	if (codec_info_element_len > CONFIG_BT_A2DP_CODEC_MAX_IE_LEN) {
		LOG_WRN("Received IE exceeds the max supported length (%u > %u)",
			codec_info_element_len, CONFIG_BT_A2DP_CODEC_MAX_IE_LEN);
		*errcode = BT_AVDTP_UNSUPPORTED_CONFIGURATION;
		return -EINVAL;
	}

	if (codec_type == BT_A2DP_SBC) {
		struct bt_a2dp_codec_sbc_params *sbc_set;
		struct bt_a2dp_codec_sbc_params *sbc;

		if (codec_info_element_len != sizeof(*sbc)) {
			*errcode = BT_AVDTP_BAD_ACP_SEID;
			return -EINVAL;
		}

		sbc_set = (struct bt_a2dp_codec_sbc_params *)codec_info_element;
		sbc = (struct bt_a2dp_codec_sbc_params *)&ep->codec_cap->codec_ie[0];

		*errcode = a2dp_sbc_check_config_param(sbc_set, sbc);
		if (*errcode != 0) {
			return -EINVAL;
		}
	}

	/* For reconfig, ep->stream must already be valid, callback can be NULL as default accept.
	 * For !reconfig, config_req must be set to get stream from upper layer
	 */
	if (reconfig) {
		stream = ep->stream;
		if (stream == NULL) {
			*errcode = BT_AVDTP_BAD_ACP_SEID;
			return -EINVAL;
		}

		if (a2dp_cb == NULL || a2dp_cb->reconfig_req == NULL) {
			goto process_done;
		}
	} else if (a2dp_cb == NULL || a2dp_cb->config_req == NULL) {
		*errcode = BT_AVDTP_BAD_ACP_SEID;
		return -EINVAL;
	}

	cfg.delay_report = delay_report;
	cfg.codec_config = &codec_config;
	cfg.codec_config->len = codec_info_element_len;
	memcpy(&cfg.codec_config->codec_ie[0], codec_info_element, codec_info_element_len);

	if (!reconfig) {
		err = a2dp_cb->config_req(a2dp, ep, &cfg, &stream, &rsp_err_code);
		if (!err && stream) {
			stream->a2dp = a2dp;
			stream->local_ep = ep;
			stream->remote_ep_id = int_seid;
			stream->remote_ep = NULL;
			stream->codec_config = *cfg.codec_config;
			stream->delay_report = cfg.delay_report;
			ep->stream = stream;
		} else {
			*errcode = rsp_err_code != 0 ? rsp_err_code : BT_AVDTP_BAD_ACP_SEID;
		}
	} else {
		err = a2dp_cb->reconfig_req(stream, &cfg, &rsp_err_code);
		if (err) {
			*errcode = rsp_err_code;
		} else {
			stream->codec_config = *cfg.codec_config;
		}
	}

process_done:
	if (*errcode == 0) {
		ops = stream->ops;
		if ((ops != NULL) && (ops->configured != NULL)) {
			ops->configured(stream);
		}
	}

	return (*errcode == 0) ? 0 : -EINVAL;
}

static int a2dp_set_config_ind(struct bt_avdtp *session, struct bt_avdtp_sep *sep, uint8_t int_seid,
			       struct net_buf *buf, uint8_t *errcode)
{
	__ASSERT(sep, "Invalid sep");
	return a2dp_process_config_ind(session, sep, int_seid, buf, errcode, false);
}

static int a2dp_re_config_ind(struct bt_avdtp *session, struct bt_avdtp_sep *sep,
			      struct net_buf *buf, uint8_t *errcode)
{
	__ASSERT(sep, "Invalid sep");
	return a2dp_process_config_ind(session, sep, 0, buf, errcode, true);
}

#if defined(CONFIG_BT_A2DP_SINK)
static void bt_a2dp_media_data_callback(struct bt_avdtp_sep *sep, struct net_buf *buf)
{
	struct bt_avdtp_media_hdr *media_hdr;
	struct bt_a2dp_ep *ep;
	struct bt_a2dp_stream *stream;

	__ASSERT(sep, "Invalid sep");
	ep = CONTAINER_OF(sep, struct bt_a2dp_ep, sep);
	if (ep->stream == NULL || buf->len < sizeof(*media_hdr)) {
		return;
	}

	stream = ep->stream;
	media_hdr = net_buf_pull_mem(buf, sizeof(*media_hdr));

	if (stream->ops == NULL || stream->ops->recv == NULL) {
		LOG_WRN("No recv callback registered for stream");
		return;
	}

	stream->ops->recv(stream, buf, sys_be16_to_cpu(media_hdr->sequence_number),
			  sys_be32_to_cpu(media_hdr->time_stamp));
}
#endif

typedef int (*bt_a2dp_ctrl_req_cb)(struct bt_a2dp_stream *stream, uint8_t *rsp_err_code);
typedef void (*bt_a2dp_ctrl_done_cb)(struct bt_a2dp_stream *stream);

static int a2dp_ctrl_ind(struct bt_avdtp *session, struct bt_avdtp_sep *sep, uint8_t *errcode,
			 bt_a2dp_ctrl_req_cb req_cb, bt_a2dp_ctrl_done_cb done_cb)
{
	struct bt_a2dp_ep *ep;

	*errcode = 0;
	ep = CONTAINER_OF(sep, struct bt_a2dp_ep, sep);
	if (ep->stream == NULL) {
		*errcode = BT_AVDTP_SEP_NOT_IN_USE;
		return -EINVAL;
	}

	if (req_cb != NULL) {
		uint8_t rsp_err_code;
		int err;

		err = req_cb(ep->stream, &rsp_err_code);
		if (err) {
			*errcode = rsp_err_code;
		}
	}

	if (*errcode == 0) {
		if (done_cb != NULL) {
			done_cb(ep->stream);
		}
	}

	return (*errcode == 0) ? 0 : -EINVAL;
}

static int a2dp_open_ind(struct bt_avdtp *session, struct bt_avdtp_sep *sep, uint8_t *errcode)
{
	bt_a2dp_ctrl_req_cb req_cb;

	__ASSERT(sep, "Invalid sep");
	req_cb = a2dp_cb != NULL ? a2dp_cb->establish_req : NULL;
	return a2dp_ctrl_ind(session, sep, errcode, req_cb, NULL);
}

static int a2dp_start_ind(struct bt_avdtp *session, struct bt_avdtp_sep *sep, uint8_t *errcode)
{
	struct bt_a2dp_ep *ep = CONTAINER_OF(sep, struct bt_a2dp_ep, sep);
	bt_a2dp_ctrl_req_cb req_cb;
	bt_a2dp_ctrl_done_cb done_cb;

	__ASSERT(sep, "Invalid sep");
	req_cb = a2dp_cb != NULL ? a2dp_cb->start_req : NULL;
	done_cb = (ep->stream != NULL && ep->stream->ops != NULL) ? ep->stream->ops->started : NULL;
	return a2dp_ctrl_ind(session, sep, errcode, req_cb, done_cb);
}

static int a2dp_suspend_ind(struct bt_avdtp *session, struct bt_avdtp_sep *sep, uint8_t *errcode)
{
	struct bt_a2dp_ep *ep = CONTAINER_OF(sep, struct bt_a2dp_ep, sep);
	bt_a2dp_ctrl_req_cb req_cb;
	bt_a2dp_ctrl_done_cb done_cb;

	__ASSERT(sep, "Invalid sep");
	req_cb = a2dp_cb != NULL ? a2dp_cb->suspend_req : NULL;
	done_cb =
		(ep->stream != NULL && ep->stream->ops != NULL) ? ep->stream->ops->suspended : NULL;
	return a2dp_ctrl_ind(session, sep, errcode, req_cb, done_cb);
}

static int a2dp_close_ind(struct bt_avdtp *session, struct bt_avdtp_sep *sep, uint8_t *errcode)
{
	bt_a2dp_ctrl_req_cb req_cb;

	__ASSERT(sep, "Invalid sep");
	req_cb = a2dp_cb != NULL ? a2dp_cb->release_req : NULL;

	/* When stream is released, the `stream->ops->released` will be called. */
	return a2dp_ctrl_ind(session, sep, errcode, req_cb, NULL);
}

static int a2dp_abort_ind(struct bt_avdtp *session, struct bt_avdtp_sep *sep, uint8_t *errcode)
{
	bt_a2dp_ctrl_req_cb req_cb;

	__ASSERT(sep, "Invalid sep");
	req_cb = a2dp_cb != NULL ? a2dp_cb->abort_req : NULL;

	/* When stream is released, the `stream->ops->released` will be called. */
	return a2dp_ctrl_ind(session, sep, errcode, req_cb, NULL);
}

static int a2dp_get_config_ind(struct bt_avdtp *session, struct bt_avdtp_sep *sep,
			       struct net_buf *rsp_buf, uint8_t *errcode)
{
	struct bt_a2dp_ep *ep;
	struct bt_avdtp_generic_service_cap *cap;
	struct bt_avdtp_media_codec_capabilities *media_cap;

	__ASSERT(sep, "Invalid sep");

	ep = CONTAINER_OF(sep, struct bt_a2dp_ep, sep);
	if (ep->stream == NULL) {
		*errcode = BT_AVDTP_SEP_NOT_IN_USE;
		return -EINVAL;
	}

	*errcode = 0;
	if (a2dp_cb != NULL && a2dp_cb->get_config_req != NULL) {
		int err;

		err = a2dp_cb->get_config_req(ep->stream, errcode);
		if (err != 0) {
			if (*errcode == 0) {
				*errcode = BT_AVDTP_BAD_ACP_SEID;
			}

			return err;
		}
	}

	if (net_buf_tailroom(rsp_buf) < sizeof(*cap)) {
		goto set_err_and_return;
	}

	/* Service Category: Media Transport */
	cap = net_buf_add(rsp_buf, sizeof(*cap));

	cap->service_category = BT_AVDTP_SERVICE_MEDIA_TRANSPORT;
	cap->losc = 0;

	if (net_buf_tailroom(rsp_buf) < ep->stream->codec_config.len + sizeof(*cap) +
	    sizeof(*media_cap)) {
		goto set_err_and_return;
	}

	/* Service Category: Media Codec */
	cap = net_buf_add(rsp_buf, sizeof(*cap));
	cap->service_category = BT_AVDTP_SERVICE_MEDIA_CODEC;
	cap->losc = ep->stream->codec_config.len + sizeof(*media_cap);

	media_cap = net_buf_add(rsp_buf, sizeof(*media_cap));
	media_cap->media_type = AVDTP_SEP_MEDIA_TYPE_PREP(sep->sep_info.media_type);
	media_cap->media_code_type = ep->codec_type;
	/* Codec Info Element */
	net_buf_add_mem(rsp_buf, &ep->stream->codec_config.codec_ie[0],
			ep->stream->codec_config.len);

	if (ep->stream->delay_report) {
		if (net_buf_tailroom(rsp_buf) < sizeof(*cap)) {
			goto set_err_and_return;
		}

		/* Service Category: Delay Report */
		cap = net_buf_add(rsp_buf, sizeof(*cap));

		cap->service_category = BT_AVDTP_SERVICE_DELAY_REPORTING;
		cap->losc = 0;
	}

	return 0;

set_err_and_return:
	*errcode = BT_AVDTP_INVALID_CAPABILITIES;
	return -ENOMEM;
}

#ifdef CONFIG_BT_A2DP_SOURCE
static int a2dp_delay_report_ind(struct bt_avdtp *session, struct bt_avdtp_sep *sep,
				 struct net_buf *buf, uint8_t *errcode)
{
	struct bt_a2dp_ep *ep;
	struct bt_a2dp_stream *stream;
	uint16_t value;

	__ASSERT(sep, "Invalid sep");

	/* delay report value is 2 bytes */
	if (buf->len != sizeof(value)) {
		*errcode = BT_AVDTP_BAD_LENGTH;
		return -EINVAL;
	}

	ep = CONTAINER_OF(sep, struct bt_a2dp_ep, sep);
	if (ep->stream == NULL) {
		*errcode = BT_AVDTP_SEP_NOT_IN_USE;
		return -EINVAL;
	}

	value = net_buf_pull_be16(buf);
	stream = ep->stream;
	*errcode = 0;

	if (a2dp_cb != NULL && a2dp_cb->delay_report_req != NULL) {
		int err;

		err = a2dp_cb->delay_report_req(stream, value, errcode);
		if (err != 0 && *errcode == 0) {
			*errcode = BT_AVDTP_BAD_ACP_SEID;
		}
	}

	if (*errcode == 0) {
		if (stream->ops != NULL && stream->ops->delay_report != NULL) {
			stream->ops->delay_report(stream, value);
		}
	}

	return (*errcode == 0) ? 0 : -EINVAL;
}
#endif

static bool bt_a2dp_req_check_busy(struct bt_avdtp_req *req)
{
	if (req->func != NULL) {
		return true;
	}

	return false;
}

static void bt_a2dp_req_clear_busy(struct bt_avdtp_req *req)
{
	k_mutex_lock(&a2dp_lock, K_FOREVER);
	req->func = NULL;
	k_mutex_unlock(&a2dp_lock);
}

static void bt_a2dp_ctrl_req_clear_busy(struct bt_a2dp *a2dp)
{
	bt_a2dp_req_clear_busy(&a2dp->ctrl_param.req);
}

static int bt_a2dp_set_config_cb(struct bt_avdtp_req *req, struct net_buf *buf)
{
	uint8_t status;
	struct bt_a2dp_ep *ep;
	struct bt_a2dp_stream *stream;
	struct bt_a2dp_stream_ops *ops;

	ep = CONTAINER_OF(SET_CONF_REQ(req)->sep, struct bt_a2dp_ep, sep);

	status = req->status;

	if (ep->stream == NULL) {
		bt_a2dp_req_clear_busy(req);
		return -EINVAL;
	}

	stream = ep->stream;
	LOG_DBG("SET CONFIGURATION result:%d", status);

	if (status == BT_AVDTP_SUCCESS) {
		struct bt_avdtp_set_configuration_params *param = SET_CONF_REQ(req);

		__ASSERT(param->codec_specific_ie_len <= CONFIG_BT_A2DP_CODEC_MAX_IE_LEN,
			 "Invalid codec IE length");

		stream->codec_config.len = param->codec_specific_ie_len;
		memcpy(&stream->codec_config.codec_ie[0], param->codec_specific_ie,
		       param->codec_specific_ie_len);
	}
	bt_a2dp_req_clear_busy(req);

	if ((a2dp_cb != NULL) && (a2dp_cb->config_rsp != NULL)) {
		a2dp_cb->config_rsp(stream, status);
	}

	ops = stream->ops;
	if ((status == BT_AVDTP_SUCCESS) && (ops != NULL) && (ops->configured != NULL)) {
		ops->configured(stream);
	}
	return 0;
}

static void a2dp_discovery_complete(struct bt_a2dp *a2dp)
{
	struct bt_a2dp_discover_param *param;

	k_mutex_lock(&a2dp_lock, K_FOREVER);
	param = a2dp->discover_cb_param;
	a2dp->discover_cb_param = NULL;
	k_mutex_unlock(&a2dp_lock);

	if (param != NULL && param->cb != NULL) {
		param->cb(a2dp, NULL, NULL);
	}
}

static int bt_a2dp_get_capabilities_cb(struct bt_avdtp_req *req, struct net_buf *buf)
{
	int err;
	uint8_t *codec_info_element;
	struct bt_a2dp *a2dp = GET_CAP_PARAM(GET_CAP_REQ(req));
	struct bt_a2dp_ep *ep = NULL;
	struct bt_a2dp_ep_info *info;
	uint16_t codec_info_element_len;
	uint8_t codec_type;
	uint8_t user_ret;
	bool delay_report;

	LOG_DBG("GET CAPABILITIES result:%d", req->status);

	if ((a2dp->discover_cb_param == NULL) || (a2dp->discover_cb_param->cb == NULL)) {
		return 0;
	}

	if ((req->status != 0) || (buf == NULL)) {
		a2dp_discovery_complete(a2dp);
		return 0;
	}

	err = bt_avdtp_parse_capability_codec(buf, &codec_type,
					      &codec_info_element, &codec_info_element_len,
					      &delay_report);
	if (err) {
		LOG_DBG("codec capability parsing fail");
		goto next_discover;
	}

	if (codec_info_element_len > CONFIG_BT_A2DP_CODEC_MAX_IE_LEN) {
		LOG_WRN("Received IE exceeds the max supported length (%u > %u)",
			codec_info_element_len, CONFIG_BT_A2DP_CODEC_MAX_IE_LEN);
		goto next_discover;
	}

	info = &a2dp->discover_cb_param->info;
	info->codec_type = codec_type;
	info->sep_info = &a2dp->discover_cb_param->seps_info[a2dp->get_cap_index];
	memcpy(&info->codec_cap.codec_ie, codec_info_element, codec_info_element_len);
	info->codec_cap.len = codec_info_element_len;
	info->delay_report = delay_report;

	user_ret = a2dp->discover_cb_param->cb(a2dp, info, &ep);

	if (ep != NULL) {
		ep->codec_type = info->codec_type;
		ep->sep.sep_info = *info->sep_info;
		*ep->codec_cap = info->codec_cap;
		ep->delay_report = info->delay_report;
		ep->stream = NULL;
	}

	if (user_ret == BT_A2DP_DISCOVER_EP_CONTINUE) {
		goto next_discover;
	}

	a2dp->discover_cb_param = NULL;
	return 0;

next_discover:
	if (bt_a2dp_get_sep_caps(a2dp) != 0) {
		a2dp_discovery_complete(a2dp);
	}
	return 0;
}

static void bt_a2dp_init_req(struct bt_avdtp_req *req, bt_avdtp_func_t cb)
{
	memset(req, 0, sizeof(*req));
	req->func = cb;
}

static int bt_a2dp_get_sep_caps(struct bt_a2dp *a2dp)
{
	int err;

	err = a2dp_call_get(a2dp);
	if (err != 0) {
		return err;
	}

	if ((a2dp->discover_cb_param == NULL) || (a2dp->discover_cb_param->cb == NULL)) {
		err = -EINVAL;
		goto done;
	}

	if (a2dp->get_cap_index == 0xFFu) {
		a2dp->get_cap_index = 0U;
	} else {
		a2dp->get_cap_index++;
	}

	for (; a2dp->get_cap_index < a2dp->peer_seps_count; a2dp->get_cap_index++) {
		if (a2dp->discover_cb_param->seps_info[a2dp->get_cap_index].media_type ==
		    BT_AVDTP_AUDIO) {
			memset(&a2dp->get_capabilities_param, 0U,
			       sizeof(a2dp->get_capabilities_param));
			bt_a2dp_init_req(&a2dp->get_capabilities_param.req,
					 bt_a2dp_get_capabilities_cb);
			a2dp->get_capabilities_param.stream_endpoint_id =
				a2dp->discover_cb_param->seps_info[a2dp->get_cap_index].id;

			/* The legacy Get Capabilities procedure is deprecated in cases
			 * where backwards compatibility with AVDTP 1.2 and earlier is irrelevant.
			 */
			if (AVDTP_VERSION >= AVDTP_VERSION_1_3 &&
			    a2dp->discover_cb_param->avdtp_version >= AVDTP_VERSION_1_3) {
				a2dp->get_capabilities_param.get_all_caps = true;
			} else {
				a2dp->get_capabilities_param.get_all_caps = false;
			}

			err = bt_avdtp_get_capabilities(&a2dp->session,
							&a2dp->get_capabilities_param);

			if (err) {
				LOG_DBG("AVDTP get codec_cap failed");
				a2dp_discovery_complete(a2dp);
			}

			err = 0;
			goto done;
		}
	}
	err = -EINVAL;
done:
	a2dp_call_put(a2dp);
	return err;
}

static int bt_a2dp_discover_cb(struct bt_avdtp_req *req, struct net_buf *buf)
{
	struct bt_a2dp *a2dp = DISCOVER_PARAM(DISCOVER_REQ(req));
	struct bt_avdtp_sep_info *sep_info;
	int err;
	uint8_t status;

	LOG_DBG("DISCOVER result:%d", req->status);

	status = req->status;
	bt_a2dp_req_clear_busy(req);

	if (a2dp->discover_cb_param == NULL) {
		return -EINVAL;
	}

	a2dp->peer_seps_count = 0U;

	if ((status == BT_AVDTP_SUCCESS) && (buf != NULL)) {
		if (a2dp->discover_cb_param->sep_count == 0) {
			a2dp_discovery_complete(a2dp);
			return -EINVAL;
		}

		do {
			sep_info = &a2dp->discover_cb_param->seps_info[a2dp->peer_seps_count];
			err = bt_avdtp_parse_sep(buf, sep_info);

			if (err) {
				break;
			}

			a2dp->peer_seps_count++;
			LOG_DBG("id:%d, inuse:%d, media_type:%d, tsep:%d, ", sep_info->id,
				sep_info->inuse, sep_info->media_type, sep_info->tsep);
		} while (a2dp->peer_seps_count < a2dp->discover_cb_param->sep_count);

		/* trigger the getting capability */
		a2dp->get_cap_index = 0xFFu;
		if (bt_a2dp_get_sep_caps(a2dp) != 0) {
			/* the peer_seps' caps is done.*/
			a2dp_discovery_complete(a2dp);
		}
	} else {
		a2dp_discovery_complete(a2dp);
	}

	return 0;
}

int bt_a2dp_discover(struct bt_a2dp *a2dp, struct bt_a2dp_discover_param *param)
{
	int err;

	if ((a2dp == NULL) || (param == NULL)) {
		return -EINVAL;
	}

	err = a2dp_call_get(a2dp);
	if (err != 0) {
		return err;
	}

	k_mutex_lock(&a2dp_lock, K_FOREVER);
	if (a2dp->a2dp_state != INTERNAL_STATE_AVDTP_CONNECTED) {
		err = -EIO;
	} else if (a2dp->discover_cb_param != NULL ||
		   bt_a2dp_req_check_busy(&a2dp->discover_param.req)) {
		err = -EBUSY;
	} else {
		a2dp->discover_cb_param = param;
		bt_a2dp_init_req(&a2dp->discover_param.req, bt_a2dp_discover_cb);
	}
	k_mutex_unlock(&a2dp_lock);

	if (err == 0) {
		err = bt_avdtp_discover(&a2dp->session, &a2dp->discover_param);
		if (err != 0) {
			bt_a2dp_req_clear_busy(&a2dp->discover_param.req);
			a2dp_discovery_complete(a2dp);
		}
	}

	a2dp_call_put(a2dp);
	return err;
}

void bt_a2dp_stream_cb_register(struct bt_a2dp_stream *stream, struct bt_a2dp_stream_ops *ops)
{
	__ASSERT_NO_MSG(stream);
	stream->ops = ops;
}

static inline void bt_a2dp_stream_config_set_param(struct bt_a2dp *a2dp,
						   struct bt_a2dp_codec_cfg *config,
						   bt_avdtp_func_t cb, uint8_t remote_id,
						   uint8_t int_id, uint8_t codec_type,
						   struct bt_avdtp_sep *sep)
{
	__ASSERT(config->codec_config->len <= CONFIG_BT_A2DP_CODEC_MAX_IE_LEN,
		 "Invalid codec IE length");

	memset(&a2dp->set_config_param, 0U, sizeof(a2dp->set_config_param));
	bt_a2dp_init_req(&a2dp->set_config_param.req, cb);
	a2dp->set_config_param.acp_stream_ep_id = remote_id;
	a2dp->set_config_param.int_stream_endpoint_id = int_id;
	a2dp->set_config_param.media_type = BT_AVDTP_AUDIO;
	a2dp->set_config_param.media_codec_type = codec_type;
	a2dp->set_config_param.codec_specific_ie_len = config->codec_config->len;
	a2dp->set_config_param.codec_specific_ie = &config->codec_config->codec_ie[0];
	a2dp->set_config_param.sep = sep;
}

int bt_a2dp_stream_config(struct bt_a2dp *a2dp, struct bt_a2dp_stream *stream,
			  struct bt_a2dp_ep *local_ep, struct bt_a2dp_ep *remote_ep,
			  struct bt_a2dp_codec_cfg *config)
{
	int err;

	if ((a2dp == NULL) || (stream == NULL) || (local_ep == NULL) || (remote_ep == NULL) ||
	    (config == NULL) || (config->codec_config == NULL) ||
	    (config->codec_config->len > CONFIG_BT_A2DP_CODEC_MAX_IE_LEN)) {
		return -EINVAL;
	}

	if ((local_ep->sep.sep_info.tsep == remote_ep->sep.sep_info.tsep) ||
	    (local_ep->codec_type != remote_ep->codec_type)) {
		return -EINVAL;
	}

	if (config->delay_report && (!local_ep->delay_report || !remote_ep->delay_report)) {
		return -EINVAL;
	}

	err = a2dp_call_get(a2dp);
	if (err != 0) {
		return err;
	}

	k_mutex_lock(&a2dp_lock, K_FOREVER);
	if (bt_a2dp_req_check_busy(&a2dp->set_config_param.req)) {
		k_mutex_unlock(&a2dp_lock);
		a2dp_call_put(a2dp);
		return -EBUSY;
	}

	stream->local_ep = local_ep;
	stream->remote_ep = remote_ep;
	stream->remote_ep_id = remote_ep->sep.sep_info.id;
	stream->a2dp = a2dp;
	local_ep->stream = stream;
	remote_ep->stream = stream;
	bt_a2dp_stream_config_set_param(a2dp, config, bt_a2dp_set_config_cb,
					remote_ep->sep.sep_info.id, local_ep->sep.sep_info.id,
					local_ep->codec_type, &local_ep->sep);
	a2dp->set_config_param.delay_report = config->delay_report;
	stream->delay_report = config->delay_report;
	k_mutex_unlock(&a2dp_lock);

	err = bt_avdtp_set_configuration(&a2dp->session, &a2dp->set_config_param);
	if (err != 0) {
		bt_a2dp_req_clear_busy(&a2dp->set_config_param.req);
	}

	a2dp_call_put(a2dp);
	return err;
}

typedef void (*bt_a2dp_rsp_cb)(struct bt_a2dp_stream *stream, uint8_t rsp_err_code);
typedef void (*bt_a2dp_done_cb)(struct bt_a2dp_stream *stream);

static int bt_a2dp_ctrl_cb(struct bt_avdtp_req *req, bt_a2dp_rsp_cb rsp_cb, bt_a2dp_done_cb done_cb)
{
	uint8_t status;
	struct bt_a2dp_ep *ep = CONTAINER_OF(CTRL_REQ(req)->sep, struct bt_a2dp_ep, sep);

	status = req->status;
	bt_a2dp_req_clear_busy(req);

	if (ep->stream == NULL) {
		return -EINVAL;
	}

	LOG_DBG("ctrl result:%d", status);

	if (rsp_cb != NULL) {
		rsp_cb(ep->stream, status);
	}

	if ((status == BT_AVDTP_SUCCESS) && (done_cb != NULL)) {
		done_cb(ep->stream);
	}

	return 0;
}

static int bt_a2dp_open_cb(struct bt_avdtp_req *req, struct net_buf *buf)
{
	bt_a2dp_rsp_cb rsp_cb = a2dp_cb != NULL ? a2dp_cb->establish_rsp : NULL;

	return bt_a2dp_ctrl_cb(req, rsp_cb, NULL);
}

static int bt_a2dp_start_cb(struct bt_avdtp_req *req, struct net_buf *buf)
{
	struct bt_a2dp_ep *ep = CONTAINER_OF(CTRL_REQ(req)->sep, struct bt_a2dp_ep, sep);
	bt_a2dp_rsp_cb rsp_cb = a2dp_cb != NULL ? a2dp_cb->start_rsp : NULL;
	bt_a2dp_done_cb done_cb =
		(ep->stream != NULL && ep->stream->ops != NULL) ? ep->stream->ops->started : NULL;

	return bt_a2dp_ctrl_cb(req, rsp_cb, done_cb);
}

static int bt_a2dp_suspend_cb(struct bt_avdtp_req *req, struct net_buf *buf)
{
	struct bt_a2dp_ep *ep = CONTAINER_OF(CTRL_REQ(req)->sep, struct bt_a2dp_ep, sep);
	bt_a2dp_rsp_cb rsp_cb = a2dp_cb != NULL ? a2dp_cb->suspend_rsp : NULL;
	bt_a2dp_done_cb done_cb =
		(ep->stream != NULL && ep->stream->ops != NULL) ? ep->stream->ops->suspended : NULL;

	return bt_a2dp_ctrl_cb(req, rsp_cb, done_cb);
}

static int bt_a2dp_close_cb(struct bt_avdtp_req *req, struct net_buf *buf)
{
	bt_a2dp_rsp_cb rsp_cb = a2dp_cb != NULL ? a2dp_cb->release_rsp : NULL;

	/* When stream is released, the `stream->ops->released` will be called. */
	return bt_a2dp_ctrl_cb(req, rsp_cb, NULL);
}

static int bt_a2dp_abort_cb(struct bt_avdtp_req *req, struct net_buf *buf)
{
	bt_a2dp_rsp_cb rsp_cb = a2dp_cb != NULL ? a2dp_cb->abort_rsp : NULL;

	/* When stream is released, the `stream->ops->released` will be called. */
	return bt_a2dp_ctrl_cb(req, rsp_cb, NULL);
}

static int bt_a2dp_get_config_cb(struct bt_avdtp_req *req, struct net_buf *buf)
{
	int err;
	bool delay_report;
	uint8_t status;
	uint8_t codec_type;
	uint8_t *codec_info_element;
	uint16_t codec_info_element_len;
	struct bt_a2dp_codec_cfg cfg;
	struct bt_a2dp_codec_ie codec_config;
	struct bt_a2dp_ep *ep = CONTAINER_OF(CTRL_REQ(req)->sep, struct bt_a2dp_ep, sep);

	status = req->status;
	bt_a2dp_req_clear_busy(req);
	if (status != BT_AVDTP_SUCCESS) {
		if (a2dp_cb != NULL && a2dp_cb->get_config_rsp != NULL) {
			a2dp_cb->get_config_rsp(ep->stream, NULL, status);
		}

		return 0;
	}

	/* parse the configuration */
	err = bt_avdtp_parse_capability_codec(buf, &codec_type, &codec_info_element,
					      &codec_info_element_len, &delay_report);
	if (err != 0) {
		status = BT_AVDTP_BAD_LENGTH;
	}

	if (err == 0 && codec_info_element_len > CONFIG_BT_A2DP_CODEC_MAX_IE_LEN) {
		LOG_WRN("Received IE exceeds the max supported length (%u > %u)",
			codec_info_element_len, CONFIG_BT_A2DP_CODEC_MAX_IE_LEN);
		status = BT_AVDTP_UNSUPPORTED_CONFIGURATION;
	}

	if (status != BT_AVDTP_SUCCESS) {
		if (a2dp_cb != NULL && a2dp_cb->get_config_rsp != NULL) {
			a2dp_cb->get_config_rsp(ep->stream, NULL, status);
		}

		return -EINVAL;
	}

	cfg.delay_report = delay_report;
	cfg.codec_config = &codec_config;
	cfg.codec_config->len = codec_info_element_len;
	memcpy(&cfg.codec_config->codec_ie[0], codec_info_element, codec_info_element_len);

	if (a2dp_cb != NULL && a2dp_cb->get_config_rsp != NULL) {
		a2dp_cb->get_config_rsp(ep->stream, &cfg, status);
	}

	return 0;
}

#ifdef CONFIG_BT_A2DP_SINK
static int bt_a2dp_delay_report_cb(struct bt_avdtp_req *req, struct net_buf *buf)
{
	uint8_t status;
	struct bt_a2dp_ep *ep = CONTAINER_OF(DELAY_REPORT_REQ(req)->sep, struct bt_a2dp_ep, sep);

	status = req->status;
	bt_a2dp_req_clear_busy(req);

	if (ep->stream == NULL) {
		return -EINVAL;
	}

	if (a2dp_cb != NULL && a2dp_cb->delay_report_rsp != NULL) {
		a2dp_cb->delay_report_rsp(ep->stream, status);
	}

	return 0;
}
#endif

static void bt_a2dp_init_ctrl_req(struct bt_avdtp_ctrl_params *ctrl_param, bt_avdtp_func_t cb)
{
	memset(ctrl_param, 0U, sizeof(*ctrl_param));
	ctrl_param->req.func = cb;
}

static int bt_a2dp_stream_ctrl_pre(struct bt_a2dp_stream *stream, bt_avdtp_func_t cb)
{
	struct bt_a2dp *a2dp;
	int err;

	if ((stream == NULL) || (stream->local_ep == NULL) || (stream->a2dp == NULL)) {
		return -EINVAL;
	}

	a2dp = stream->a2dp;
	err = a2dp_call_get(a2dp);
	if (err != 0) {
		return err;
	}

	k_mutex_lock(&a2dp_lock, K_FOREVER);
	if (bt_a2dp_req_check_busy(&a2dp->ctrl_param.req)) {
		k_mutex_unlock(&a2dp_lock);
		a2dp_call_put(a2dp);
		return -EBUSY;
	}

	bt_a2dp_init_ctrl_req(&a2dp->ctrl_param, cb);
	a2dp->ctrl_param.acp_stream_ep_id = stream->remote_ep != NULL
						    ? stream->remote_ep->sep.sep_info.id
						    : stream->remote_ep_id;
	a2dp->ctrl_param.sep = &stream->local_ep->sep;
	k_mutex_unlock(&a2dp_lock);
	return 0;
}

int bt_a2dp_stream_establish(struct bt_a2dp_stream *stream)
{
	int err;
	struct bt_a2dp *a2dp;

	err = bt_a2dp_stream_ctrl_pre(stream, bt_a2dp_open_cb);
	if (err) {
		return err;
	}

	a2dp = stream->a2dp;
	err = bt_avdtp_open(&a2dp->session, &a2dp->ctrl_param);
	if (err != 0) {
		bt_a2dp_ctrl_req_clear_busy(a2dp);
	}

	a2dp_call_put(a2dp);
	return err;
}

int bt_a2dp_stream_release(struct bt_a2dp_stream *stream)
{
	int err;
	struct bt_a2dp *a2dp;

	err = bt_a2dp_stream_ctrl_pre(stream, bt_a2dp_close_cb);
	if (err) {
		return err;
	}

	a2dp = stream->a2dp;
	err = bt_avdtp_close(&a2dp->session, &a2dp->ctrl_param);
	if (err != 0) {
		bt_a2dp_ctrl_req_clear_busy(a2dp);
	}

	a2dp_call_put(a2dp);
	return err;
}

int bt_a2dp_stream_start(struct bt_a2dp_stream *stream)
{
	int err;
	struct bt_a2dp *a2dp;

	err = bt_a2dp_stream_ctrl_pre(stream, bt_a2dp_start_cb);
	if (err) {
		return err;
	}

	a2dp = stream->a2dp;
	err = bt_avdtp_start(&a2dp->session, &a2dp->ctrl_param);
	if (err != 0) {
		bt_a2dp_ctrl_req_clear_busy(a2dp);
	}

	a2dp_call_put(a2dp);
	return err;
}

int bt_a2dp_stream_suspend(struct bt_a2dp_stream *stream)
{
	int err;
	struct bt_a2dp *a2dp;

	err = bt_a2dp_stream_ctrl_pre(stream, bt_a2dp_suspend_cb);
	if (err) {
		return err;
	}

	a2dp = stream->a2dp;
	err = bt_avdtp_suspend(&a2dp->session, &a2dp->ctrl_param);
	if (err != 0) {
		bt_a2dp_ctrl_req_clear_busy(a2dp);
	}

	a2dp_call_put(a2dp);
	return err;
}

int bt_a2dp_stream_abort(struct bt_a2dp_stream *stream)
{
	int err;
	struct bt_a2dp *a2dp;

	err = bt_a2dp_stream_ctrl_pre(stream, bt_a2dp_abort_cb);
	if (err) {
		return err;
	}

	a2dp = stream->a2dp;
	err = bt_avdtp_abort(&a2dp->session, &a2dp->ctrl_param);
	if (err != 0) {
		bt_a2dp_ctrl_req_clear_busy(a2dp);
	}

	a2dp_call_put(a2dp);
	return err;
}

int bt_a2dp_stream_reconfig(struct bt_a2dp_stream *stream, struct bt_a2dp_codec_cfg *config)
{
	int err;
	uint8_t remote_id;
	struct bt_a2dp *a2dp;

	if ((stream == NULL) || (config == NULL) || (config->codec_config == NULL) ||
	    (config->codec_config->len > CONFIG_BT_A2DP_CODEC_MAX_IE_LEN)) {
		return -EINVAL;
	}

	a2dp = stream->a2dp;
	if (a2dp == NULL || stream->local_ep == NULL) {
		return -EINVAL;
	}

	err = a2dp_call_get(a2dp);
	if (err != 0) {
		return err;
	}

	k_mutex_lock(&a2dp_lock, K_FOREVER);
	if (bt_a2dp_req_check_busy(&a2dp->set_config_param.req)) {
		k_mutex_unlock(&a2dp_lock);
		a2dp_call_put(a2dp);
		return -EBUSY;
	}

	remote_id = stream->remote_ep != NULL ? stream->remote_ep->sep.sep_info.id
					      : stream->remote_ep_id;
	bt_a2dp_stream_config_set_param(stream->a2dp, config, bt_a2dp_set_config_cb, remote_id,
					stream->local_ep->sep.sep_info.id,
					stream->local_ep->codec_type, &stream->local_ep->sep);
	k_mutex_unlock(&a2dp_lock);
	err = bt_avdtp_reconfigure(&a2dp->session, &a2dp->set_config_param);
	if (err != 0) {
		bt_a2dp_req_clear_busy(&a2dp->set_config_param.req);
	}

	a2dp_call_put(a2dp);
	return err;
}

int bt_a2dp_stream_get_config(struct bt_a2dp_stream *stream)
{
	int err;
	struct bt_a2dp *a2dp;

	err = bt_a2dp_stream_ctrl_pre(stream, bt_a2dp_get_config_cb);
	if (err != 0) {
		return err;
	}

	a2dp = stream->a2dp;
	err = bt_avdtp_get_configuration(&a2dp->session, &a2dp->ctrl_param);
	if (err != 0) {
		bt_a2dp_ctrl_req_clear_busy(a2dp);
	}

	a2dp_call_put(a2dp);
	return err;
}

uint32_t bt_a2dp_get_mtu(struct bt_a2dp_stream *stream)
{
	if ((stream == NULL) || (stream->local_ep == NULL)) {
		return 0;
	}

	return bt_avdtp_get_media_mtu(&stream->local_ep->sep);
}

#if defined(CONFIG_BT_A2DP_SOURCE)
struct net_buf *bt_a2dp_stream_create_pdu(struct net_buf_pool *pool, k_timeout_t timeout)
{
	struct net_buf *buf;

	buf = bt_l2cap_create_pdu_timeout(pool, 0, timeout);
	if (buf == NULL) {
		return NULL;
	}

	/* add AVDTP header */
	if (net_buf_tailroom(buf) < sizeof(struct bt_avdtp_media_hdr)) {
		net_buf_unref(buf);
		return NULL;
	}

	net_buf_add(buf, sizeof(struct bt_avdtp_media_hdr));

	return buf;
}

int bt_a2dp_stream_send(struct bt_a2dp_stream *stream, struct net_buf *buf, uint16_t seq_num,
			uint32_t ts)
{
	struct bt_avdtp_media_hdr *media_hdr;

	if (stream == NULL || stream->local_ep == NULL) {
		return -EINVAL;
	}

	media_hdr = (struct bt_avdtp_media_hdr *)buf->data;
	memset(media_hdr, 0, sizeof(struct bt_avdtp_media_hdr));

	if (stream->local_ep->codec_type == BT_A2DP_SBC) {
		media_hdr->playload_type = A2DP_SBC_PAYLOAD_TYPE;
	}

	media_hdr->RTP_version = BT_AVDTP_RTP_VERSION;
	media_hdr->synchronization_source = 0U;
	/* update time_stamp in the buf */
	sys_put_be32(ts, (uint8_t *)&media_hdr->time_stamp);
	/* update sequence_number in the buf */
	sys_put_be16(seq_num, (uint8_t *)&media_hdr->sequence_number);
	/* send the buf */
	return bt_avdtp_send_media_data(&stream->local_ep->sep, buf);
}
#endif

#if defined(CONFIG_BT_A2DP_SINK)
int bt_a2dp_stream_delay_report(struct bt_a2dp_stream *stream, uint16_t delay)
{
	int err;
	struct bt_a2dp *a2dp;

	if (stream == NULL) {
		return -EINVAL;
	}

	if (stream->local_ep == NULL || stream->a2dp == NULL) {
		return -EINVAL;
	}

	if (stream->local_ep->sep.sep_info.tsep != BT_AVDTP_SINK) {
		LOG_ERR("Delay report is only supported for sink endpoint");
		return -ENOTSUP;
	}

	a2dp = stream->a2dp;
	err = a2dp_call_get(a2dp);
	if (err != 0) {
		return err;
	}

	k_mutex_lock(&a2dp_lock, K_FOREVER);
	if (bt_a2dp_req_check_busy(&a2dp->delay_report_param.req)) {
		k_mutex_unlock(&a2dp_lock);
		a2dp_call_put(a2dp);
		return -EBUSY;
	}

	memset(&a2dp->delay_report_param, 0U, sizeof(a2dp->delay_report_param));
	a2dp->delay_report_param.req.func = bt_a2dp_delay_report_cb;
	a2dp->delay_report_param.sep = &stream->local_ep->sep;
	a2dp->delay_report_param.delay_report = delay;
	a2dp->delay_report_param.acp_stream_ep_id = stream->remote_ep != NULL
							    ? stream->remote_ep->sep.sep_info.id
							    : stream->remote_ep_id;
	k_mutex_unlock(&a2dp_lock);

	err = bt_avdtp_delay_report(&a2dp->session, &a2dp->delay_report_param);
	if (err != 0) {
		bt_a2dp_req_clear_busy(&a2dp->delay_report_param.req);
	}

	a2dp_call_put(a2dp);
	return err;
}
#endif

static const struct bt_avdtp_ops_cb signaling_avdtp_ops = {
	.connected = a2dp_connected,
	.disconnected = a2dp_disconnected,
	.alloc_buf = a2dp_alloc_buf,
	.discovery_ind = a2dp_discovery_ind,
	.get_capabilities_ind = a2dp_get_capabilities_ind,
	.set_configuration_ind = a2dp_set_config_ind,
	.get_configuration_ind = a2dp_get_config_ind,
	.re_configuration_ind = a2dp_re_config_ind,
	.open_ind = a2dp_open_ind,
	.start_ind = a2dp_start_ind,
	.close_ind = a2dp_close_ind,
	.suspend_ind = a2dp_suspend_ind,
	.abort_ind = a2dp_abort_ind,
#ifdef CONFIG_BT_A2DP_SOURCE
	.delay_report_ind = a2dp_delay_report_ind,
#endif
};

static void stream_connected(struct bt_avdtp_sep *sep)
{
	struct bt_a2dp_ep *ep;
	struct bt_a2dp_stream *stream;

	__ASSERT(sep, "Invalid sep");
	ep = CONTAINER_OF(sep, struct bt_a2dp_ep, sep);
	if (ep->stream == NULL) {
		return;
	}

	stream = ep->stream;
	if (stream->ops != NULL && stream->ops->established != NULL) {
		stream->ops->established(stream);
	}
}

static void stream_disconnected(struct bt_avdtp_sep *sep)
{
	struct bt_a2dp_ep *ep;
	struct bt_a2dp_stream *stream;

	__ASSERT(sep, "Invalid sep");
	ep = CONTAINER_OF(sep, struct bt_a2dp_ep, sep);
	if (ep->stream == NULL) {
		return;
	}

	stream = ep->stream;
	ep->stream = NULL;
	if (stream->ops != NULL && stream->ops->released != NULL) {
		stream->ops->released(stream);
	}
}

static const struct bt_avdtp_sep_ops source_sep_ops = {
	.connected = stream_connected,
	.disconnected = stream_disconnected,
};

#if defined(CONFIG_BT_A2DP_SINK)
static const struct bt_avdtp_sep_ops sink_sep_ops = {
	.connected = stream_connected,
	.disconnected = stream_disconnected,
	.media_data_cb = bt_a2dp_media_data_callback,
};
#endif

static int a2dp_accept(struct bt_conn *conn, struct bt_avdtp **session)
{
	struct bt_a2dp *a2dp;

	a2dp = a2dp_get_connection(conn, true);
	if (!a2dp) {
		return -ENOMEM;
	}

	*session = &(a2dp->session);
	a2dp->session.ops = &signaling_avdtp_ops;
	LOG_DBG("session: %p", &(a2dp->session));

	return 0;
}

/* The above callback structures need to be packed and passed to AVDTP */
static struct bt_avdtp_event_cb avdtp_cb = {
	.accept = a2dp_accept,
};

struct bt_a2dp *bt_a2dp_connect(struct bt_conn *conn)
{
	struct bt_a2dp *a2dp;
	int err;

	a2dp = a2dp_get_connection(conn, false);
	if (!a2dp) {
		LOG_ERR("Cannot allocate memory");
		return NULL;
	}

	a2dp->a2dp_state = INTERNAL_STATE_IDLE;
	a2dp->session.ops = &signaling_avdtp_ops;

	err = bt_avdtp_connect(conn, &(a2dp->session));
	if (err < 0) {
		/* An immediate failure need not generate a signalling callback. */
		k_mutex_lock(&a2dp_lock, K_FOREVER);
		a2dp_init_complete_locked(a2dp);
		k_mutex_unlock(&a2dp_lock);
	}
	a2dp_call_put(a2dp);
	if (err < 0) {
		LOG_DBG("AVDTP Connect failed");
		return NULL;
	}

	LOG_DBG("Connect request sent");
	return a2dp;
}

int bt_a2dp_disconnect(struct bt_a2dp *a2dp)
{
	int err;

	__ASSERT_NO_MSG(a2dp);
	err = a2dp_call_get(a2dp);
	if (err != 0) {
		return err;
	}

	err = bt_avdtp_disconnect(&a2dp->session);
	a2dp_call_put(a2dp);
	return err;
}

int bt_a2dp_register_ep(struct bt_a2dp_ep *ep, uint8_t media_type, uint8_t sep_type)
{
	int err;

	__ASSERT_NO_MSG(ep);

#if defined(CONFIG_BT_A2DP_SINK)
	if (sep_type == BT_AVDTP_SINK) {
		ep->sep.ops = &sink_sep_ops;
	} else {
		ep->sep.ops = &source_sep_ops;
	}
#else
	ep->sep.ops = &source_sep_ops;
#endif

	err = bt_avdtp_register_sep(media_type, sep_type, &(ep->sep));
	if (err < 0) {
		return err;
	}

	return 0;
}

struct bt_conn *bt_a2dp_get_conn(struct bt_a2dp *a2dp)
{
	if (a2dp == NULL) {
		return NULL;
	}

	if (!a2dp->session.br_chan.chan.conn) {
		return NULL;
	}

	return bt_conn_ref(a2dp->session.br_chan.chan.conn);
}

int bt_a2dp_register_cb(struct bt_a2dp_cb *cb)
{
	int err;

	if (cb == NULL) {
		return -EINVAL;
	}

	if (a2dp_cb != NULL) {
		return -EALREADY;
	}

	a2dp_cb = cb;

	/* Register event handlers with AVDTP */
	err = bt_avdtp_register(&avdtp_cb);
	if ((err < 0) && (err != -EALREADY)) {
		a2dp_cb = NULL;
		LOG_ERR("A2DP registration failed (err %d)", err);
		return err;
	}

	LOG_DBG("A2DP cbs registered.");

	return 0;
}
