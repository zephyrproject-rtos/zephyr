/*
 * Copyright 2025-2026 Morse Micro
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_DRIVERS_WIFI_MORSEMICRO_FNO_MORSEMICRO_H_
#define ZEPHYR_DRIVERS_WIFI_MORSEMICRO_FNO_MORSEMICRO_H_

#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/wifi/morsemicro/fno/morsemicro_fno.h>
#include <zephyr/kernel.h>
#include <zephyr/net/net_context.h>
#include <zephyr/net/net_offload.h>
#include <zephyr/net/net_pkt.h>
#include <zephyr/net/socket.h>
#include <zephyr/net/wifi_mgmt.h>

#include <mmfno.h>

#define MORSEMICRO_MAX_STREAMS (8)

#define MORSEMICRO_K_STACK_SIZE 4096

#define MORSEMICRO_WORKQ_PRIO K_PRIO_COOP(CONFIG_WIFI_MORSEMICRO_FNO_WORKQ_THREAD_PRIORITY)
BUILD_ASSERT(CONFIG_WIFI_MORSEMICRO_FNO_WORKQ_THREAD_PRIORITY < CONFIG_NUM_COOP_PRIORITIES);

#define MORSEMICRO_AGENT_ACTION_TIMEOUT_MS 1000

/* Ignore agent-start notifications this long after a resync */
#define MORSEMICRO_AGENT_RESTART_GRACE_MS 750

#define MORSEMICRO_AGENT_RESYNC_RETRY_MS 500

#define MORSEMICRO_AGENT_RESTART_TIMEOUT_MS 5000

#define MORSEMICRO_AGENT_INIT_RETRY_MS     1000
#define MORSEMICRO_AGENT_INIT_RETRY_MAX_MS 30000

#define MORSEMICRO_SOCKET_TLS_DISABLED     false
#define MORSEMICRO_SOCKET_ASYNC_OP_TIMEOUT 100
/* Size of the controller's buffer1536 */
#define MORSEMICRO_SOCKET_BUFFER_SIZE      1536

/* Packets a socket queues for the agent before sends fail with -EAGAIN */
#define MORSEMICRO_TX_QUEUE_LEN        4
/* How long queued sends wait before trying a full agent TX buffer again */
#define MORSEMICRO_TX_RETRY_MS         10
/* How long close() waits for queued sends */
#define MORSEMICRO_TX_DRAIN_TIMEOUT_MS 1000

/* How long a receive waits for a free RX packet before trying again */
#define MORSEMICRO_RECV_RETRY_MS 10

/* Scan results the agent can report before the work queue runs */
#define MORSEMICRO_SCAN_RESULT_QUEUE_LEN 8

#define MORSEMICRO_VERSION_STR_LENG 254

#define MORSEMICRO_IP_ADDR_STR_SIZE (MMFNO_IP_IP_ADDR_MAXLEN + 1)
#define MORSEMICRO_URL_STR_SIZE     255

struct morse_data {
	struct net_if *iface;
	struct k_work_q workq;
	struct k_work_delayable init_work;
	uint32_t init_retry_ms;
	struct k_work scan_work;
	char scan_ssid[MMFNO_WLAN_SSID_MAXLEN + 1];
	struct k_work_delayable scan_timeout_work;
	struct k_work connect_work;
	k_timeout_t connect_timeout;
	struct k_work_delayable connect_timeout_work;
	struct k_work recovery_work;
	struct k_work_delayable resync_work;
	/*
	 * Clears state back to READY MORSEMICRO_AGENT_RESTART_GRACE_MS after a
	 * successful resync.
	 */
	struct k_work_delayable recovery_grace_work;
	struct k_sem restart_done;
	atomic_t agent_state;

	struct k_work sta_event_work;

	struct k_work ip_status_work;
	struct mmfno_ip_link_status_event_args ip_status_args;
	atomic_t ip_link_up;
	struct net_in_addr lease_addr;
	struct k_work scan_result_work;
	struct k_work scan_done_work;
	struct mmfno_wlan_scan_done_event_args scan_done_args;

	scan_result_cb_t scan_cb;
	atomic_t connect_in_progress;

	/* Set after init. A later agent-start notification means a reboot */
	atomic_t agent_ready;
	uint8_t mac_addr[6];
	char fw_version[MORSEMICRO_VERSION_STR_LENG + 1];
};

enum morse_agent_state {
	MORSE_AGENT_STATE_READY = 0,
	MORSE_AGENT_STATE_INVALID,
};

enum morse_socket_state_bits {
	MORSEMICRO_SOCKET_IS_CLOSING = 0,
	MORSEMICRO_SOCKET_IS_OPEN = 1,
	MORSEMICRO_SOCKET_IS_CONNECTED = 2,
	MORSEMICRO_SOCKET_IS_RECV = 3,
	MORSEMICRO_SOCKET_IS_LISTENING = 4,
	MORSEMICRO_SOCKET_IS_BOUND = 5,
	MORSEMICRO_SOCKET_HAS_LOCAL_PORT = 6,
	MORSEMICRO_SOCKET_AGENT_LOST = 7,
};

struct morse_sockaddr_in {
	char url[MORSEMICRO_URL_STR_SIZE];
	uint16_t port;
};

struct morse_connection;
struct morse_socket_ops;

struct morse_socket {
	const struct morse_socket_ops *ops;
	atomic_t state;
	struct net_context *context;
	struct morse_connection *connection;
	sys_snode_t release_node;
};

struct morse_connection {
	struct morse_sockaddr_in addr;
	uint8_t stream_id;
	uint16_t local_port;
	bool rx_evt_enabled;

	struct k_work recv_work;
	struct k_work_delayable recv_retry_work;
	struct k_spinlock recv_lock;
	struct user_data *recv_user_data;
	net_context_recv_cb_t recv_cb;
	struct k_sem recv_done;

	struct k_work_delayable accept_work;
	struct user_data *accept_user_data;
	net_tcp_accept_cb_t accept_cb;
	struct k_sem accept_done;

	/* Sends queued for morse_workq */
	struct k_fifo tx_fifo;
	atomic_t tx_queued;
	atomic_t tx_err;
	struct k_work_delayable send_work;
	net_context_send_cb_t send_cb;
	void *send_user_data;

	struct morse_socket *socket;
};

extern const struct wifi_mgmt_ops morse_mgmt_api;

struct morse_data *morse_get_data(void);

static inline bool morse_agent_invalid(void)
{
	return atomic_get(&morse_get_data()->agent_state) == MORSE_AGENT_STATE_INVALID;
}

int morse_datalink_reset(void);

void morse_datalink_hold(void);
void morse_datalink_release(void);

static inline int morse_status_to_errno(enum mmfno_status status)
{
	switch (status) {
	case MMFNO_STATUS_OK:
		return 0;
	case MMFNO_STATUS_INVALID_ARG:
		return -EINVAL;
	case MMFNO_STATUS_UNAVAILABLE:
	case MMFNO_STATUS_QUEUE_FULL:
		return -EAGAIN;
	case MMFNO_STATUS_ALREADY_IN_PROGRESS:
		return -EALREADY;
	case MMFNO_STATUS_AGENT_RESTARTED:
		return -ECONNRESET;
	case MMFNO_STATUS_BLOCKED:
		return -EBUSY;
	case MMFNO_STATUS_TIMEOUT:
		return -ETIMEDOUT;
	case MMFNO_STATUS_INVALID_STREAM:
	case MMFNO_STATUS_SOCKET_FAILED:
		return -EBADF;
	case MMFNO_STATUS_NOT_FOUND:
	case MMFNO_STATUS_NOT_RUNNING:
		return -ENODEV;
	case MMFNO_STATUS_NOT_SUPPORTED:
		return -ENOTSUP;
	case MMFNO_STATUS_TX_ERROR:
		return -ECOMM;
	case MMFNO_STATUS_NO_MEM:
		return -ENOMEM;
	case MMFNO_STATUS_CLOSED:
		return -ENOTCONN;
	case MMFNO_STATUS_CHANNEL_LIST_NOT_SET:
	case MMFNO_STATUS_CHANNEL_INVALID:
		return -ECHRNG;
	case MMFNO_STATUS_NO_LINK:
		return -ENOLINK;
	case MMFNO_STATUS_UNKNOWN_HOST:
		return -EHOSTUNREACH;
	case MMFNO_STATUS_SOCKET_CONNECT_FAILED:
		return -ECONNREFUSED;
	case MMFNO_STATUS_ERROR:
	case MMFNO_STATUS_SHUTDOWN_BLOCKED:
	default:
		return -EIO;
	}
}

bool morse_stream_enable_rx_events(uint8_t stream_id);

void morse_socket_offload_init(struct net_if *iface);

void morse_wifi_mgmt_init(void);

enum mmfno_status morse_commit_wlan_settings(void);

void morse_raise_iface_status(bool connected);

bool morse_link_down(void);

void morse_connect_result(enum wifi_conn_status status);

void morse_scan_init(void);

int morse_mgmt_scan(const struct device *dev, struct net_if *iface, struct wifi_scan_params *params,
		    scan_result_cb_t cb);

void morse_scan_finish(int status);

#endif /* ZEPHYR_DRIVERS_WIFI_MORSEMICRO_FNO_MORSEMICRO_H_ */
