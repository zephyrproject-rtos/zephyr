/*
 * Copyright 2025-2026 Morse Micro
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/net_context.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_offload.h>
#include <zephyr/net/net_pkt.h>
#include <zephyr/net/socket.h>
#include <zephyr/sys/util.h>

#include "morsemicro.h"
#include "morse_net_context.h"

LOG_MODULE_DECLARE(wifi_morsemicro_fno, CONFIG_WIFI_LOG_LEVEL);

BUILD_ASSERT(MORSEMICRO_IP_ADDR_STR_SIZE == sizeof(mmfno_ipaddr_t),
	     "MORSEMICRO_IP_ADDR_STR_SIZE must match the controller API's mmfno_ipaddr_t");

struct morse_socket_ops {
	int (*read)(struct morse_socket *socket, uint32_t max_len, struct net_pkt **pkt);
	int (*send)(struct morse_socket *socket, struct net_pkt *pkt);
	int (*sendto)(struct morse_socket *socket, struct net_pkt *pkt,
		      const struct net_sockaddr *dst_addr);
	int (*connect)(struct morse_socket *socket, const struct morse_sockaddr_in *addr);
	int (*bind)(struct morse_socket *socket, const struct net_sockaddr_in *addr);
	int (*listen)(struct morse_socket *socket);
};

static int morse_sockaddr_to_mm(const struct net_sockaddr_in *addr,
				struct morse_sockaddr_in *m_addr)
{
	char *res;

	res = net_addr_ntop(NET_AF_INET, &addr->sin_addr, m_addr->url, sizeof(m_addr->url));
	if (res == NULL) {
		return -EINVAL;
	}

	m_addr->port = net_ntohs(addr->sin_port);

	return 0;
}

static int morse_socket_check_addr(const struct net_sockaddr *addr, net_socklen_t addrlen)
{
	if (addr == NULL || addrlen < sizeof(struct net_sockaddr_in)) {
		return -EINVAL;
	}

	if (addr->sa_family != NET_AF_INET) {
		return -EAFNOSUPPORT;
	}

	return 0;
}

static int morse_pkt_to_mm(struct net_pkt *pkt, uint8_t *buffer, size_t *buffer_len)
{
	size_t pkt_len;
	int ret;

	net_pkt_cursor_init(pkt);

	pkt_len = net_pkt_get_len(pkt);
	if (pkt_len > MORSEMICRO_SOCKET_BUFFER_SIZE) {
		return -EMSGSIZE;
	}

	ret = net_pkt_read(pkt, buffer, pkt_len);
	if (ret != 0) {
		return ret;
	}

	*buffer_len = pkt_len;
	return 0;
}

static int morse_mm_to_pkt(const uint8_t *buffer, size_t buffer_len, struct net_pkt *pkt)
{
	int ret;

	net_pkt_cursor_init(pkt);
	ret = net_pkt_write(pkt, buffer, buffer_len);
	net_pkt_cursor_init(pkt);

	return ret;
}

static net_context_recv_cb_t morse_socket_recv_cb_get(struct morse_connection *connection,
						      void **user_data)
{
	k_spinlock_key_t key = k_spin_lock(&connection->recv_lock);
	net_context_recv_cb_t cb = connection->recv_cb;

	*user_data = connection->recv_user_data;
	k_spin_unlock(&connection->recv_lock, key);

	return cb;
}

static void morse_socket_recv_cb_set(struct morse_connection *connection, net_context_recv_cb_t cb,
				     void *user_data)
{
	k_spinlock_key_t key = k_spin_lock(&connection->recv_lock);

	connection->recv_cb = cb;
	connection->recv_user_data = user_data;
	k_spin_unlock(&connection->recv_lock, key);
}

static void morse_socket_offload_socket_cleanup_recv(struct morse_socket *socket)
{
	atomic_clear_bit(&socket->state, MORSEMICRO_SOCKET_IS_RECV);
	morse_socket_recv_cb_set(socket->connection, NULL, NULL);
}

static void morse_socket_start_recv(struct morse_socket *socket)
{
	struct morse_data *data = morse_get_data();
	void *user_data;

	if (morse_socket_recv_cb_get(socket->connection, &user_data) == NULL) {
		return;
	}

	atomic_set_bit(&socket->state, MORSEMICRO_SOCKET_IS_RECV);
	k_work_submit_to_queue(&data->workq, &socket->connection->recv_work);
}

static void morse_addr_to_ip(const struct morse_sockaddr_in *m_addr,
			     char ip[static MORSEMICRO_IP_ADDR_STR_SIZE], uint16_t *port)
{
	(void)strncpy(ip, m_addr->url, MORSEMICRO_IP_ADDR_STR_SIZE - 1);
	ip[MORSEMICRO_IP_ADDR_STR_SIZE - 1] = '\0';
	*port = m_addr->port;
}

/* The agent only does UDP on a bound stream */
static int morse_udp_ensure_stream(struct morse_socket *socket)
{
	struct mmfno *ctrl = morsemicro_fno_get_controller();
	struct mmfno_socket_bind_cmd_args cmd_args = {
		.port = 0, /* ephemeral */
		.protocol = MMFNO_SOCKET_PROTO_UDP,
	};
	struct mmfno_socket_bind_rsp_args rsp = {0};
	enum mmfno_status status;

	if (atomic_test_bit(&socket->state, MORSEMICRO_SOCKET_IS_BOUND) ||
	    atomic_test_bit(&socket->state, MORSEMICRO_SOCKET_IS_CONNECTED)) {
		return 0;
	}

	if (morse_agent_invalid()) {
		return -ENETDOWN;
	}

	status = mmfno_socket_bind(ctrl, &cmd_args, &rsp);
	if (status != MMFNO_STATUS_OK) {
		LOG_ERR("UDP bind failed: %d", status);
		return morse_status_to_errno(status);
	}

	socket->connection->stream_id = rsp.stream_id;
	k_work_init(&socket->connection->recv_work, morse_socket_offload_recv_work);
	atomic_clear_bit(&socket->state, MORSEMICRO_SOCKET_IS_OPEN);
	atomic_set_bit(&socket->state, MORSEMICRO_SOCKET_IS_BOUND);
	/* Zephyr's connect() binds again unless the context is marked bound */
	socket->context->flags |= NET_CONTEXT_LOCAL_ADDR_SET;
	morse_socket_enable_rx_events(socket); /* also registers stream_sockets[] */
	LOG_DBG("UDP stream bound: stream id %d", socket->connection->stream_id);
	return 0;
}

static int morse_socket_check_writable(struct morse_socket *socket)
{
	struct mmfno *ctrl = morsemicro_fno_get_controller();
	struct mmfno_socket_write_poll_cmd_args cmd_args;
	enum mmfno_status status;

	if (atomic_test_bit(&socket->state, MORSEMICRO_SOCKET_IS_CLOSING)) {
		return -ESHUTDOWN;
	}

	cmd_args = (struct mmfno_socket_write_poll_cmd_args){
		.stream_id = socket->connection->stream_id,
	};
	status = mmfno_socket_write_poll(ctrl, &cmd_args);
	if (atomic_test_bit(&socket->state, MORSEMICRO_SOCKET_IS_CLOSING)) {
		return -ESHUTDOWN;
	}

	if (status == MMFNO_STATUS_TIMEOUT) {
		/* The socket layer retries until the send timeout expires */
		return -EAGAIN;
	}

	if (status != MMFNO_STATUS_OK) {
		LOG_ERR("Send: write_poll raised %d", status);
		return morse_status_to_errno(status);
	}

	return 0;
}

static int morse_udp_send_to(struct morse_socket *socket,
			     const char ip[static MORSEMICRO_IP_ADDR_STR_SIZE], uint16_t port,
			     struct net_pkt *pkt)
{
	struct mmfno *ctrl = morsemicro_fno_get_controller();
	struct morse_connection *connection = socket->connection;
	int ret = morse_socket_check_writable(socket);
	uint8_t buffer[MORSEMICRO_SOCKET_BUFFER_SIZE];
	struct mmfno_socket_send_to_cmd_args cmd_args;
	enum mmfno_status status;

	if (ret != 0) {
		return ret;
	}

	cmd_args = (struct mmfno_socket_send_to_cmd_args){
		.stream_id = connection->stream_id,
		.buffer = buffer,
		.ip_addr = ip,
		.port = port,
	};
	ret = morse_pkt_to_mm(pkt, buffer, &cmd_args.buffer_len);
	if (ret != 0) {
		LOG_ERR("UDP Send: Failed to read pkt: %d", ret);
		return ret;
	}

	status = mmfno_socket_send_to(ctrl, &cmd_args);
	if (status != MMFNO_STATUS_OK) {
		LOG_ERR("UDP Send: socket_send_to raised %d", status);
		return morse_status_to_errno(status);
	}

	return 0;
}

static void morse_socket_recv_stop(struct morse_socket *socket, int status)
{
	void *user_data;
	net_context_recv_cb_t recv_cb = morse_socket_recv_cb_get(socket->connection, &user_data);

	if (recv_cb != NULL) {
		recv_cb(socket->context, NULL, NULL, NULL, status, user_data);
		k_sem_give(&socket->connection->recv_done);
	}

	morse_socket_offload_socket_cleanup_recv(socket);
}

static bool morse_socket_state_can_recv(atomic_t *state)
{
	return atomic_test_bit(state, MORSEMICRO_SOCKET_IS_RECV) &&
	       !atomic_test_bit(state, MORSEMICRO_SOCKET_IS_CLOSING);
}

static void morse_rx_drop(struct net_pkt **pkt)
{
	net_pkt_unref(*pkt);
	*pkt = NULL;
}

static int morse_rx_pkt(const uint8_t *buf, size_t len, struct net_pkt **pkt)
{
	int ret = morse_mm_to_pkt(buf, len, *pkt);

	if (ret != 0) {
		LOG_ERR("Recv: Stopping recv - failed to write pkt: %d", ret);
		morse_rx_drop(pkt);
		return ret;
	}

	net_pkt_trim_buffer(*pkt);
	return 0;
}

static int morse_tcp_read(struct morse_socket *socket, uint32_t max_len, struct net_pkt **pkt)
{
	struct mmfno *ctrl = morsemicro_fno_get_controller();
	struct mmfno_socket_recv_cmd_args cmd_args = {
		.stream_id = socket->connection->stream_id,
		.len = max_len,
		.timeout = UINT32_MAX,
	};
	struct mmfno_socket_recv_rsp_args rsp = {0};
	enum mmfno_status status = mmfno_socket_recv(ctrl, &cmd_args, &rsp);

	if (!morse_socket_state_can_recv(&socket->state)) {
		morse_rx_drop(pkt);
		return -ECANCELED;
	}

	if (status == MMFNO_STATUS_CLOSED) {
		morse_rx_drop(pkt);
		return 0;
	}

	if (status != MMFNO_STATUS_OK) {
		LOG_ERR("TCP Recv: Stopping recv - mmfno_socket_recv raised %d", status);
		morse_rx_drop(pkt);
		return morse_status_to_errno(status);
	}

	return morse_rx_pkt(rsp.buffer, rsp.buffer_len, pkt);
}

static int morse_udp_read(struct morse_socket *socket, uint32_t max_len, struct net_pkt **pkt)
{
	struct mmfno *ctrl = morsemicro_fno_get_controller();
	struct mmfno_socket_recv_from_cmd_args cmd_args = {
		.stream_id = socket->connection->stream_id,
		.len = max_len,
		.timeout = UINT32_MAX,
	};
	struct mmfno_socket_recv_from_rsp_args rsp = {0};
	enum mmfno_status status = mmfno_socket_recv_from(ctrl, &cmd_args, &rsp);
	int ret;
	struct net_sockaddr_in src;

	if (!morse_socket_state_can_recv(&socket->state)) {
		morse_rx_drop(pkt);
		return -ECANCELED;
	}

	if (status != MMFNO_STATUS_OK) {
		LOG_ERR("UDP Recv: Stopping recv - socket_recv_from raised %d", status);
		morse_rx_drop(pkt);
		return morse_status_to_errno(status);
	}

	ret = morse_rx_pkt(rsp.buffer, rsp.buffer_len, pkt);
	if (ret != 0) {
		return ret;
	}

	src = (struct net_sockaddr_in){
		.sin_family = NET_AF_INET,
		.sin_port = net_htons(rsp.port),
	};
	if (net_addr_pton(NET_AF_INET, rsp.ip_addr, &src.sin_addr) == 0) {
		net_pkt_set_remote_address(*pkt, (struct net_sockaddr *)&src, sizeof(src));
	}

	return 0;
}

static int morse_tcp_send(struct morse_socket *socket, struct net_pkt *pkt)
{
	struct mmfno *ctrl = morsemicro_fno_get_controller();
	int ret = morse_socket_check_writable(socket);
	uint8_t buffer[MORSEMICRO_SOCKET_BUFFER_SIZE];
	struct mmfno_socket_send_cmd_args cmd_args = {
		.buffer = buffer,
	};
	enum mmfno_status status;

	if (ret != 0) {
		return ret;
	}

	ret = morse_pkt_to_mm(pkt, buffer, &cmd_args.buffer_len);
	if (ret != 0) {
		LOG_ERR("TCP Send: Failed to read pkt: %d", ret);
		return ret;
	}

	cmd_args.stream_id = socket->connection->stream_id;

	status = mmfno_socket_send(ctrl, &cmd_args);
	if (status != MMFNO_STATUS_OK) {
		LOG_ERR("TCP Send: mmfno_socket_send raised %d", status);
		return morse_status_to_errno(status);
	}

	return 0;
}

static int morse_udp_send(struct morse_socket *socket, struct net_pkt *pkt)
{
	char ip[MORSEMICRO_IP_ADDR_STR_SIZE];
	uint16_t port;

	morse_addr_to_ip(&socket->connection->addr, ip, &port);
	return morse_udp_send_to(socket, ip, port, pkt);
}

static int morse_tcp_connect(struct morse_socket *socket, const struct morse_sockaddr_in *addr)
{
	struct mmfno *ctrl = morsemicro_fno_get_controller();
	struct mmfno_socket_connect_cmd_args cmd_args = {
		.url = addr->url,
		.port = addr->port,
		.protocol = MMFNO_SOCKET_PROTO_TCP,
		.enable_tls = MORSEMICRO_SOCKET_TLS_DISABLED,
	};
	struct mmfno_socket_connect_rsp_args rsp = {0};
	enum mmfno_status status;

	LOG_DBG("TCP connecting to %s:%d", cmd_args.url, cmd_args.port);

	status = mmfno_socket_connect(ctrl, &cmd_args, &rsp);
	if (status != MMFNO_STATUS_OK) {
		LOG_ERR("TCP Connect: Connection failed: %d", status);
		return morse_status_to_errno(status);
	}

	LOG_DBG("TCP Connect: Connection established with stream id: %d", rsp.stream_id);

	morse_connection_init(socket->connection, addr, rsp.stream_id);
	atomic_clear_bit(&socket->state, MORSEMICRO_SOCKET_IS_OPEN);
	atomic_set_bit(&socket->state, MORSEMICRO_SOCKET_IS_CONNECTED);
	net_context_set_state(socket->context, NET_CONTEXT_CONNECTED);

	morse_socket_enable_rx_events(socket);
	/* recv() may have set a callback before the stream existed */
	morse_socket_start_recv(socket);
	return 0;
}

static int morse_udp_connect(struct morse_socket *socket, const struct morse_sockaddr_in *addr)
{
	int ret = morse_udp_ensure_stream(socket);

	if (ret != 0) {
		return ret;
	}

	LOG_DBG("UDP connected to %s:%d (stream id %d)", addr->url, addr->port,
		socket->connection->stream_id);

	memcpy(&socket->connection->addr, addr, sizeof(*addr));
	atomic_set_bit(&socket->state, MORSEMICRO_SOCKET_IS_CONNECTED);
	net_context_set_state(socket->context, NET_CONTEXT_CONNECTED);

	if (!atomic_test_bit(&socket->state, MORSEMICRO_SOCKET_IS_RECV)) {
		morse_socket_start_recv(socket);
	}

	return 0;
}

static int morse_tcp_sendto(struct morse_socket *socket, struct net_pkt *pkt,
			    const struct net_sockaddr *dst_addr)
{
	ARG_UNUSED(socket);
	ARG_UNUSED(pkt);
	ARG_UNUSED(dst_addr);

	return -ENOTCONN;
}

static int morse_udp_sendto(struct morse_socket *socket, struct net_pkt *pkt,
			    const struct net_sockaddr *dst_addr)
{
	int ret = morse_udp_ensure_stream(socket);
	struct morse_sockaddr_in m_addr = {0};
	char ip[MORSEMICRO_IP_ADDR_STR_SIZE];
	void *user_data;
	uint16_t port;

	if (ret != 0) {
		return ret;
	}

	if (morse_socket_recv_cb_get(socket->connection, &user_data) != NULL &&
	    !atomic_test_bit(&socket->state, MORSEMICRO_SOCKET_IS_RECV)) {
		morse_socket_start_recv(socket);
	}

	if (morse_sockaddr_to_mm((const struct net_sockaddr_in *)dst_addr, &m_addr) != 0) {
		LOG_ERR("sendto: Failed to parse address");
		return -EINVAL;
	}

	morse_addr_to_ip(&m_addr, ip, &port);
	return morse_udp_send_to(socket, ip, port, pkt);
}

/*
 * The agent creates a stream for every bind() and connect() call, and
 * Zephyr's socket layer calls bind() before connect().
 * Defer a TCP bind to explicit listen() calls so only a listener gets a stream from it.
 */
static int morse_tcp_bind(struct morse_socket *socket, const struct net_sockaddr_in *addr)
{
	socket->connection->local_port = net_ntohs(addr->sin_port);
	atomic_set_bit(&socket->state, MORSEMICRO_SOCKET_HAS_LOCAL_PORT);
	return 0;
}

static int morse_udp_bind(struct morse_socket *socket, const struct net_sockaddr_in *addr)
{
	struct mmfno *ctrl = morsemicro_fno_get_controller();
	struct mmfno_socket_bind_cmd_args cmd_args = {
		.port = net_ntohs(addr->sin_port),
		.protocol = MMFNO_SOCKET_PROTO_UDP,
	};
	struct mmfno_socket_bind_rsp_args rsp = {0};
	enum mmfno_status status = mmfno_socket_bind(ctrl, &cmd_args, &rsp);
	struct morse_sockaddr_in m_addr = {0};
	int ret;

	if (status != MMFNO_STATUS_OK) {
		return morse_status_to_errno(status);
	}

	ret = morse_sockaddr_to_mm(addr, &m_addr);
	if (ret != 0) {
		LOG_ERR("Failed to connect - unable to parse address");
		return -EINVAL;
	}

	morse_connection_init(socket->connection, &m_addr, rsp.stream_id);
	atomic_set_bit(&socket->state, MORSEMICRO_SOCKET_IS_BOUND);
	atomic_clear_bit(&socket->state, MORSEMICRO_SOCKET_IS_OPEN);
	morse_socket_enable_rx_events(socket);
	morse_socket_start_recv(socket);
	return 0;
}

static int morse_tcp_listen(struct morse_socket *socket)
{
	struct mmfno *ctrl = morsemicro_fno_get_controller();
	struct mmfno_socket_bind_cmd_args cmd_args;
	struct mmfno_socket_bind_rsp_args rsp = {0};
	enum mmfno_status status;

	if (atomic_test_bit(&socket->state, MORSEMICRO_SOCKET_IS_BOUND)) {
		return 0;
	}

	if (!atomic_test_bit(&socket->state, MORSEMICRO_SOCKET_HAS_LOCAL_PORT)) {
		LOG_ERR("listen: socket not bound");
		return -EDESTADDRREQ;
	}

	cmd_args = (struct mmfno_socket_bind_cmd_args){
		.port = socket->connection->local_port,
		.protocol = MMFNO_SOCKET_PROTO_TCP,
	};
	status = mmfno_socket_bind(ctrl, &cmd_args, &rsp);
	if (status != MMFNO_STATUS_OK) {
		return morse_status_to_errno(status);
	}

	socket->connection->stream_id = rsp.stream_id;
	atomic_set_bit(&socket->state, MORSEMICRO_SOCKET_IS_BOUND);
	morse_stream_sockets_add(socket);
	return 0;
}

static int morse_udp_listen(struct morse_socket *socket)
{
	ARG_UNUSED(socket);

	return -EOPNOTSUPP;
}

static const struct morse_socket_ops morse_tcp_ops = {
	.read = morse_tcp_read,
	.send = morse_tcp_send,
	.sendto = morse_tcp_sendto,
	.connect = morse_tcp_connect,
	.bind = morse_tcp_bind,
	.listen = morse_tcp_listen,
};

static const struct morse_socket_ops morse_udp_ops = {
	.read = morse_udp_read,
	.send = morse_udp_send,
	.sendto = morse_udp_sendto,
	.connect = morse_udp_connect,
	.bind = morse_udp_bind,
	.listen = morse_udp_listen,
};

static bool morse_socket_read_poll(struct morse_socket *socket)
{
	struct mmfno *ctrl = morsemicro_fno_get_controller();
	struct morse_connection *connection = socket->connection;
	struct mmfno_socket_read_poll_cmd_args cmd_args = {
		.stream_id = connection->stream_id,
		/* Only poll when rx_ready events are not enabled */
		.timeout = connection->rx_evt_enabled ? 0 : MORSEMICRO_SOCKET_ASYNC_OP_TIMEOUT,
	};
	enum mmfno_status status = mmfno_socket_read_poll(ctrl, &cmd_args);

	if (!morse_socket_state_can_recv(&socket->state)) {
		if (atomic_test_bit(&socket->state, MORSEMICRO_SOCKET_IS_CLOSING)) {
			LOG_WRN("Unable to recv. Socket is closing");
		} else {
			LOG_ERR("Socket state is unable to recv");
		}

		morse_socket_offload_socket_cleanup_recv(socket);
		return false;
	}

	if (status == MMFNO_STATUS_TIMEOUT) {
		if (!connection->rx_evt_enabled) {
			struct morse_data *data = morse_get_data();

			k_work_submit_to_queue(&data->workq, &connection->recv_work);
		}

		return false;
	}

	if (status == MMFNO_STATUS_CLOSED) {
		morse_socket_recv_stop(socket, 0);
		return false;
	}

	if (status != MMFNO_STATUS_OK) {
		LOG_ERR("Recv: Stopping recv - mmfno_socket_read_poll raised %d", status);
		morse_socket_recv_stop(socket, morse_status_to_errno(status));
		return false;
	}

	return true;
}

static bool morse_socket_deliver(struct morse_socket *socket)
{
	struct morse_data *data = morse_get_data();
	struct morse_connection *connection = socket->connection;
	/* net_pkt buffers are capped at the MTU */
	uint32_t recv_len =
		MIN((uint32_t)MORSEMICRO_SOCKET_BUFFER_SIZE, net_if_get_mtu(data->iface));
	enum net_ip_protocol proto =
		socket->ops == &morse_tcp_ops ? NET_IPPROTO_TCP : NET_IPPROTO_UDP;
	struct net_pkt *pkt =
		net_pkt_rx_alloc_with_buffer(data->iface, recv_len, NET_AF_INET, proto, K_NO_WAIT);
	net_context_recv_cb_t recv_cb;
	void *user_data;
	int ret;

	if (pkt == NULL) {
		/* The data stays on the agent until the app frees an RX packet */
		k_work_schedule_for_queue(&data->workq, &connection->recv_retry_work,
					  K_MSEC(MORSEMICRO_RECV_RETRY_MS));
		return false;
	}

	ret = socket->ops->read(socket, recv_len, &pkt);
	if (ret == -ECANCELED) {
		LOG_ERR("Socket state is unable to recv");
		morse_socket_offload_socket_cleanup_recv(socket);
		return false;
	}

	if (pkt == NULL) {
		morse_socket_recv_stop(socket, ret);
		return false;
	}

	recv_cb = morse_socket_recv_cb_get(connection, &user_data);
	if (recv_cb == NULL) {
		net_pkt_unref(pkt);
		morse_socket_offload_socket_cleanup_recv(socket);
		return false;
	}

	recv_cb(socket->context, pkt, NULL, NULL, 0, user_data);
	k_sem_give(&connection->recv_done);
	return true;
}

void morse_socket_recv_retry_work(struct k_work *work)
{
	struct morse_data *data = morse_get_data();
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct morse_connection *connection =
		CONTAINER_OF(dwork, struct morse_connection, recv_retry_work);

	k_work_submit_to_queue(&data->workq, &connection->recv_work);
}

void morse_socket_offload_recv_work(struct k_work *work)
{
	struct morse_data *data = morse_get_data();
	struct morse_connection *connection;
	struct morse_socket *socket;
	void *user_data;
	int ret;

	connection = CONTAINER_OF(work, struct morse_connection, recv_work);
	socket = connection->socket;

	if (atomic_test_and_clear_bit(&socket->state, MORSEMICRO_SOCKET_AGENT_LOST)) {
		net_context_recv_cb_t recv_cb = morse_socket_recv_cb_get(connection, &user_data);

		/* A NULL pkt tells the socket layer the connection closed */
		if (recv_cb != NULL) {
			recv_cb(socket->context, NULL, NULL, NULL, 0, user_data);
			k_sem_give(&connection->recv_done);
		}

		return;
	}

	if (morse_agent_invalid()) {
		return;
	}

	if (!morse_socket_state_can_recv(&socket->state)) {
		LOG_ERR("Socket state is unable to recv");
		goto stop_recv;
	}

	/* Leave the data on the agent until recv() sets a callback */
	if (morse_socket_recv_cb_get(connection, &user_data) == NULL) {
		return;
	}

	if (!morse_socket_read_poll(socket) || !morse_socket_deliver(socket)) {
		return;
	}

	if (!morse_socket_state_can_recv(&socket->state)) {
		LOG_ERR("Socket state is unable to recv");
		goto stop_recv;
	}

	ret = k_work_submit_to_queue(&data->workq, &connection->recv_work);
	if (ret < 0) {
		LOG_ERR("Recv: Failed to requeue: %d", ret);
		goto stop_recv;
	}

	return;

stop_recv:
	morse_socket_offload_socket_cleanup_recv(socket);
}

static int morse_socket_offload_recv(struct net_context *context, net_context_recv_cb_t cb,
				     int32_t timeout, void *user_data)
{
	struct morse_socket *socket;
	int ret;

	socket = (struct morse_socket *)context->offload_context;
	if (socket == NULL) {
		LOG_ERR("Failed to receive - socket does not exist");
		return -ENOENT;
	}

	/* Zephyr calls recv() with a NULL cb when the socket is closing */
	if (cb == NULL) {
		morse_socket_recv_cb_set(socket->connection, NULL, NULL);
		return 0;
	}

	k_sem_reset(&socket->connection->recv_done);
	morse_socket_recv_cb_set(socket->connection, cb, user_data);

	if (atomic_test_bit(&socket->state, MORSEMICRO_SOCKET_IS_OPEN)) {
		LOG_DBG("Receive registered before connection established");
		return 0;
	}

	if (!atomic_test_bit(&socket->state, MORSEMICRO_SOCKET_IS_CONNECTED) &&
	    !atomic_test_bit(&socket->state, MORSEMICRO_SOCKET_IS_BOUND)) {
		LOG_ERR("Failed to receive on socket - not connected");
		return -ENOTCONN;
	}

	morse_socket_start_recv(socket);

	if (timeout == 0) {
		return 0;
	}

	ret = k_sem_take(&socket->connection->recv_done, SYS_TIMEOUT_MS(timeout));

	morse_socket_offload_socket_cleanup_recv(socket);
	return ret == -EAGAIN ? -ETIMEDOUT : ret;
}

static int morse_socket_offload_connect(struct net_context *context,
					const struct net_sockaddr *addr, net_socklen_t addrlen,
					net_context_connect_cb_t cb, int32_t timeout,
					void *user_data)
{
	int ret = 0;
	struct morse_sockaddr_in m_addr = {0};
	struct morse_socket *socket;

	ARG_UNUSED(timeout);

	ret = morse_socket_check_addr(addr, addrlen);
	if (ret != 0) {
		goto out;
	}

	ret = morse_sockaddr_to_mm((const struct net_sockaddr_in *)addr, &m_addr);
	if (ret != 0) {
		LOG_ERR("Failed to connect - unable to parse address");
		ret = -EINVAL;
		goto out;
	}

	if (morse_agent_invalid()) {
		ret = -ENETDOWN;
		goto out;
	}

	socket = context->offload_context;

	ret = socket->ops->connect(socket, &m_addr);

out:
	if (cb != NULL) {
		cb(context, ret, user_data);
	}

	return ret;
}

static void morse_socket_send_done(struct morse_socket *socket, struct net_pkt *pkt, int ret)
{
	struct morse_connection *connection = socket->connection;

	if (ret != 0 && socket->ops == &morse_tcp_ops) {
		(void)atomic_cas(&connection->tx_err, 0, ret);
	}

	if (connection->send_cb != NULL) {
		connection->send_cb(socket->context, ret == 0 ? (int)net_pkt_get_len(pkt) : ret,
				    connection->send_user_data);
	}

	net_pkt_unref(pkt);
}

static int morse_socket_send_pkt(struct morse_socket *socket, struct net_pkt *pkt)
{
	const struct net_sockaddr *dst_addr = net_pkt_remote_address(pkt);
	int ret = atomic_get(&socket->connection->tx_err);

	if (ret != 0) {
		return ret;
	}

	if (dst_addr->sa_family == NET_AF_UNSPEC) {
		return socket->ops->send(socket, pkt);
	}

	return socket->ops->sendto(socket, pkt, dst_addr);
}

void morse_socket_send_work(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct morse_connection *connection =
		CONTAINER_OF(dwork, struct morse_connection, send_work);
	struct morse_socket *socket = connection->socket;
	struct net_pkt *pkt;

	while ((pkt = k_fifo_peek_head(&connection->tx_fifo)) != NULL) {
		int ret = morse_socket_send_pkt(socket, pkt);

		if (atomic_test_bit(&socket->state, MORSEMICRO_SOCKET_IS_CLOSING)) {
			return;
		}

		if (ret == -EAGAIN) {
			struct morse_data *data = morse_get_data();

			k_work_schedule_for_queue(&data->workq, dwork,
						  K_MSEC(MORSEMICRO_TX_RETRY_MS));
			return;
		}

		(void)k_fifo_get(&connection->tx_fifo, K_NO_WAIT);
		atomic_dec(&connection->tx_queued);
		morse_socket_send_done(socket, pkt, ret);
	}
}

static int morse_socket_queue_send(struct morse_socket *socket, struct net_pkt *pkt,
				   net_context_send_cb_t cb, void *user_data)
{
	struct morse_data *data = morse_get_data();
	struct morse_connection *connection = socket->connection;
	int ret = atomic_get(&connection->tx_err);

	if (atomic_test_bit(&socket->state, MORSEMICRO_SOCKET_IS_CLOSING)) {
		return -ESHUTDOWN;
	}

	if (ret != 0) {
		return ret;
	}

	if (net_pkt_get_len(pkt) > MORSEMICRO_SOCKET_BUFFER_SIZE) {
		return -EMSGSIZE;
	}

	if (atomic_inc(&connection->tx_queued) >= MORSEMICRO_TX_QUEUE_LEN) {
		atomic_dec(&connection->tx_queued);
		return -EAGAIN;
	}

	connection->send_cb = cb;
	connection->send_user_data = user_data;
	k_fifo_put(&connection->tx_fifo, pkt);
	k_work_schedule_for_queue(&data->workq, &connection->send_work, K_NO_WAIT);
	return 0;
}

static void morse_socket_wait_tx_empty(struct morse_socket *socket)
{
	k_timepoint_t end = sys_timepoint_calc(K_MSEC(MORSEMICRO_TX_DRAIN_TIMEOUT_MS));

	while (atomic_get(&socket->connection->tx_queued) > 0 && !sys_timepoint_expired(end)) {
		k_msleep(MORSEMICRO_TX_RETRY_MS);
	}
}

static int morse_socket_offload_send(struct net_pkt *pkt, net_context_send_cb_t cb, int32_t timeout,
				     void *user_data)
{
	struct net_context *context;
	struct morse_socket *socket;

	ARG_UNUSED(timeout);

	context = net_pkt_context(pkt);
	socket = (struct morse_socket *)context->offload_context;
	if (socket == NULL) {
		LOG_ERR("Failed to send - socket does not exist");
		return -ENOENT;
	}

	if (!atomic_test_bit(&socket->state, MORSEMICRO_SOCKET_IS_CONNECTED)) {
		LOG_ERR("Failed to send - socket not connected");
		return -ENOTCONN;
	}

	net_pkt_remote_address(pkt)->sa_family = NET_AF_UNSPEC;

	return morse_socket_queue_send(socket, pkt, cb, user_data);
}

static int morse_socket_offload_put(struct net_context *context)
{
	struct morse_socket *socket;
	bool has_stream;

	socket = (struct morse_socket *)context->offload_context;
	if (socket == NULL) {
		/* Return 0 so the net_context is still released */
		return 0;
	}

	morse_socket_wait_tx_empty(socket);
	atomic_set_bit(&socket->state, MORSEMICRO_SOCKET_IS_CLOSING);
	morse_socket_offload_socket_cleanup_recv(socket);
	morse_net_context_unregister(socket);

	has_stream = atomic_test_bit(&socket->state, MORSEMICRO_SOCKET_IS_CONNECTED) ||
		     atomic_test_bit(&socket->state, MORSEMICRO_SOCKET_IS_LISTENING) ||
		     atomic_test_bit(&socket->state, MORSEMICRO_SOCKET_IS_BOUND);

	if (has_stream) {
		struct mmfno *ctrl = morsemicro_fno_get_controller();
		struct mmfno_socket_close_cmd_args cmd_args = {
			.stream_id = socket->connection->stream_id,
		};
		enum mmfno_status status = mmfno_socket_close(ctrl, &cmd_args);

		if (status == MMFNO_STATUS_OK) {
			atomic_clear_bit(&socket->state, MORSEMICRO_SOCKET_IS_CONNECTED);
			LOG_DBG("Socket stream %d closed", cmd_args.stream_id);
		} else {
			LOG_ERR("Socket close failed: %d", status);
		}
	}

	context->offload_context = NULL;
	morse_socket_release(socket);
	return 0;
}

static int morse_socket_offload_get(net_sa_family_t family, enum net_sock_type type,
				    enum net_ip_protocol ip_proto, struct net_context **context)
{
	struct morse_data *data = morse_get_data();
	const struct morse_socket_ops *ops;
	struct morse_socket *socket;

	ARG_UNUSED(type);

	if (family != NET_AF_INET) {
		return -EAFNOSUPPORT;
	}

	ops = ip_proto == NET_IPPROTO_TCP ? &morse_tcp_ops : &morse_udp_ops;
	socket = morse_socket_create(*context, ops);
	if (socket == NULL) {
		LOG_ERR("Failed to create socket");
		return -ENOMEM;
	}

	net_context_bind_iface(*context, data->iface);
	return 0;
}

static int morse_socket_offload_bind(struct net_context *context, const struct net_sockaddr *addr,
				     net_socklen_t addrlen)
{
	int ret;
	struct morse_socket *socket;

	ret = morse_socket_check_addr(addr, addrlen);
	if (ret != 0) {
		return ret;
	}

	socket = (struct morse_socket *)context->offload_context;
	if (socket == NULL) {
		LOG_ERR("bind: socket does not exist");
		return -ENOENT;
	}

	if (atomic_test_bit(&socket->state, MORSEMICRO_SOCKET_IS_BOUND) ||
	    atomic_test_bit(&socket->state, MORSEMICRO_SOCKET_IS_CONNECTED)) {
		return -EINVAL;
	}

	if (morse_agent_invalid()) {
		return -ENETDOWN;
	}

	return socket->ops->bind(socket, (const struct net_sockaddr_in *)addr);
}

static int morse_socket_offload_sendto(struct net_pkt *pkt, const struct net_sockaddr *dst_addr,
				       net_socklen_t addrlen, net_context_send_cb_t cb,
				       int32_t timeout, void *user_data)
{
	struct net_context *context = net_pkt_context(pkt);
	struct morse_socket *socket = (struct morse_socket *)context->offload_context;
	int ret;

	if (socket == NULL) {
		LOG_ERR("sendto: socket does not exist");
		return -ENOENT;
	}

	/* Connected sockets ignore dst_addr */
	if (atomic_test_bit(&socket->state, MORSEMICRO_SOCKET_IS_CONNECTED)) {
		return morse_socket_offload_send(pkt, cb, timeout, user_data);
	}

	ret = morse_socket_check_addr(dst_addr, addrlen);
	if (ret != 0) {
		goto report_error;
	}

	ret = socket->ops == &morse_tcp_ops ? -ENOTCONN : morse_udp_ensure_stream(socket);
	if (ret != 0) {
		goto report_error;
	}

	net_pkt_set_remote_address(pkt, (struct net_sockaddr *)dst_addr, addrlen);
	ret = morse_socket_queue_send(socket, pkt, cb, user_data);
	if (ret != 0) {
		goto report_error;
	}

	return 0;

report_error:
	if (cb != NULL) {
		cb(context, ret, user_data);
	}

	return ret;
}

static int morse_socket_offload_listen(struct net_context *context, int backlog)
{
	struct morse_socket *socket = context->offload_context;
	int ret;

	ARG_UNUSED(backlog);

	if (socket == NULL) {
		return -ENODEV;
	}

	ret = socket->ops->listen(socket);
	if (ret < 0) {
		return ret;
	}

	atomic_set_bit(&socket->state, MORSEMICRO_SOCKET_IS_LISTENING);
	net_context_set_state(context, NET_CONTEXT_LISTENING);
	return 0;
}

static void morse_accept_failed(struct morse_connection *connection, int ret)
{
	net_tcp_accept_cb_t accept_cb = connection->accept_cb;

	if (accept_cb != NULL &&
	    !atomic_test_bit(&connection->socket->state, MORSEMICRO_SOCKET_IS_CLOSING)) {
		accept_cb(NULL, NULL, 0, ret, connection->accept_user_data);
		k_sem_give(&connection->accept_done);
	}
}

static void morse_accept_drop_stream(struct mmfno *ctrl, uint8_t stream_id)
{
	struct mmfno_socket_close_cmd_args close_args = {.stream_id = stream_id};

	(void)mmfno_socket_close(ctrl, &close_args);
}

static void morse_accept_poll_later(struct k_work_delayable *dwork)
{
	struct morse_data *data = morse_get_data();

	k_work_schedule_for_queue(&data->workq, dwork, K_MSEC(MORSEMICRO_SOCKET_ASYNC_OP_TIMEOUT));
}

void morse_socket_offload_accept_work(struct k_work *work)
{
	struct mmfno *ctrl = morsemicro_fno_get_controller();
	struct morse_data *data = morse_get_data();
	struct k_work_delayable *dwork;
	struct morse_connection *connection;
	struct mmfno_socket_accept_cmd_args cmd_args;
	struct mmfno_socket_accept_rsp_args rsp = {0};
	enum mmfno_status status;
	struct net_context *new_ctx;
	int ret;
	struct morse_socket *new_socket;
	struct net_sockaddr_in *peer;
	net_tcp_accept_cb_t accept_cb;

	dwork = k_work_delayable_from_work(work);
	connection = CONTAINER_OF(dwork, struct morse_connection, accept_work);

	if (morse_agent_invalid()) {
		morse_accept_failed(connection, -ENETDOWN);
		return;
	}

	/* The agent runs one command at a time, so poll rather than wait for a client */
	cmd_args = (struct mmfno_socket_accept_cmd_args){
		.stream_id = connection->stream_id,
		.timeout = 0,
	};

	status = mmfno_socket_accept(ctrl, &cmd_args, &rsp);
	if (status == MMFNO_STATUS_TIMEOUT) {
		morse_accept_poll_later(dwork);
		return;
	}

	if (status != MMFNO_STATUS_OK) {
		LOG_ERR("Unable to accept - %d", morse_status_to_errno(status));
		morse_accept_failed(connection, morse_status_to_errno(status));
		return;
	}

	new_ctx = NULL;
	ret = net_context_get(NET_AF_INET, NET_SOCK_STREAM, NET_IPPROTO_TCP, &new_ctx);
	if (ret < 0) {
		LOG_ERR("No context for a new connection, dropping it: %d", ret);
		morse_accept_drop_stream(ctrl, rsp.stream_id);
		morse_accept_poll_later(dwork);
		return;
	}

	/* The net_context we got above from net_context_get() might not belong to our iface */
	if (net_context_get_iface(new_ctx) != data->iface) {
		LOG_ERR("New connection is not on this interface, dropping it");
		net_context_put(new_ctx);
		morse_accept_drop_stream(ctrl, rsp.stream_id);
		morse_accept_failed(connection, -EADDRNOTAVAIL);
		return;
	}

	new_socket = new_ctx->offload_context;

	morse_connection_init(new_socket->connection, &connection->addr, rsp.stream_id);
	net_context_set_state(new_ctx, NET_CONTEXT_CONNECTED);
	atomic_clear_bit(&new_socket->state, MORSEMICRO_SOCKET_IS_OPEN);
	atomic_set_bit(&new_socket->state, MORSEMICRO_SOCKET_IS_CONNECTED);

	peer = net_sin(&new_ctx->remote);

	peer->sin_family = NET_AF_INET;
	peer->sin_port = net_htons(rsp.port);
	if (net_addr_pton(NET_AF_INET, rsp.ip_addr, &peer->sin_addr) != 0) {
		LOG_ERR("Invalid peer address %s", rsp.ip_addr);
		net_context_put(new_ctx);
		morse_accept_poll_later(dwork);
		return;
	}

	new_ctx->flags |= NET_CONTEXT_REMOTE_ADDR_SET;

	accept_cb = connection->accept_cb;
	if (accept_cb == NULL ||
	    atomic_test_bit(&connection->socket->state, MORSEMICRO_SOCKET_IS_CLOSING)) {
		LOG_DBG("Listener closing - dropping accepted stream %d", rsp.stream_id);
		net_context_put(new_ctx);
		return;
	}

	morse_socket_enable_rx_events(new_socket);
	accept_cb(new_ctx, NULL, 0, 0, connection->accept_user_data);
	k_sem_give(&connection->accept_done);
	morse_socket_start_recv(new_socket);

	k_work_schedule_for_queue(&data->workq, dwork, K_NO_WAIT);
}

static int morse_socket_offload_accept(struct net_context *context, net_tcp_accept_cb_t cb,
				       int32_t timeout, void *user_data)
{
	struct morse_data *data = morse_get_data();
	struct morse_socket *socket = context->offload_context;
	struct k_work_sync sync;
	int ret;

	if (socket == NULL) {
		return -ENODEV;
	}

	if (!atomic_test_bit(&socket->state, MORSEMICRO_SOCKET_IS_LISTENING)) {
		LOG_ERR("Socket is not listening");
		return -EINVAL;
	}

	if (cb != NULL && morse_agent_invalid()) {
		return -ENETDOWN;
	}

	k_sem_reset(&socket->connection->accept_done);
	socket->connection->accept_cb = cb;
	socket->connection->accept_user_data = user_data;

	if (cb == NULL) {
		/* Zephyr calls accept() with a NULL cb when the socket is closing */
		k_work_cancel_delayable_sync(&socket->connection->accept_work, &sync);
		return 0;
	}

	k_work_reschedule_for_queue(&data->workq, &socket->connection->accept_work, K_NO_WAIT);

	if (timeout == 0) {
		return 0;
	}

	ret = k_sem_take(&socket->connection->accept_done, SYS_TIMEOUT_MS(timeout));

	socket->connection->accept_cb = NULL;
	k_work_cancel_delayable_sync(&socket->connection->accept_work, &sync);
	return ret == -EAGAIN ? -ETIMEDOUT : ret;
}

static struct net_offload morse_socket_offload_vtable = {
	.get = morse_socket_offload_get,
	.bind = morse_socket_offload_bind,
	.connect = morse_socket_offload_connect,
	.send = morse_socket_offload_send,
	.recv = morse_socket_offload_recv,
	.put = morse_socket_offload_put,
	.sendto = morse_socket_offload_sendto,
	.listen = morse_socket_offload_listen,
	.accept = morse_socket_offload_accept,
};

void morse_socket_offload_init(struct net_if *iface)
{
	net_if_offload_set(iface, &morse_socket_offload_vtable);
}
