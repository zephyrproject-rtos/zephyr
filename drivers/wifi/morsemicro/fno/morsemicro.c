/*
 * Copyright 2025-2026 Morse Micro
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <limits.h>
#include <stdint.h>
#include <stdlib.h>

#include <zephyr/drivers/wifi/morsemicro/fno/morsemicro_fno.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/conn_mgr/connectivity_wifi_mgmt.h>
#include <zephyr/net/net_core.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_offload.h>
#include <zephyr/net/net_pkt.h>
#include <zephyr/net/socket.h>
#include <zephyr/net/wifi_mgmt.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/minmax.h>

#include <mmfno.h>

#include "morsemicro.h"
#include "morse_net_context.h"

#define DT_DRV_COMPAT morsemicro_fno

BUILD_ASSERT(DT_NUM_INST_STATUS_OKAY(DT_DRV_COMPAT) <= 1,
	     "Only one Morse Micro FNO instance is supported");

LOG_MODULE_REGISTER(wifi_morsemicro_fno, CONFIG_WIFI_LOG_LEVEL);

static struct mmfno *morse_ctrl;

static K_KERNEL_STACK_DEFINE(morse_workq_stack, MORSEMICRO_K_STACK_SIZE);

static struct morse_data morse_data0;

static K_SEM_DEFINE(agent_started_semb, 0, 1);

struct mmfno *morsemicro_fno_get_controller(void)
{
	return morse_ctrl;
}

struct morse_data *morse_get_data(void)
{
	return &morse_data0;
}

static void morse_agent_start_handler(struct mmfno *controller, void *arg)
{
	struct k_sem *started = (struct k_sem *)arg;

	ARG_UNUSED(controller);

	LOG_DBG("Agent start notification received");

	if (atomic_get(&morse_data0.agent_ready) != 0) {
		if (atomic_cas(&morse_data0.agent_state, MORSE_AGENT_STATE_READY,
			       MORSE_AGENT_STATE_INVALID)) {
			morse_datalink_hold();
			k_work_submit_to_queue(&morse_data0.workq, &morse_data0.recovery_work);
		}

		return;
	}

	k_sem_give(started);
}

bool morse_stream_enable_rx_events(uint8_t stream_id)
{
	struct mmfno_socket_set_rx_ready_event_en_cmd_args cmd_args = {
		.stream_id = stream_id,
		.enabled = true,
	};
	enum mmfno_status status = mmfno_socket_set_rx_ready_event_en(morse_ctrl, &cmd_args);

	if (status != MMFNO_STATUS_OK) {
		LOG_WRN("RX ready events unavailable for stream %d (%d), polling instead",
			stream_id, status);
		return false;
	}

	return true;
}

static void morse_socket_rx_ready_handler(const struct mmfno_socket_rx_ready_event_args *event_args,
					  void *arg)
{
	ARG_UNUSED(arg);

	morse_net_context_rx_ready(event_args->stream_id);
}

static enum offloaded_net_if_types morse_offload_get_type(void)
{
	return L2_OFFLOADED_NET_IF_TYPE_WIFI;
}

static void morse_agent_resync_work(struct k_work *work)
{
	enum mmfno_status status = mmfno_agent_sync(morse_ctrl, MORSEMICRO_AGENT_ACTION_TIMEOUT_MS);

	ARG_UNUSED(work);

	if (status != MMFNO_STATUS_OK) {
		LOG_ERR("Agent re-sync failed with status %d - retrying in %d ms", status,
			MORSEMICRO_AGENT_RESYNC_RETRY_MS);
		k_work_reschedule_for_queue(&morse_data0.workq, &morse_data0.resync_work,
					    K_MSEC(MORSEMICRO_AGENT_RESYNC_RETRY_MS));
		return;
	}

	LOG_DBG("Agent re-synced");
	morse_datalink_release();

	k_work_reschedule_for_queue(&morse_data0.workq, &morse_data0.recovery_grace_work,
				    K_MSEC(MORSEMICRO_AGENT_RESTART_GRACE_MS));
}

static void morse_agent_recovery_work(struct k_work *work)
{
	ARG_UNUSED(work);

	LOG_WRN("Agent restart detected - recovering offload state");

	net_if_carrier_off(morse_data0.iface);
	morse_link_down();
	wifi_mgmt_raise_disconnect_result_event(morse_data0.iface, WIFI_REASON_DISCONN_UNSPECIFIED);
	morse_raise_iface_status(false);

	/* The agent drops in-flight connects and scans when it restarts */
	morse_connect_result(WIFI_STATUS_CONN_FAIL);
	morse_scan_finish(-EIO);

	morse_net_context_abort_all();

	k_work_reschedule_for_queue(&morse_data0.workq, &morse_data0.resync_work, K_NO_WAIT);
}

static void morse_agent_recovery_grace_expiry(struct k_work *work)
{
	ARG_UNUSED(work);

	atomic_set(&morse_data0.agent_state, MORSE_AGENT_STATE_READY);
	net_if_carrier_on(morse_data0.iface);
	k_sem_give(&morse_data0.restart_done);
}

static void morse_agent_init_work(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	enum mmfno_status status;
	struct mmfno_sys_get_version_rsp_args version_rsp = {0};
	struct mmfno_wlan_get_mac_addr_rsp_args mac_rsp = {0};

	morse_datalink_hold();
	k_sem_reset(&agent_started_semb);
	if (morse_datalink_reset() != 0) {
		goto retry;
	}

	if (k_sem_take(&agent_started_semb, K_MSEC(MORSEMICRO_AGENT_ACTION_TIMEOUT_MS)) != 0) {
		LOG_WRN("Agent start timeout");
		goto retry;
	}

	LOG_DBG("Performing capability sync with agent");
	status = mmfno_agent_sync(morse_ctrl, MORSEMICRO_AGENT_ACTION_TIMEOUT_MS);
	if (status != MMFNO_STATUS_OK) {
		LOG_ERR("Agent sync failed with status %d", status);
		goto retry;
	}

	status = morse_commit_wlan_settings();
	if (status != MMFNO_STATUS_OK) {
		goto retry;
	}

	status = mmfno_sys_get_version(morse_ctrl, &version_rsp);
	if (status == MMFNO_STATUS_OK) {
		BUILD_ASSERT(sizeof(morse_data0.fw_version) >=
			     sizeof(version_rsp.results.fw_version));
		memcpy(morse_data0.fw_version, version_rsp.results.fw_version,
		       sizeof(version_rsp.results.fw_version));
	} else {
		LOG_WRN("Failed to get firmware version: %d", status);
	}

	status = mmfno_wlan_get_mac_addr(morse_ctrl, &mac_rsp);
	if (status != MMFNO_STATUS_OK) {
		LOG_ERR("mmfno_wlan_get_mac_addr failed with code %d", status);
	} else {
		memcpy(morse_data0.mac_addr, mac_rsp.mac_addr.addr, sizeof(morse_data0.mac_addr));
		if (net_if_set_link_addr(morse_data0.iface, morse_data0.mac_addr,
					 sizeof(morse_data0.mac_addr), NET_LINK_ETHERNET) != 0) {
			LOG_ERR("Failed to set link address");
		}
	}

	/* An agent-start notification after this means the agent rebooted */
	atomic_set(&morse_data0.agent_ready, 1);
	atomic_set(&morse_data0.agent_state, MORSE_AGENT_STATE_READY);

	LOG_DBG("Morse Micro FNO agent ready");
	morse_datalink_release();
	net_if_carrier_on(morse_data0.iface);
	return;

retry:
	morse_datalink_release();
	LOG_WRN("Retrying agent init in %u ms", morse_data0.init_retry_ms);
	k_work_reschedule_for_queue(&morse_data0.workq, dwork, K_MSEC(morse_data0.init_retry_ms));
	morse_data0.init_retry_ms =
		MIN(morse_data0.init_retry_ms * 2, MORSEMICRO_AGENT_INIT_RETRY_MAX_MS);
}

static void morse_wifi_iface_init(struct net_if *iface)
{
	morse_data0.iface = iface;

	morse_socket_offload_init(iface);

	net_if_carrier_off(iface);
	net_if_up(iface);
	net_if_dormant_on(iface);

	k_work_reschedule_for_queue(&morse_data0.workq, &morse_data0.init_work, K_NO_WAIT);
}

static DEVICE_API(wifi_offload, morse_api) = {
	.wifi_iface.iface_api.init = morse_wifi_iface_init,
	.wifi_iface.get_type = morse_offload_get_type,
	.wifi_mgmt_api = &morse_mgmt_api,
};

static int morsemicro_fno_init(const struct device *dev);

NET_DEVICE_DT_INST_OFFLOAD_DEFINE(0, morsemicro_fno_init, NULL, &morse_data0, NULL,
				  CONFIG_WIFI_INIT_PRIORITY, &morse_api, NET_ETH_MTU);

CONNECTIVITY_WIFI_MGMT_BIND(Z_DEVICE_DT_DEV_ID(DT_DRV_INST(0)));

static int morsemicro_fno_init(const struct device *dev)
{
	struct mmfno_init_args init_args = MMFNO_ARGS_INIT;

	init_args.agent_start_cb = morse_agent_start_handler;
	init_args.agent_start_arg = (void *)&agent_started_semb;
	morse_ctrl = mmfno_init(&init_args);
	if (morse_ctrl == NULL) {
		LOG_ERR("Unable to create Controller");
		return -ENODEV;
	}

	atomic_set(&morse_data0.agent_state, MORSE_AGENT_STATE_INVALID);
	morse_data0.init_retry_ms = MORSEMICRO_AGENT_INIT_RETRY_MS;
	k_work_init_delayable(&morse_data0.init_work, morse_agent_init_work);
	k_work_init(&morse_data0.recovery_work, morse_agent_recovery_work);
	k_work_init_delayable(&morse_data0.resync_work, morse_agent_resync_work);
	k_work_init_delayable(&morse_data0.recovery_grace_work, morse_agent_recovery_grace_expiry);
	k_sem_init(&morse_data0.restart_done, 0, 1);
	k_work_queue_start(&morse_data0.workq, morse_workq_stack,
			   K_KERNEL_STACK_SIZEOF(morse_workq_stack), MORSEMICRO_WORKQ_PRIO, NULL);

	k_thread_name_set(k_work_queue_thread_get(&morse_data0.workq), "morse_workq");

	morse_wifi_mgmt_init();
	morse_scan_init();
	mmfno_register_socket_rx_ready_event_handler(morse_ctrl, morse_socket_rx_ready_handler,
						     NULL);

	return 0;
}
