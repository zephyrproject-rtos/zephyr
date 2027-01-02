/*
 * Copyright (c) Qualcomm Technologies, Inc. and/or its subsidiaries.
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* AF_VSOCK stream sockets on top of the virtio socket packet protocol.
 *
 * All socket state is protected by vsock_lock. Socket calls arrive with the
 * descriptor lock held; a blocking call drops both locks while it waits so
 * that other calls on the same descriptor and the receive path can progress.
 */

#include <errno.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/socket.h>
#include <zephyr/net/vsock.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/fdtable.h>
#include <zephyr/sys/slist.h>

LOG_MODULE_REGISTER(net_sock_vsock, CONFIG_NET_SOCKETS_LOG_LEVEL);

#define VSOCK_MAX      ((uint32_t)CONFIG_NET_SOCKETS_VSOCK_MAX)
#define VSOCK_BUF_SIZE ((uint32_t)CONFIG_NET_SOCKETS_VSOCK_BUF_SIZE)

#define VSOCK_SHUTDOWN_BOTH (VSOCK_SHUTDOWN_RCV | VSOCK_SHUTDOWN_SEND)

/* First port handed out to sockets that do not bind a port */
#define VSOCK_EPHEMERAL_PORT_MIN 1024U

#define VSOCK_CONNECT_TIMEOUT K_SECONDS(2)
/* Time for the peer to reset a connection after close() */
#define VSOCK_CLOSE_TIMEOUT   K_SECONDS(8)

enum vsock_state {
	VSOCK_FREE,
	/* Created, not connected */
	VSOCK_UNCONNECTED,
	VSOCK_LISTEN,
	/* REQUEST sent, waiting for RESPONSE */
	VSOCK_CONNECTING,
	VSOCK_CONNECTED,
	/* Peer reset the connection, the descriptor is still open */
	VSOCK_DISCONNECTED,
	/* Descriptor closed, SHUTDOWN sent, waiting for RST */
	VSOCK_CLOSING,
};

__net_socket struct vsock_sock {
	enum vsock_state state;
	bool has_fd;
	bool bound;
	bool nonblock;
	/* Accepted connection waiting in the accept queue of its parent */
	bool pending;
	/* Threads blocked on this socket */
	uint8_t waiters;
	uint8_t local_shut;
	uint8_t peer_shut;
	/* Control packets the transport refused, sent once it has a free buffer */
	bool pend_shut;
	bool pend_credit;
	int err;

	uint32_t local_port;
	uint32_t peer_cid;
	uint32_t peer_port;

	/* Receive ring, counters are in bytes */
	uint32_t rx_head;
	uint32_t rx_len;
	uint32_t fwd_cnt;
	uint32_t fwd_cnt_sent;

	/* Credit of the peer */
	uint32_t peer_buf_alloc;
	uint32_t peer_fwd_cnt;
	uint32_t tx_cnt;

	/* Listening socket */
	sys_slist_t accept_q;
	uint16_t backlog;
	uint16_t n_pending;
	sys_snode_t node;

	k_timeout_t rcvtimeo;
	k_timeout_t sndtimeo;

	struct k_mutex *fd_lock;
	struct k_condvar cond;
	struct k_poll_signal sig_rd;
	struct k_poll_signal sig_wr;
	/* Connect and close timeout */
	struct k_work_delayable timer;
};

static struct vsock_sock vsock_socks[VSOCK_MAX];
static uint8_t vsock_rxbuf[VSOCK_MAX][VSOCK_BUF_SIZE];

static K_MUTEX_DEFINE(vsock_lock);
static const struct device *vsock_dev;
static const struct vsock_transport *vsock_tp;
static uint32_t vsock_next_port = VSOCK_EPHEMERAL_PORT_MIN;
/* Set when the transport refused a packet, until it reports a free buffer */
static atomic_t vsock_tx_full;

static void tx_work_handler(struct k_work *work);
static K_WORK_DEFINE(vsock_tx_work, tx_work_handler);

static const struct socket_op_vtable vsock_fd_op_vtable;

static inline uint8_t *sock_rxbuf(struct vsock_sock *s)
{
	return vsock_rxbuf[s - vsock_socks];
}

static uint32_t local_cid(void)
{
	if (vsock_tp == NULL) {
		return NET_VMADDR_CID_ANY;
	}

	return vsock_tp->get_local_cid(vsock_dev);
}

/* Wake every thread and poll() waiting on the socket */
static void sock_notify(struct vsock_sock *s)
{
	(void)k_condvar_broadcast(&s->cond);
	(void)k_poll_signal_raise(&s->sig_rd, 0);
	(void)k_poll_signal_raise(&s->sig_wr, 0);
}

static uint32_t peer_credit(const struct vsock_sock *s)
{
	uint32_t in_flight = s->tx_cnt - s->peer_fwd_cnt;

	if (in_flight >= s->peer_buf_alloc) {
		return 0U;
	}

	return s->peer_buf_alloc - in_flight;
}

static void fill_hdr(struct vsock_pkt_hdr *hdr, uint32_t src_cid, uint32_t src_port,
		     uint32_t dst_cid, uint32_t dst_port, enum vsock_op op, uint32_t flags,
		     uint32_t len, uint32_t fwd_cnt)
{
	hdr->src_cid = sys_cpu_to_le64(src_cid);
	hdr->dst_cid = sys_cpu_to_le64(dst_cid);
	hdr->src_port = sys_cpu_to_le32(src_port);
	hdr->dst_port = sys_cpu_to_le32(dst_port);
	hdr->len = sys_cpu_to_le32(len);
	hdr->type = sys_cpu_to_le16(VSOCK_TYPE_STREAM);
	hdr->op = sys_cpu_to_le16(op);
	hdr->flags = sys_cpu_to_le32(flags);
	hdr->buf_alloc = sys_cpu_to_le32(VSOCK_BUF_SIZE);
	hdr->fwd_cnt = sys_cpu_to_le32(fwd_cnt);
}

static void sock_fill_hdr(struct vsock_sock *s, struct vsock_pkt_hdr *hdr, enum vsock_op op,
			  uint32_t flags, uint32_t len)
{
	fill_hdr(hdr, local_cid(), s->local_port, s->peer_cid, s->peer_port, op, flags, len,
		 s->fwd_cnt);
}

/* Queue a packet, -EAGAIN if the transport has no free buffer */
static int tp_send(const struct vsock_pkt_hdr *hdr, const void *payload, size_t len)
{
	int ret = vsock_tp->send(vsock_dev, hdr, payload, len);

	if (ret == -EAGAIN) {
		/* Retry in case a buffer was freed before the flag was set */
		(void)atomic_set(&vsock_tx_full, 1);
		ret = vsock_tp->send(vsock_dev, hdr, payload, len);
	}

	return ret;
}

/* Send a packet without payload */
static int sock_send_ctrl(struct vsock_sock *s, enum vsock_op op, uint32_t flags)
{
	struct vsock_pkt_hdr hdr;
	int ret;

	if (vsock_tp == NULL) {
		return -ENETDOWN;
	}

	sock_fill_hdr(s, &hdr, op, flags, 0U);
	ret = tp_send(&hdr, NULL, 0U);
	if (ret < 0) {
		LOG_WRN("op %d to %u:%u failed: %d", op, s->peer_cid, s->peer_port, ret);
		return ret;
	}

	s->fwd_cnt_sent = sys_le32_to_cpu(hdr.fwd_cnt);

	return 0;
}

/* The peer would stall or never see the end of the stream without these */
static void sock_send_credit(struct vsock_sock *s)
{
	s->pend_credit = sock_send_ctrl(s, VSOCK_OP_CREDIT_UPDATE, 0U) < 0;
}

static void sock_send_shutdown(struct vsock_sock *s)
{
	s->pend_shut = sock_send_ctrl(s, VSOCK_OP_SHUTDOWN, s->local_shut) < 0;
}

/* Reply RST to a packet that matches no socket */
static void send_rst_reply(const struct vsock_pkt_hdr *in)
{
	struct vsock_pkt_hdr hdr;

	if (vsock_tp == NULL) {
		return;
	}

	fill_hdr(&hdr, (uint32_t)sys_le64_to_cpu(in->dst_cid), sys_le32_to_cpu(in->dst_port),
		 (uint32_t)sys_le64_to_cpu(in->src_cid), sys_le32_to_cpu(in->src_port),
		 VSOCK_OP_RST, 0U, 0U, 0U);
	(void)tp_send(&hdr, NULL, 0U);
}

static void sock_release(struct vsock_sock *s)
{
	if (s->has_fd || s->waiters > 0U || s->pending || s->state == VSOCK_CLOSING) {
		return;
	}

	(void)k_work_cancel_delayable(&s->timer);
	s->state = VSOCK_FREE;
	LOG_DBG("socket %d free", (int)(s - vsock_socks));
}

static void timer_handler(struct k_work *work);

static struct vsock_sock *sock_alloc(void)
{
	ARRAY_FOR_EACH_PTR(vsock_socks, s) {
		if (s->state != VSOCK_FREE) {
			continue;
		}

		/* The timer may still run once after an earlier user cancelled it */
		if (k_work_delayable_busy_get(&s->timer) != 0) {
			continue;
		}

		memset(s, 0, offsetof(struct vsock_sock, cond));
		s->state = VSOCK_UNCONNECTED;
		s->local_port = NET_VMADDR_PORT_ANY;
		s->rcvtimeo = K_FOREVER;
		s->sndtimeo = K_FOREVER;
		sys_slist_init(&s->accept_q);
		k_condvar_init(&s->cond);
		k_poll_signal_init(&s->sig_rd);
		k_poll_signal_init(&s->sig_wr);
		k_work_init_delayable(&s->timer, timer_handler);
		return s;
	}

	return NULL;
}

static bool port_in_use(uint32_t port)
{
	ARRAY_FOR_EACH_PTR(vsock_socks, s) {
		if (s->state != VSOCK_FREE && s->bound && s->local_port == port) {
			return true;
		}
	}

	return false;
}

static int sock_autobind(struct vsock_sock *s)
{
	/* Other sockets use at most VSOCK_MAX - 1 ports */
	for (uint32_t i = 0U; i < VSOCK_MAX; i++) {
		uint32_t port = vsock_next_port++;

		if (vsock_next_port == NET_VMADDR_PORT_ANY) {
			vsock_next_port = VSOCK_EPHEMERAL_PORT_MIN;
		}

		if (!port_in_use(port)) {
			s->local_port = port;
			s->bound = true;
			return 0;
		}
	}

	return -EADDRINUSE;
}

/* Wait for a change of the socket state until end, called with vsock_lock held */
static int sock_wait(struct vsock_sock *s, k_timepoint_t end)
{
	struct k_mutex *fd_lock = s->fd_lock;
	int ret;

	if (fd_lock != NULL) {
		(void)k_mutex_unlock(fd_lock);
	}

	s->waiters++;
	ret = k_condvar_wait(&s->cond, &vsock_lock, sys_timepoint_timeout(end));

	if (fd_lock != NULL) {
		/* Keep the descriptor lock before vsock_lock ordering */
		(void)k_mutex_unlock(&vsock_lock);
		(void)k_mutex_lock(fd_lock, K_FOREVER);
		(void)k_mutex_lock(&vsock_lock, K_FOREVER);
	}

	s->waiters--;

	if (!s->has_fd) {
		/* Closed by another thread */
		sock_release(s);
		return -EBADF;
	}

	return ret == 0 ? 0 : -EAGAIN;
}

static void sock_set_addr(struct net_sockaddr *addr, net_socklen_t *addrlen, uint32_t cid,
			  uint32_t port)
{
	struct net_sockaddr_vm vm = {
		.svm_family = NET_AF_VSOCK,
		.svm_port = port,
		.svm_cid = cid,
	};

	if (addr == NULL || addrlen == NULL) {
		return;
	}

	memcpy(addr, &vm, MIN(*addrlen, sizeof(vm)));
	*addrlen = sizeof(vm);
}

static int sock_check_addr(const struct net_sockaddr *addr, net_socklen_t addrlen,
			   const struct net_sockaddr_vm **vm)
{
	if (addr == NULL || addrlen < sizeof(struct net_sockaddr_vm)) {
		return -EINVAL;
	}

	*vm = (const struct net_sockaddr_vm *)addr;
	if ((*vm)->svm_family != NET_AF_VSOCK) {
		return -EAFNOSUPPORT;
	}

	return 0;
}

/* Drop vsock_lock and convert a negative errno value to the socket API convention */
static int sock_ret(int ret)
{
	(void)k_mutex_unlock(&vsock_lock);

	if (ret < 0) {
		errno = -ret;
		return -1;
	}

	return ret;
}

static int vsock_socket(int family, int type, int proto)
{
	struct vsock_sock *s;
	int fd;

	ARG_UNUSED(family);
	ARG_UNUSED(type);
	ARG_UNUSED(proto);

	fd = zvfs_reserve_fd();
	if (fd < 0) {
		return -1;
	}

	(void)k_mutex_lock(&vsock_lock, K_FOREVER);
	s = sock_alloc();
	if (s != NULL) {
		s->has_fd = true;
	}
	(void)k_mutex_unlock(&vsock_lock);

	if (s == NULL) {
		zvfs_free_fd(fd);
		errno = ENOMEM;
		return -1;
	}

	zvfs_finalize_typed_fd(fd, s, &vsock_fd_op_vtable.fd_vtable, ZVFS_MODE_IFSOCK);

	return fd;
}

static int vsock_bind(void *obj, const struct net_sockaddr *addr, net_socklen_t addrlen)
{
	struct vsock_sock *s = obj;
	const struct net_sockaddr_vm *vm;
	int ret;

	ret = sock_check_addr(addr, addrlen, &vm);
	if (ret < 0) {
		errno = -ret;
		return -1;
	}

	(void)k_mutex_lock(&vsock_lock, K_FOREVER);

	if (s->state != VSOCK_UNCONNECTED || s->bound) {
		return sock_ret(-EINVAL);
	}

	if (vm->svm_cid != NET_VMADDR_CID_ANY && vm->svm_cid != local_cid()) {
		return sock_ret(-EADDRNOTAVAIL);
	}

	if (vm->svm_port == NET_VMADDR_PORT_ANY) {
		return sock_ret(sock_autobind(s));
	}

	if (port_in_use(vm->svm_port)) {
		return sock_ret(-EADDRINUSE);
	}

	s->local_port = vm->svm_port;
	s->bound = true;

	return sock_ret(0);
}

static int vsock_connect(void *obj, const struct net_sockaddr *addr, net_socklen_t addrlen)
{
	struct vsock_sock *s = obj;
	const struct net_sockaddr_vm *vm;
	int ret;

	ret = sock_check_addr(addr, addrlen, &vm);
	if (ret < 0) {
		errno = -ret;
		return -1;
	}

	(void)k_mutex_lock(&vsock_lock, K_FOREVER);

	switch (s->state) {
	case VSOCK_UNCONNECTED:
		break;
	case VSOCK_CONNECTING:
		return sock_ret(-EALREADY);
	case VSOCK_CONNECTED:
	case VSOCK_DISCONNECTED:
		return sock_ret(-EISCONN);
	default:
		return sock_ret(-EINVAL);
	}

	if (vsock_tp == NULL) {
		return sock_ret(-ENETUNREACH);
	}

	if (!s->bound) {
		ret = sock_autobind(s);
		if (ret < 0) {
			return sock_ret(ret);
		}
	}

	s->peer_cid = vm->svm_cid;
	s->peer_port = vm->svm_port;
	s->peer_buf_alloc = 0U;
	s->peer_fwd_cnt = 0U;
	s->tx_cnt = 0U;
	s->err = 0;
	s->state = VSOCK_CONNECTING;

	ret = sock_send_ctrl(s, VSOCK_OP_REQUEST, 0U);
	while (ret == -EAGAIN && !s->nonblock) {
		/* Wait for a free transport buffer */
		ret = sock_wait(s, sys_timepoint_calc(K_FOREVER));
		if (ret == -EBADF) {
			return sock_ret(ret);
		}

		if (s->state != VSOCK_CONNECTING) {
			ret = -ECONNRESET;
			break;
		}

		ret = sock_send_ctrl(s, VSOCK_OP_REQUEST, 0U);
	}

	if (ret < 0) {
		s->state = VSOCK_UNCONNECTED;
		s->err = 0;
		return sock_ret(ret);
	}

	(void)k_work_reschedule(&s->timer, VSOCK_CONNECT_TIMEOUT);

	while (s->state == VSOCK_CONNECTING) {
		if (s->nonblock) {
			return sock_ret(-EINPROGRESS);
		}

		ret = sock_wait(s, sys_timepoint_calc(K_FOREVER));
		if (ret == -EBADF) {
			return sock_ret(ret);
		}
	}

	if (s->state == VSOCK_CONNECTED) {
		return sock_ret(0);
	}

	ret = s->err != 0 ? -s->err : -ECONNREFUSED;
	s->err = 0;

	return sock_ret(ret);
}

static int vsock_listen(void *obj, int backlog)
{
	struct vsock_sock *s = obj;

	(void)k_mutex_lock(&vsock_lock, K_FOREVER);

	if (!s->bound || (s->state != VSOCK_UNCONNECTED && s->state != VSOCK_LISTEN)) {
		return sock_ret(-EINVAL);
	}

	s->backlog = (uint16_t)CLAMP(backlog, 1, (int)VSOCK_MAX);
	s->state = VSOCK_LISTEN;

	return sock_ret(0);
}

static int vsock_accept(void *obj, struct net_sockaddr *addr, net_socklen_t *addrlen)
{
	struct vsock_sock *s = obj;
	struct vsock_sock *child;
	sys_snode_t *node;
	k_timepoint_t end;
	int fd;
	int ret;

	/* Reserve the descriptor first, closing a descriptor locks in the other order */
	fd = zvfs_reserve_fd();
	if (fd < 0) {
		return -1;
	}

	(void)k_mutex_lock(&vsock_lock, K_FOREVER);
	end = sys_timepoint_calc(s->rcvtimeo);

	for (;;) {
		if (s->state != VSOCK_LISTEN) {
			ret = -EINVAL;
			goto fail;
		}

		node = sys_slist_get(&s->accept_q);
		if (node != NULL) {
			break;
		}

		if (s->nonblock) {
			ret = -EAGAIN;
			goto fail;
		}

		ret = sock_wait(s, end);
		if (ret < 0) {
			goto fail;
		}
	}

	child = CONTAINER_OF(node, struct vsock_sock, node);
	s->n_pending--;
	child->pending = false;
	child->has_fd = true;
	sock_set_addr(addr, addrlen, child->peer_cid, child->peer_port);
	(void)k_mutex_unlock(&vsock_lock);

	zvfs_finalize_typed_fd(fd, child, &vsock_fd_op_vtable.fd_vtable, ZVFS_MODE_IFSOCK);

	return fd;

fail:
	(void)k_mutex_unlock(&vsock_lock);
	zvfs_free_fd(fd);
	errno = -ret;
	return -1;
}

/* Tell the peer about freed receive space. While less than a 1/4 is not
 * announced, the peer still has 3/4 of the buffer as credit.
 */
static void sock_update_credit(struct vsock_sock *s)
{
	if (s->state == VSOCK_CONNECTED && s->fwd_cnt - s->fwd_cnt_sent >= VSOCK_BUF_SIZE / 4U) {
		sock_send_credit(s);
	}
}

/* Copy received data to buf, return the number of bytes copied */
static size_t sock_copy_out(struct vsock_sock *s, uint8_t *buf, size_t max_len, int flags)
{
	const uint8_t *ring = sock_rxbuf(s);
	size_t n = MIN(max_len, s->rx_len);
	size_t first = MIN(n, VSOCK_BUF_SIZE - s->rx_head);

	memcpy(buf, &ring[s->rx_head], first);
	memcpy(buf + first, ring, n - first);

	if ((flags & ZSOCK_MSG_PEEK) == 0) {
		s->rx_head = (s->rx_head + n) % VSOCK_BUF_SIZE;
		s->rx_len -= n;
		s->fwd_cnt += n;
		sock_update_credit(s);
	}

	return n;
}

static int sock_eof(struct vsock_sock *s)
{
	int err = s->err;

	s->err = 0;

	return -err;
}

static ssize_t sock_recv(struct vsock_sock *s, void *buf, size_t max_len, int flags)
{
	bool nonblock = s->nonblock || (flags & ZSOCK_MSG_DONTWAIT) != 0;
	bool waitall = (flags & (ZSOCK_MSG_WAITALL | ZSOCK_MSG_PEEK)) == ZSOCK_MSG_WAITALL;
	k_timepoint_t end = sys_timepoint_calc(s->rcvtimeo);
	size_t copied = 0U;
	int ret = 0;

	for (;;) {
		if (s->state != VSOCK_CONNECTED && s->state != VSOCK_DISCONNECTED) {
			ret = -ENOTCONN;
			break;
		}

		if (s->rx_len > 0U) {
			copied +=
				sock_copy_out(s, (uint8_t *)buf + copied, max_len - copied, flags);
			if (!waitall || copied == max_len) {
				break;
			}

			continue;
		}

		if ((s->peer_shut & VSOCK_SHUTDOWN_SEND) != 0U ||
		    (s->local_shut & VSOCK_SHUTDOWN_RCV) != 0U || s->state == VSOCK_DISCONNECTED) {
			ret = copied > 0U ? 0 : sock_eof(s);
			break;
		}

		if (nonblock) {
			ret = -EAGAIN;
			break;
		}

		ret = sock_wait(s, end);
		if (ret < 0) {
			break;
		}
	}

	if (copied > 0U) {
		return copied;
	}

	return ret;
}

static ssize_t sock_send(struct vsock_sock *s, const void *buf, size_t len, int flags)
{
	bool nonblock = s->nonblock || (flags & ZSOCK_MSG_DONTWAIT) != 0;
	k_timepoint_t end = sys_timepoint_calc(s->sndtimeo);
	struct vsock_pkt_hdr hdr;
	size_t sent = 0U;
	int ret = 0;

	while (sent < len) {
		uint32_t credit;
		size_t chunk;

		if (s->state == VSOCK_DISCONNECTED) {
			ret = -ECONNRESET;
			break;
		}

		if (s->state != VSOCK_CONNECTED) {
			ret = -ENOTCONN;
			break;
		}

		if ((s->local_shut & VSOCK_SHUTDOWN_SEND) != 0U ||
		    (s->peer_shut & VSOCK_SHUTDOWN_RCV) != 0U) {
			ret = -EPIPE;
			break;
		}

		credit = peer_credit(s);
		if (credit > 0U) {
			chunk = MIN(len - sent, MIN(credit, vsock_tp->max_payload));
			sock_fill_hdr(s, &hdr, VSOCK_OP_RW, 0U, chunk);
			ret = tp_send(&hdr, (const uint8_t *)buf + sent, chunk);
			if (ret == 0) {
				s->tx_cnt += chunk;
				s->fwd_cnt_sent = sys_le32_to_cpu(hdr.fwd_cnt);
				sent += chunk;
				continue;
			}

			if (ret != -EAGAIN) {
				break;
			}
		}

		/* No credit, or no free transport buffer */
		if (nonblock) {
			ret = -EAGAIN;
			break;
		}

		ret = sock_wait(s, end);
		if (ret < 0) {
			break;
		}
	}

	if (sent > 0U) {
		return sent;
	}

	return ret;
}

static ssize_t vsock_recvfrom(void *obj, void *buf, size_t max_len, int flags,
			      struct net_sockaddr *src_addr, net_socklen_t *addrlen)
{
	struct vsock_sock *s = obj;
	ssize_t ret;

	(void)k_mutex_lock(&vsock_lock, K_FOREVER);
	ret = sock_recv(s, buf, max_len, flags);
	if (ret >= 0) {
		sock_set_addr(src_addr, addrlen, s->peer_cid, s->peer_port);
	}

	return sock_ret(ret);
}

static ssize_t vsock_sendto(void *obj, const void *buf, size_t len, int flags,
			    const struct net_sockaddr *dest_addr, net_socklen_t addrlen)
{
	struct vsock_sock *s = obj;

	ARG_UNUSED(dest_addr);
	ARG_UNUSED(addrlen);

	(void)k_mutex_lock(&vsock_lock, K_FOREVER);
	return sock_ret(sock_send(s, buf, len, flags));
}

static ssize_t vsock_read(void *obj, void *buf, size_t sz)
{
	return vsock_recvfrom(obj, buf, sz, 0, NULL, NULL);
}

static ssize_t vsock_write(void *obj, const void *buf, size_t sz)
{
	return vsock_sendto(obj, buf, sz, 0, NULL, 0);
}

static int vsock_shutdown(void *obj, int how)
{
	struct vsock_sock *s = obj;
	uint8_t flags;

	switch (how) {
	case ZSOCK_SHUT_RD:
		flags = VSOCK_SHUTDOWN_RCV;
		break;
	case ZSOCK_SHUT_WR:
		flags = VSOCK_SHUTDOWN_SEND;
		break;
	case ZSOCK_SHUT_RDWR:
		flags = VSOCK_SHUTDOWN_BOTH;
		break;
	default:
		errno = EINVAL;
		return -1;
	}

	(void)k_mutex_lock(&vsock_lock, K_FOREVER);

	if (s->state != VSOCK_CONNECTED) {
		return sock_ret(-ENOTCONN);
	}

	s->local_shut |= flags;
	sock_send_shutdown(s);
	sock_notify(s);

	return sock_ret(0);
}

static void sock_reset_child(struct vsock_sock *child)
{
	(void)sock_send_ctrl(child, VSOCK_OP_RST, 0U);
	child->pending = false;
	child->state = VSOCK_DISCONNECTED;
	sock_release(child);
}

static int vsock_close(void *obj, int fd)
{
	struct vsock_sock *s = obj;
	sys_snode_t *node;

	ARG_UNUSED(fd);

	(void)k_mutex_lock(&vsock_lock, K_FOREVER);

	s->has_fd = false;
	LOG_DBG("close socket %d state %d", (int)(s - vsock_socks), s->state);
	s->fd_lock = NULL;

	switch (s->state) {
	case VSOCK_LISTEN:
		while ((node = sys_slist_get(&s->accept_q)) != NULL) {
			sock_reset_child(CONTAINER_OF(node, struct vsock_sock, node));
		}
		s->n_pending = 0U;
		s->state = VSOCK_UNCONNECTED;
		break;
	case VSOCK_CONNECTING:
		(void)sock_send_ctrl(s, VSOCK_OP_RST, 0U);
		s->state = VSOCK_UNCONNECTED;
		break;
	case VSOCK_CONNECTED:
		if (s->peer_shut == VSOCK_SHUTDOWN_BOTH) {
			(void)sock_send_ctrl(s, VSOCK_OP_RST, 0U);
			s->state = VSOCK_UNCONNECTED;
			break;
		}

		/* Wait for the peer to reset the connection */
		s->local_shut = VSOCK_SHUTDOWN_BOTH;
		sock_send_shutdown(s);
		s->state = VSOCK_CLOSING;
		(void)k_work_reschedule(&s->timer, VSOCK_CLOSE_TIMEOUT);
		break;
	default:
		break;
	}

	sock_notify(s);
	sock_release(s);

	(void)k_mutex_unlock(&vsock_lock);

	return 0;
}

static bool sock_readable(const struct vsock_sock *s)
{
	if (s->state == VSOCK_LISTEN) {
		return !sys_slist_is_empty(&s->accept_q);
	}

	return s->rx_len > 0U || (s->peer_shut & VSOCK_SHUTDOWN_SEND) != 0U ||
	       (s->local_shut & VSOCK_SHUTDOWN_RCV) != 0U || s->state == VSOCK_DISCONNECTED;
}

static bool sock_writable(const struct vsock_sock *s)
{
	if (s->state == VSOCK_CONNECTED) {
		return (peer_credit(s) > 0U && atomic_get(&vsock_tx_full) == 0) ||
		       (s->local_shut & VSOCK_SHUTDOWN_SEND) != 0U ||
		       (s->peer_shut & VSOCK_SHUTDOWN_RCV) != 0U;
	}

	/* A failed connect or reset connection does not block writers */
	return s->state == VSOCK_DISCONNECTED || (s->state == VSOCK_UNCONNECTED && s->err != 0);
}

static short sock_revents(const struct vsock_sock *s, short events)
{
	short revents = 0;

	if ((events & ZSOCK_POLLIN) != 0 && sock_readable(s)) {
		revents |= ZSOCK_POLLIN;
	}

	if ((events & ZSOCK_POLLOUT) != 0 && sock_writable(s)) {
		revents |= ZSOCK_POLLOUT;
	}

	if (s->err != 0) {
		revents |= ZSOCK_POLLERR;
	}

	if (s->state == VSOCK_DISCONNECTED ||
	    (s->state == VSOCK_CONNECTED && s->peer_shut == VSOCK_SHUTDOWN_BOTH)) {
		revents |= ZSOCK_POLLHUP;
	}

	return revents;
}

static size_t sock_poll_sigs(struct vsock_sock *s, short events, struct k_poll_signal *sigs[2])
{
	size_t n = 0U;

	if ((events & ZSOCK_POLLIN) != 0 || (events & ZSOCK_POLLOUT) == 0) {
		sigs[n] = &s->sig_rd;
		n++;
	}

	if ((events & ZSOCK_POLLOUT) != 0) {
		sigs[n] = &s->sig_wr;
		n++;
	}

	return n;
}

static int vsock_poll_prepare(void *obj, struct zvfs_pollfd *pfd, struct k_poll_event **pev,
			      struct k_poll_event *pev_end)
{
	struct vsock_sock *s = obj;
	struct k_poll_signal *sigs[2];
	size_t n = sock_poll_sigs(s, pfd->events, sigs);
	int ret = 0;

	if ((size_t)(pev_end - *pev) < n) {
		return -ENOMEM;
	}

	(void)k_mutex_lock(&vsock_lock, K_FOREVER);

	for (size_t i = 0U; i < n; i++) {
		k_poll_signal_reset(sigs[i]);
		k_poll_event_init(*pev, K_POLL_TYPE_SIGNAL, K_POLL_MODE_NOTIFY_ONLY, sigs[i]);
		(*pev)++;
	}

	if (sock_revents(s, pfd->events) != 0) {
		ret = -EALREADY;
	}

	(void)k_mutex_unlock(&vsock_lock);

	return ret;
}

static int vsock_poll_update(void *obj, struct zvfs_pollfd *pfd, struct k_poll_event **pev)
{
	struct vsock_sock *s = obj;
	struct k_poll_signal *sigs[2];
	size_t n = sock_poll_sigs(s, pfd->events, sigs);
	int ret = 0;

	*pev += n;

	(void)k_mutex_lock(&vsock_lock, K_FOREVER);

	pfd->revents = sock_revents(s, pfd->events);
	if (pfd->revents == 0) {
		/* Woken by a change that did not make the socket ready */
		for (size_t i = 0U; i < n; i++) {
			k_poll_signal_reset(sigs[i]);
		}
		ret = -EAGAIN;
	}

	(void)k_mutex_unlock(&vsock_lock);

	return ret;
}

static int vsock_ioctl(void *obj, unsigned int request, va_list args)
{
	struct vsock_sock *s = obj;
	int ret = 0;

	(void)k_mutex_lock(&vsock_lock, K_FOREVER);

	switch (request) {
	case ZVFS_F_GETFL:
		ret = s->nonblock ? (int)ZVFS_O_NONBLOCK : 0;
		break;
	case ZVFS_F_SETFL:
		s->nonblock = (va_arg(args, int) & ZVFS_O_NONBLOCK) != 0;
		break;
	case ZFD_IOCTL_FIONBIO:
		s->nonblock = true;
		break;
	case ZFD_IOCTL_FIONREAD:
		*va_arg(args, int *) = (int)s->rx_len;
		break;
	case ZFD_IOCTL_SET_LOCK:
		s->fd_lock = va_arg(args, struct k_mutex *);
		break;
	default:
		ret = -EOPNOTSUPP;
		break;
	}

	return sock_ret(ret);
}

static int sock_get_timeout(k_timeout_t *timeout, const void *optval, net_socklen_t optlen)
{
	const struct zsock_timeval *tv = optval;

	if (optval == NULL || optlen != sizeof(*tv) || tv->tv_sec < 0 || tv->tv_usec < 0) {
		return -EINVAL;
	}

	if (tv->tv_sec == 0 && tv->tv_usec == 0) {
		*timeout = K_FOREVER;
	} else {
		*timeout = K_USEC(tv->tv_sec * 1000000ULL + tv->tv_usec);
	}

	return 0;
}

static int vsock_setsockopt(void *obj, int level, int optname, const void *optval,
			    net_socklen_t optlen)
{
	struct vsock_sock *s = obj;
	int ret = -ENOPROTOOPT;

	(void)k_mutex_lock(&vsock_lock, K_FOREVER);

	if (level == ZSOCK_SOL_SOCKET && optname == ZSOCK_SO_RCVTIMEO) {
		ret = sock_get_timeout(&s->rcvtimeo, optval, optlen);
	} else if (level == ZSOCK_SOL_SOCKET && optname == ZSOCK_SO_SNDTIMEO) {
		ret = sock_get_timeout(&s->sndtimeo, optval, optlen);
	} else {
		/* Unsupported option, let ret stays as -ENOPROTOOPT */
	}

	return sock_ret(ret);
}

static int vsock_getsockopt(void *obj, int level, int optname, void *optval, net_socklen_t *optlen)
{
	struct vsock_sock *s = obj;
	int val;

	if (level != ZSOCK_SOL_SOCKET) {
		errno = ENOPROTOOPT;
		return -1;
	}

	if (optval == NULL || optlen == NULL || *optlen < sizeof(int)) {
		errno = EINVAL;
		return -1;
	}

	(void)k_mutex_lock(&vsock_lock, K_FOREVER);

	switch (optname) {
	case ZSOCK_SO_ERROR:
		val = s->err;
		s->err = 0;
		break;
	case ZSOCK_SO_TYPE:
		val = NET_SOCK_STREAM;
		break;
	case ZSOCK_SO_DOMAIN:
		val = NET_AF_VSOCK;
		break;
	case ZSOCK_SO_PROTOCOL:
		val = 0;
		break;
	case ZSOCK_SO_RCVBUF:
		val = (int)VSOCK_BUF_SIZE;
		break;
	default:
		return sock_ret(-ENOPROTOOPT);
	}

	*(int *)optval = val;
	*optlen = sizeof(int);

	return sock_ret(0);
}

static int vsock_getsockname(void *obj, struct net_sockaddr *addr, net_socklen_t *addrlen)
{
	struct vsock_sock *s = obj;

	(void)k_mutex_lock(&vsock_lock, K_FOREVER);
	sock_set_addr(addr, addrlen, local_cid(), s->local_port);
	return sock_ret(0);
}

static int vsock_getpeername(void *obj, struct net_sockaddr *addr, net_socklen_t *addrlen)
{
	struct vsock_sock *s = obj;

	(void)k_mutex_lock(&vsock_lock, K_FOREVER);

	if (s->state != VSOCK_CONNECTED && s->state != VSOCK_DISCONNECTED) {
		return sock_ret(-ENOTCONN);
	}

	sock_set_addr(addr, addrlen, s->peer_cid, s->peer_port);
	return sock_ret(0);
}

/* The connection is gone, err is reported to connect() or after the received data */
static void sock_reset(struct vsock_sock *s, int err)
{
	switch (s->state) {
	case VSOCK_CONNECTING:
		(void)k_work_cancel_delayable(&s->timer);
		s->err = err;
		s->state = VSOCK_UNCONNECTED;
		break;
	case VSOCK_CONNECTED:
		s->err = err;
		s->peer_shut = VSOCK_SHUTDOWN_BOTH;
		s->state = VSOCK_DISCONNECTED;
		break;
	case VSOCK_CLOSING:
		s->state = VSOCK_UNCONNECTED;
		sock_release(s);
		break;
	default:
		return;
	}

	sock_notify(s);
}

static void timer_handler(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct vsock_sock *s = CONTAINER_OF(dwork, struct vsock_sock, timer);

	(void)k_mutex_lock(&vsock_lock, K_FOREVER);

	/* Otherwise a stale run for an earlier state */
	if (s->state == VSOCK_CONNECTING || s->state == VSOCK_CLOSING) {
		(void)sock_send_ctrl(s, VSOCK_OP_RST, 0U);
		sock_reset(s, ETIMEDOUT);
	}

	(void)k_mutex_unlock(&vsock_lock);
}

static struct vsock_sock *find_conn(uint32_t local_port, uint32_t peer_cid, uint32_t peer_port)
{
	ARRAY_FOR_EACH_PTR(vsock_socks, s) {
		switch (s->state) {
		case VSOCK_CONNECTING:
		case VSOCK_CONNECTED:
		case VSOCK_CLOSING:
			break;
		default:
			continue;
		}

		if (s->local_port == local_port && s->peer_cid == peer_cid &&
		    s->peer_port == peer_port) {
			return s;
		}
	}

	return NULL;
}

static struct vsock_sock *find_listener(uint32_t port)
{
	ARRAY_FOR_EACH_PTR(vsock_socks, s) {
		if (s->state == VSOCK_LISTEN && s->local_port == port) {
			return s;
		}
	}

	return NULL;
}

static void handle_request(struct vsock_sock *l, const struct vsock_pkt_hdr *hdr)
{
	struct vsock_sock *child;

	if (l->n_pending >= l->backlog) {
		send_rst_reply(hdr);
		return;
	}

	child = sock_alloc();
	if (child == NULL) {
		LOG_WRN("no free socket for connection on port %u", l->local_port);
		send_rst_reply(hdr);
		return;
	}

	child->local_port = l->local_port;
	child->peer_cid = (uint32_t)sys_le64_to_cpu(hdr->src_cid);
	child->peer_port = sys_le32_to_cpu(hdr->src_port);
	child->peer_buf_alloc = sys_le32_to_cpu(hdr->buf_alloc);
	child->peer_fwd_cnt = sys_le32_to_cpu(hdr->fwd_cnt);
	child->rcvtimeo = l->rcvtimeo;
	child->sndtimeo = l->sndtimeo;
	child->state = VSOCK_CONNECTED;
	child->pending = true;

	if (sock_send_ctrl(child, VSOCK_OP_RESPONSE, 0U) < 0) {
		child->pending = false;
		child->state = VSOCK_UNCONNECTED;
		sock_release(child);
		send_rst_reply(hdr);
		return;
	}

	sys_slist_append(&l->accept_q, &child->node);
	l->n_pending++;
	sock_notify(l);
}

static void handle_rw(struct vsock_sock *s, const void *payload, size_t len)
{
	uint8_t *ring = sock_rxbuf(s);

	uint32_t tail;
	size_t first;

	if ((s->local_shut & VSOCK_SHUTDOWN_RCV) != 0U) {
		/* Nobody reads anymore, keep the peer credit flowing */
		s->fwd_cnt += len;
		sock_update_credit(s);
		return;
	}

	if (len > VSOCK_BUF_SIZE - s->rx_len) {
		LOG_WRN("peer %u:%u overran its credit by %zu bytes", s->peer_cid, s->peer_port,
			len - (VSOCK_BUF_SIZE - s->rx_len));
		(void)sock_send_ctrl(s, VSOCK_OP_RST, 0U);
		sock_reset(s, ECONNRESET);
		return;
	}

	tail = (s->rx_head + s->rx_len) % VSOCK_BUF_SIZE;
	first = MIN(len, VSOCK_BUF_SIZE - tail);
	memcpy(&ring[tail], payload, first);
	memcpy(ring, (const uint8_t *)payload + first, len - first);
	s->rx_len += len;
}

static void handle_conn(struct vsock_sock *s, const struct vsock_pkt_hdr *hdr, const void *payload,
			size_t len)
{
	uint16_t op = sys_le16_to_cpu(hdr->op);

	s->peer_buf_alloc = sys_le32_to_cpu(hdr->buf_alloc);
	s->peer_fwd_cnt = sys_le32_to_cpu(hdr->fwd_cnt);

	if (s->state == VSOCK_CONNECTING) {
		if (op == VSOCK_OP_RESPONSE) {
			(void)k_work_cancel_delayable(&s->timer);
			s->state = VSOCK_CONNECTED;
			sock_notify(s);
			return;
		}

		if (op != VSOCK_OP_RST) {
			(void)sock_send_ctrl(s, VSOCK_OP_RST, 0U);
		}
		sock_reset(s, ECONNRESET);
		return;
	}

	switch (op) {
	case VSOCK_OP_RW:
		handle_rw(s, payload, len);
		break;
	case VSOCK_OP_CREDIT_REQUEST:
		sock_send_credit(s);
		break;
	case VSOCK_OP_CREDIT_UPDATE:
		break;
	case VSOCK_OP_SHUTDOWN:
		s->peer_shut |= sys_le32_to_cpu(hdr->flags) & VSOCK_SHUTDOWN_BOTH;
		if (s->state == VSOCK_CLOSING && s->peer_shut == VSOCK_SHUTDOWN_BOTH) {
			(void)sock_send_ctrl(s, VSOCK_OP_RST, 0U);
			sock_reset(s, 0);
			return;
		}
		break;
	case VSOCK_OP_RST:
		sock_reset(s, 0);
		return;
	default:
		/* REQUEST or RESPONSE on an established connection */
		break;
	}

	sock_notify(s);
}

void vsock_transport_recv(const struct vsock_pkt_hdr *hdr, const void *payload, size_t len)
{
	uint16_t op = sys_le16_to_cpu(hdr->op);
	uint64_t src_cid = sys_le64_to_cpu(hdr->src_cid);
	uint32_t src_port = sys_le32_to_cpu(hdr->src_port);
	uint32_t dst_port = sys_le32_to_cpu(hdr->dst_port);
	struct vsock_sock *s;

	LOG_DBG("op %u from %u:%u to port %u, %zu bytes", op, (uint32_t)src_cid, src_port, dst_port,
		len);

	(void)k_mutex_lock(&vsock_lock, K_FOREVER);

	/* Only stream packets addressed to this guest from a valid CID match a socket */
	if (sys_le16_to_cpu(hdr->type) != VSOCK_TYPE_STREAM || src_cid > UINT32_MAX ||
	    sys_le64_to_cpu(hdr->dst_cid) != local_cid()) {
		goto reject;
	}

	s = find_conn(dst_port, (uint32_t)src_cid, src_port);
	if (s != NULL) {
		handle_conn(s, hdr, payload, len);
		goto out;
	}

	if (op == VSOCK_OP_REQUEST) {
		s = find_listener(dst_port);
		if (s != NULL) {
			handle_request(s, hdr);
			goto out;
		}
	}

reject:
	if (op != VSOCK_OP_RST) {
		send_rst_reply(hdr);
	}

out:
	(void)k_mutex_unlock(&vsock_lock);
}

void vsock_transport_reset(void)
{
	(void)k_mutex_lock(&vsock_lock, K_FOREVER);

	ARRAY_FOR_EACH_PTR(vsock_socks, s) {
		sock_reset(s, ECONNRESET);
	}

	(void)k_mutex_unlock(&vsock_lock);
}

/* Retry the refused control packets and wake the blocked senders */
static void tx_work_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	(void)k_mutex_lock(&vsock_lock, K_FOREVER);

	ARRAY_FOR_EACH_PTR(vsock_socks, s) {
		if (s->state == VSOCK_FREE) {
			continue;
		}

		if (s->state == VSOCK_CONNECTED || s->state == VSOCK_CLOSING) {
			if (s->pend_shut) {
				sock_send_shutdown(s);
			}

			if (s->pend_credit) {
				sock_send_credit(s);
			}
		}

		sock_notify(s);
	}

	(void)k_mutex_unlock(&vsock_lock);
}

void vsock_transport_tx_ready(void)
{
	if (atomic_cas(&vsock_tx_full, 1, 0)) {
		(void)k_work_submit(&vsock_tx_work);
	}
}

void vsock_transport_register(const struct device *dev, const struct vsock_transport *transport)
{
	(void)k_mutex_lock(&vsock_lock, K_FOREVER);
	vsock_dev = dev;
	vsock_tp = transport;
	(void)k_mutex_unlock(&vsock_lock);

	LOG_INF("vsock transport %s, local CID %u", dev->name, local_cid());
}

static const struct socket_op_vtable vsock_fd_op_vtable = {
	.fd_vtable = {
		.read = vsock_read,
		.write = vsock_write,
		.close2 = vsock_close,
		.ioctl = vsock_ioctl,
		.poll_prepare = vsock_poll_prepare,
		.poll_update = vsock_poll_update,
	},
	.shutdown = vsock_shutdown,
	.bind = vsock_bind,
	.connect = vsock_connect,
	.listen = vsock_listen,
	.accept = vsock_accept,
	.sendto = vsock_sendto,
	.recvfrom = vsock_recvfrom,
	.getsockopt = vsock_getsockopt,
	.setsockopt = vsock_setsockopt,
	.getsockname = vsock_getsockname,
	.getpeername = vsock_getpeername,
};

static bool vsock_is_supported(int family, int type, int proto)
{
	return family == NET_AF_VSOCK && type == NET_SOCK_STREAM && proto == 0;
}

NET_SOCKET_REGISTER(af_vsock, NET_SOCKET_DEFAULT_PRIO, NET_AF_VSOCK, vsock_is_supported,
		    vsock_socket);
