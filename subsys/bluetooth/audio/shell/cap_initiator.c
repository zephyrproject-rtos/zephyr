/**
 * @file
 * @brief Shell APIs for Bluetooth CAP initiator
 *
 * Copyright (c) 2022-2025 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>

#include <zephyr/autoconf.h>
#include <zephyr/bluetooth/assigned_numbers.h>
#include <zephyr/bluetooth/audio/audio.h>
#include <zephyr/bluetooth/audio/bap.h>
#include <zephyr/bluetooth/audio/cap.h>
#include <zephyr/bluetooth/audio/csip.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/crypto.h>
#include <zephyr/bluetooth/data.h>
#include <zephyr/bluetooth/gap.h>
#include <zephyr/bluetooth/gatt.h>
#include <zephyr/bluetooth/iso.h>
#include <zephyr/bluetooth/uuid.h>
#include <zephyr/net_buf.h>
#include <zephyr/shell/shell.h>
#include <zephyr/shell/shell_string_conv.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/util.h>
#include <zephyr/sys/util_macro.h>
#include <zephyr/toolchain.h>
#include <zephyr/types.h>

#include "audio.h"
#include "common/bt_shell_private.h"
#include "host/shell/bt.h"

#if defined(CONFIG_BT_BAP_UNICAST_CLIENT)
#define UNICAST_SINK_SUPPORTED (CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK_COUNT > 0)
#define UNICAST_SRC_SUPPORTED  (CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC_COUNT > 0)


struct bt_cap_unicast_audio_start_stream_param
	cap_initiator_audio_start_stream_params[CAP_UNICAST_CLIENT_STREAM_COUNT];
struct bt_cap_unicast_group_stream_param
	cap_initiator_unicast_group_stream_params[CAP_UNICAST_CLIENT_STREAM_COUNT];
struct bt_cap_unicast_group_stream_pair_param
	cap_initiator_unicast_group_pair_params[CAP_UNICAST_CLIENT_STREAM_COUNT];
struct bt_cap_unicast_audio_start_param cap_initiator_unicast_audio_start_param;
struct bt_cap_unicast_group_param cap_initiator_unicast_group_param;

static void cap_discover_cb(struct bt_conn *conn, int err,
			    const struct bt_csip_set_coordinator_set_member *member,
			    const struct bt_csip_set_coordinator_csis_inst *csis_inst)
{
	ARG_UNUSED(conn);
	ARG_UNUSED(member);

	if (err != 0) {
		bt_shell_error("discover failed (%d)", err);
		return;
	}

	bt_shell_print("discovery completed%s", csis_inst == NULL ? "" : " with CSIS");
}

static void cap_unicast_start_complete_cb(int err, struct bt_conn *conn)
{
	if (err == -ECANCELED) {
		bt_shell_print("Unicast start was cancelled for conn %p", conn);
	} else if (err != 0) {
		bt_shell_error("Unicast start failed for conn %p (%d)", conn, err);
	} else {
		bt_shell_print("Unicast start completed");
	}
}

static void unicast_update_complete_cb(int err, struct bt_conn *conn)
{
	if (err == -ECANCELED) {
		bt_shell_print("Unicast update was cancelled for conn %p", conn);
	} else if (err != 0) {
		bt_shell_error("Unicast update failed for conn %p (%d)", conn, err);
	} else {
		bt_shell_print("Unicast updated completed");
	}
}

static void unicast_stop_complete_cb(int err, struct bt_conn *conn)
{
	if (err == -ECANCELED) {
		bt_shell_print("Unicast stop was cancelled for conn %p", conn);
	} else if (err != 0) {
		bt_shell_error("Unicast stop failed for conn %p (%d)", conn, err);
	} else {
		bt_shell_print("Unicast stop completed");
	}
}

static struct bt_cap_initiator_cb cbs = {
	.unicast_discovery_complete = cap_discover_cb,
	.unicast_start_complete = cap_unicast_start_complete_cb,
	.unicast_update_complete = unicast_update_complete_cb,
	.unicast_stop_complete = unicast_stop_complete_cb,
};

static int cmd_cap_initiator_discover(const struct shell *sh, size_t argc, char *argv[])
{
	static bool cbs_registered;
	int err;

	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	if (default_conn == NULL) {
		shell_error(sh, "Not connected");
		return -ENOEXEC;
	}

	if (!cbs_registered) {
		err = bt_cap_initiator_register_cb(&cbs);
		if (err != 0) {
			shell_error(sh, "Failed to register CAP initiator callbacks: %d", err);
			return -ENOEXEC;
		}

		cbs_registered = true;
	}

	err = bt_cap_initiator_unicast_discover(default_conn);
	if (err != 0) {
		shell_error(sh, "Fail: %d", err);
	}

	return err;
}

static void populate_connected_conns(struct bt_conn *conn, void *data)
{
	struct bt_conn **connected_conns = (struct bt_conn **)data;

	for (int i = 0; i < CONFIG_BT_MAX_CONN; i++) {
		if (connected_conns[i] == NULL) {
			connected_conns[i] = conn;
			return;
		}
	}
}

static int cmd_cap_initiator_unicast_start(const struct shell *sh, size_t argc, char *argv[])
{
	struct bt_conn *connected_conns[CONFIG_BT_MAX_CONN] = {0};
	size_t source_cnt = 1U;
	size_t stream_cnt = 0U;
	ssize_t conn_cnt = 1U;
	size_t sink_cnt = 1U;
	size_t pair_cnt = 0U;
	bool group_change_requested = false;
	int err = 0;

	if (default_conn == NULL) {
		shell_error(sh, "Not connected");
		return -ENOEXEC;
	}

#if defined(CONFIG_BT_BAP_BROADCAST_SOURCE)
	if (default_source.handover_in_progress) {
		shell_error(sh, "Handover already in progress");

		return -ENOEXEC;
	}
#endif /* CONFIG_BT_BAP_BROADCAST_SOURCE */

	if (default_unicast_group.bap_group != NULL && !default_unicast_group.is_cap) {
		shell_error(sh, "Cannot perform action on BAP unicast group");

		return -ENOEXEC;
	}

	(void)memset(cap_initiator_audio_start_stream_params, 0,
		     sizeof(cap_initiator_audio_start_stream_params));
	(void)memset(cap_initiator_unicast_group_stream_params, 0,
		     sizeof(cap_initiator_unicast_group_stream_params));
	(void)memset(&cap_initiator_unicast_audio_start_param, 0,
		     sizeof(cap_initiator_unicast_audio_start_param));
	(void)memset(&cap_initiator_unicast_group_pair_params, 0,
		     sizeof(cap_initiator_unicast_group_pair_params));
	(void)memset(&cap_initiator_unicast_group_param, 0,
		     sizeof(cap_initiator_unicast_group_param));
	cap_initiator_unicast_group_param.packing = BT_ISO_PACKING_SEQUENTIAL;

	cap_initiator_unicast_audio_start_param.type = BT_CAP_SET_TYPE_AD_HOC;

	size_t argn = 1U;

	while (argn < argc) {
		const char *arg = argv[argn];

		if (strcmp(arg, "csip") == 0) {
			cap_initiator_unicast_audio_start_param.type = BT_CAP_SET_TYPE_CSIP;
		} else if (strcmp(arg, "sinks") == 0) {
			argn++;
			if (argn == argc) {
				shell_help(sh);

				return SHELL_CMD_HELP_PRINTED;
			}

			sink_cnt = shell_strtoul(argv[argn], 10, &err);
		} else if (strcmp(arg, "sources") == 0) {
			argn++;
			if (argn == argc) {
				shell_help(sh);

				return SHELL_CMD_HELP_PRINTED;
			}

			source_cnt = shell_strtoul(argv[argn], 10, &err);
		} else if (strcmp(arg, "conns") == 0) {
			argn++;
			if (argn == argc) {
				shell_help(sh);

				return SHELL_CMD_HELP_PRINTED;
			}

			if (strcmp(argv[argn], "all") == 0) {
				conn_cnt = CONFIG_BT_MAX_CONN;
			} else {
				conn_cnt = shell_strtoul(argv[argn], 10, &err);

				/* Ensure that we do not iterate over more conns
				 * than the array supports
				 */
				conn_cnt = MIN(conn_cnt, ARRAY_SIZE(connected_conns));
			}
		} else if (strcmp(arg, "packing") == 0) {
			unsigned long val;

			argn++;
			if (argn == argc) {
				shell_help(sh);

				return SHELL_CMD_HELP_PRINTED;
			}

			val = shell_strtoul(argv[argn], 0, &err);
			if (err == 0 && val > BT_ISO_PACKING_INTERLEAVED) {
				err = -EINVAL;
			}

			cap_initiator_unicast_group_param.packing = (uint8_t)val;
			group_change_requested = true;
#if defined(CONFIG_BT_ISO_TEST_PARAMS)
		} else if (strcmp(arg, "iso_interval") == 0) {
			unsigned long val;

			argn++;
			if (argn == argc) {
				shell_help(sh);

				return SHELL_CMD_HELP_PRINTED;
			}

			val = shell_strtoul(argv[argn], 0, &err);
			if (err == 0 &&
			    !IN_RANGE(val, BT_ISO_ISO_INTERVAL_MIN, BT_ISO_ISO_INTERVAL_MAX)) {
				err = -EINVAL;
			}

			cap_initiator_unicast_group_param.iso_interval = (uint16_t)val;
			group_change_requested = true;
		} else if (strcmp(arg, "c_to_p_ft") == 0) {
			unsigned long val;

			argn++;
			if (argn == argc) {
				shell_help(sh);

				return SHELL_CMD_HELP_PRINTED;
			}

			val = shell_strtoul(argv[argn], 0, &err);
			if (err == 0 && !IN_RANGE(val, BT_ISO_FT_MIN, BT_ISO_FT_MAX)) {
				err = -EINVAL;
			}

			cap_initiator_unicast_group_param.c_to_p_ft = (uint8_t)val;
		} else if (strcmp(arg, "p_to_c_ft") == 0) {
			unsigned long val;

			argn++;
			if (argn == argc) {
				shell_help(sh);

				return SHELL_CMD_HELP_PRINTED;
			}

			val = shell_strtoul(argv[argn], 0, &err);
			if (err == 0 && !IN_RANGE(val, BT_ISO_FT_MIN, BT_ISO_FT_MAX)) {
				err = -EINVAL;
			}

			cap_initiator_unicast_group_param.p_to_c_ft = (uint8_t)val;
#endif /* CONFIG_BT_ISO_TEST_PARAMS */
		} else {
			shell_help(sh);

			return SHELL_CMD_HELP_PRINTED;
		}

		if (err != 0) {
			shell_error(sh, "Failed to parse argument: %s: %s (%d)", arg, argv[argn],
				    err);

			return err;
		}

		argn++;
	}

#if defined(CONFIG_BT_ISO_TEST_PARAMS)
	if ((cap_initiator_unicast_group_param.iso_interval != 0U) !=
		    (cap_initiator_unicast_group_param.c_to_p_ft != 0U) ||
	    (cap_initiator_unicast_group_param.iso_interval != 0U) !=
		    (cap_initiator_unicast_group_param.p_to_c_ft != 0U)) {
		shell_error(sh, "iso_interval, c_to_p_ft and p_to_c_ft must be set together");

		return -EINVAL;
	}
#endif /* CONFIG_BT_ISO_TEST_PARAMS */

	if ((source_cnt + sink_cnt) * conn_cnt > ARRAY_SIZE(unicast_streams)) {
		shell_error(sh, "Cannot start %zu sinks and %zu sources (max %zu)", sink_cnt,
			    source_cnt, ARRAY_SIZE(unicast_streams));
		return -ENOEXEC;
	}

	shell_print(sh, "Setting up %u sinks and %u sources on each (%u) conn", sink_cnt,
		    source_cnt, conn_cnt);

	/* Populate the array of connected connections */
	(void)memset(connected_conns, 0, sizeof(connected_conns));
	bt_conn_foreach(BT_CONN_TYPE_LE, populate_connected_conns, (void *)connected_conns);

	cap_initiator_unicast_audio_start_param.stream_params =
		cap_initiator_audio_start_stream_params;
	for (size_t i = 0U; i < conn_cnt; i++) {
		struct bt_conn *conn = connected_conns[i];
		size_t conn_src_cnt = 0U;
		size_t conn_snk_cnt = 0U;

		if (conn == NULL) {
			break;
		}

#if CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK_COUNT > 0
		conn_snk_cnt = sink_cnt;
		for (size_t j = 0U; j < sink_cnt; j++) {
			struct bt_cap_unicast_audio_start_stream_param *stream_param =
				&cap_initiator_audio_start_stream_params[stream_cnt];
			struct bt_cap_unicast_group_stream_param *group_stream_param =
				&cap_initiator_unicast_group_stream_params[stream_cnt];
			struct bt_cap_unicast_group_stream_pair_param *stream_pair_param =
				&cap_initiator_unicast_group_pair_params[pair_cnt + j];
			struct bt_cap_stream *stream = &unicast_streams[stream_cnt].stream;
			struct shell_stream *uni_stream =
				CONTAINER_OF(stream, struct shell_stream, stream);
			struct bt_bap_ep *snk_ep = snks[bt_conn_index(conn)][j];

			if (snk_ep == NULL) {
				shell_info(sh, "Could only setup %zu/%zu sink endpoints", j,
					   sink_cnt);
				conn_snk_cnt = j;
				break;
			}

			stream_param->member.member = conn;
			stream_param->stream = stream;
			stream_param->ep = snk_ep;
			copy_unicast_stream_preset(uni_stream, &default_sink_preset);
			stream_param->codec_cfg = &uni_stream->codec_cfg;

			group_stream_param->stream = stream_param->stream;
			group_stream_param->qos_cfg = &uni_stream->qos;
			stream_pair_param->tx_param = group_stream_param;

			stream_cnt++;
		}
#endif /* CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK_COUNT > 0 */

#if CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC_COUNT > 0
		conn_src_cnt = source_cnt;
		for (size_t j = 0U; j < source_cnt; j++) {
			struct bt_cap_unicast_audio_start_stream_param *stream_param =
				&cap_initiator_audio_start_stream_params[stream_cnt];
			struct bt_cap_unicast_group_stream_param *group_stream_param =
				&cap_initiator_unicast_group_stream_params[stream_cnt];
			struct bt_cap_unicast_group_stream_pair_param *stream_pair_param =
				&cap_initiator_unicast_group_pair_params[pair_cnt + j];
			struct bt_cap_stream *stream = &unicast_streams[stream_cnt].stream;
			struct shell_stream *uni_stream =
				CONTAINER_OF(stream, struct shell_stream, stream);
			struct bt_bap_ep *src_ep = srcs[bt_conn_index(conn)][j];

			if (src_ep == NULL) {
				shell_info(sh, "Could only setup %zu/%zu source endpoints", j,
					   source_cnt);
				conn_src_cnt = j;
				break;
			}

			stream_param->member.member = conn;
			stream_param->stream = stream;
			stream_param->ep = src_ep;
			copy_unicast_stream_preset(uni_stream, &default_source_preset);
			stream_param->codec_cfg = &uni_stream->codec_cfg;
			group_stream_param->stream = stream_param->stream;
			group_stream_param->qos_cfg = &uni_stream->qos;
			stream_pair_param->rx_param = group_stream_param;

			stream_cnt++;
		}
#endif /* CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC_COUNT > 0 */

		/* Increment pair count with the max of sink and source for this connection, as
		 * we cannot have pairs across connections
		 */
		pair_cnt += MAX(conn_snk_cnt, conn_src_cnt);
	}

	if (pair_cnt == 0U) {
		shell_error(sh, "No streams to setup");

		return -ENOEXEC;
	}

	cap_initiator_unicast_audio_start_param.count = stream_cnt;

	cap_initiator_unicast_group_param.params_count = pair_cnt;
	cap_initiator_unicast_group_param.params = cap_initiator_unicast_group_pair_params;

	if (default_unicast_group.cap_group == NULL) {
		err = bt_cap_unicast_group_create(&cap_initiator_unicast_group_param,
						  &default_unicast_group.cap_group);
		if (err != 0) {
			shell_print(sh, "Failed to create group: %d", err);

			return -ENOEXEC;
		}

		default_unicast_group.is_cap = true;
	} else if (group_change_requested) {
		err = bt_cap_unicast_group_reconfig(default_unicast_group.cap_group,
						    &cap_initiator_unicast_group_param);
		if (err != 0) {
			shell_error(sh, "Failed to reconfigure group: %d", err);

			return -ENOEXEC;
		}
	} else {
		/* No group reconfiguration requested */
	}

	shell_print(sh, "Starting %zu streams", cap_initiator_unicast_audio_start_param.count);

	err = bt_cap_initiator_unicast_audio_start(&cap_initiator_unicast_audio_start_param);
	if (err != 0) {
		shell_print(sh, "Failed to start unicast audio: %d", err);

		return -ENOEXEC;
	}

	return 0;
}

static int cmd_cap_initiator_unicast_list(const struct shell *sh, size_t argc, char *argv[])
{
	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	for (size_t i = 0U; i < ARRAY_SIZE(unicast_streams); i++) {
		if (unicast_streams[i].stream.bap_stream.conn == NULL) {
			break;
		}

		shell_print(sh, "Stream #%zu: %p", i, &unicast_streams[i].stream);
	}
	return 0;
}

static int cmd_cap_initiator_unicast_update(const struct shell *sh, size_t argc, char *argv[])
{
	struct bt_cap_unicast_audio_update_stream_param
		stream_params[CAP_UNICAST_CLIENT_STREAM_COUNT] = {0};
	struct bt_cap_unicast_audio_update_param param = {0};
	int err = 0;

	if (default_conn == NULL) {
		shell_error(sh, "Not connected");
		return -ENOEXEC;
	}

	if (argc == 2 && strcmp(argv[1], "all") == 0) {
		for (size_t i = 0U; i < ARRAY_SIZE(unicast_streams); i++) {
			struct bt_cap_stream *stream = &unicast_streams[i].stream;
			struct shell_stream *uni_stream =
				CONTAINER_OF(stream, struct shell_stream, stream);
			struct bt_bap_ep_info ep_info;

			if (stream->bap_stream.conn == NULL) {
				break;
			}

			err = bt_bap_ep_get_info(stream->bap_stream.ep, &ep_info);
			if (err != 0) {
				shell_error(sh, "Failed to get endpoint info: %d", err);

				return -ENOEXEC;
			}

			stream_params[param.count].stream = stream;

			if (ep_info.dir == BT_AUDIO_DIR_SINK) {
				copy_unicast_stream_preset(uni_stream, &default_sink_preset);
			} else {
				copy_unicast_stream_preset(uni_stream, &default_source_preset);
			}

			stream_params[param.count].meta = uni_stream->codec_cfg.meta;
			stream_params[param.count].meta_len = uni_stream->codec_cfg.meta_len;

			param.count++;
		}

	} else {
		for (size_t i = 1U; i < argc; i++) {
			struct bt_cap_stream *stream = (void *)shell_strtoul(argv[i], 16, &err);
			struct shell_stream *uni_stream =
				CONTAINER_OF(stream, struct shell_stream, stream);
			struct bt_bap_ep_info ep_info;

			if (err != 0) {
				shell_error(sh, "Failed to parse stream argument %s: %d", argv[i],
					    err);

				return err;
			}

			if (!PART_OF_ARRAY(unicast_streams, stream)) {
				shell_error(sh, "Pointer %p is not a CAP stream pointer", stream);

				return -ENOEXEC;
			}

			err = bt_bap_ep_get_info(stream->bap_stream.ep, &ep_info);
			if (err != 0) {
				shell_error(sh, "Failed to get endpoint info: %d", err);

				return -ENOEXEC;
			}

			stream_params[param.count].stream = stream;

			if (ep_info.dir == BT_AUDIO_DIR_SINK) {
				copy_unicast_stream_preset(uni_stream, &default_sink_preset);
			} else {
				copy_unicast_stream_preset(uni_stream, &default_source_preset);
			}

			stream_params[param.count].meta = uni_stream->codec_cfg.meta;
			stream_params[param.count].meta_len = uni_stream->codec_cfg.meta_len;

			param.count++;
		}
	}

	if (param.count == 0) {
		shell_error(sh, "No streams to update");

		return -ENOEXEC;
	}

	param.stream_params = stream_params;
	param.type = BT_CAP_SET_TYPE_AD_HOC;

	shell_print(sh, "Updating %zu streams", param.count);

	err = bt_cap_initiator_unicast_audio_update(&param);
	if (err != 0) {
		shell_print(sh, "Failed to update unicast audio: %d", err);
	}

	return err;
}

static int cmd_cap_initiator_unicast_stop(const struct shell *sh, size_t argc, char *argv[])
{
	struct bt_cap_stream *streams[CAP_UNICAST_CLIENT_STREAM_COUNT];
	struct bt_cap_unicast_audio_stop_param param = {0};
	int err = 0;

	if (default_conn == NULL) {
		shell_error(sh, "Not connected");
		return -ENOEXEC;
	}

	if (argc == 1) {
		for (size_t i = 0U; i < ARRAY_SIZE(unicast_streams); i++) {
			struct bt_cap_stream *stream = &unicast_streams[i].stream;
			struct bt_bap_ep_info ep_info;

			if (stream->bap_stream.conn == NULL) {
				break;
			}

			err = bt_bap_ep_get_info(stream->bap_stream.ep, &ep_info);
			if (err != 0) {
				shell_error(sh, "Failed to get endpoint info: %d", err);

				return -ENOEXEC;
			}

			streams[param.count] = stream;
			param.count++;
		}

	} else {
		for (size_t i = 1U; i < argc; i++) {
			struct bt_cap_stream *stream = (void *)shell_strtoul(argv[i], 16, &err);
			struct bt_bap_ep_info ep_info;

			if (err != 0) {
				shell_error(sh, "Failed to parse stream argument %s: %d", argv[i],
					    err);

				return err;
			}

			if (!PART_OF_ARRAY(unicast_streams, stream)) {
				shell_error(sh, "Pointer %p is not a CAP stream pointer", stream);

				return -ENOEXEC;
			}

			err = bt_bap_ep_get_info(stream->bap_stream.ep, &ep_info);
			if (err != 0) {
				shell_error(sh, "Failed to get endpoint info: %d", err);

				return -ENOEXEC;
			}

			streams[param.count] = stream;
			param.count++;
		}
	}

	if (param.count == 0) {
		shell_error(sh, "No streams to update");

		return -ENOEXEC;
	}

	param.streams = streams;
	param.type = BT_CAP_SET_TYPE_AD_HOC;
	param.release = true;

	err = bt_cap_initiator_unicast_audio_stop(&param);
	if (err != 0) {
		shell_print(sh, "Failed to update unicast audio: %d", err);
	}

	return err;
}

static int cmd_cap_initiator_unicast_cancel(const struct shell *sh, size_t argc, char *argv[])
{
	int err = 0;

	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	err = bt_cap_initiator_unicast_audio_cancel();
	if (err != 0) {
		shell_print(sh, "Failed to cancel unicast audio procedure: %d", err);
		return -ENOEXEC;
	}

	return 0;
}

static int cap_ac_unicast_start(const struct cap_unicast_ac_param *param,
				struct bt_conn *connected_conns[],
				struct shell_stream *snk_uni_streams[], size_t snk_cnt,
				struct shell_stream *src_uni_streams[], size_t src_cnt)
{
	struct bt_audio_codec_cfg *snk_codec_cfgs[BAP_UNICAST_AC_MAX_SNK] = {0};
	struct bt_audio_codec_cfg *src_codec_cfgs[BAP_UNICAST_AC_MAX_SRC] = {0};
	struct bt_cap_stream *snk_cap_streams[BAP_UNICAST_AC_MAX_SNK] = {0};
	struct bt_cap_stream *src_cap_streams[BAP_UNICAST_AC_MAX_SRC] = {0};
	struct bt_bap_ep *snk_eps[BAP_UNICAST_AC_MAX_SNK] = {0};
	struct bt_bap_ep *src_eps[BAP_UNICAST_AC_MAX_SRC] = {0};
	size_t snk_stream_cnt = 0U;
	size_t src_stream_cnt = 0U;
	size_t stream_cnt = 0U;
	size_t snk_ep_cnt = 0U;
	size_t src_ep_cnt = 0U;

	for (size_t i = 0U; i < param->conn_cnt; i++) {
		const struct cap_unicast_ac_conn_param *conn_param = &param->conn_param[i];
		__maybe_unused size_t conn_snk_ep_cnt = 0U;
		__maybe_unused size_t conn_src_ep_cnt = 0U;

		for (size_t j = 0U; j < conn_param->cis_cnt; j++) {
			const struct cap_unicast_ac_cis_param *cis_param =
				&conn_param->cis_param[j];

#if defined(CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK)
			if (cis_param->has_snk) {
				snk_eps[snk_ep_cnt] =
					snks[bt_conn_index(connected_conns[i])][conn_snk_ep_cnt];
				if (snk_eps[snk_ep_cnt] == NULL) {
					bt_shell_error("No sink[%zu][%zu] endpoint available", i,
						       conn_snk_ep_cnt);

					return -ENOEXEC;
				}
				conn_snk_ep_cnt++;
				snk_ep_cnt++;
			}
#endif /* CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK */

#if defined(CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC)
			if (cis_param->has_src) {
				src_eps[src_ep_cnt] =
					srcs[bt_conn_index(connected_conns[i])][conn_src_ep_cnt];
				if (src_eps[src_ep_cnt] == NULL) {
					bt_shell_error("No source[%zu][%zu] endpoint available", i,
						       conn_src_ep_cnt);

					return -ENOEXEC;
				}
				conn_src_ep_cnt++;
				src_ep_cnt++;
			}
#endif /* CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC */
		}
	}

	if (snk_ep_cnt != snk_cnt) {
		bt_shell_error("Sink endpoint and stream count mismatch: %zu != %zu", snk_ep_cnt,
			       snk_cnt);

		return -ENOEXEC;
	}

	if (src_ep_cnt != src_cnt) {
		bt_shell_error("Source endpoint and stream count mismatch: %zu != %zu", src_ep_cnt,
			       src_cnt);

		return -ENOEXEC;
	}

	(void)memset(cap_initiator_audio_start_stream_params, 0,
		     sizeof(cap_initiator_audio_start_stream_params));
	(void)memset(&cap_initiator_unicast_audio_start_param, 0,
		     sizeof(cap_initiator_unicast_audio_start_param));

	/* Setup arrays of parameters based on the preset for easier access. This also copies the
	 * preset so that we can modify them (e.g. update the metadata)
	 */
	for (size_t i = 0U; i < snk_cnt; i++) {
		snk_cap_streams[i] = &snk_uni_streams[i]->stream;
		snk_codec_cfgs[i] = &snk_uni_streams[i]->codec_cfg;
	}

	for (size_t i = 0U; i < src_cnt; i++) {
		src_cap_streams[i] = &src_uni_streams[i]->stream;
		src_codec_cfgs[i] = &src_uni_streams[i]->codec_cfg;
	}

	/* CAP Start */
	for (size_t i = 0U; i < param->conn_cnt; i++) {
		const struct cap_unicast_ac_conn_param *conn_param = &param->conn_param[i];

		for (size_t j = 0U; j < conn_param->cis_cnt; j++) {
			const struct cap_unicast_ac_cis_param *cis_param =
				&conn_param->cis_param[j];

			if (cis_param->has_snk) {
				struct bt_cap_unicast_audio_start_stream_param *stream_param =
					&cap_initiator_audio_start_stream_params[stream_cnt];

				stream_param->member.member = connected_conns[i];
				stream_param->codec_cfg = snk_codec_cfgs[snk_stream_cnt];
				stream_param->ep = snk_eps[snk_stream_cnt];
				stream_param->stream = snk_cap_streams[snk_stream_cnt];

				snk_stream_cnt++;
				stream_cnt++;
			}

			if (cis_param->has_src) {
				struct bt_cap_unicast_audio_start_stream_param *stream_param =
					&cap_initiator_audio_start_stream_params[stream_cnt];

				stream_param->member.member = connected_conns[i];
				stream_param->codec_cfg = src_codec_cfgs[src_stream_cnt];
				stream_param->ep = src_eps[src_stream_cnt];
				stream_param->stream = src_cap_streams[src_stream_cnt];

				src_stream_cnt++;
				stream_cnt++;
			}
		}
	}

	cap_initiator_unicast_audio_start_param.stream_params =
		cap_initiator_audio_start_stream_params;
	cap_initiator_unicast_audio_start_param.count = stream_cnt;
	cap_initiator_unicast_audio_start_param.type = BT_CAP_SET_TYPE_AD_HOC;

	return bt_cap_initiator_unicast_audio_start(&cap_initiator_unicast_audio_start_param);
}

static int set_unicast_codec_config(const struct shell *sh, struct shell_stream *sh_stream,
				    struct named_lc3_preset *preset,
				    enum bt_audio_location location, size_t conn_index,
				    size_t ep_index)
{
	enum bt_audio_location chan_alloc;
	int err;

	copy_unicast_stream_preset(sh_stream, preset);

	/* Some audio configuration requires multiple sink channels,
	 * so multiply the SDU based on the channel count
	 */
	sh_stream->qos.sdu *= bt_audio_get_chan_count(location);

	err = bt_audio_codec_cfg_get_chan_allocation(&sh_stream->codec_cfg, &chan_alloc, false);
	if (err != 0) {
		if (err == -ENODATA) {
			shell_info(sh, "Could not get channel allocation, defaulting to mono");
			chan_alloc = BT_AUDIO_LOCATION_MONO_AUDIO;
		} else {
			shell_error(sh, "Could not get channel allocation: %d", err);

			return err;
		}
	}

	if (chan_alloc != location) {
		shell_info(sh,
			   "[%zu][%zu]: Overwriting existing channel allocation 0x%08X with 0x%08X",
			   conn_index, ep_index, chan_alloc, location);

		err = bt_audio_codec_cfg_set_chan_allocation(&sh_stream->codec_cfg, location);
		if (err < 0) {
			return err;
		}
	}

	return 0;
}

static int cap_ac_create_unicast_group(const struct cap_unicast_ac_param *param,
				       struct shell_stream *snk_uni_streams[], size_t snk_cnt,
				       struct shell_stream *src_uni_streams[], size_t src_cnt)
{
	struct bt_cap_unicast_group_stream_param snk_group_stream_params[BAP_UNICAST_AC_MAX_SNK] = {
		0};
	struct bt_cap_unicast_group_stream_param src_group_stream_params[BAP_UNICAST_AC_MAX_SRC] = {
		0};
	struct bt_bap_qos_cfg *snk_qos[BAP_UNICAST_AC_MAX_SNK];
	struct bt_bap_qos_cfg *src_qos[BAP_UNICAST_AC_MAX_SRC];
	size_t snk_stream_cnt = 0U;
	size_t src_stream_cnt = 0U;
	size_t pair_cnt = 0U;
	int err;

	for (size_t i = 0U; i < snk_cnt; i++) {
		snk_qos[i] = &snk_uni_streams[i]->qos;
	}

	for (size_t i = 0U; i < src_cnt; i++) {
		src_qos[i] = &src_uni_streams[i]->qos;
	}

	(void)memset(&cap_initiator_unicast_group_pair_params, 0,
		     sizeof(cap_initiator_unicast_group_pair_params));
	(void)memset(&cap_initiator_unicast_group_param, 0,
		     sizeof(cap_initiator_unicast_group_param));

	/* Create Group
	 *
	 * First setup the individual stream parameters and then match them in pairs by connection
	 * and direction
	 */
	for (size_t i = 0U; i < snk_cnt; i++) {
		snk_group_stream_params[i].qos_cfg = snk_qos[i];
		snk_group_stream_params[i].stream =
			cap_stream_from_shell_stream(snk_uni_streams[i]);
	}
	for (size_t i = 0U; i < src_cnt; i++) {
		src_group_stream_params[i].qos_cfg = src_qos[i];
		src_group_stream_params[i].stream =
			cap_stream_from_shell_stream(src_uni_streams[i]);
	}

	for (size_t i = 0U; i < param->conn_cnt; i++) {
		const struct cap_unicast_ac_conn_param *conn_param = &param->conn_param[i];

		for (size_t j = 0U; j < conn_param->cis_cnt; j++) {
			const struct cap_unicast_ac_cis_param *cis_param =
				&conn_param->cis_param[j];
			struct bt_cap_unicast_group_stream_pair_param *stream_pair_param =
				&cap_initiator_unicast_group_pair_params[pair_cnt];

			if (cis_param->has_snk) {
				stream_pair_param->tx_param =
					&snk_group_stream_params[snk_stream_cnt];
				snk_stream_cnt++;
			} else {
				stream_pair_param->tx_param = NULL;
			}

			if (cis_param->has_src) {
				stream_pair_param->rx_param =
					&src_group_stream_params[src_stream_cnt];
				src_stream_cnt++;
			} else {
				stream_pair_param->rx_param = NULL;
			}

			pair_cnt++;
		}
	}

	cap_initiator_unicast_group_param.packing = BT_ISO_PACKING_SEQUENTIAL;
	cap_initiator_unicast_group_param.params = cap_initiator_unicast_group_pair_params;
	cap_initiator_unicast_group_param.params_count = pair_cnt;

	err = bt_cap_unicast_group_create(&cap_initiator_unicast_group_param,
					  &default_unicast_group.cap_group);
	if (err == 0) {
		default_unicast_group.is_cap = true;
	}

	return err;
}

int cap_ac_unicast(const struct shell *sh, const struct cap_unicast_ac_param *param)
{
	/* Allocate params large enough for any params, but only use what is required */
	struct bt_conn *connected_conns[BAP_UNICAST_AC_MAX_CONN] = {0};
	struct shell_stream *snk_uni_streams[BAP_UNICAST_AC_MAX_SNK];
	struct shell_stream *src_uni_streams[BAP_UNICAST_AC_MAX_SRC];
	size_t conn_avail_cnt;
	size_t total_snk_cnt;
	size_t total_src_cnt;
	size_t total_cis_cnt;
	size_t total_cnt;
	int err;

	if (default_unicast_group.cap_group != NULL) {
		shell_error(sh, "Unicast Group already exist, please delete first");
		return -ENOEXEC;
	}

	if (param->conn_cnt > BAP_UNICAST_AC_MAX_CONN) {
		shell_error(sh, "Invalid conn_cnt: %zu", param->conn_cnt);
		return -ENOEXEC;
	}

	total_cnt = 0U;
#if defined(CONFIG_BT_BAP_BROADCAST_SOURCE)
	if (default_source.handover_in_progress) {
		shell_error(sh, "Handover already in progress");

		return -ENOEXEC;
	}
#endif /* CONFIG_BT_BAP_BROADCAST_SOURCE */

	total_snk_cnt = 0U;
	total_src_cnt = 0U;
	total_cis_cnt = 0U;
	for (size_t i = 0U; i < param->conn_cnt; i++) {
		const struct cap_unicast_ac_conn_param *conn_param = &param->conn_param[i];

		if (conn_param->cis_cnt > BAP_UNICAST_AC_MAX_PAIR) {
			shell_error(sh, "Invalid param->conn_param[%zu].cis_cnt: %zu > max pair %u",
				    i, conn_param->cis_cnt, BAP_UNICAST_AC_MAX_PAIR);
			return -ENOEXEC;
		}

		/* Verify conn values */
		for (size_t j = 0U; j < conn_param->cis_cnt; j++) {
			const struct cap_unicast_ac_cis_param *cis_param =
				&conn_param->cis_param[j];

			if (!cis_param->has_snk && !cis_param->has_src) {
				shell_error(sh,
					    "Invalid param->conn_param[%zu].cis_param[%zu] has "
					    "neither snk nor src",
					    i, j);
				return -ENOEXEC;
			}

			if (cis_param->has_snk) {
				total_snk_cnt++;
				if (total_snk_cnt > BAP_UNICAST_AC_MAX_SNK) {
					shell_error(sh, "Invalid total_snk_cnt: %zu",
						    total_snk_cnt);
					return -ENOEXEC;
				}

				if (!IS_ENABLED(CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK)) {
					shell_error(sh,
						    "Invalid "
						    "param->conn_param[%zu].cis_param[%zu].has_snk",
						    i, j);
					return -ENOEXEC;
				}
			}

			if (cis_param->has_src) {
				total_src_cnt++;
				if (total_src_cnt > BAP_UNICAST_AC_MAX_SRC) {
					shell_error(sh, "Invalid total_src_cnt: %zu",
						    total_src_cnt);
					return -ENOEXEC;
				}

				if (!IS_ENABLED(CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC)) {
					shell_error(sh,
						    "Invalid "
						    "param->conn_param[%zu].cis_param[%zu].has_src",
						    i, j);
					return -ENOEXEC;
				}
			}

			total_cis_cnt++;
			if (total_cis_cnt > BAP_UNICAST_AC_MAX_PAIR) {
				shell_error(sh, "Invalid total_cis_cnt: %zu", total_cis_cnt);
				return -ENOEXEC;
			}

			total_cnt +=
				(cis_param->has_snk ? 1U : 0U) + (cis_param->has_src ? 1U : 0U);
			if (total_cnt > ARRAY_SIZE(unicast_streams)) {
				shell_error(sh, "Cannot start %zu streams (max supported is %zu)",
					    total_cnt, ARRAY_SIZE(unicast_streams));
				return -ENOEXEC;
			}
		}
	}

	/* Populate the array of connected connections */
	bt_conn_foreach(BT_CONN_TYPE_LE, populate_connected_conns, (void *)connected_conns);
	for (conn_avail_cnt = 0U; conn_avail_cnt < ARRAY_SIZE(connected_conns); conn_avail_cnt++) {
		if (connected_conns[conn_avail_cnt] == NULL) {
			break;
		}
	}

	if (conn_avail_cnt < param->conn_cnt) {
		shell_error(sh,
			    "Only %zu/%u connected devices, please connect additional devices for "
			    "this audio configuration",
			    conn_avail_cnt, param->conn_cnt);
		return -ENOEXEC;
	}

	/* Set all endpoints from multiple connections in a single array, and verify that the known
	 * endpoints matches the audio configuration
	 */
	total_cnt = 0U;
	total_snk_cnt = 0U;
	total_src_cnt = 0U;
	for (size_t i = 0U; i < param->conn_cnt; i++) {
		const struct cap_unicast_ac_conn_param *conn_param = &param->conn_param[i];

		/* Verify conn values */
		for (size_t j = 0U; j < conn_param->cis_cnt; j++) {
			const struct cap_unicast_ac_cis_param *cis_param =
				&conn_param->cis_param[j];

			if (!cis_param->has_snk && !cis_param->has_src) {
				shell_error(sh,
					    "Invalid param->conn_param[%zu].cis_param[%zu] has "
					    "neither snk nor src",
					    i, j);
				return -ENOEXEC;
			}

			if (cis_param->has_snk) {
				snk_uni_streams[total_snk_cnt] = &unicast_streams[total_cnt];

				err = set_unicast_codec_config(sh, snk_uni_streams[total_snk_cnt],
							       &default_sink_preset,
							       cis_param->snk_loc, i, j);
				if (err != 0) {
					shell_error(sh, "Failed to set codec configuration: %d",
						    err);

					return -ENOEXEC;
				}

				total_snk_cnt++;
				total_cnt++;
			}

			if (cis_param->has_src) {
				src_uni_streams[total_src_cnt] = &unicast_streams[total_cnt];

				err = set_unicast_codec_config(sh, src_uni_streams[total_src_cnt],
							       &default_source_preset,
							       cis_param->src_loc, i, j);
				if (err != 0) {
					shell_error(sh, "Failed to set codec configuration: %d",
						    err);

					return -ENOEXEC;
				}

				total_src_cnt++;
				total_cnt++;
			}
		}
	}

	err = cap_ac_create_unicast_group(param, snk_uni_streams, total_snk_cnt, src_uni_streams,
					  total_src_cnt);
	if (err != 0) {
		shell_error(sh, "Failed to create group: %d", err);

		return -ENOEXEC;
	}

	shell_print(sh, "Starting %zu streams for %s", total_snk_cnt + total_src_cnt, param->name);
	err = cap_ac_unicast_start(param, connected_conns, snk_uni_streams, total_snk_cnt,
				   src_uni_streams, total_src_cnt);
	if (err != 0) {
		shell_error(sh, "Failed to start unicast audio: %d", err);

		err = bt_cap_unicast_group_delete(default_unicast_group.cap_group);
		if (err != 0) {
			shell_error(sh, "Failed to delete group: %d", err);
		} else {
			default_unicast_group.cap_group = NULL;
			default_unicast_group.is_cap = false;
		}

		return -ENOEXEC;
	}

	return 0;
}

#if UNICAST_SINK_SUPPORTED
static int cmd_cap_ac_1(const struct shell *sh, size_t argc, char **argv)
{
	const struct cap_unicast_ac_param param = {
		.name = "AC_1",
		.conn_cnt = 1U,

		.conn_param[0].cis_cnt = 1U,

		.conn_param[0].cis_param[0].has_snk = true,
		.conn_param[0].cis_param[0].snk_loc = BT_AUDIO_LOCATION_MONO_AUDIO,
		.conn_param[0].cis_param[0].has_src = false,
	};

	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	return cap_ac_unicast(sh, &param);
}
#endif /* UNICAST_SINK_SUPPORTED */

#if UNICAST_SRC_SUPPORTED
static int cmd_cap_ac_2(const struct shell *sh, size_t argc, char **argv)
{
	const struct cap_unicast_ac_param param = {
		.name = "AC_2",
		.conn_cnt = 1U,

		.conn_param[0].cis_cnt = 1U,

		.conn_param[0].cis_param[0].has_snk = false,
		.conn_param[0].cis_param[0].has_src = true,
		.conn_param[0].cis_param[0].src_loc = BT_AUDIO_LOCATION_MONO_AUDIO,
	};

	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	return cap_ac_unicast(sh, &param);
}
#endif /* UNICAST_SRC_SUPPORTED */

#if UNICAST_SINK_SUPPORTED && UNICAST_SRC_SUPPORTED
static int cmd_cap_ac_3(const struct shell *sh, size_t argc, char **argv)
{
	const struct cap_unicast_ac_param param = {
		.name = "AC_3",
		.conn_cnt = 1U,

		.conn_param[0].cis_cnt = 1U,

		.conn_param[0].cis_param[0].has_snk = true,
		.conn_param[0].cis_param[0].snk_loc = BT_AUDIO_LOCATION_MONO_AUDIO,
		.conn_param[0].cis_param[0].has_src = true,
		.conn_param[0].cis_param[0].src_loc = BT_AUDIO_LOCATION_MONO_AUDIO,
	};

	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	return cap_ac_unicast(sh, &param);
}
#endif /* UNICAST_SINK_SUPPORTED && UNICAST_SRC_SUPPORTED */

#if UNICAST_SINK_SUPPORTED
static int cmd_cap_ac_4(const struct shell *sh, size_t argc, char **argv)
{
	const struct cap_unicast_ac_param param = {
		.name = "AC_4",
		.conn_cnt = 1,

		.conn_param[0].cis_cnt = 1U,

		.conn_param[0].cis_param[0].has_snk = true,
		.conn_param[0].cis_param[0].snk_loc =
			BT_AUDIO_LOCATION_FRONT_LEFT | BT_AUDIO_LOCATION_FRONT_RIGHT,
		.conn_param[0].cis_param[0].has_src = false,
	};

	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	return cap_ac_unicast(sh, &param);
}
#endif /* UNICAST_SINK_SUPPORTED */

#if UNICAST_SINK_SUPPORTED && UNICAST_SRC_SUPPORTED
static int cmd_cap_ac_5(const struct shell *sh, size_t argc, char **argv)
{
	const struct cap_unicast_ac_param param = {
		.name = "AC_5",
		.conn_cnt = 1U,

		.conn_param[0].cis_cnt = 1U,

		.conn_param[0].cis_param[0].has_snk = true,
		.conn_param[0].cis_param[0].snk_loc =
			BT_AUDIO_LOCATION_FRONT_LEFT | BT_AUDIO_LOCATION_FRONT_RIGHT,
		.conn_param[0].cis_param[0].has_src = true,
		.conn_param[0].cis_param[0].src_loc = BT_AUDIO_LOCATION_MONO_AUDIO,
	};

	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	return cap_ac_unicast(sh, &param);
}
#endif /* UNICAST_SINK_SUPPORTED && UNICAST_SRC_SUPPORTED */

#if UNICAST_SINK_SUPPORTED
#if CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK_COUNT > 1
static int cmd_cap_ac_6_i(const struct shell *sh, size_t argc, char **argv)
{
	const struct cap_unicast_ac_param param = {
		.name = "AC_6_I",
		.conn_cnt = 1U,

		.conn_param[0].cis_cnt = 2U,

		.conn_param[0].cis_param[0].has_snk = true,
		.conn_param[0].cis_param[0].snk_loc = BT_AUDIO_LOCATION_FRONT_LEFT,
		.conn_param[0].cis_param[0].has_src = false,

		.conn_param[0].cis_param[1].has_snk = true,
		.conn_param[0].cis_param[1].snk_loc = BT_AUDIO_LOCATION_FRONT_RIGHT,
		.conn_param[0].cis_param[1].has_src = false,
	};

	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	return cap_ac_unicast(sh, &param);
}
#endif /* CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK_COUNT > 1 */

#if CONFIG_BT_MAX_CONN >= 2
static int cmd_cap_ac_6_ii(const struct shell *sh, size_t argc, char **argv)
{
	const struct cap_unicast_ac_param param = {
		.name = "AC_6_II",
		.conn_cnt = 2U,

		.conn_param[0].cis_cnt = 1U,

		.conn_param[0].cis_param[0].has_snk = true,
		.conn_param[0].cis_param[0].snk_loc = BT_AUDIO_LOCATION_FRONT_LEFT,
		.conn_param[0].cis_param[0].has_src = false,

		.conn_param[1].cis_cnt = 1U,

		.conn_param[1].cis_param[0].has_snk = true,
		.conn_param[1].cis_param[0].snk_loc = BT_AUDIO_LOCATION_FRONT_RIGHT,
		.conn_param[1].cis_param[0].has_src = false,
	};

	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	return cap_ac_unicast(sh, &param);
}
#endif /* CONFIG_BT_MAX_CONN >= 2 */
#endif /* UNICAST_SINK_SUPPORTED */

#if UNICAST_SINK_SUPPORTED && UNICAST_SRC_SUPPORTED
static int cmd_cap_ac_7_i(const struct shell *sh, size_t argc, char **argv)
{
	const struct cap_unicast_ac_param param = {
		.name = "AC_7_I",
		.conn_cnt = 1U,

		.conn_param[0].cis_cnt = 2U,

		.conn_param[0].cis_param[0].has_snk = true,
		.conn_param[0].cis_param[0].snk_loc = BT_AUDIO_LOCATION_MONO_AUDIO,
		.conn_param[0].cis_param[0].has_src = false,

		.conn_param[0].cis_param[1].has_snk = false,
		.conn_param[0].cis_param[1].has_src = true,
		.conn_param[0].cis_param[1].src_loc = BT_AUDIO_LOCATION_MONO_AUDIO,
	};

	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	return cap_ac_unicast(sh, &param);
}

#if CONFIG_BT_MAX_CONN >= 2
static int cmd_cap_ac_7_ii(const struct shell *sh, size_t argc, char **argv)
{
	const struct cap_unicast_ac_param param = {
		.name = "AC_7_II",
		.conn_cnt = 2U,

		.conn_param[0].cis_cnt = 1U,

		.conn_param[0].cis_param[0].has_snk = true,
		.conn_param[0].cis_param[0].snk_loc = BT_AUDIO_LOCATION_MONO_AUDIO,
		.conn_param[0].cis_param[0].has_src = false,

		.conn_param[1].cis_cnt = 1U,

		.conn_param[1].cis_param[0].has_snk = false,
		.conn_param[1].cis_param[0].has_src = true,
		.conn_param[1].cis_param[0].src_loc = BT_AUDIO_LOCATION_MONO_AUDIO,
	};

	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	return cap_ac_unicast(sh, &param);
}
#endif /* CONFIG_BT_MAX_CONN >= 2 */

#if CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK_COUNT > 1
static int cmd_cap_ac_8_i(const struct shell *sh, size_t argc, char **argv)
{
	const struct cap_unicast_ac_param param = {
		.name = "AC_8_I",
		.conn_cnt = 1U,

		.conn_param[0].cis_cnt = 2U,

		.conn_param[0].cis_param[0].has_snk = true,
		.conn_param[0].cis_param[0].snk_loc = BT_AUDIO_LOCATION_FRONT_LEFT,
		.conn_param[0].cis_param[0].has_src = false,

		.conn_param[0].cis_param[1].has_snk = true,
		.conn_param[0].cis_param[1].snk_loc = BT_AUDIO_LOCATION_FRONT_RIGHT,
		.conn_param[0].cis_param[1].has_src = true,
		.conn_param[0].cis_param[1].src_loc = BT_AUDIO_LOCATION_MONO_AUDIO,
	};

	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	return cap_ac_unicast(sh, &param);
}
#endif /* CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK_COUNT > 1 */

#if CONFIG_BT_MAX_CONN >= 2
static int cmd_cap_ac_8_ii(const struct shell *sh, size_t argc, char **argv)
{
	const struct cap_unicast_ac_param param = {
		.name = "AC_8_II",
		.conn_cnt = 2U,

		.conn_param[0].cis_cnt = 1U,

		.conn_param[0].cis_param[0].has_snk = true,
		.conn_param[0].cis_param[0].snk_loc = BT_AUDIO_LOCATION_FRONT_LEFT,
		.conn_param[0].cis_param[0].has_src = false,

		.conn_param[1].cis_cnt = 1U,

		.conn_param[1].cis_param[0].has_snk = true,
		.conn_param[1].cis_param[0].snk_loc = BT_AUDIO_LOCATION_FRONT_RIGHT,
		.conn_param[1].cis_param[0].has_src = true,
		.conn_param[1].cis_param[0].src_loc = BT_AUDIO_LOCATION_MONO_AUDIO,
	};

	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	return cap_ac_unicast(sh, &param);
}
#endif /* CONFIG_BT_MAX_CONN >= 2 */

#if CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC_COUNT > 1
static int cmd_cap_ac_9_i(const struct shell *sh, size_t argc, char **argv)
{
	const struct cap_unicast_ac_param param = {
		.name = "AC_9_I",
		.conn_cnt = 1U,

		.conn_param[0].cis_cnt = 2U,

		.conn_param[0].cis_param[0].has_snk = false,
		.conn_param[0].cis_param[0].has_src = true,
		.conn_param[0].cis_param[0].src_loc = BT_AUDIO_LOCATION_FRONT_LEFT,

		.conn_param[0].cis_param[1].has_snk = false,
		.conn_param[0].cis_param[1].has_src = true,
		.conn_param[0].cis_param[1].src_loc = BT_AUDIO_LOCATION_FRONT_RIGHT,
	};

	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	return cap_ac_unicast(sh, &param);
}
#endif /* CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC_COUNT > 1 */

#if CONFIG_BT_MAX_CONN >= 2 && CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC_COUNT > 1
static int cmd_cap_ac_9_ii(const struct shell *sh, size_t argc, char **argv)
{
	const struct cap_unicast_ac_param param = {
		.name = "AC_9_II",
		.conn_cnt = 2U,

		.conn_param[0].cis_cnt = 1U,

		.conn_param[0].cis_param[0].has_snk = false,
		.conn_param[0].cis_param[0].has_src = true,
		.conn_param[0].cis_param[0].src_loc = BT_AUDIO_LOCATION_FRONT_LEFT,

		.conn_param[1].cis_cnt = 1U,

		.conn_param[1].cis_param[0].has_snk = false,
		.conn_param[1].cis_param[0].has_src = true,
		.conn_param[1].cis_param[0].src_loc = BT_AUDIO_LOCATION_FRONT_RIGHT,
	};

	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	return cap_ac_unicast(sh, &param);
}
#endif /* CONFIG_BT_MAX_CONN >= 2 && CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC_COUNT > 1 */

#if CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC_COUNT > 1
static int cmd_cap_ac_10(const struct shell *sh, size_t argc, char **argv)
{
	const struct cap_unicast_ac_param param = {
		.name = "AC_10",
		.conn_cnt = 1U,

		.conn_param[0].cis_cnt = 1U,

		.conn_param[0].cis_param[0].has_snk = false,
		.conn_param[0].cis_param[0].has_src = true,
		.conn_param[0].cis_param[0].src_loc =
			BT_AUDIO_LOCATION_FRONT_LEFT | BT_AUDIO_LOCATION_FRONT_RIGHT,
	};

	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	return cap_ac_unicast(sh, &param);
}
#endif /* CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC_COUNT > 1 */

#if CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK_COUNT > 1 && CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC_COUNT > 1
static int cmd_cap_ac_11_i(const struct shell *sh, size_t argc, char **argv)
{
	const struct cap_unicast_ac_param param = {
		.name = "AC_11_I",
		.conn_cnt = 1U,

		.conn_param[0].cis_cnt = 2U,

		.conn_param[0].cis_param[0].has_snk = true,
		.conn_param[0].cis_param[0].snk_loc = BT_AUDIO_LOCATION_FRONT_LEFT,
		.conn_param[0].cis_param[0].has_src = true,
		.conn_param[0].cis_param[0].src_loc = BT_AUDIO_LOCATION_FRONT_LEFT,

		.conn_param[0].cis_param[1].has_snk = true,
		.conn_param[0].cis_param[1].snk_loc = BT_AUDIO_LOCATION_FRONT_RIGHT,
		.conn_param[0].cis_param[1].has_src = true,
		.conn_param[0].cis_param[1].src_loc = BT_AUDIO_LOCATION_FRONT_RIGHT,
	};

	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	return cap_ac_unicast(sh, &param);
}
#endif /* CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK_COUNT > 1 &&                                        \
	* CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC_COUNT > 1                                           \
	*/

#if CONFIG_BT_MAX_CONN >= 2
static int cmd_cap_ac_11_ii(const struct shell *sh, size_t argc, char **argv)
{
	const struct cap_unicast_ac_param param = {
		.name = "AC_11_II",
		.conn_cnt = 2U,

		.conn_param[0].cis_cnt = 1U,

		.conn_param[0].cis_param[0].has_snk = true,
		.conn_param[0].cis_param[0].snk_loc = BT_AUDIO_LOCATION_FRONT_LEFT,
		.conn_param[0].cis_param[0].has_src = true,
		.conn_param[0].cis_param[0].src_loc = BT_AUDIO_LOCATION_FRONT_LEFT,

		.conn_param[1].cis_cnt = 1U,

		.conn_param[1].cis_param[0].has_snk = true,
		.conn_param[1].cis_param[0].snk_loc = BT_AUDIO_LOCATION_FRONT_RIGHT,
		.conn_param[1].cis_param[0].has_src = true,
		.conn_param[1].cis_param[0].src_loc = BT_AUDIO_LOCATION_FRONT_RIGHT,
	};

	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	return cap_ac_unicast(sh, &param);
}
#endif /* CONFIG_BT_MAX_CONN >= 2 */
#endif /* UNICAST_SINK_SUPPORTED && UNICAST_SRC_SUPPORTED */
#endif /* CONFIG_BT_BAP_UNICAST_CLIENT */

#if defined(CONFIG_BT_BAP_BROADCAST_SOURCE)

struct bt_cap_initiator_broadcast_stream_param
	cap_initiator_broadcast_stream_params[MAX_CAP_BROADCAST_STREAMS];
struct bt_cap_initiator_broadcast_subgroup_param cap_initiator_broadcast_subgroup_param;
struct bt_cap_initiator_broadcast_create_param cap_initiator_broadcast_create_param;

static int cmd_broadcast_start(const struct shell *sh, size_t argc, char *argv[])
{
	struct bt_le_ext_adv *adv = adv_sets[selected_adv];
	int err;

	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	if (adv == NULL) {
		shell_info(sh, "Extended advertising set is NULL");

		return -ENOEXEC;
	}

	if (default_source.handover_in_progress) {
		shell_info(sh, "CAP Handover in progress");

		return -ENOEXEC;
	}

	if (default_source.cap_source == NULL || !default_source.is_cap) {
		shell_info(sh, "CAP Broadcast source not created");

		return -ENOEXEC;
	}

	err = bt_cap_initiator_broadcast_audio_start(default_source.cap_source,
						     adv_sets[selected_adv]);
	if (err != 0) {
		shell_error(sh, "Unable to start broadcast source: %d", err);

		return -ENOEXEC;
	}

	return 0;
}

static int cmd_broadcast_update(const struct shell *sh, size_t argc, char *argv[])
{
	uint8_t meta[CONFIG_BT_AUDIO_CODEC_CFG_MAX_METADATA_SIZE];
	size_t len;
	int err;

	ARG_UNUSED(argc);

	if (default_source.handover_in_progress) {
		shell_info(sh, "CAP Handover in progress");

		return -ENOEXEC;
	}

	if (default_source.cap_source == NULL || !default_source.is_cap) {
		shell_info(sh, "CAP Broadcast source not created");

		return -ENOEXEC;
	}

	len = hex2bin(argv[1], strlen(argv[1]), meta, sizeof(meta));
	if (len == 0U) {
		shell_print(sh, "Unable to parse metadata (len was %zu, max len is %d)",
			    strlen(argv[1]) / 2U + strlen(argv[1]) % 2U,
			    CONFIG_BT_AUDIO_CODEC_CFG_MAX_METADATA_SIZE);

		return -ENOEXEC;
	}

	err = bt_cap_initiator_broadcast_audio_update(default_source.cap_source, meta, len);
	if (err != 0) {
		shell_error(sh, "Unable to update broadcast source: %d", err);

		return -ENOEXEC;
	}

	shell_print(sh, "CAP Broadcast source updated with new metadata. Update the advertised "
			"base via `bt per-adv-data`");

	return 0;
}

static int cmd_broadcast_stop(const struct shell *sh, size_t argc, char *argv[])
{
	int err;

	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	if (default_source.handover_in_progress) {
		shell_info(sh, "CAP Handover in progress");

		return -ENOEXEC;
	}

	if (default_source.cap_source == NULL || !default_source.is_cap) {
		shell_info(sh, "CAP Broadcast source not created");

		return -ENOEXEC;
	}

	err = bt_cap_initiator_broadcast_audio_stop(default_source.cap_source);
	if (err != 0) {
		shell_error(sh, "Unable to stop broadcast source: %d", err);

		return -ENOEXEC;
	}

	default_source.adv_sid = BT_GAP_SID_INVALID;

	return 0;
}

static int cmd_broadcast_delete(const struct shell *sh, size_t argc, char *argv[])
{
	int err;

	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	if (IS_ENABLED(CONFIG_BT_CAP_HANDOVER) && default_source.handover_in_progress) {
		shell_info(sh, "CAP Handover in progress");

		return -ENOEXEC;
	}

	if (default_source.cap_source == NULL || !default_source.is_cap) {
		shell_info(sh, "CAP Broadcast source not created");

		return -ENOEXEC;
	}

	err = bt_cap_initiator_broadcast_audio_delete(default_source.cap_source);
	if (err != 0) {
		shell_error(sh, "Unable to stop broadcast source: %d", err);

		return -ENOEXEC;
	}

	default_source.cap_source = NULL;
	default_source.is_cap = false;
	default_source.broadcast_id = BT_BAP_INVALID_BROADCAST_ID;
	default_source.adv_sid = BT_GAP_SID_INVALID;

	return 0;
}

static int set_broadcast_codec_config(const struct shell *sh, struct broadcast_source *source,
				      struct named_lc3_preset *preset, size_t stream_cnt,
				      size_t chan_cnt)
{
	const size_t total_chan_cnt = stream_cnt * chan_cnt;
	enum bt_audio_location new_chan_alloc;
	enum bt_audio_location chan_alloc;
	int err;

	copy_broadcast_source_preset(source, preset);

	if (stream_cnt == 1U && chan_cnt > 1U) {
		/* If there is more than a single channel in a single stream, we multiply the SDU by
		 * the number of channels to be able to send multiple frames per SDU
		 */
		if (source->qos.sdu * chan_cnt > BT_ISO_MAX_SDU) {

			shell_error(sh,
				    "Could not set SDU size for chan_cnt %zu that would result in "
				    "SDU of size %u",
				    chan_cnt, source->qos.sdu * chan_cnt);
			return -EINVAL;
		}

		source->qos.sdu *= chan_cnt;
	} else {
		if (stream_cnt > 1U && chan_cnt > 1U) {
			shell_error(sh,
				    "Could not set SDU size for stream_cnt %zu and chan_cnt %zu",
				    stream_cnt, chan_cnt);

			return -EINVAL;
		}
	}

	if (total_chan_cnt == 1U) {
		/* If a broadcast source has 1 channel, we make it mono */
		new_chan_alloc = BT_AUDIO_LOCATION_MONO_AUDIO;
	} else if (total_chan_cnt == 2U) {
		/* If a broadcast source has 2 channels, we make it stereo */
		new_chan_alloc = BT_AUDIO_LOCATION_FRONT_LEFT | BT_AUDIO_LOCATION_FRONT_RIGHT;
	} else {
		shell_error(sh, "Could not set chan alloc for stream_cnt %zu and chan_cnt %zu",
			    stream_cnt, chan_cnt);

		return -EINVAL;
	}

	err = bt_audio_codec_cfg_get_chan_allocation(&source->codec_cfg, &chan_alloc, false);
	if (err != 0) {
		if (err == -ENODATA) {
			shell_info(
				sh,
				"Could not get broadcast channel allocation, defaulting to mono");
			chan_alloc = BT_AUDIO_LOCATION_MONO_AUDIO;
		} else {
			shell_error(sh, "Could not get channel allocation: %d", err);

			return err;
		}
	}

	if (chan_alloc != new_chan_alloc) {
		shell_info(sh,
			   "Overwriting existing broadcast channel allocation 0x%08X with 0x%08X "
			   "for chan_cnt %zu",
			   chan_alloc, new_chan_alloc, chan_cnt);

		err = bt_audio_codec_cfg_set_chan_allocation(&source->codec_cfg, new_chan_alloc);
		if (err < 0) {
			return err;
		}
	}

	return 0;
}

int cap_ac_broadcast(const struct shell *sh, size_t argc, char **argv,
		     const struct bap_broadcast_ac_param *param)
{
	uint8_t right_data[] = {
		BT_AUDIO_CODEC_DATA(BT_AUDIO_CODEC_CFG_CHAN_ALLOC, BT_AUDIO_LOCATION_FRONT_RIGHT)};
	uint8_t left_data[] = {
		BT_AUDIO_CODEC_DATA(BT_AUDIO_CODEC_CFG_CHAN_ALLOC, BT_AUDIO_LOCATION_FRONT_LEFT)};
	struct bt_le_ext_adv_info adv_info;
	uint32_t broadcast_id = 0U;
	struct bt_le_ext_adv *adv;
	int err;

	ARG_UNUSED(argc);
	ARG_UNUSED(argv);

	if (default_source.cap_source != NULL) {
		shell_error(sh, "Broadcast Source already created, please delete first");
		return -ENOEXEC;
	}

	if (IS_ENABLED(CONFIG_BT_CAP_HANDOVER) && default_source.handover_in_progress) {
		shell_info(sh, "CAP Handover in progress");

		return -ENOEXEC;
	}

	adv = adv_sets[selected_adv];
	if (adv == NULL) {
		shell_error(sh, "Extended advertising set is NULL");
		return -ENOEXEC;
	}

	err = bt_le_ext_adv_get_info(adv, &adv_info);
	if (err != 0) {
		shell_error(sh, "Failed to get adv info: %d", err);
		return -ENOEXEC;
	}

	err = bt_rand(&broadcast_id, BT_AUDIO_BROADCAST_ID_SIZE);
	if (err != 0) {
		bt_shell_error("Unable to generate broadcast ID: %d", err);

		return -ENOEXEC;
	}

	shell_print(sh, "Generated broadcast_id 0x%06X", broadcast_id);

	err = set_broadcast_codec_config(sh, &default_source, &default_broadcast_source_preset,
					 param->stream_cnt, param->chan_cnt);
	if (err != 0) {
		shell_error(sh, "Failed to set codec configuration: %d", err);

		return -ENOEXEC;
	}

	(void)memset(cap_initiator_broadcast_stream_params, 0,
		     sizeof(cap_initiator_broadcast_stream_params));
	(void)memset(&cap_initiator_broadcast_subgroup_param, 0,
		     sizeof(cap_initiator_broadcast_subgroup_param));
	(void)memset(&cap_initiator_broadcast_create_param, 0,
		     sizeof(cap_initiator_broadcast_create_param));

	for (size_t i = 0U; i < param->stream_cnt; i++) {
		struct bt_cap_initiator_broadcast_stream_param *stream_param =
			&cap_initiator_broadcast_stream_params[i];

		stream_param->stream = &broadcast_source_streams[i].stream;

		if (param->stream_cnt > 1U) {
			if (i == 0U) {
				stream_param->data_len = ARRAY_SIZE(left_data);
				stream_param->data = left_data;
			} else if (i == 1U) {
				stream_param->data_len = ARRAY_SIZE(right_data);
				stream_param->data = right_data;
			}
		}
	}

	cap_initiator_broadcast_subgroup_param.stream_count = param->stream_cnt;
	cap_initiator_broadcast_subgroup_param.stream_params =
		cap_initiator_broadcast_stream_params;
	cap_initiator_broadcast_subgroup_param.codec_cfg = &default_source.codec_cfg;
	cap_initiator_broadcast_create_param.subgroup_count = 1U;
	cap_initiator_broadcast_create_param.subgroup_params =
		&cap_initiator_broadcast_subgroup_param;
	cap_initiator_broadcast_create_param.qos = &default_source.qos;

	err = bt_cap_initiator_broadcast_audio_create(&cap_initiator_broadcast_create_param,
						      &default_source.cap_source);
	if (err != 0) {
		shell_error(sh, "Failed to create broadcast source: %d", err);

		return -ENOEXEC;
	}

	/* We don't start the broadcast source here, because in order to populate the BASE in the
	 * periodic advertising data, the broadcast source needs to be created but not started.
	 */
	shell_print(sh,
		    "CAP Broadcast source for %s created. "
		    "Start via `cap_initiator broadcast_start`, "
		    "and update / set the base via `bt per-adv data`",
		    param->name);
	default_source.is_cap = true;
	default_source.broadcast_id = broadcast_id;
	default_source.addr_type = adv_info.addr->type;
	default_source.adv_sid = adv_info.sid;

	return 0;
}

static int cmd_cap_ac_12(const struct shell *sh, size_t argc, char **argv)
{
	const struct bap_broadcast_ac_param param = {
		.name = "AC_12",
		.stream_cnt = 1U,
		.chan_cnt = 1U,
	};

	return cap_ac_broadcast(sh, argc, argv, &param);
}

#if CONFIG_BT_BAP_BROADCAST_SRC_STREAM_COUNT > 1
static int cmd_cap_ac_13(const struct shell *sh, size_t argc, char **argv)
{
	const struct bap_broadcast_ac_param param = {
		.name = "AC_13",
		.stream_cnt = 2U,
		.chan_cnt = 1U,
	};

	return cap_ac_broadcast(sh, argc, argv, &param);
}
#endif /* CONFIG_BT_BAP_BROADCAST_SRC_STREAM_COUNT > 1 */

static int cmd_cap_ac_14(const struct shell *sh, size_t argc, char **argv)
{
	const struct bap_broadcast_ac_param param = {
		.name = "AC_14",
		.stream_cnt = 1U,
		.chan_cnt = 2U,
	};

	return cap_ac_broadcast(sh, argc, argv, &param);
}
#endif /* CONFIG_BT_BAP_BROADCAST_SOURCE */

static int cmd_cap_initiator(const struct shell *sh, size_t argc, char **argv)
{
	if (argc > 1) {
		shell_error(sh, "%s unknown parameter: %s", argv[0], argv[1]);
	} else {
		shell_error(sh, "%s Missing subcommand", argv[0]);
	}

	return -ENOEXEC;
}

#if defined(CONFIG_BT_ISO_TEST_PARAMS)
#define HELP_CIG_TEST_PARAMS " [iso_interval <interval>] [c_to_p_ft <ft>] [p_to_c_ft <ft>]"
#else
#define HELP_CIG_TEST_PARAMS ""
#endif /* CONFIG_BT_ISO_TEST_PARAMS */

SHELL_STATIC_SUBCMD_SET_CREATE(
	cap_initiator_cmds,
#if defined(CONFIG_BT_BAP_UNICAST_CLIENT)
	SHELL_CMD_ARG(discover, NULL, "Discover CAS", cmd_cap_initiator_discover, 1, 0),
	SHELL_CMD_ARG(unicast_start, NULL,
		      "Unicast Start [csip] [sinks <cnt> (default 1)] "
		      "[sources <cnt> (default 1)] "
		      "[conns (<cnt> | all) (default 1)] [packing <packing>]" HELP_CIG_TEST_PARAMS,
		      cmd_cap_initiator_unicast_start, 1,
		      IS_ENABLED(CONFIG_BT_ISO_TEST_PARAMS) ? 15 : 9),
	SHELL_CMD_ARG(unicast_list, NULL, "Unicast list streams", cmd_cap_initiator_unicast_list, 1,
		      0),
	SHELL_CMD_ARG(unicast_update, NULL, "Unicast Update <all | stream [stream [stream...]]>",
		      cmd_cap_initiator_unicast_update, 2, CAP_UNICAST_CLIENT_STREAM_COUNT),
	SHELL_CMD_ARG(unicast_stop, NULL,
		      "Unicast stop streams [stream [stream [stream...]]] (all by default)",
		      cmd_cap_initiator_unicast_stop, 1, CAP_UNICAST_CLIENT_STREAM_COUNT),
	SHELL_CMD_ARG(unicast_cancel, NULL, "Unicast cancel current procedure",
		      cmd_cap_initiator_unicast_cancel, 1, 0),
#if UNICAST_SINK_SUPPORTED
	SHELL_CMD_ARG(ac_1, NULL, "Unicast audio configuration 1", cmd_cap_ac_1, 1, 0),
#endif /* UNICAST_SINK_SUPPORTED */
#if UNICAST_SRC_SUPPORTED
	SHELL_CMD_ARG(ac_2, NULL, "Unicast audio configuration 2", cmd_cap_ac_2, 1, 0),
#endif /* UNICAST_SRC_SUPPORTED */
#if UNICAST_SINK_SUPPORTED && UNICAST_SRC_SUPPORTED
	SHELL_CMD_ARG(ac_3, NULL, "Unicast audio configuration 3", cmd_cap_ac_3, 1, 0),
#endif /* UNICAST_SINK_SUPPORTED && UNICAST_SRC_SUPPORTED */
#if UNICAST_SINK_SUPPORTED
	SHELL_CMD_ARG(ac_4, NULL, "Unicast audio configuration 4", cmd_cap_ac_4, 1, 0),
#endif /* UNICAST_SINK_SUPPORTED */
#if UNICAST_SINK_SUPPORTED && UNICAST_SRC_SUPPORTED
	SHELL_CMD_ARG(ac_5, NULL, "Unicast audio configuration 5", cmd_cap_ac_5, 1, 0),
#endif /* UNICAST_SINK_SUPPORTED && UNICAST_SRC_SUPPORTED */
#if UNICAST_SINK_SUPPORTED
#if CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK_COUNT > 1
	SHELL_CMD_ARG(ac_6_i, NULL, "Unicast audio configuration 6(i)", cmd_cap_ac_6_i, 1, 0),
#endif /* CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK_COUNT > 1 */
#if CONFIG_BT_MAX_CONN >= 2
	SHELL_CMD_ARG(ac_6_ii, NULL, "Unicast audio configuration 6(ii)", cmd_cap_ac_6_ii, 1, 0),
#endif /* CONFIG_BT_MAX_CONN >= 2 */
#endif /* UNICAST_SINK_SUPPORTED */
#if UNICAST_SINK_SUPPORTED && UNICAST_SRC_SUPPORTED
	SHELL_CMD_ARG(ac_7_i, NULL, "Unicast audio configuration 7(i)", cmd_cap_ac_7_i, 1, 0),
#if CONFIG_BT_MAX_CONN >= 2
	SHELL_CMD_ARG(ac_7_ii, NULL, "Unicast audio configuration 7(ii)", cmd_cap_ac_7_ii, 1, 0),
#endif /* CONFIG_BT_MAX_CONN >= 2 */
#if CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK_COUNT > 1
	SHELL_CMD_ARG(ac_8_i, NULL, "Unicast audio configuration 8(i)", cmd_cap_ac_8_i, 1, 0),
#endif /* CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK_COUNT > 1 */
#if CONFIG_BT_MAX_CONN >= 2
	SHELL_CMD_ARG(ac_8_ii, NULL, "Unicast audio configuration 8(ii)", cmd_cap_ac_8_ii, 1, 0),
#endif /* CONFIG_BT_MAX_CONN >= 2 */
#if UNICAST_SRC_SUPPORTED
#if CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC_COUNT > 1
	SHELL_CMD_ARG(ac_9_i, NULL, "Unicast audio configuration 9(i)", cmd_cap_ac_9_i, 1, 0),
#endif /* CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC_COUNT > 1 */
#if CONFIG_BT_MAX_CONN >= 2
	SHELL_CMD_ARG(ac_9_ii, NULL, "Unicast audio configuration 9(ii)", cmd_cap_ac_9_ii, 1, 0),
#endif /* CONFIG_BT_MAX_CONN >= 2 */
	SHELL_CMD_ARG(ac_10, NULL, "Unicast audio configuration 10", cmd_cap_ac_10, 1, 0),
#endif /* UNICAST_SRC_SUPPORTED */
#if CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK_COUNT > 1 && CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC_COUNT > 1
	SHELL_CMD_ARG(ac_11_i, NULL, "Unicast audio configuration 11(i)", cmd_cap_ac_11_i, 1, 0),
#endif /* CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SNK_COUNT > 1 &&                                        \
	* CONFIG_BT_BAP_UNICAST_CLIENT_ASE_SRC_COUNT > 1                                           \
	*/
#if CONFIG_BT_MAX_CONN >= 2
	SHELL_CMD_ARG(ac_11_ii, NULL, "Unicast audio configuration 11(ii)", cmd_cap_ac_11_ii, 1, 0),
#endif /* CONFIG_BT_MAX_CONN >= 2 */
#endif /* UNICAST_SINK_SUPPORTED && UNICAST_SRC_SUPPORTED */
#endif /* CONFIG_BT_BAP_UNICAST_CLIENT */
#if defined(CONFIG_BT_BAP_BROADCAST_SOURCE)
	SHELL_CMD_ARG(broadcast_start, NULL, "", cmd_broadcast_start, 1, 0),
	SHELL_CMD_ARG(broadcast_update, NULL, "<meta>", cmd_broadcast_update, 2, 0),
	SHELL_CMD_ARG(broadcast_stop, NULL, "", cmd_broadcast_stop, 1, 0),
	SHELL_CMD_ARG(broadcast_delete, NULL, "", cmd_broadcast_delete, 1, 0),
	SHELL_CMD_ARG(ac_12, NULL, "Broadcast audio configuration 12", cmd_cap_ac_12, 1, 0),
#if CONFIG_BT_BAP_BROADCAST_SRC_STREAM_COUNT > 1
	SHELL_CMD_ARG(ac_13, NULL, "Broadcast audio configuration 13", cmd_cap_ac_13, 1, 0),
#endif /* CONFIG_BT_BAP_BROADCAST_SRC_STREAM_COUNT > 1 */
	SHELL_CMD_ARG(ac_14, NULL, "Broadcast audio configuration 14", cmd_cap_ac_14, 1, 0),
#endif /* CONFIG_BT_BAP_BROADCAST_SOURCE */
	SHELL_SUBCMD_SET_END);

SHELL_CMD_ARG_REGISTER(cap_initiator, &cap_initiator_cmds, "Bluetooth CAP initiator shell commands",
		       cmd_cap_initiator, 1, 1);

size_t cap_initiator_pa_data_add(struct bt_data *data_array, const size_t data_array_size)
{
#if defined(CONFIG_BT_BAP_BROADCAST_SOURCE)
	if (default_source.cap_source != NULL && default_source.is_cap) {
		/* Required size of the buffer depends on what has been
		 * configured. We just use the maximum size possible.
		 */
		NET_BUF_SIMPLE_DEFINE_STATIC(base_buf, UINT8_MAX);
		int err;

		if (data_array_size == 0U) {
			bt_shell_warn("No space for CAP BASE");

			return 0U;
		}

		net_buf_simple_reset(&base_buf);

		err = bt_cap_initiator_broadcast_get_base(default_source.cap_source, &base_buf);
		if (err != 0) {
			bt_shell_error("Unable to get BASE: %d", err);

			return 0U;
		}

		data_array[0].type = BT_DATA_SVC_DATA16;
		data_array[0].data_len = base_buf.len;
		data_array[0].data = base_buf.data;

		return 1U;
	}
#endif /* CONFIG_BT_BAP_BROADCAST_SOURCE */

	return 0U;
}
