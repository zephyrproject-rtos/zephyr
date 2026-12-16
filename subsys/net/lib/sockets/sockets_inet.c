/*
 * Copyright (c) 2017 Linaro Limited
 * Copyright (c) 2021 Nordic Semiconductor
 * Copyright (c) 2023 Arm Limited (or its affiliates). All rights reserved.
 * Copyright (c) 2025 Aerlync Labs Inc.
 * Copyright 2025 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* Zephyr headers */
#include <zephyr/logging/log.h>
LOG_MODULE_DECLARE(net_sock, CONFIG_NET_SOCKETS_LOG_LEVEL);

#include <zephyr/kernel.h>
#include <zephyr/net/mld.h>
#include <zephyr/net/net_context.h>
#include <zephyr/net/net_log.h>
#include <zephyr/net/net_pkt.h>
#include <zephyr/tracing/tracing.h>
#include <zephyr/net/socket.h>
#include <zephyr/net/socket_types.h>
#include <zephyr/sys/fdtable.h>
#include <zephyr/sys/math_extras.h>
#include <zephyr/sys/iterable_sections.h>

#if defined(CONFIG_SOCKS)
#include "socks.h"
#endif

#include <zephyr/net/igmp.h>
#include "../../ip/ipv6.h"

#include "../../ip/net_stats.h"

#include "sockets_internal.h"
#include "../../ip/tcp_internal.h"
#include "../../ip/net_private.h"
#if defined(CONFIG_NET_UDP_OPTIONS)
#include "../../ip/udp_internal.h"
#endif

#if defined(CONFIG_NET_SOCKETS_INET_RAW)
BUILD_ASSERT(NET_IPPROTO_IP == 0, "Wildcard IPPROTO_IP must equal 0.");
#endif

BUILD_ASSERT(sizeof(net_socklen_t) == sizeof(uint32_t),
	     "net_socklen_t must be 32-bit wide");

const struct socket_op_vtable sock_fd_op_vtable;

/* Guards the receive queue of a socket that has no lock of its own, which is
 * the case for a connection until accept() returns it. Only held to work on
 * the queue and to set the lock of the socket, never while waiting.
 */
static K_MUTEX_DEFINE(zsock_no_fd_lock);

static void zsock_set_error(struct net_context *ctx, int err, bool wake)
{
	k_spinlock_key_t key = k_spin_lock(&zsock_flag_lock);

	ctx->sock_error = err;
	sock_set_flag_locked(ctx, SOCK_ERROR, SOCK_ERROR);
	if (wake) {
		sock_set_flag_locked(ctx, SOCK_ERROR_WAKE, SOCK_ERROR_WAKE);
	}

	k_spin_unlock(&zsock_flag_lock, key);
}

static struct k_mutex *zsock_recv_lock_get(struct net_context *ctx)
{
	return ctx->cond.lock != NULL ? ctx->cond.lock : &zsock_no_fd_lock;
}

/* Lock the receive queue against the receive callback, or from it */
static struct k_mutex *zsock_recv_lock(struct net_context *ctx)
{
	struct k_mutex *lock = zsock_recv_lock_get(ctx);

	(void)k_mutex_lock(lock, K_FOREVER);

	/* The socket may have got its own lock in the meantime */
	while (lock != zsock_recv_lock_get(ctx)) {
		(void)k_mutex_unlock(lock);
		lock = zsock_recv_lock_get(ctx);
		(void)k_mutex_lock(lock, K_FOREVER);
	}

	return lock;
}

static void zsock_received_cb(struct net_context *ctx,
			      struct net_pkt *pkt,
			      union net_ip_header *ip_hdr,
			      union net_proto_header *proto_hdr,
			      int status,
			      void *user_data);

static int fifo_wait_non_empty(struct k_fifo *fifo, k_timeout_t timeout)
{
	struct k_poll_event events[] = {
		K_POLL_EVENT_INITIALIZER(K_POLL_TYPE_FIFO_DATA_AVAILABLE,
					 K_POLL_MODE_NOTIFY_ONLY, fifo),
	};

	return k_poll(events, ARRAY_SIZE(events), timeout);
}

/* Read the send/receive timeout without going through
 * net_context_get_option(): that helper takes the context mutex for what
 * is a single k_timeout_t load.  These are called on every blocking
 * send/recv, where the per-socket fd mutex already serializes against
 * setsockopt(SO_SNDTIMEO/SO_RCVTIMEO) from other threads.
 */
static k_timeout_t zsock_get_sndtimeo(const struct net_context *ctx)
{
#if defined(CONFIG_NET_CONTEXT_SNDTIMEO)
	return ctx->options.sndtimeo;
#else
	ARG_UNUSED(ctx);
	return K_FOREVER;
#endif
}

static k_timeout_t zsock_get_rcvtimeo(const struct net_context *ctx)
{
#if defined(CONFIG_NET_CONTEXT_RCVTIMEO)
	return ctx->options.rcvtimeo;
#else
	ARG_UNUSED(ctx);
	return K_FOREVER;
#endif
}

/* Release the packets in the receive queue of a socket */
static void zsock_flush_recv_q(struct net_context *ctx)
{
	struct k_mutex *lock;
	struct net_pkt *pkt;

	/* The receive callback works on the queued packets */
	lock = zsock_recv_lock(ctx);

	for (pkt = k_fifo_get(&ctx->recv_q, K_NO_WAIT); pkt != NULL;
	     pkt = k_fifo_get(&ctx->recv_q, K_NO_WAIT)) {
		NET_DBG("discarding pkt %p", pkt);
		net_pkt_unref(pkt);
	}

	(void)k_mutex_unlock(lock);

	/* Some threads might be waiting on recv, cancel the wait */
	k_fifo_cancel_wait(&ctx->recv_q);

	/* Wake reader if it was sleeping */
	(void)k_condvar_broadcast(&ctx->cond.recv);
}

/* Release a connection that accept() has not returned */
static void zsock_discard_conn(struct net_context *ctx)
{
	struct k_mutex *lock;

	(void)net_context_recv(ctx, NULL, K_NO_WAIT, NULL);

	/* A receive callback that is already on its way drops its packet */
	lock = zsock_recv_lock(ctx);
	sock_set_eof(ctx);
	(void)k_mutex_unlock(lock);

	zsock_flush_recv_q(ctx);
	(void)net_context_put(ctx);
}

static void zsock_flush_queue(struct net_context *ctx)
{
	struct net_context *child;

	if (net_context_get_state(ctx) != NET_CONTEXT_LISTENING) {
		zsock_flush_recv_q(ctx);
		return;
	}

	/* recv_q and accept_q are shared via a union */
	for (child = k_fifo_get(&ctx->accept_q, K_NO_WAIT); child != NULL;
	     child = k_fifo_get(&ctx->accept_q, K_NO_WAIT)) {
		NET_DBG("discarding ctx %p", child);

		/* Note that we must release all the packets we
		 * might have received to the accepted socket.
		 */
		zsock_discard_conn(child);
	}

	/* Some threads might be waiting on accept, cancel the wait */
	k_fifo_cancel_wait(&ctx->accept_q);

	/* Wake reader if it was sleeping */
	(void)k_condvar_signal(&ctx->cond.recv);
}

static int zsock_socket_internal(int family, int type, int proto)
{
	int fd = zvfs_reserve_fd();
	struct net_context *ctx;
	int res;

	if (fd < 0) {
		return -1;
	}

	if (proto == 0) {
		if (family == NET_AF_INET || family == NET_AF_INET6) {
			if (type == NET_SOCK_DGRAM) {
				proto = NET_IPPROTO_UDP;
			} else if (type == NET_SOCK_STREAM) {
				proto = NET_IPPROTO_TCP;
			}
		}
	}

	res = net_context_get(family, type, proto, &ctx);
	if (res < 0) {
		zvfs_free_fd(fd);
		errno = -res;
		return -1;
	}

	/* Initialize user_data, all other calls will preserve it */
	ctx->user_data = NULL;

	/* The socket flags are stored here */
	ctx->socket_data = NULL;

	/* recv_q and accept_q are in union */
	k_fifo_init(&ctx->recv_q);

	/* Condition variable is used to avoid keeping lock for a long time
	 * when waiting data to be received
	 */
	k_condvar_init(&ctx->cond.recv);

	zsock_errqueue_init(ctx);

	/* TCP context is effectively owned by both application
	 * and the stack: stack may detect that peer closed/aborted
	 * connection, but it must not dispose of the context behind
	 * the application back. Likewise, when application "closes"
	 * context, it's not disposed of immediately - there's yet
	 * closing handshake for stack to perform.
	 */
	if (proto == NET_IPPROTO_TCP) {
		net_context_ref(ctx);
	}

	zvfs_finalize_typed_fd(fd, ctx, (const struct fd_op_vtable *)&sock_fd_op_vtable,
			    ZVFS_MODE_IFSOCK);

	NET_DBG("socket: ctx=%p, fd=%d", ctx, fd);

	return fd;
}

int zsock_close_ctx(struct net_context *ctx, int sock)
{
	int ret;

	SYS_PORT_TRACING_OBJ_FUNC_ENTER(socket, close, sock);

	NET_DBG("close: ctx=%p, fd=%d", ctx, sock);

	/* Reset callbacks to avoid any race conditions while
	 * flushing queues. No need to check return values here,
	 * as these are fail-free operations and we're closing
	 * socket anyway.
	 */
	if (net_context_get_state(ctx) == NET_CONTEXT_LISTENING) {
		(void)net_context_accept(ctx, NULL, K_NO_WAIT, NULL);
	} else {
		(void)net_context_recv(ctx, NULL, K_NO_WAIT, NULL);
	}

	zsock_set_error(ctx, EINTR, false);

	if (net_context_get_state(ctx) != NET_CONTEXT_LISTENING) {
		/* A receive callback that is already on its way drops its
		 * packet, as nothing reads or flushes the queue any more.
		 */
		sock_set_eof(ctx);
	}

	zsock_flush_queue(ctx);
	zsock_errqueue_flush(ctx);

	ret = net_context_put(ctx);
	if (ret < 0) {
		errno = -ret;
		ret = -1;
	}

	SYS_PORT_TRACING_OBJ_FUNC_EXIT(socket, close, sock, ret < 0 ? -errno : ret);

	if (ret == 0) {
		(void)sock_obj_core_dealloc(sock);
	}

	return ret;
}

static void zsock_accepted_cb(struct net_context *new_ctx,
			      struct net_sockaddr *addr, net_socklen_t addrlen,
			      int status, void *user_data)
{
	struct net_context *parent = user_data;

	NET_DBG("parent=%p, ctx=%p, st=%d", parent, new_ctx, status);

	if (status == 0) {
		/* The callback uses these as soon as it is installed */
		k_fifo_init(&new_ctx->recv_q);
		k_condvar_init(&new_ctx->cond.recv);
		zsock_errqueue_init(new_ctx);
		zsock_errqueue_inherit(new_ctx, parent);

		/* This just installs a callback, so cannot fail. */
		(void)net_context_recv(new_ctx, zsock_received_cb, K_NO_WAIT,
				       NULL);

		k_fifo_put(&parent->accept_q, new_ctx);

		/* TCP context is effectively owned by both application
		 * and the stack: stack may detect that peer closed/aborted
		 * connection, but it must not dispose of the context behind
		 * the application back. Likewise, when application "closes"
		 * context, it's not disposed of immediately - there's yet
		 * closing handshake for stack to perform.
		 */
		net_context_ref(new_ctx);

		(void)k_condvar_signal(&parent->cond.recv);
	} else if (status < 0) {
		zsock_set_error(parent, -status, false);

		k_fifo_cancel_wait(&parent->recv_q);
		(void)k_condvar_signal(&parent->cond.recv);
	}
}

/* Buffers a queued packet has to hold for the receive queue to use the RX
 * packets no faster than the RX buffers.
 */
#define STREAM_MERGE_BUF_COUNT DIV_ROUND_UP(CONFIG_NET_BUF_RX_COUNT, CONFIG_NET_PKT_RX_COUNT)

/* Give a buffer its whole data area back: the packet allocator shrinks the
 * size of a fixed size buffer to what was asked for.
 */
static void zsock_stream_buf_unshrink(struct net_buf *buf)
{
	size_t max_size = net_buf_pool_get(buf->pool_id)->alloc->max_alloc_size;

	if ((buf->flags & NET_BUF_EXTERNAL_DATA) == 0U && max_size > buf->size) {
		buf->size = max_size;
	}
}

/* Move the payload of a TCP segment of a few buffers into the last packet of
 * the receive queue, so that segments the application does not read take
 * buffers by the amount of data, and not a packet each.
 * Returns true if the packet was consumed.
 */
static bool zsock_stream_merge(struct net_context *ctx, struct net_pkt *pkt)
{
	struct net_buf *buf = pkt->cursor.buf;
	struct net_pkt *tail;
	struct net_buf *last;
	struct net_buf *frag;
	size_t tail_count = 1U;
	size_t seg_count = 0U;
	size_t hdr_len;
	size_t len = 0U;

	/* Larger segments use their buffers well enough, leave them alone */
	for (frag = buf; frag != NULL; frag = frag->frags) {
		seg_count++;
		if (seg_count > STREAM_MERGE_BUF_COUNT || frag->ref != 1U) {
			return false;
		}

		len += frag->len;
	}

	if (buf == NULL) {
		return false;
	}

	hdr_len = pkt->cursor.pos - buf->data;
	len -= hdr_len;
	if (len == 0U) {
		return false;
	}

	tail = k_fifo_peek_tail(&ctx->recv_q);
	if (tail == NULL || net_pkt_eof(tail) || tail->buffer == NULL) {
		return false;
	}

	for (last = tail->buffer; last->frags != NULL; last = last->frags) {
		tail_count++;
	}

	if (last->ref != 1U) {
		return false;
	}

	zsock_stream_buf_unshrink(last);

	if (len <= net_buf_tailroom(last)) {
		net_buf_add_mem(last, pkt->cursor.pos, buf->len - hdr_len);

		for (frag = buf->frags; frag != NULL; frag = frag->frags) {
			net_buf_add_mem(last, frag->data, frag->len);
		}
	} else if (tail_count + seg_count <= STREAM_MERGE_BUF_COUNT) {
		/* Buffers that hold nothing but headers */
		while (pkt->buffer != buf) {
			(void)net_pkt_frag_del(pkt, NULL, pkt->buffer);
		}

		net_buf_pull(buf, hdr_len);

		/* Let the following segments use the room of the headers */
		if (seg_count == 1U) {
			zsock_stream_buf_unshrink(buf);

			if (len < buf->size / 2U) {
				memmove(buf->__buf, buf->data, len);
				buf->data = buf->__buf;
			}
		}

		pkt->buffer = NULL;
		net_buf_frag_insert(last, buf);
	} else {
		return false;
	}

	net_pkt_unref(pkt);

	return true;
}

static void zsock_received_cb(struct net_context *ctx,
			      struct net_pkt *pkt,
			      union net_ip_header *ip_hdr,
			      union net_proto_header *proto_hdr,
			      int status,
			      void *user_data)
{
	struct k_mutex *lock;

	if (sock_is_eof(ctx)) {
		/* If receiving is not desired and socket is shutdown,
		 * ignore all incoming data.
		 */
		NET_DBG("%sctx=%p, pkt=%p, st=%d, user_data=%p",
			"DROP: ", ctx, pkt, status, user_data);
		net_pkt_unref(pkt);
		return;
	}

	if (pkt == NULL && status >= 0 && net_context_get_type(ctx) != NET_SOCK_STREAM) {
		return;
	}

	lock = zsock_recv_lock(ctx);

	if (!net_context_is_used(ctx) || (pkt != NULL && sock_is_eof(ctx))) {
		/* The socket was closed or shut down for reading while this
		 * waited for the lock, after the queue was flushed.
		 */
		NET_DBG("%sctx=%p, pkt=%p, st=%d, user_data=%p",
			"DROP: ", ctx, pkt, status, user_data);
		net_pkt_unref(pkt);
		goto unlock;
	}

	NET_DBG("%sctx=%p, pkt=%p, st=%d, user_data=%p", "", ctx, pkt, status,
		user_data);

	if (status < 0) {
		zsock_set_error(ctx, -status,
				pkt == NULL && net_context_get_type(ctx) != NET_SOCK_STREAM);
	}

	if (pkt == NULL && net_context_get_type(ctx) != NET_SOCK_STREAM) {
		k_fifo_cancel_wait(&ctx->recv_q);
		(void)k_condvar_broadcast(&ctx->cond.recv);
		(void)k_mutex_unlock(lock);
		return;
	}

	/* if pkt is NULL, EOF */
	if (!pkt) {
		struct net_pkt *last_pkt = k_fifo_peek_tail(&ctx->recv_q);

		if (!last_pkt) {
			/* If there're no packets in the queue, recv() may
			 * be blocked waiting on it to become non-empty,
			 * so cancel that wait.
			 */
			sock_set_eof(ctx);
			k_fifo_cancel_wait(&ctx->recv_q);
			NET_DBG("Marked socket %p as peer-closed", ctx);
		} else {
			net_pkt_set_eof(last_pkt, true);
			NET_DBG("Set EOF flag on pkt %p", last_pkt);
		}

		goto unlock;
	}

	/* Normal packet */
	net_pkt_set_eof(pkt, false);

	if (net_context_get_type(ctx) == NET_SOCK_STREAM) {
		if (zsock_stream_merge(ctx, pkt)) {
			goto unlock;
		}
	}

	net_pkt_set_rx_stats_tick(pkt, k_cycle_get_32());

	k_fifo_put(&ctx->recv_q, pkt);

unlock:
	/* Wake reader if it was sleeping */
	(void)k_condvar_signal(&ctx->cond.recv);

	(void)k_mutex_unlock(lock);
}

int zsock_shutdown_ctx(struct net_context *ctx, int how)
{
	int ret;

	if (how == ZSOCK_SHUT_RD) {
		if (net_context_get_state(ctx) == NET_CONTEXT_LISTENING) {
			ret = net_context_accept(ctx, NULL, K_NO_WAIT, NULL);
			if (ret < 0) {
				errno = -ret;
				return -1;
			}
		} else {
			ret = net_context_recv(ctx, NULL, K_NO_WAIT, NULL);
			if (ret < 0) {
				errno = -ret;
				return -1;
			}
		}

		sock_set_eof(ctx);

		zsock_flush_queue(ctx);

		return 0;
	}

	if (how == ZSOCK_SHUT_WR || how == ZSOCK_SHUT_RDWR) {
		errno = ENOTSUP;
		return -1;
	}

	errno = EINVAL;
	return -1;
}

int zsock_bind_ctx(struct net_context *ctx, const struct net_sockaddr *addr,
		   net_socklen_t addrlen)
{
	int ret;

	ret = net_context_bind(ctx, addr, addrlen);
	if (ret < 0) {
		errno = -ret;
		return -1;
	}

	/* For DGRAM or RAW socket, we expect to receive packets after call to
	 * bind(), but for STREAM socket, next expected operation is
	 * listen(), which doesn't work if recv callback is set.
	 */
	if (net_context_get_type(ctx) == NET_SOCK_DGRAM ||
	    net_context_get_type(ctx) == NET_SOCK_RAW) {
		ret = net_context_recv(ctx, zsock_received_cb, K_NO_WAIT,
				       ctx->user_data);
		if (ret < 0) {
			errno = -ret;
			return -1;
		}
	}

	return 0;
}

static void zsock_connected_cb(struct net_context *ctx, int status, void *user_data)
{
	if (status < 0) {
		zsock_set_error(ctx, -status, true);

		/* Wake pending threads, if any. */
		k_fifo_cancel_wait(&ctx->recv_q);
		(void)k_condvar_broadcast(&ctx->cond.recv);
	}
}

int zsock_connect_ctx(struct net_context *ctx, const struct net_sockaddr *addr,
		      net_socklen_t addrlen)
{
	k_timeout_t timeout = K_MSEC(CONFIG_NET_SOCKETS_CONNECT_TIMEOUT);
	net_context_connect_cb_t cb = NULL;
	int ret;

	if (net_context_get_type(ctx) == NET_SOCK_RAW) {
		errno = EOPNOTSUPP;
		return -1;
	}

#if defined(CONFIG_SOCKS)
	if (net_context_is_proxy_enabled(ctx)) {
		struct net_pkt *leftover = NULL;

		ret = net_socks5_connect(ctx, addr, addrlen, &leftover);
		if (ret < 0) {
			errno = -ret;
			return -1;
		}

		/* Data that came in behind the CONNECT reply has to be queued
		 * before the receive callback is installed, so that it stays
		 * ahead of whatever arrives next.
		 */
		if (leftover != NULL) {
			zsock_received_cb(ctx, leftover, NULL, NULL, 0,
					  ctx->user_data);
		}

		if (!sock_is_eof(ctx)) {
			ret = net_context_recv(ctx, zsock_received_cb,
					       K_NO_WAIT, ctx->user_data);
			if (ret < 0) {
				errno = -ret;
				return -1;
			}
		}

		return 0;
	}
#endif
	if (net_context_get_state(ctx) == NET_CONTEXT_CONNECTED) {
		return 0;
	}

	if (net_context_get_state(ctx) == NET_CONTEXT_CONNECTING) {
		if (sock_is_error(ctx)) {
			errno = sock_get_error(ctx);
			return -1;
		}

		errno = EALREADY;
		return -1;
	}

	if (sock_is_nonblock(ctx)) {
		timeout = K_NO_WAIT;
		cb = zsock_connected_cb;
	}

	if (net_context_get_type(ctx) == NET_SOCK_STREAM) {
		/* For STREAM sockets net_context_recv() only installs
		 * recv callback w/o side effects, and it has to be done
		 * first to avoid race condition, when TCP stream data
		 * arrives right after connect.
		 */
		ret = net_context_recv(ctx, zsock_received_cb,
					K_NO_WAIT, ctx->user_data);
		if (ret < 0) {
			errno = -ret;
			return -1;
		}
		ret = net_context_connect(ctx, addr, addrlen, cb,
						timeout, ctx->user_data);
		if (ret < 0) {
			errno = -ret;
			return -1;
		}
	} else {
		ret = net_context_connect(ctx, addr, addrlen, cb,
						timeout, ctx->user_data);
		if (ret < 0) {
			errno = -ret;
			return -1;
		}

		if (!sock_is_eof(ctx)) {
			ret = net_context_recv(ctx, zsock_received_cb,
					       K_NO_WAIT, ctx->user_data);
			if (ret < 0) {
				errno = -ret;
				return -1;
			}
		}
	}

	return 0;
}

int zsock_listen_ctx(struct net_context *ctx, int backlog)
{
	int ret;

	if (net_context_get_type(ctx) == NET_SOCK_RAW) {
		errno = EOPNOTSUPP;
		return -1;
	}

	ret = net_context_listen(ctx, backlog);
	if (ret < 0) {
		errno = -ret;
		return -1;
	}

	ret = net_context_accept(ctx, zsock_accepted_cb, K_NO_WAIT, ctx);
	if (ret < 0) {
		errno = -ret;
		return -1;
	}

	return 0;
}

static int sock_get_stream_src_addr(struct net_context *ctx, struct net_sockaddr *addr,
				    net_socklen_t *addrlen)
{
	if (addr != NULL && addrlen != NULL) {
		size_t len;

		if (ctx->remote.sa_family == NET_AF_INET) {
			len = sizeof(struct net_sockaddr_in);
		} else if (ctx->remote.sa_family == NET_AF_INET6) {
			len = sizeof(struct net_sockaddr_in6);
		} else {
			return -ENOTSUP;
		}

		memcpy(addr, &ctx->remote, MIN(len, *addrlen));

		/* addrlen is a value-result argument, set to actual
		 * size of source address
		 */
		*addrlen = len;
	}

	return 0;
}

int zsock_accept_ctx(struct net_context *parent, struct net_sockaddr *addr,
		     net_socklen_t *addrlen)
{
	struct net_context *ctx;
	int fd, ret;

	if (net_context_get_type(parent) == NET_SOCK_RAW) {
		errno = EOPNOTSUPP;
		return -1;
	}

	if (sock_is_error(parent)) {
		errno = sock_get_error(parent);
		return -1;
	}

	if (!sock_is_nonblock(parent)) {
		k_timeout_t timeout = K_FOREVER;

		/* accept() can reuse zsock_wait_data(), as underneath it's
		 * monitoring the same queue (accept_q is an alias for recv_q).
		 */
		ret = zsock_wait_data(parent, &timeout);
		if (ret < 0) {
			errno = -ret;
			return -1;
		}
	}

	ctx = k_fifo_get(&parent->accept_q, K_NO_WAIT);
	if (ctx == NULL) {
		errno = EAGAIN;
		return -1;
	}

	net_tcp_conn_accepted(ctx);

	fd = zvfs_reserve_fd();
	if (fd < 0) {
		zsock_discard_conn(ctx);
		return -1;
	}

	ret = sock_get_stream_src_addr(ctx, addr, addrlen);
	if (ret < 0) {
		zvfs_free_fd(fd);
		errno = -ret;
		zsock_discard_conn(ctx);
		return -1;
	}

	NET_DBG("accept: ctx=%p, fd=%d", ctx, fd);

	zvfs_finalize_typed_fd(fd, ctx, (const struct fd_op_vtable *)&sock_fd_op_vtable,
			    ZVFS_MODE_IFSOCK);

	return fd;
}

#define WAIT_BUFS_INITIAL_MS 10
#define WAIT_BUFS_MAX_MS 100
#define MAX_WAIT_BUFS K_MSEC(CONFIG_NET_SOCKET_MAX_SEND_WAIT)

static int send_check_and_wait(struct net_context *ctx, int status,
			       k_timepoint_t buf_timeout, k_timeout_t timeout,
			       uint32_t *retry_timeout)
{
	if (K_TIMEOUT_EQ(timeout, K_NO_WAIT)) {
		goto out;
	}

	if (status != -ENOBUFS && status != -EAGAIN) {
		goto out;
	}

	/* If we cannot get any buffers in reasonable
	 * amount of time, then do not wait forever as
	 * there might be some bigger issue.
	 * If we get -EAGAIN and cannot recover, then
	 * it means that the sending window is blocked
	 * and we just cannot send anything.
	 */
	if (sys_timepoint_expired(buf_timeout)) {
		if (status == -ENOBUFS) {
			status = -ENOMEM;
		} else {
			status = -ENOBUFS;
		}

		goto out;
	}

	if (!K_TIMEOUT_EQ(timeout, K_FOREVER)) {
		*retry_timeout =
			MIN(*retry_timeout, k_ticks_to_ms_ceil32(timeout.ticks));
	}

	if (ctx->cond.lock) {
		(void)k_mutex_unlock(ctx->cond.lock);
	}

	if (status == -ENOBUFS) {
		/* We can't monitor net_pkt/net_buf availability, so just wait. */
		k_sleep(K_MSEC(*retry_timeout));
	}

	if (status == -EAGAIN) {
		if (IS_ENABLED(CONFIG_NET_NATIVE_TCP) &&
		    net_context_get_type(ctx) == NET_SOCK_STREAM &&
		    !net_if_is_ip_offloaded(net_context_get_iface(ctx))) {
			struct k_poll_event event;

			k_poll_event_init(&event,
					  K_POLL_TYPE_SEM_AVAILABLE,
					  K_POLL_MODE_NOTIFY_ONLY,
					  net_tcp_tx_sem_get(ctx));

			k_poll(&event, 1, K_MSEC(*retry_timeout));
		} else {
			k_sleep(K_MSEC(*retry_timeout));
		}
	}
	/* Exponentially increase the retry timeout
	 * Cap the value to WAIT_BUFS_MAX_MS
	 */
	*retry_timeout = MIN(WAIT_BUFS_MAX_MS, *retry_timeout << 1);

	if (ctx->cond.lock) {
		(void)k_mutex_lock(ctx->cond.lock, K_FOREVER);
	}

	return 0;

out:
	errno = -status;
	return -1;
}

/* Register the callback before sending in order to receive the response
 * from the peer. Once registered, a context with a connection handler
 * needs no update.
 */
static int sock_register_recv(struct net_context *ctx)
{
	if (sock_is_eof(ctx) ||
	    (ctx->recv_cb == zsock_received_cb && ctx->conn_handler != NULL)) {
		return 0;
	}

	return net_context_recv(ctx, zsock_received_cb, K_NO_WAIT, ctx->user_data);
}

ssize_t zsock_sendto_ctx(struct net_context *ctx, const void *buf, size_t len,
			 int flags,
			 const struct net_sockaddr *dest_addr, net_socklen_t addrlen)
{
	k_timeout_t timeout = K_FOREVER;
	uint32_t retry_timeout = WAIT_BUFS_INITIAL_MS;
	k_timepoint_t buf_timeout, end;
	struct zsock_zc_notif *zc;
	int status;

	if ((flags & ZSOCK_MSG_DONTWAIT) || sock_is_nonblock(ctx)) {
		timeout = K_NO_WAIT;
		buf_timeout = sys_timepoint_calc(K_NO_WAIT);
	} else {
		timeout = zsock_get_sndtimeo(ctx);
		buf_timeout = sys_timepoint_calc(MAX_WAIT_BUFS);
	}
	end = sys_timepoint_calc(timeout);

	status = sock_register_recv(ctx);
	if (status < 0) {
		errno = -status;
		return -1;
	}

	status = zsock_zc_send_begin(ctx, flags, len, &zc);
	if (status < 0) {
		errno = -status;
		return -1;
	}

	while (1) {
		if (dest_addr) {
			status = net_context_sendto(ctx, buf, len, dest_addr,
						    addrlen, NULL, timeout,
						    ctx->user_data);
		} else {
			status = net_context_send(ctx, buf, len, NULL, timeout,
						  ctx->user_data);
		}

		if (status < 0) {
			status = send_check_and_wait(ctx, status, buf_timeout,
						     timeout, &retry_timeout);
			if (status < 0) {
				break;
			}

			/* Update the timeout value in case loop is repeated. */
			timeout = sys_timepoint_timeout(end);

			continue;
		}

		break;
	}

	zsock_zc_send_end(ctx, zc, status);

	return status;
}

ssize_t zsock_sendmsg_ctx(struct net_context *ctx, const struct net_msghdr *msg,
			  int flags)
{
	k_timeout_t timeout = K_FOREVER;
	uint32_t retry_timeout = WAIT_BUFS_INITIAL_MS;
	k_timepoint_t buf_timeout, end;
	struct zsock_zc_notif *zc;
	int status;

	if ((flags & ZSOCK_MSG_DONTWAIT) || sock_is_nonblock(ctx)) {
		timeout = K_NO_WAIT;
		buf_timeout = sys_timepoint_calc(K_NO_WAIT);
	} else {
		timeout = zsock_get_sndtimeo(ctx);
		buf_timeout = sys_timepoint_calc(MAX_WAIT_BUFS);
	}
	end = sys_timepoint_calc(timeout);

	status = sock_register_recv(ctx);
	if (status < 0) {
		errno = -status;
		return -1;
	}

	status = zsock_zc_send_begin(ctx, flags, zsock_msg_data_len(msg), &zc);
	if (status < 0) {
		errno = -status;
		return -1;
	}

	while (1) {
		status = net_context_sendmsg(ctx, msg, flags, NULL, timeout, NULL);
		if (status < 0) {
			status = send_check_and_wait(ctx, status,
						     buf_timeout,
						     timeout, &retry_timeout);
			if (status < 0) {
				break;
			}

			/* Update the timeout value in case loop is repeated. */
			timeout = sys_timepoint_timeout(end);

			continue;
		}

		break;
	}

	zsock_zc_send_end(ctx, zc, status);

	return status;
}

/* A link-local source is scoped to the interface it arrived on */
static uint8_t sock_get_pkt_src_scope_id(struct net_pkt *pkt, const struct net_in6_addr *src)
{
	int ifindex;

	if (!net_ipv6_is_ll_addr(src)) {
		return 0U;
	}

	ifindex = net_if_get_by_iface(net_pkt_iface(pkt));
	if (ifindex <= 0 || ifindex > UINT8_MAX) {
		return 0U;
	}

	return (uint8_t)ifindex;
}

static int sock_get_pkt_src_addr(struct net_context *ctx,
				 struct net_pkt *pkt,
				 struct net_sockaddr *addr,
				 net_socklen_t addrlen)
{
	int ret = 0;
	struct net_pkt_cursor backup;
	uint16_t *port;
	enum net_ip_protocol proto = net_context_get_proto(ctx);
	enum net_sock_type type = net_context_get_type(ctx);
	net_sa_family_t family;
	bool map_ipv4;

	if (!addr || !pkt) {
		return -EINVAL;
	}

	family = net_pkt_family(pkt);
	map_ipv4 = IS_ENABLED(CONFIG_NET_IPV4_MAPPING_TO_IPV6) && family == NET_AF_INET &&
		   net_context_get_family(ctx) == NET_AF_INET6 && !net_context_is_v6only_set(ctx);

	net_pkt_cursor_backup(pkt, &backup);
	net_pkt_cursor_init(pkt);

	if (IS_ENABLED(CONFIG_NET_IPV4) && family == NET_AF_INET) {
		NET_PKT_DATA_ACCESS_CONTIGUOUS_DEFINE(ipv4_access,
						      struct net_ipv4_hdr);
		struct net_sockaddr_in *addr4 = net_sin(addr);
		struct net_ipv4_hdr *ipv4_hdr;

		if (addrlen < (map_ipv4 ? sizeof(struct net_sockaddr_in6) : sizeof(*addr4))) {
			ret = -EINVAL;
			goto error;
		}

		ipv4_hdr = (struct net_ipv4_hdr *)net_pkt_get_data(
							pkt, &ipv4_access);
		if (!ipv4_hdr ||
		    net_pkt_acknowledge_data(pkt, &ipv4_access) ||
		    net_pkt_skip(pkt, net_pkt_ipv4_opts_len(pkt))) {
			ret = -ENOBUFS;
			goto error;
		}

		net_ipv4_addr_copy_raw((uint8_t *)&addr4->sin_addr, ipv4_hdr->src);
		port = &addr4->sin_port;
	} else if (IS_ENABLED(CONFIG_NET_IPV6) && family == NET_AF_INET6) {
		NET_PKT_DATA_ACCESS_CONTIGUOUS_DEFINE(ipv6_access,
						      struct net_ipv6_hdr);
		struct net_sockaddr_in6 *addr6 = net_sin6(addr);
		struct net_ipv6_hdr *ipv6_hdr;

		if (addrlen < sizeof(struct net_sockaddr_in6)) {
			ret = -EINVAL;
			goto error;
		}

		ipv6_hdr = (struct net_ipv6_hdr *)net_pkt_get_data(
							pkt, &ipv6_access);
		if (!ipv6_hdr ||
		    net_pkt_acknowledge_data(pkt, &ipv6_access) ||
		    net_pkt_skip(pkt, net_pkt_ipv6_ext_len(pkt))) {
			ret = -ENOBUFS;
			goto error;
		}

		net_ipv6_addr_copy_raw((uint8_t *)&addr6->sin6_addr, ipv6_hdr->src);
		addr6->sin6_scope_id = sock_get_pkt_src_scope_id(pkt, &addr6->sin6_addr);
		port = &addr6->sin6_port;
	} else {
		ret = -ENOTSUP;
		goto error;
	}

	if (IS_ENABLED(CONFIG_NET_UDP) && proto == NET_IPPROTO_UDP) {
		NET_PKT_DATA_ACCESS_DEFINE(udp_access, struct net_udp_hdr);
		struct net_udp_hdr *udp_hdr;

		udp_hdr = (struct net_udp_hdr *)net_pkt_get_data(pkt,
								 &udp_access);
		if (!udp_hdr) {
			ret = -ENOBUFS;
			goto error;
		}

		*port = udp_hdr->src_port;
	} else if (IS_ENABLED(CONFIG_NET_TCP) && proto == NET_IPPROTO_TCP) {
		NET_PKT_DATA_ACCESS_DEFINE(tcp_access, struct net_tcp_hdr);
		struct net_tcp_hdr *tcp_hdr;

		tcp_hdr = (struct net_tcp_hdr *)net_pkt_get_data(pkt,
								 &tcp_access);
		if (!tcp_hdr) {
			ret = -ENOBUFS;
			goto error;
		}

		*port = tcp_hdr->src_port;
	} else if (IS_ENABLED(CONFIG_NET_SOCKETS_INET_RAW) && type == NET_SOCK_RAW) {
		*port = 0;
	} else {
		ret = -ENOTSUP;
	}

	if (map_ipv4) {
		struct net_sockaddr_in6 mapped_addr;

		net_ipv6_addr_create_v4_mapped(&net_sin(addr)->sin_addr, &(mapped_addr.sin6_addr));
		net_ipaddr_copy(&net_sin6(addr)->sin6_addr, &mapped_addr.sin6_addr);
		net_sin6(addr)->sin6_scope_id = 0U;
		family = NET_AF_INET6;
	}

	addr->sa_family = family;

error:
	net_pkt_cursor_restore(pkt, &backup);

	return ret;
}

#if defined(CONFIG_NET_OFFLOAD)
static bool net_pkt_remote_addr_is_unspecified(struct net_pkt *pkt)
{
	bool ret = true;

	if (net_pkt_family(pkt) == NET_AF_INET) {
		ret = net_ipv4_is_addr_unspecified(&net_sin(&pkt->remote)->sin_addr);
	} else if (net_pkt_family(pkt) == NET_AF_INET6) {
		ret = net_ipv6_is_addr_unspecified(&net_sin6(&pkt->remote)->sin6_addr);
	}

	return ret;
}

static int sock_get_offload_pkt_src_addr(struct net_pkt *pkt,
					 struct net_context *ctx,
					 struct net_sockaddr *addr,
					 net_socklen_t addrlen)
{
	int ret = 0;

	if (addr == NULL || pkt == NULL || addrlen < sizeof(addr->sa_family)) {
		return -EINVAL;
	}

	if (!net_pkt_remote_addr_is_unspecified(pkt)) {
		if (IS_ENABLED(CONFIG_NET_IPV4) &&
		    net_pkt_family(pkt) == NET_AF_INET) {
			if (addrlen < sizeof(struct net_sockaddr_in)) {
				ret = -EINVAL;
				goto error;
			}

			memcpy(addr, &pkt->remote, sizeof(struct net_sockaddr_in));
		} else if (IS_ENABLED(CONFIG_NET_IPV6) &&
			   net_pkt_family(pkt) == NET_AF_INET6) {
			if (addrlen < sizeof(struct net_sockaddr_in6)) {
				ret = -EINVAL;
				goto error;
			}

			memcpy(addr, &pkt->remote, sizeof(struct net_sockaddr_in6));
		}
	} else if (ctx->flags & NET_CONTEXT_REMOTE_ADDR_SET) {
		memcpy(addr, &ctx->remote, MIN(addrlen, sizeof(ctx->remote)));
	} else {
		ret = -ENOTSUP;
	}

error:
	return ret;
}
#else
static int sock_get_offload_pkt_src_addr(struct net_pkt *pkt,
					 struct net_context *ctx,
					 struct net_sockaddr *addr,
					 net_socklen_t addrlen)
{
	ARG_UNUSED(pkt);
	ARG_UNUSED(ctx);
	ARG_UNUSED(addr);
	ARG_UNUSED(addrlen);

	return 0;
}
#endif /* CONFIG_NET_OFFLOAD */

void net_socket_update_tc_rx_time(struct net_pkt *pkt, uint32_t end_tick)
{
	net_pkt_set_rx_stats_tick(pkt, end_tick);

	net_stats_update_tc_rx_time(net_pkt_iface(pkt),
				    net_pkt_priority(pkt),
				    net_pkt_create_time(pkt),
				    end_tick);

	SYS_PORT_TRACING_FUNC(net, rx_time, pkt, end_tick);

	if (IS_ENABLED(CONFIG_NET_PKT_RXTIME_STATS_DETAIL)) {
		uint32_t val, prev = net_pkt_create_time(pkt);
		int i;

		for (i = 0; i < net_pkt_stats_tick_count(pkt); i++) {
			if (!net_pkt_stats_tick(pkt)[i]) {
				break;
			}

			val = net_pkt_stats_tick(pkt)[i] - prev;
			prev = net_pkt_stats_tick(pkt)[i];
			net_pkt_stats_tick(pkt)[i] = val;
		}

		net_stats_update_tc_rx_time_detail(
			net_pkt_iface(pkt),
			net_pkt_priority(pkt),
			net_pkt_stats_tick(pkt));
	}
}

int zsock_wait_data(struct net_context *ctx, k_timeout_t *timeout)
{
	int ret;

	if (ctx->cond.lock == NULL) {
		/* For some reason the lock pointer is not set properly
		 * when called by fdtable.c:zvfs_finalize_fd()
		 * It is not practical to try to figure out the fdtable
		 * lock at this point so skip it.
		 */
		NET_WARN("No lock pointer set for context %p", ctx);
		return -EINVAL;
	}

	if (k_fifo_is_empty(&ctx->recv_q)) {
		/* Wait for the data to arrive but without holding a lock */
		ret = k_condvar_wait(&ctx->cond.recv, ctx->cond.lock,
				     *timeout);
		if (ret < 0) {
			return ret;
		}

		if (sock_is_error(ctx)) {
			return -sock_get_error(ctx);
		}
	}

	return 0;
}

static int insert_pktinfo(struct net_msghdr *msg, int level, int type,
			  void *pktinfo, size_t pktinfo_len)
{
	struct net_cmsghdr *cmsg;
	size_t cmsg_space = NET_CMSG_SPACE(pktinfo_len);

	if (msg->msg_controllen < cmsg_space) {
		return -ENOMEM;
	}

	for (cmsg = NET_CMSG_FIRSTHDR(msg); cmsg != NULL; cmsg = NET_CMSG_NXTHDR(msg, cmsg)) {
		if (cmsg->cmsg_len == 0) {
			break;
		}
	}

	if (cmsg == NULL) {
		return -EINVAL;
	}

	/* Ensure the full element fits at the selected location, not just a header. */
	if (cmsg_space > (size_t)((uint8_t *)msg->msg_control + msg->msg_controllen -
				  (uint8_t *)cmsg)) {
		return -ENOMEM;
	}

	cmsg->cmsg_len = NET_CMSG_LEN(pktinfo_len);
	cmsg->cmsg_level = level;
	cmsg->cmsg_type = type;

	memcpy(NET_CMSG_DATA(cmsg), pktinfo, pktinfo_len);

	return 0;
}

static int add_timestamping(struct net_context *ctx,
			    struct net_pkt *pkt,
			    struct net_msghdr *msg)
{
	uint8_t timestamping = 0;

	net_context_get_option(ctx, NET_OPT_TIMESTAMPING, &timestamping, NULL);

	if (timestamping) {
		return insert_pktinfo(msg, ZSOCK_SOL_SOCKET, ZSOCK_SO_TIMESTAMPING,
				      net_pkt_timestamp(pkt), sizeof(struct net_ptp_time));
	}

	return -ENOTSUP;
}

static int add_pktinfo(struct net_pkt *pkt, struct net_msghdr *msg)
{
	int ret = -ENOTSUP;
	struct net_pkt_cursor backup;

	net_pkt_cursor_backup(pkt, &backup);
	net_pkt_cursor_init(pkt);

	if (IS_ENABLED(CONFIG_NET_IPV4) && net_pkt_family(pkt) == NET_AF_INET) {
		NET_PKT_DATA_ACCESS_CONTIGUOUS_DEFINE(ipv4_access,
						      struct net_ipv4_hdr);
		struct net_in_pktinfo info;
		struct net_ipv4_hdr *ipv4_hdr;

		ipv4_hdr = (struct net_ipv4_hdr *)net_pkt_get_data(
							pkt, &ipv4_access);
		if (ipv4_hdr == NULL ||
		    net_pkt_acknowledge_data(pkt, &ipv4_access) ||
		    net_pkt_skip(pkt, net_pkt_ipv4_opts_len(pkt))) {
			ret = -ENOBUFS;
			goto out;
		}

		net_ipv4_addr_copy_raw((uint8_t *)&info.ipi_addr, ipv4_hdr->dst);

		/* Report the packet's interface and local address, not the
		 * socket's: a socket bound to the wildcard address can receive
		 * on several interfaces, and the caller needs to know which one
		 * to answer from. For a multicast or broadcast packet, the
		 * local address is the one a reply would be sent from.
		 */
		if (net_ipv4_is_addr_mcast(&info.ipi_addr) ||
		    net_ipv4_is_addr_bcast(net_pkt_iface(pkt), &info.ipi_addr)) {
			struct net_in_addr peer;

			net_ipv4_addr_copy_raw((uint8_t *)&peer, ipv4_hdr->src);
			net_ipaddr_copy(&info.ipi_spec_dst,
					net_if_ipv4_select_src_addr(net_pkt_iface(pkt), &peer));
		} else {
			net_ipaddr_copy(&info.ipi_spec_dst, &info.ipi_addr);
		}

		info.ipi_ifindex = (unsigned int)net_if_get_by_iface(net_pkt_iface(pkt));

		ret = insert_pktinfo(msg, NET_IPPROTO_IP, ZSOCK_IP_PKTINFO,
				     &info, sizeof(info));

		goto out;
	}

	if (IS_ENABLED(CONFIG_NET_IPV6) && net_pkt_family(pkt) == NET_AF_INET6) {
		NET_PKT_DATA_ACCESS_CONTIGUOUS_DEFINE(ipv6_access,
						      struct net_ipv6_hdr);
		struct net_in6_pktinfo info;
		struct net_ipv6_hdr *ipv6_hdr;

		ipv6_hdr = (struct net_ipv6_hdr *)net_pkt_get_data(
							pkt, &ipv6_access);
		if (ipv6_hdr == NULL ||
		    net_pkt_acknowledge_data(pkt, &ipv6_access) ||
		    net_pkt_skip(pkt, net_pkt_ipv6_ext_len(pkt))) {
			ret = -ENOBUFS;
			goto out;
		}

		net_ipv6_addr_copy_raw((uint8_t *)&info.ipi6_addr, ipv6_hdr->dst);
		info.ipi6_ifindex = (unsigned int)net_if_get_by_iface(net_pkt_iface(pkt));

		ret = insert_pktinfo(msg, NET_IPPROTO_IPV6, ZSOCK_IPV6_PKTINFO,
				     &info, sizeof(info));

		goto out;
	}

out:
	net_pkt_cursor_restore(pkt, &backup);

	return ret;
}

static int add_hoplimit(struct net_context *ctx,
			struct net_pkt *pkt,
			struct net_msghdr *msg)
{
	int ret = -ENOTSUP;

	if (IS_ENABLED(CONFIG_NET_IPV4) && net_pkt_family(pkt) == NET_AF_INET) {
		int ttl = net_pkt_ipv4_ttl(pkt);

		ret = insert_pktinfo(msg, NET_IPPROTO_IP, ZSOCK_IP_TTL,
				     &ttl, sizeof(ttl));

		goto out;
	}

	if (IS_ENABLED(CONFIG_NET_IPV6) && net_pkt_family(pkt) == NET_AF_INET6) {
		int hop_limit = net_pkt_ipv6_hop_limit(pkt);

		ret = insert_pktinfo(msg, NET_IPPROTO_IPV6, ZSOCK_IPV6_HOPLIMIT,
				     &hop_limit, sizeof(hop_limit));

		goto out;
	}

out:

	return ret;
}

#if defined(CONFIG_NET_UDP_OPTIONS)
static int add_udp_options(struct net_context *ctx,
			   struct net_pkt *pkt,
			   struct net_msghdr *msg)
{
	struct net_udp_opt_info info;
	struct net_udp_opt_mrds mrds;
	struct net_udp_opt_time time_val;
	int ret;

	if (net_context_get_proto(ctx) != NET_IPPROTO_UDP ||
	    net_pkt_udp_opt_surplus_len(pkt) == 0U) {
		return 0;
	}

	ret = net_udp_opt_parse(pkt, &info);
	if (ret < 0 || !info.ocs_valid) {
		return 0;
	}

	if ((info.present & NET_UDP_OPT_F_APC) != 0U) {
		ret = insert_pktinfo(msg, NET_IPPROTO_UDP, ZSOCK_UDP_OPT_CMSG_APC,
				     &info.apc_crc, sizeof(info.apc_crc));
		if (ret < 0) {
			return ret;
		}
	}

	if ((info.present & NET_UDP_OPT_F_MDS) != 0U) {
		ret = insert_pktinfo(msg, NET_IPPROTO_UDP, ZSOCK_UDP_OPT_CMSG_MDS,
				     &info.mds, sizeof(info.mds));
		if (ret < 0) {
			return ret;
		}
	}

	if ((info.present & NET_UDP_OPT_F_MRDS) != 0U) {
		mrds.size = info.mrds.size;
		mrds.segs = info.mrds.segs;

		ret = insert_pktinfo(msg, NET_IPPROTO_UDP, ZSOCK_UDP_OPT_CMSG_MRDS,
				     &mrds, sizeof(mrds));
		if (ret < 0) {
			return ret;
		}
	}

	if ((info.present & NET_UDP_OPT_F_REQ) != 0U) {
		ret = insert_pktinfo(msg, NET_IPPROTO_UDP, ZSOCK_UDP_OPT_CMSG_REQ,
				     &info.req_token, sizeof(info.req_token));
		if (ret < 0) {
			return ret;
		}
	}

	if ((info.present & NET_UDP_OPT_F_RES) != 0U) {
		ret = insert_pktinfo(msg, NET_IPPROTO_UDP, ZSOCK_UDP_OPT_CMSG_RES,
				     &info.res_token, sizeof(info.res_token));
		if (ret < 0) {
			return ret;
		}
	}

	if ((info.present & NET_UDP_OPT_F_TIME) != 0U) {
		time_val.tsval = info.time.tsval;
		time_val.tsecr = info.time.tsecr;

		ret = insert_pktinfo(msg, NET_IPPROTO_UDP, ZSOCK_UDP_OPT_CMSG_TIME,
				     &time_val, sizeof(time_val));
		if (ret < 0) {
			return ret;
		}
	}

	return 0;
}
#endif /* CONFIG_NET_UDP_OPTIONS */

static int update_msg_controllen(struct net_msghdr *msg)
{
	struct net_cmsghdr *cmsg;
	size_t cmsg_space = 0;

	for (cmsg = NET_CMSG_FIRSTHDR(msg); cmsg != NULL; cmsg = NET_CMSG_NXTHDR(msg, cmsg)) {
		size_t left = (uint8_t *)msg->msg_control + msg->msg_controllen - (uint8_t *)cmsg;

		/* Stop at the unused part of the buffer or at a header that does not fit */
		if (cmsg->cmsg_len < sizeof(struct net_cmsghdr) || cmsg->cmsg_len > left) {
			break;
		}

		cmsg_space += MIN(NET_ALIGN_H(cmsg->cmsg_len), left);
	}
	msg->msg_controllen = cmsg_space;

	return 0;
}

static size_t dgram_pkt_payload_len(struct net_context *ctx, struct net_pkt *pkt)
{
	size_t recv_len = net_pkt_remaining_data(pkt);

	if (IS_ENABLED(CONFIG_NET_UDP_OPTIONS) &&
	    net_context_get_proto(ctx) == NET_IPPROTO_UDP) {
		uint16_t surplus_len = net_pkt_udp_opt_surplus_len(pkt);

		if (surplus_len >= recv_len) {
			return 0;
		}

		recv_len -= surplus_len;
	}

	return recv_len;
}

static ssize_t zsock_recv_dgram(struct net_context *ctx,
				struct net_msghdr *msg,
				void *buf,
				size_t max_len,
				int flags,
				struct net_sockaddr *src_addr,
				net_socklen_t *addrlen)
{
	k_timeout_t timeout = K_FOREVER;
	size_t recv_len = 0;
	size_t read_len;
	struct net_pkt_cursor backup;
	struct net_pkt *pkt;

	if ((flags & ZSOCK_MSG_DONTWAIT) || sock_is_nonblock(ctx)) {
		timeout = K_NO_WAIT;

		if (k_fifo_is_empty(&ctx->recv_q) && !sock_is_eof(ctx) &&
		    (flags & ZSOCK_MSG_PEEK) == 0) {
			int err = sock_take_error(ctx);

			if (err != 0) {
				errno = err;
				return -1;
			}
		}
	} else {
		k_timepoint_t end;
		int err;
		int ret;

		timeout = zsock_get_rcvtimeo(ctx);
		end = sys_timepoint_calc(timeout);

		while (k_fifo_is_empty(&ctx->recv_q)) {
			if (sock_is_eof(ctx)) {
				return 0;
			}

			if ((flags & ZSOCK_MSG_PEEK) == 0) {
				err = sock_take_error(ctx);
			} else if (sock_is_error(ctx)) {
				err = sock_get_error(ctx);
			} else {
				err = 0;
			}

			if (err != 0) {
				errno = err;
				return -1;
			}

			ret = zsock_wait_data(ctx, &timeout);
			if (!k_fifo_is_empty(&ctx->recv_q)) {
				break;
			}

			if (sock_is_eof(ctx)) {
				if (ret == -EINTR) {
					errno = EINTR;
					return -1;
				}

				return 0;
			}

			if (ret == -EINVAL && ctx->cond.lock == NULL) {
				errno = EINVAL;
				return -1;
			}

			if (!sock_is_error(ctx) && sys_timepoint_expired(end)) {
				errno = EAGAIN;
				return -1;
			}

			timeout = sys_timepoint_timeout(end);
		}
	}

	if (flags & ZSOCK_MSG_PEEK) {
		int res;

		res = fifo_wait_non_empty(&ctx->recv_q, timeout);
		/* EAGAIN when timeout expired, EINTR when cancelled */
		if (res && res != -EAGAIN && res != -EINTR) {
			errno = -res;
			return -1;
		}

		pkt = k_fifo_peek_head(&ctx->recv_q);
	} else {
		pkt = k_fifo_get(&ctx->recv_q, timeout);
	}

	if (!pkt) {
		errno = EAGAIN;
		return -1;
	}

	net_pkt_cursor_backup(pkt, &backup);

	if (src_addr && addrlen) {
		if (IS_ENABLED(CONFIG_NET_OFFLOAD) &&
		    net_if_is_ip_offloaded(net_context_get_iface(ctx))) {
			int ret;

			ret  = sock_get_offload_pkt_src_addr(pkt, ctx, src_addr,
								*addrlen);
			if (ret < 0) {
				errno = -ret;
				NET_DBG("sock_get_offload_pkt_src_addr %d", ret);
				goto fail;
			}
		} else {
			int ret;

			ret = sock_get_pkt_src_addr(ctx, pkt, src_addr, *addrlen);
			if (ret < 0) {
				errno = -ret;
				NET_DBG("sock_get_pkt_src_addr %d", ret);
				goto fail;
			}
		}

		/* addrlen is a value-result argument, set to actual
		 * size of source address
		 */
		if (src_addr->sa_family == NET_AF_INET) {
			*addrlen = sizeof(struct net_sockaddr_in);
		} else if (src_addr->sa_family == NET_AF_INET6) {
			*addrlen = sizeof(struct net_sockaddr_in6);
		} else {
			errno = ENOTSUP;
			goto fail;
		}
	}

	if (msg != NULL) {
		int iovec = 0;
		size_t tmp_read_len;

		if (msg->msg_iovlen < 1 || msg->msg_iov == NULL) {
			errno = ENOMEM;
			return -1;
		}

		recv_len = dgram_pkt_payload_len(ctx, pkt);
		tmp_read_len = read_len = MIN(recv_len, max_len);

		while (tmp_read_len > 0) {
			size_t len;

			buf = msg->msg_iov[iovec].iov_base;
			if (buf == NULL) {
				errno = EINVAL;
				return -1;
			}

			len = MIN(tmp_read_len, msg->msg_iov[iovec].iov_len);

			if (net_pkt_read(pkt, buf, len)) {
				errno = ENOBUFS;
				goto fail;
			}

			if (len <= tmp_read_len) {
				tmp_read_len -= len;
				iovec++;
			} else {
				errno = EINVAL;
				return -1;
			}
		}

		if (recv_len != read_len) {
			msg->msg_flags |= ZSOCK_MSG_TRUNC;
		}

	} else {
		recv_len = dgram_pkt_payload_len(ctx, pkt);
		read_len = MIN(recv_len, max_len);

		if (net_pkt_read(pkt, buf, read_len)) {
			errno = ENOBUFS;
			goto fail;
		}
	}

	if (msg != NULL) {
		if (msg->msg_control != NULL) {
			if (msg->msg_controllen > 0) {
				if (IS_ENABLED(CONFIG_NET_CONTEXT_TIMESTAMPING) &&
				    net_context_is_timestamping_set(ctx)) {
					if (add_timestamping(ctx, pkt, msg) < 0) {
						msg->msg_flags |= ZSOCK_MSG_CTRUNC;
					}
				}

				if (IS_ENABLED(CONFIG_NET_CONTEXT_RECV_PKTINFO) &&
				    net_context_is_recv_pktinfo_set(ctx)) {
					if (add_pktinfo(pkt, msg) < 0) {
						msg->msg_flags |= ZSOCK_MSG_CTRUNC;
					}
				}

				if (IS_ENABLED(CONFIG_NET_CONTEXT_RECV_HOPLIMIT) &&
				    net_context_is_recv_hoplimit_set(ctx)) {
					if (add_hoplimit(ctx, pkt, msg) < 0) {
						msg->msg_flags |= ZSOCK_MSG_CTRUNC;
					}
				}

#if defined(CONFIG_NET_UDP_OPTIONS)
				if (add_udp_options(ctx, pkt, msg) < 0) {
					msg->msg_flags |= ZSOCK_MSG_CTRUNC;
				}
#endif /* CONFIG_NET_UDP_OPTIONS */

				/* msg_controllen must be updated to reflect the total length of all
				 * control messages in the buffer. If there are no control data,
				 * msg_controllen will be cleared as expected It will also take into
				 * account pre-existing control data
				 */
				update_msg_controllen(msg);
			}
		} else {
			msg->msg_controllen = 0U;
		}
	}

	if ((IS_ENABLED(CONFIG_NET_PKT_RXTIME_STATS) ||
	     IS_ENABLED(CONFIG_TRACING_NET_CORE)) &&
	    !(flags & ZSOCK_MSG_PEEK)) {
		net_socket_update_tc_rx_time(pkt, k_cycle_get_32());
	}

	if (!(flags & ZSOCK_MSG_PEEK)) {
		net_pkt_unref(pkt);
	} else {
		net_pkt_cursor_restore(pkt, &backup);
	}

	return (flags & ZSOCK_MSG_TRUNC) ? recv_len : read_len;

fail:
	if (!(flags & ZSOCK_MSG_PEEK)) {
		net_pkt_unref(pkt);
	}

	return -1;
}

/* With MSG_PEEK, peek_offset bytes from the head of the queue are skipped: the
 * caller already copied them in this call.
 */
static size_t zsock_recv_stream_immediate(struct net_context *ctx, uint8_t **buf, size_t *max_len,
					  int flags, size_t peek_offset)
{
	size_t len;
	size_t pkt_len;
	size_t skip;
	size_t recv_len = 0;
	struct net_pkt *pkt;
	struct net_pkt_cursor backup;
	struct net_pkt *origin = NULL;
	const bool do_recv = !(buf == NULL || max_len == NULL);
	size_t _max_len = (max_len == NULL) ? SIZE_MAX : *max_len;
	const bool peek = (flags & ZSOCK_MSG_PEEK) == ZSOCK_MSG_PEEK;
	const struct net_pkt *head = k_fifo_peek_head(&ctx->recv_q);

	while (_max_len > 0) {
		/* only peek until we know we can dequeue and / or requeue buffer */
		pkt = k_fifo_peek_head(&ctx->recv_q);
		if (pkt == NULL || pkt == origin) {
			break;
		}

		if (origin == NULL) {
			/* mark first pkt to avoid cycles when observing */
			origin = pkt;
		}

		pkt_len = net_pkt_remaining_data(pkt);
		skip = peek ? MIN(peek_offset, pkt_len) : 0U;
		peek_offset -= skip;
		len = MIN(_max_len, pkt_len - skip);
		recv_len += len;
		_max_len -= len;

		if (do_recv && len > 0) {
			if (peek) {
				net_pkt_cursor_backup(pkt, &backup);
				net_pkt_skip(pkt, skip);
			}

			net_pkt_read(pkt, *buf, len);
			/* update buffer position for caller */
			*buf += len;

			if (peek) {
				net_pkt_cursor_restore(pkt, &backup);
			}
		}

		if (do_recv && !peek) {
			if (len == pkt_len) {
				/* dequeue empty packets when not observing */
				pkt = k_fifo_get(&ctx->recv_q, K_NO_WAIT);
				if (net_pkt_eof(pkt)) {
					sock_set_eof(ctx);
				}

				if (IS_ENABLED(CONFIG_NET_PKT_RXTIME_STATS) ||
				    IS_ENABLED(CONFIG_TRACING_NET_CORE)) {
					net_socket_update_tc_rx_time(pkt, k_cycle_get_32());
				}

				net_pkt_unref(pkt);
			} else {
				/* The receive window was opened by the data
				 * read, so give its buffers back as well.
				 */
				while (pkt->buffer != pkt->cursor.buf) {
					(void)net_pkt_frag_del(pkt, NULL, pkt->buffer);
				}
			}
		} else if ((!do_recv || peek) && _max_len > 0) {
			/* requeue packets when observing, do not requeue if it is the last packet
			 * as it will be requeued below. This allows to skip requeuing when
			 * observing only the first packet
			 */
			k_fifo_put(&ctx->recv_q, k_fifo_get(&ctx->recv_q, K_NO_WAIT));
		}
	}

	if (do_recv) {
		/* convey remaining buffer size back to caller */
		*max_len = _max_len;
	}

	/* when observing, the queue should return to the initial state */
	while ((!do_recv || peek) && k_fifo_peek_head(&ctx->recv_q) != head) {
		k_fifo_put(&ctx->recv_q, k_fifo_get(&ctx->recv_q, K_NO_WAIT));
	}

	return recv_len;
}

static int zsock_fionread_ctx(struct net_context *ctx)
{
	size_t ret = zsock_recv_stream_immediate(ctx, NULL, NULL, 0, 0);

	return MIN(ret, INT_MAX);
}

static int zsock_fionwrite_ctx(struct net_context *ctx)
{
	int outq_bytes = 0;
	int ret;

	if (net_context_get_proto(ctx) != NET_IPPROTO_TCP) {
		return -EOPNOTSUPP;
	}

	if (net_context_get_state(ctx) == NET_CONTEXT_LISTENING) {
		return -EINVAL;
	}

	ret = net_tcp_get_outq(ctx, &outq_bytes);
	if (ret < 0) {
		return ret;
	}

	return outq_bytes;
}

/* Open the receive window by the data consumed, while recv() waits for more */
static void zsock_recv_stream_consumed(struct net_context *ctx, size_t len, int flags)
{
	if (len > 0 && !(flags & ZSOCK_MSG_PEEK)) {
		net_context_update_recv_wnd(ctx, len);
	}
}

/* Wait for the next packet, even if the queue already holds data */
static int zsock_wait_more_data(struct net_context *ctx, k_timeout_t *timeout)
{
	int ret;

	if (ctx->cond.lock == NULL) {
		return -EINVAL;
	}

	ret = k_condvar_wait(&ctx->cond.recv, ctx->cond.lock, *timeout);
	if (ret < 0) {
		return ret;
	}

	if (sock_is_error(ctx)) {
		return -sock_get_error(ctx);
	}

	return 0;
}

/* True when MSG_PEEK has already copied everything queued */
static bool zsock_peeked_all(struct net_context *ctx, size_t peeked)
{
	return zsock_recv_stream_immediate(ctx, NULL, NULL, 0, 0) <= peeked;
}

/* Index of the first non-empty iovec at or after idx */
static size_t zsock_next_iovec(const struct net_msghdr *msg, size_t idx)
{
	while (idx < msg->msg_iovlen && msg->msg_iov[idx].iov_len == 0) {
		idx++;
	}

	return idx;
}

static ssize_t zsock_recv_stream_timed(struct net_context *ctx, struct net_msghdr *msg,
				       uint8_t *buf, size_t max_len,
				       int flags, k_timeout_t timeout)
{
	int res;
	k_timepoint_t end;
	size_t recv_len = 0, iovec = 0, available_len;
	const bool waitall = (flags & ZSOCK_MSG_WAITALL) == ZSOCK_MSG_WAITALL;
	const bool peek = (flags & ZSOCK_MSG_PEEK) == ZSOCK_MSG_PEEK;

	if (msg != NULL && buf == NULL) {
		if (msg->msg_iovlen < 1) {
			return -EINVAL;
		}

		/* Skip zero-length iovecs, e.g. a consumed prefix left by the caller */
		iovec = zsock_next_iovec(msg, 0);
		if (iovec == msg->msg_iovlen) {
			return 0;
		}

		buf = msg->msg_iov[iovec].iov_base;
		available_len = msg->msg_iov[iovec].iov_len;
	}

	for (end = sys_timepoint_calc(timeout); max_len > 0; timeout = sys_timepoint_timeout(end)) {

		/* Peeked data stays queued, so only newly received data can add to it */
		if (peek && waitall && recv_len > 0 && zsock_peeked_all(ctx, recv_len)) {
			struct net_pkt *last = k_fifo_peek_tail(&ctx->recv_q);

			if (sock_is_error(ctx) || sock_is_eof(ctx) ||
			    (last != NULL && net_pkt_eof(last)) ||
			    K_TIMEOUT_EQ(timeout, K_NO_WAIT)) {
				break;
			}

			if (zsock_wait_more_data(ctx, &timeout) < 0) {
				break;
			}

			continue;
		}

		/* Drain any buffered data before reporting a pending error or
		 * EOF. This ensures data received before the connection was
		 * closed (for example just before a peer RST) is delivered to
		 * the application prior to returning the error. If some data
		 * was already received in this call (for example with
		 * MSG_WAITALL), return it now and let the next recv() report
		 * the pending error or EOF.
		 */
		if (k_fifo_is_empty(&ctx->recv_q)) {
			if (sock_is_error(ctx)) {
				if (recv_len > 0) {
					break;
				}

				return -sock_get_error(ctx);
			}

			if (sock_is_eof(ctx)) {
				if (recv_len > 0) {
					break;
				}

				return 0;
			}
		}

		if (!K_TIMEOUT_EQ(timeout, K_NO_WAIT)) {
			res = zsock_wait_data(ctx, &timeout);
			if (res < 0) {
				/* Return the data already received in this
				 * call (with MSG_WAITALL) instead of the
				 * timeout or error.
				 */
				if (recv_len > 0) {
					break;
				}

				return res;
			}
		}

		if (msg != NULL) {
again:
			res = zsock_recv_stream_immediate(ctx, &buf, &available_len, flags,
							  recv_len);
			recv_len += res;
			zsock_recv_stream_consumed(ctx, res, flags);

			if (res == 0 && K_TIMEOUT_EQ(timeout, K_NO_WAIT)) {
				if (recv_len == 0) {
					return -EAGAIN;
				}

				break;
			}

			max_len -= res;

			if (available_len == 0) {
				/* All data to this iovec was written */
				iovec = zsock_next_iovec(msg, iovec + 1);
				if (iovec == msg->msg_iovlen) {
					break;
				}

				buf = msg->msg_iov[iovec].iov_base;
				available_len = msg->msg_iov[iovec].iov_len;

				/* If there is more data, read it now and do not wait */
				if (buf != NULL && available_len > 0) {
					goto again;
				}

				continue;
			}

		} else {
			res = zsock_recv_stream_immediate(ctx, &buf, &max_len, flags, recv_len);
			recv_len += res;
			zsock_recv_stream_consumed(ctx, res, flags);

			if (res == 0 && K_TIMEOUT_EQ(timeout, K_NO_WAIT)) {
				if (recv_len == 0) {
					return -EAGAIN;
				}

				break;
			}
		}

		if (!waitall) {
			break;
		}
	}

	return recv_len;
}

static ssize_t zsock_recv_stream(struct net_context *ctx, struct net_msghdr *msg,
				 void *buf, size_t max_len, int flags,
				 struct net_sockaddr *src_addr, net_socklen_t *addrlen)
{
	ssize_t res;
	size_t recv_len = 0;
	k_timeout_t timeout = K_FOREVER;

	if (!net_context_is_used(ctx)) {
		errno = EBADF;
		return -1;
	}

	if (net_context_get_state(ctx) != NET_CONTEXT_CONNECTED) {
		errno = ENOTCONN;
		return -1;
	}

	if ((flags & ZSOCK_MSG_DONTWAIT) || sock_is_nonblock(ctx)) {
		timeout = K_NO_WAIT;
	} else if (!sock_is_eof(ctx) && !sock_is_error(ctx)) {
		timeout = zsock_get_rcvtimeo(ctx);
	}

	if (max_len == 0) {
		/* no bytes requested - done! */
		return 0;
	}

	res = zsock_recv_stream_timed(ctx, msg, buf, max_len, flags, timeout);
	recv_len += MAX(0, res);

	if (res < 0) {
		errno = -res;
		return -1;
	}

	res = sock_get_stream_src_addr(ctx, src_addr, addrlen);
	if (res < 0) {
		errno = -res;
		return -1;
	}

	return recv_len;
}

ssize_t zsock_recvfrom_ctx(struct net_context *ctx, void *buf, size_t max_len,
			   int flags,
			   struct net_sockaddr *src_addr, net_socklen_t *addrlen)
{
	enum net_sock_type sock_type = net_context_get_type(ctx);

	if ((flags & ZSOCK_MSG_ERRQUEUE) != 0) {
		return zsock_errqueue_recv(ctx, NULL);
	}

	if (max_len == 0) {
		return 0;
	}

	if (sock_type == NET_SOCK_DGRAM || sock_type == NET_SOCK_RAW) {
		return zsock_recv_dgram(ctx, NULL, buf, max_len, flags, src_addr, addrlen);
	} else if (sock_type == NET_SOCK_STREAM) {
		return zsock_recv_stream(ctx, NULL, buf, max_len, flags, src_addr, addrlen);
	}

	__ASSERT(0, "Unknown socket type");

	errno = ENOTSUP;

	return -1;
}

ssize_t zsock_recvmsg_ctx(struct net_context *ctx, struct net_msghdr *msg,
			  int flags)
{
	enum net_sock_type sock_type = net_context_get_type(ctx);
	size_t i, max_len = 0;

	if (msg == NULL) {
		errno = EINVAL;
		return -1;
	}

	if ((flags & ZSOCK_MSG_ERRQUEUE) != 0) {
		return zsock_errqueue_recv(ctx, msg);
	}

	if (msg->msg_iov == NULL) {
		errno = ENOMEM;
		return -1;
	}

	for (i = 0; i < msg->msg_iovlen; i++) {
		max_len += msg->msg_iov[i].iov_len;
	}

	if (sock_type == NET_SOCK_DGRAM || sock_type == NET_SOCK_RAW) {
		return zsock_recv_dgram(ctx, msg, NULL, max_len, flags,
					msg->msg_name, &msg->msg_namelen);
	} else if (sock_type == NET_SOCK_STREAM) {
		return zsock_recv_stream(ctx, msg, NULL, max_len, flags,
					 msg->msg_name, &msg->msg_namelen);
	}

	__ASSERT(0, "Unknown socket type");

	errno = ENOTSUP;

	return -1;
}

static int zsock_poll_prepare_ctx(struct net_context *ctx,
				  struct zsock_pollfd *pfd,
				  struct k_poll_event **pev,
				  struct k_poll_event *pev_end)
{
	struct k_poll_event *in = NULL;
	int errqueue;

	errqueue = zsock_errqueue_poll_prepare(ctx, pev, pev_end);
	if (errqueue == -ENOMEM) {
		return -ENOMEM;
	}

	if (pfd->events & ZSOCK_POLLIN) {
		if (*pev == pev_end) {
			return -ENOMEM;
		}

		(*pev)->obj = &ctx->recv_q;
		(*pev)->type = K_POLL_TYPE_FIFO_DATA_AVAILABLE;
		(*pev)->mode = K_POLL_MODE_NOTIFY_ONLY;
		(*pev)->state = K_POLL_STATE_NOT_READY;
		(*pev)->tag = 0;
		in = *pev;
		(*pev)++;
	}

	if (pfd->events & ZSOCK_POLLOUT) {
		if (IS_ENABLED(CONFIG_NET_NATIVE_TCP) &&
		    net_context_get_type(ctx) == NET_SOCK_STREAM &&
		    !net_if_is_ip_offloaded(net_context_get_iface(ctx))) {
			if (*pev == pev_end) {
				return -ENOMEM;
			}

			if (net_context_get_state(ctx) == NET_CONTEXT_CONNECTING) {
				(*pev)->obj = net_tcp_conn_sem_get(ctx);
			} else {
				(*pev)->obj = net_tcp_tx_sem_get(ctx);
			}

			(*pev)->type = K_POLL_TYPE_SEM_AVAILABLE;
			(*pev)->mode = K_POLL_MODE_NOTIFY_ONLY;
			(*pev)->state = K_POLL_STATE_NOT_READY;
			(*pev)++;
		} else {
			return -EALREADY;
		}

	}

	/* If socket is already in EOF or error, or has a notification in its
	 * error queue, it can be reported immediately, so we tell poll() to
	 * short-circuit wait.
	 */
	if (sock_is_eof(ctx) || sock_is_error(ctx) || errqueue == -EALREADY) {
		if (in != NULL && sock_is_error(ctx)) {
			in->tag = ZSOCK_POLL_TAG_ERROR;
		}

		return -EALREADY;
	}

	return 0;
}

static int zsock_poll_update_ctx(struct net_context *ctx,
				 struct zsock_pollfd *pfd,
				 struct k_poll_event **pev)
{
	struct k_poll_event *errqueue_ev = zsock_errqueue_poll_event(ctx, pev);
	bool retry = false;
	int ret;

	if (pfd->events & ZSOCK_POLLIN) {
		if (((*pev)->state != K_POLL_STATE_NOT_READY &&
		     (*pev)->state != K_POLL_STATE_CANCELLED) ||
		    sock_is_eof(ctx)) {
			pfd->revents |= ZSOCK_POLLIN;
		} else if ((*pev)->tag == ZSOCK_POLL_TAG_ERROR) {
			pfd->revents |= ZSOCK_POLLERR;
		} else if ((*pev)->state == K_POLL_STATE_CANCELLED &&
			   sock_get_flag(ctx, SOCK_ERROR_WAKE) != 0U && !sock_is_error(ctx)) {
			(*pev)->state = K_POLL_STATE_NOT_READY;
			retry = true;
		}
		(*pev)++;
	}
	if (pfd->events & ZSOCK_POLLOUT) {
		if (IS_ENABLED(CONFIG_NET_NATIVE_TCP) &&
		    net_context_get_type(ctx) == NET_SOCK_STREAM &&
		    !net_if_is_ip_offloaded(net_context_get_iface(ctx))) {
			if ((*pev)->state != K_POLL_STATE_NOT_READY &&
			    !sock_is_eof(ctx) &&
			    (net_context_get_state(ctx) == NET_CONTEXT_CONNECTED)) {
				pfd->revents |= ZSOCK_POLLOUT;
			}
			(*pev)++;
		} else {
			pfd->revents |= ZSOCK_POLLOUT;
		}
	}

	if (sock_is_error(ctx)) {
		pfd->revents |= ZSOCK_POLLERR;
	}

	if (sock_is_eof(ctx)) {
		pfd->revents |= ZSOCK_POLLHUP;
	}

	/* Can add ZSOCK_POLLERR, so it comes before the check for a retry */
	ret = zsock_errqueue_poll_update(ctx, pfd, errqueue_ev);
	if (retry && pfd->revents == 0) {
		return -EAGAIN;
	}

	return ret;
}

static int sock_poll_prepare_vmeth(void *obj, struct zvfs_pollfd *pfd, struct k_poll_event **pev,
				   struct k_poll_event *pev_end)
{
	return zsock_poll_prepare_ctx(obj, pfd, pev, pev_end);
}

static int sock_poll_update_vmeth(void *obj, struct zvfs_pollfd *pfd, struct k_poll_event **pev)
{
	return zsock_poll_update_ctx(obj, pfd, pev);
}

static enum tcp_conn_option get_tcp_option(int optname)
{
	switch (optname) {
	case ZSOCK_TCP_KEEPIDLE:
		return TCP_OPT_KEEPIDLE;
	case ZSOCK_TCP_KEEPINTVL:
		return TCP_OPT_KEEPINTVL;
	case ZSOCK_TCP_KEEPCNT:
		return TCP_OPT_KEEPCNT;
	}

	return -EINVAL;
}

static int ipv4_multicast_if(struct net_context *ctx, const void *optval,
			     net_socklen_t optlen, bool do_get)
{
	struct net_if *iface = NULL;
	int ifindex, ret;

	if (do_get) {
		struct net_if_addr *ifaddr;
		uint32_t len = sizeof(ifindex);

		if (optval == NULL || (optlen != sizeof(struct net_in_addr))) {
			errno = EINVAL;
			return -1;
		}

		ret = net_context_get_option(ctx, NET_OPT_MCAST_IFINDEX,
					     &ifindex, &len);
		if (ret < 0) {
			errno  = -ret;
			return -1;
		}

		if (ifindex == 0) {
			/* No interface set */
			((struct net_in_addr *)optval)->s_addr = NET_INADDR_ANY;
			return 0;
		}

		ifaddr = net_if_ipv4_addr_get_first_by_index(ifindex);
		if (ifaddr == NULL) {
			errno = ENOENT;
			return -1;
		}

		net_ipaddr_copy((struct net_in_addr *)optval, &ifaddr->address.in_addr);

		return 0;
	}

	/* setsockopt() can accept struct ip_mreqn, struct ip_mreq, or
	 * a bare struct in_addr. We need to handle all three cases.
	 */
	if (optval == NULL || (optlen != sizeof(struct net_ip_mreqn) &&
			       optlen != sizeof(struct net_ip_mreq) &&
			       optlen != sizeof(struct net_in_addr))) {
		errno = EINVAL;
		return -1;
	}

	if (optlen == sizeof(struct net_ip_mreqn)) {
		const struct net_ip_mreqn *mreqn = (const struct net_ip_mreqn *)optval;

		if (mreqn->imr_ifindex != 0) {
			iface = net_if_get_by_index(mreqn->imr_ifindex);

		} else if (mreqn->imr_address.s_addr != NET_INADDR_ANY) {
			struct net_if_addr *ifaddr;

			ifaddr = net_if_ipv4_addr_lookup(&mreqn->imr_address, &iface);
			if (ifaddr == NULL) {
				errno = ENOENT;
				return -1;
			}
		}
	} else {
		const struct net_in_addr *addr;

		if (optlen == sizeof(struct net_ip_mreq)) {
			addr = &((const struct net_ip_mreq *)optval)->imr_interface;
		} else {
			addr = (const struct net_in_addr *)optval;
		}

		if (addr->s_addr != NET_INADDR_ANY) {
			struct net_if_addr *ifaddr;

			ifaddr = net_if_ipv4_addr_lookup(addr, &iface);
			if (ifaddr == NULL) {
				errno = ENOENT;
				return -1;
			}
		}
	}

	if (iface == NULL) {
		ifindex = 0;
	} else {
		ifindex = net_if_get_by_iface(iface);
	}

	ret = net_context_set_option(ctx, NET_OPT_MCAST_IFINDEX,
				     &ifindex, sizeof(ifindex));
	if (ret < 0) {
		errno  = -ret;
		return -1;
	}

	return 0;
}

#if defined(CONFIG_NET_UDP_OPTIONS)
static enum net_context_option udp_opt_to_net_opt(int optname)
{
	switch (optname) {
	case ZSOCK_UDP_OPT:
		return NET_OPT_UDP_OPT;
	case ZSOCK_UDP_OPT_OCS:
		return NET_OPT_UDP_OPT_OCS;
	case ZSOCK_UDP_OPT_APC:
		return NET_OPT_UDP_OPT_APC;
	case ZSOCK_UDP_OPT_FRAG:
		return NET_OPT_UDP_OPT_FRAG;
	case ZSOCK_UDP_OPT_MDS:
		return NET_OPT_UDP_OPT_MDS;
	case ZSOCK_UDP_OPT_MRDS:
		return NET_OPT_UDP_OPT_MRDS;
	case ZSOCK_UDP_OPT_REQ:
		return NET_OPT_UDP_OPT_REQ;
	case ZSOCK_UDP_OPT_RES:
		return NET_OPT_UDP_OPT_RES;
	case ZSOCK_UDP_OPT_TIME:
		return NET_OPT_UDP_OPT_TIME;
	case ZSOCK_UDP_OPT_AUTH:
		return NET_OPT_UDP_OPT_AUTH;
	case ZSOCK_UDP_OPT_EXP:
		return NET_OPT_UDP_OPT_EXP;
	case ZSOCK_UDP_OPT_UCMP:
		return NET_OPT_UDP_OPT_UCMP;
	case ZSOCK_UDP_OPT_UENC:
		return NET_OPT_UDP_OPT_UENC;
	case ZSOCK_UDP_OPT_UEXP:
		return NET_OPT_UDP_OPT_UEXP;
#if defined(CONFIG_NET_UDP_OPTIONS_DPLPMTUD)
	case ZSOCK_UDP_OPT_DPLPMTUD:
		return NET_OPT_UDP_OPT_DPLPMTUD;
	case ZSOCK_UDP_OPT_DPLPMTUD_APP_RESPOND:
		return NET_OPT_UDP_OPT_DPLPMTUD_APP_RESPOND;
#endif /* CONFIG_NET_UDP_OPTIONS_DPLPMTUD */
	default:
		return NET_OPT_UDP_OPT;
	}
}
#endif /* CONFIG_NET_UDP_OPTIONS */

int zsock_getsockopt_ctx(struct net_context *ctx, int level, int optname,
			 void *optval, net_socklen_t *optlen)
{
	int ret;

	switch (level) {
	case ZSOCK_SOL_SOCKET:
		switch (optname) {
		case ZSOCK_SO_ERROR: {
			if (*optlen != sizeof(int)) {
				errno = EINVAL;
				return -1;
			}

			if (net_context_get_type(ctx) == NET_SOCK_STREAM) {
				*(int *)optval = sock_get_error(ctx);
				return 0;
			}

			*(int *)optval = sock_take_error(ctx);

			return 0;
		}

		case ZSOCK_SO_TYPE: {
			int type = (int)net_context_get_type(ctx);

			if (*optlen != sizeof(type)) {
				errno = EINVAL;
				return -1;
			}

			*(int *)optval = type;

			return 0;
		}

		case ZSOCK_SO_TXTIME:
			if (IS_ENABLED(CONFIG_NET_CONTEXT_TXTIME)) {
				ret = net_context_get_option(ctx,
							     NET_OPT_TXTIME,
							     optval, optlen);
				if (ret < 0) {
					errno = -ret;
					return -1;
				}

				return 0;
			}
			break;

		case ZSOCK_SO_ZEROCOPY:
			if (IS_ENABLED(CONFIG_NET_SOCKETS_ZEROCOPY)) {
				ret = zsock_errqueue_get_zerocopy(ctx, optval, optlen);
				if (ret < 0) {
					errno = -ret;
					return -1;
				}

				return 0;
			}

			break;

		case ZSOCK_SO_PROTOCOL: {
			int proto = (int)net_context_get_proto(ctx);

			if (*optlen != sizeof(proto)) {
				errno = EINVAL;
				return -1;
			}

			*(int *)optval = proto;

			return 0;
		}

		case ZSOCK_SO_DOMAIN: {
			if (*optlen != sizeof(int)) {
				errno = EINVAL;
				return -1;
			}

			*(int *)optval = net_context_get_family(ctx);

			return 0;
		}

		break;

		case ZSOCK_SO_RCVBUF:
			if (IS_ENABLED(CONFIG_NET_CONTEXT_RCVBUF)) {
				ret = net_context_get_option(ctx,
							     NET_OPT_RCVBUF,
							     optval, optlen);
				if (ret < 0) {
					errno = -ret;
					return -1;
				}

				return 0;
			}
			break;

		case ZSOCK_SO_SNDBUF:
			if (IS_ENABLED(CONFIG_NET_CONTEXT_SNDBUF)) {
				ret = net_context_get_option(ctx,
							     NET_OPT_SNDBUF,
							     optval, optlen);
				if (ret < 0) {
					errno = -ret;
					return -1;
				}

				return 0;
			}
			break;

		case ZSOCK_SO_REUSEADDR:
			if (IS_ENABLED(CONFIG_NET_CONTEXT_REUSEADDR)) {
				ret = net_context_get_option(ctx,
							     NET_OPT_REUSEADDR,
							     optval, optlen);
				if (ret < 0) {
					errno = -ret;
					return -1;
				}

				return 0;
			}
			break;

		case ZSOCK_SO_BROADCAST:
			ret = net_context_get_option(ctx, NET_OPT_BROADCAST,
						     optval, optlen);
			if (ret < 0) {
				errno = -ret;
				return -1;
			}

			return 0;

		case ZSOCK_SO_REUSEPORT:
			if (IS_ENABLED(CONFIG_NET_CONTEXT_REUSEPORT)) {
				ret = net_context_get_option(ctx,
							     NET_OPT_REUSEPORT,
							     optval, optlen);
				if (ret < 0) {
					errno = -ret;
					return -1;
				}

				return 0;
			}
			break;

		case ZSOCK_SO_LINGER:
			if (IS_ENABLED(CONFIG_NET_CONTEXT_LINGER)) {
				ret = net_context_get_option(ctx,
							     NET_OPT_LINGER,
							     optval, optlen);
				if (ret < 0) {
					errno = -ret;
					return -1;
				}

				return 0;
			}
			break;

		case ZSOCK_SO_KEEPALIVE:
			if (IS_ENABLED(CONFIG_NET_TCP_KEEPALIVE) &&
			    net_context_get_proto(ctx) == NET_IPPROTO_TCP) {
				ret = net_tcp_get_option(ctx,
							 TCP_OPT_KEEPALIVE,
							 optval, optlen);
				if (ret < 0) {
					errno = -ret;
					return -1;
				}

				return 0;
			}

			break;

		case ZSOCK_SO_TIMESTAMPING:
			if (IS_ENABLED(CONFIG_NET_CONTEXT_TIMESTAMPING)) {
				ret = net_context_get_option(ctx,
							     NET_OPT_TIMESTAMPING,
							     optval, optlen);

				if (ret < 0) {
					errno = -ret;
					return -1;
				}

				return 0;
			}

			break;
		}

		break;

#if defined(CONFIG_NET_UDP_OPTIONS) || defined(CONFIG_NET_UDP_GSO)
	case NET_IPPROTO_UDP:
		if (net_context_get_proto(ctx) != NET_IPPROTO_UDP) {
			break;
		}

		switch (optname) {
#if defined(CONFIG_NET_UDP_GSO)
		case ZSOCK_UDP_SEGMENT:
			ret = net_context_get_option(ctx, NET_OPT_UDP_SEGMENT, optval, optlen);
			if (ret < 0) {
				errno = -ret;
				return -1;
			}

			return 0;
#endif /* CONFIG_NET_UDP_GSO */
#if defined(CONFIG_NET_UDP_OPTIONS)
		case ZSOCK_UDP_OPT:
		case ZSOCK_UDP_OPT_OCS:
		case ZSOCK_UDP_OPT_APC:
		case ZSOCK_UDP_OPT_FRAG:
		case ZSOCK_UDP_OPT_MDS:
		case ZSOCK_UDP_OPT_MRDS:
		case ZSOCK_UDP_OPT_REQ:
		case ZSOCK_UDP_OPT_RES:
		case ZSOCK_UDP_OPT_TIME:
		case ZSOCK_UDP_OPT_AUTH:
		case ZSOCK_UDP_OPT_EXP:
		case ZSOCK_UDP_OPT_UCMP:
		case ZSOCK_UDP_OPT_UENC:
		case ZSOCK_UDP_OPT_UEXP:
#if defined(CONFIG_NET_UDP_OPTIONS_DPLPMTUD)
		case ZSOCK_UDP_OPT_DPLPMTUD:
		case ZSOCK_UDP_OPT_DPLPMTUD_APP_RESPOND:
#endif /* CONFIG_NET_UDP_OPTIONS_DPLPMTUD */
			ret = net_context_get_option(ctx, udp_opt_to_net_opt(optname),
						     optval, optlen);
			if (ret < 0) {
				errno = -ret;
				return -1;
			}

			return 0;
#endif /* CONFIG_NET_UDP_OPTIONS */
		}

		break;
#endif /* CONFIG_NET_UDP_OPTIONS || CONFIG_NET_UDP_GSO */

	case NET_IPPROTO_TCP:
		switch (optname) {
		case ZSOCK_TCP_NODELAY:
			ret = net_tcp_get_option(ctx, TCP_OPT_NODELAY, optval, optlen);
			if (ret < 0) {
				errno = -ret;
				return -1;
			}

			return 0;

		case ZSOCK_TCP_QUICKACK:
			ret = net_tcp_get_option(ctx, TCP_OPT_QUICKACK, optval, optlen);
			if (ret < 0) {
				errno = -ret;
				return -1;
			}

			return 0;

		case ZSOCK_TCP_KEEPIDLE:
			__fallthrough;
		case ZSOCK_TCP_KEEPINTVL:
			__fallthrough;
		case ZSOCK_TCP_KEEPCNT:
			if (IS_ENABLED(CONFIG_NET_TCP_KEEPALIVE)) {
				ret = net_tcp_get_option(ctx,
							 get_tcp_option(optname),
							 optval, optlen);
				if (ret < 0) {
					errno = -ret;
					return -1;
				}

				return 0;
			}

			break;
		}

		break;

	case NET_IPPROTO_IP:
		switch (optname) {
		case ZSOCK_IP_TOS:
			if (IS_ENABLED(CONFIG_NET_CONTEXT_DSCP_ECN)) {
				ret = net_context_get_option(ctx,
							     NET_OPT_DSCP_ECN,
							     optval,
							     optlen);
				if (ret < 0) {
					errno  = -ret;
					return -1;
				}

				return 0;
			}

			break;

		case ZSOCK_IP_TTL:
			ret = net_context_get_option(ctx, NET_OPT_TTL,
						     optval, optlen);
			if (ret < 0) {
				errno  = -ret;
				return -1;
			}

			return 0;

		case ZSOCK_IP_MULTICAST_IF:
			if (IS_ENABLED(CONFIG_NET_IPV4)) {
				if (net_context_get_family(ctx) != NET_AF_INET) {
					errno = EAFNOSUPPORT;
					return -1;
				}

				return ipv4_multicast_if(ctx, optval, *optlen, true);
			}

			break;

		case ZSOCK_IP_MULTICAST_TTL:
			ret = net_context_get_option(ctx, NET_OPT_MCAST_TTL,
						     optval, optlen);
			if (ret < 0) {
				errno  = -ret;
				return -1;
			}

			return 0;

		case ZSOCK_IP_MTU:
			if (IS_ENABLED(CONFIG_NET_IPV4)) {
				ret = net_context_get_option(ctx, NET_OPT_MTU,
							     optval, optlen);
				if (ret < 0) {
					errno  = -ret;
					return -1;
				}

				return 0;
			}

			break;

		case ZSOCK_IP_DONTFRAG:
			if (IS_ENABLED(CONFIG_NET_IPV4)) {
				ret = net_context_get_option(ctx,
							     NET_OPT_DONT_FRAGMENT,
							     optval, optlen);
				if (ret < 0) {
					errno  = -ret;
					return -1;
				}

				return 0;
			}

			break;

		case ZSOCK_IP_LOCAL_PORT_RANGE:
			if (IS_ENABLED(CONFIG_NET_CONTEXT_CLAMP_PORT_RANGE)) {
				ret = net_context_get_option(ctx,
							     NET_OPT_LOCAL_PORT_RANGE,
							     optval, optlen);
				if (ret < 0) {
					errno  = -ret;
					return -1;
				}

				return 0;
			}

			break;
#if defined(CONFIG_NET_IPV4)
		case ZSOCK_IP_MULTICAST_LOOP:
			ret = net_context_get_option(ctx,
						     NET_OPT_IPV4_MCAST_LOOP,
						     optval, optlen);
			if (ret < 0) {
				errno  = -ret;
				return -1;
			}

			return 0;
#endif
		}

		break;

	case NET_IPPROTO_IPV6:
		switch (optname) {
		case ZSOCK_IPV6_MTU:
			if (IS_ENABLED(CONFIG_NET_IPV6)) {
				ret = net_context_get_option(ctx, NET_OPT_MTU,
							     optval, optlen);
				if (ret < 0) {
					errno  = -ret;
					return -1;
				}

				return 0;
			}

			break;

		case ZSOCK_IPV6_DONTFRAG:
			if (IS_ENABLED(CONFIG_NET_IPV6)) {
				ret = net_context_get_option(ctx,
							     NET_OPT_DONT_FRAGMENT,
							     optval, optlen);
				if (ret < 0) {
					errno  = -ret;
					return -1;
				}

				return 0;
			}

			break;

		case ZSOCK_IPV6_V6ONLY:
			if (IS_ENABLED(CONFIG_NET_IPV4_MAPPING_TO_IPV6)) {
				ret = net_context_get_option(ctx,
							     NET_OPT_IPV6_V6ONLY,
							     optval,
							     optlen);
				if (ret < 0) {
					errno  = -ret;
					return -1;
				}

				return 0;
			}

			break;

		case ZSOCK_IPV6_ADDR_PREFERENCES:
			if (IS_ENABLED(CONFIG_NET_IPV6)) {
				ret = net_context_get_option(ctx,
							     NET_OPT_ADDR_PREFERENCES,
							     optval,
							     optlen);
				if (ret < 0) {
					errno  = -ret;
					return -1;
				}

				return 0;
			}

			break;

		case ZSOCK_IPV6_TCLASS:
			if (IS_ENABLED(CONFIG_NET_CONTEXT_DSCP_ECN)) {
				ret = net_context_get_option(ctx,
							     NET_OPT_DSCP_ECN,
							     optval,
							     optlen);
				if (ret < 0) {
					errno  = -ret;
					return -1;
				}

				return 0;
			}

			break;

		case ZSOCK_IPV6_UNICAST_HOPS:
			ret = net_context_get_option(ctx,
						     NET_OPT_UNICAST_HOP_LIMIT,
						     optval, optlen);
			if (ret < 0) {
				errno  = -ret;
				return -1;
			}

			return 0;

		case ZSOCK_IPV6_MULTICAST_IF:
			if (IS_ENABLED(CONFIG_NET_IPV6)) {
				if (net_context_get_family(ctx) != NET_AF_INET6) {
					errno = EAFNOSUPPORT;
					return -1;
				}

				ret = net_context_get_option(ctx,
							     NET_OPT_MCAST_IFINDEX,
							     optval, optlen);
				if (ret < 0) {
					errno  = -ret;
					return -1;
				}

				return 0;
			}

			break;

		case ZSOCK_IPV6_MULTICAST_HOPS:
			ret = net_context_get_option(ctx,
						     NET_OPT_MCAST_HOP_LIMIT,
						     optval, optlen);
			if (ret < 0) {
				errno  = -ret;
				return -1;
			}

			return 0;

		case ZSOCK_IPV6_MULTICAST_LOOP:
			ret = net_context_get_option(ctx,
						     NET_OPT_IPV6_MCAST_LOOP,
						     optval, optlen);
			if (ret < 0) {
				errno = -ret;
				return -1;
			}

			return 0;

		}

		break;
	}

	errno = ENOPROTOOPT;
	return -1;
}

static int ipv4_multicast_group(struct net_context *ctx, const void *optval,
				net_socklen_t optlen, bool do_join)
{
	const struct net_in_addr *multiaddr;
	const struct net_in_addr *if_addr;
	struct net_if *iface = NULL;
	int ifindex = 0;
	int ret;

	if (optval == NULL || (optlen != sizeof(struct net_ip_mreqn) &&
			       optlen != sizeof(struct net_ip_mreq))) {
		errno = EINVAL;
		return -1;
	}

	if (optlen == sizeof(struct net_ip_mreqn)) {
		const struct net_ip_mreqn *mreqn = (const struct net_ip_mreqn *)optval;

		multiaddr = &mreqn->imr_multiaddr;
		if_addr = &mreqn->imr_address;
		ifindex = mreqn->imr_ifindex;
	} else {
		const struct net_ip_mreq *mreq = (const struct net_ip_mreq *)optval;

		multiaddr = &mreq->imr_multiaddr;
		if_addr = &mreq->imr_interface;
	}

	if (multiaddr->s_addr == NET_INADDR_ANY) {
		errno = EINVAL;
		return -1;
	}

	if (ifindex != 0) {
		iface = net_if_get_by_index(ifindex);
	} else if (if_addr->s_addr != NET_INADDR_ANY) {
		ifindex = net_if_ipv4_addr_lookup_by_index(if_addr);
		iface = net_if_get_by_index(ifindex);
	}

	if (iface == NULL && do_join &&
	    (ifindex != 0 || if_addr->s_addr != NET_INADDR_ANY)) {
		errno = ENODEV;
		return -1;
	}

	if (iface == NULL) {
		/* Check if ctx has already an interface and if not,
		 * then select the default interface.
		 */
		if (ctx->iface <= 0) {
			iface = net_if_get_default();
		} else {
			iface = net_if_get_by_index(ctx->iface);
		}

		if (iface == NULL) {
			errno = EINVAL;
			return -1;
		}
	}

	if (do_join) {
		ret = net_ipv4_igmp_join(iface, multiaddr, NULL);
	} else {
		ret = net_ipv4_igmp_leave(iface, multiaddr);
	}

	if (ret == -ENETDOWN) {
		/* If the interface is down, we can still return success as the
		 * join will be performed when the interface comes up.
		 */
		return 0;
	}

	if (ret < 0) {
		errno  = -ret;
		return -1;
	}

	return 0;
}

static int ipv6_multicast_group(struct net_context *ctx, const void *optval,
				net_socklen_t optlen, bool do_join)
{
	struct net_ipv6_mreq *mreq;
	struct net_if *iface;
	int ret;

	if (optval == NULL || optlen != sizeof(struct net_ipv6_mreq)) {
		errno = EINVAL;
		return -1;
	}

	mreq = (struct net_ipv6_mreq *)optval;

	if (memcmp(&mreq->ipv6mr_multiaddr,
		   net_ipv6_unspecified_address(),
		   sizeof(mreq->ipv6mr_multiaddr)) == 0) {
		errno = EINVAL;
		return -1;
	}

	iface = net_if_get_by_index(mreq->ipv6mr_ifindex);
	if (iface == NULL) {
		/* Check if ctx has already an interface and if not,
		 * then select the default interface.
		 */
		if (ctx->iface <= 0) {
			iface = net_if_get_default();
		} else {
			iface = net_if_get_by_index(ctx->iface);
		}

		if (iface == NULL) {
			errno = ENOENT;
			return -1;
		}
	}

	if (do_join) {
		ret = net_ipv6_mld_join(iface, &mreq->ipv6mr_multiaddr);
	} else {
		ret = net_ipv6_mld_leave(iface, &mreq->ipv6mr_multiaddr);
	}

	if (ret == -ENETDOWN) {
		/* If the interface is down, we can still return success as the
		 * join will be performed when the interface comes up.
		 */
		return 0;
	}

	if (ret < 0) {
		errno  = -ret;
		return -1;
	}

	return 0;
}

int zsock_setsockopt_ctx(struct net_context *ctx, int level, int optname,
			 const void *optval, net_socklen_t optlen)
{
	int ret;

	switch (level) {
	case ZSOCK_SOL_SOCKET:
		switch (optname) {
		case ZSOCK_SO_RCVBUF:
			if (IS_ENABLED(CONFIG_NET_CONTEXT_RCVBUF)) {
				ret = net_context_set_option(ctx,
							     NET_OPT_RCVBUF,
							     optval, optlen);
				if (ret < 0) {
					errno = -ret;
					return -1;
				}

				return 0;
			}

			break;

		case ZSOCK_SO_SNDBUF:
			if (IS_ENABLED(CONFIG_NET_CONTEXT_SNDBUF)) {
				ret = net_context_set_option(ctx,
							     NET_OPT_SNDBUF,
							     optval, optlen);
				if (ret < 0) {
					errno = -ret;
					return -1;
				}

				return 0;
			}

			break;

		case ZSOCK_SO_REUSEADDR:
			if (IS_ENABLED(CONFIG_NET_CONTEXT_REUSEADDR)) {
				ret = net_context_set_option(ctx,
							     NET_OPT_REUSEADDR,
							     optval, optlen);
				if (ret < 0) {
					errno = -ret;
					return -1;
				}

				return 0;
			}

			break;

		case ZSOCK_SO_BROADCAST:
			ret = net_context_set_option(ctx, NET_OPT_BROADCAST,
						     optval, optlen);
			if (ret < 0) {
				errno = -ret;
				return -1;
			}

			return 0;

		case ZSOCK_SO_REUSEPORT:
			if (IS_ENABLED(CONFIG_NET_CONTEXT_REUSEPORT)) {
				ret = net_context_set_option(ctx,
							     NET_OPT_REUSEPORT,
							     optval, optlen);
				if (ret < 0) {
					errno = -ret;
					return -1;
				}

				return 0;
			}

			break;

		case ZSOCK_SO_PRIORITY:
			if (IS_ENABLED(CONFIG_NET_CONTEXT_PRIORITY)) {
				ret = net_context_set_option(ctx,
							     NET_OPT_PRIORITY,
							     optval, optlen);
				if (ret < 0) {
					errno = -ret;
					return -1;
				}

				return 0;
			}

			break;

		case ZSOCK_SO_RCVTIMEO:
			if (IS_ENABLED(CONFIG_NET_CONTEXT_RCVTIMEO)) {
				const struct zsock_timeval *tv = optval;
				k_timeout_t timeout;

				if (optlen != sizeof(struct zsock_timeval)) {
					errno = EINVAL;
					return -1;
				}

				if (tv->tv_sec == 0 && tv->tv_usec == 0) {
					timeout = K_FOREVER;
				} else {
					timeout = K_USEC(tv->tv_sec * 1000000ULL
							 + tv->tv_usec);
				}

				ret = net_context_set_option(ctx,
							     NET_OPT_RCVTIMEO,
							     &timeout,
							     sizeof(timeout));

				if (ret < 0) {
					errno = -ret;
					return -1;
				}

				return 0;
			}

			break;

		case ZSOCK_SO_SNDTIMEO:
			if (IS_ENABLED(CONFIG_NET_CONTEXT_SNDTIMEO)) {
				const struct zsock_timeval *tv = optval;
				k_timeout_t timeout;

				if (optlen != sizeof(struct zsock_timeval)) {
					errno = EINVAL;
					return -1;
				}

				if (tv->tv_sec == 0 && tv->tv_usec == 0) {
					timeout = K_FOREVER;
				} else {
					timeout = K_USEC(tv->tv_sec * 1000000ULL
							 + tv->tv_usec);
				}

				ret = net_context_set_option(ctx,
							     NET_OPT_SNDTIMEO,
							     &timeout,
							     sizeof(timeout));
				if (ret < 0) {
					errno = -ret;
					return -1;
				}

				return 0;
			}

			break;

		case ZSOCK_SO_TXTIME:
			if (IS_ENABLED(CONFIG_NET_CONTEXT_TXTIME)) {
				ret = net_context_set_option(ctx,
							     NET_OPT_TXTIME,
							     optval, optlen);
				if (ret < 0) {
					errno = -ret;
					return -1;
				}

				return 0;
			}

			break;

		case ZSOCK_SO_ZEROCOPY:
			if (IS_ENABLED(CONFIG_NET_SOCKETS_ZEROCOPY)) {
				ret = zsock_errqueue_set_zerocopy(ctx, optval, optlen);
				if (ret < 0) {
					errno = -ret;
					return -1;
				}

				return 0;
			}

			break;

		case ZSOCK_SO_SOCKS5:
			if (IS_ENABLED(CONFIG_SOCKS)) {
				ret = net_context_set_option(ctx,
							     NET_OPT_SOCKS5,
							     optval, optlen);
				if (ret < 0) {
					errno = -ret;
					return -1;
				}

				net_context_set_proxy_enabled(ctx, true);

				return 0;
			}

			break;

		case ZSOCK_SO_BINDTODEVICE: {
			struct net_if *iface;
			const struct net_ifreq *ifreq = optval;

			if (net_context_get_family(ctx) != NET_AF_INET &&
			    net_context_get_family(ctx) != NET_AF_INET6) {
				errno = EAFNOSUPPORT;
				return -1;
			}

			/* optlen equal to 0 or empty interface name should
			 * remove the binding.
			 */
			if ((optlen == 0) || (ifreq != NULL &&
					      strlen(ifreq->ifr_name) == 0)) {
				ctx->flags &= ~NET_CONTEXT_BOUND_TO_IFACE;
				return 0;
			}

			if ((ifreq == NULL) || (optlen != sizeof(*ifreq))) {
				errno = EINVAL;
				return -1;
			}

			if (IS_ENABLED(CONFIG_NET_INTERFACE_NAME)) {
				ret = net_if_get_by_name(ifreq->ifr_name);
				if (ret < 0) {
					errno = -ret;
					return -1;
				}

				iface = net_if_get_by_index(ret);
				if (iface == NULL) {
					errno = ENODEV;
					return -1;
				}
			} else {
				const struct device *dev;

				dev = device_get_binding(ifreq->ifr_name);
				if (dev == NULL) {
					errno = ENODEV;
					return -1;
				}

				iface = net_if_lookup_by_dev(dev);
				if (iface == NULL) {
					errno = ENODEV;
					return -1;
				}
			}

			net_context_bind_iface(ctx, iface);

			return 0;
		}

		case ZSOCK_SO_LINGER:
			if (IS_ENABLED(CONFIG_NET_CONTEXT_LINGER)) {
				ret = net_context_set_option(ctx,
							     NET_OPT_LINGER,
							     optval, optlen);
				if (ret < 0) {
					errno = -ret;
					return -1;
				}

				return 0;
			}

			/* Without linger support, accept the option for
			 * compatibility purposes only.
			 */
			return 0;

		case ZSOCK_SO_KEEPALIVE:
			if (IS_ENABLED(CONFIG_NET_TCP_KEEPALIVE) &&
			    net_context_get_proto(ctx) == NET_IPPROTO_TCP) {
				ret = net_tcp_set_option(ctx,
							 TCP_OPT_KEEPALIVE,
							 optval, optlen);
				if (ret < 0) {
					errno = -ret;
					return -1;
				}

				return 0;
			}

			break;

		case ZSOCK_SO_TIMESTAMPING:
			if (IS_ENABLED(CONFIG_NET_CONTEXT_TIMESTAMPING)) {
				ret = net_context_set_option(ctx,
							     NET_OPT_TIMESTAMPING,
							     optval, optlen);

				if (ret < 0) {
					errno = -ret;
					return -1;
				}

				return 0;
			}

			break;
		}

		break;

#if defined(CONFIG_NET_UDP_OPTIONS) || defined(CONFIG_NET_UDP_GSO)
	case NET_IPPROTO_UDP:
		if (net_context_get_proto(ctx) != NET_IPPROTO_UDP) {
			break;
		}

		switch (optname) {
#if defined(CONFIG_NET_UDP_GSO)
		case ZSOCK_UDP_SEGMENT:
			ret = net_context_set_option(ctx, NET_OPT_UDP_SEGMENT, optval, optlen);
			if (ret < 0) {
				errno = -ret;
				return -1;
			}

			return 0;
#endif /* CONFIG_NET_UDP_GSO */
#if defined(CONFIG_NET_UDP_OPTIONS)
		case ZSOCK_UDP_OPT:
		case ZSOCK_UDP_OPT_OCS:
		case ZSOCK_UDP_OPT_APC:
		case ZSOCK_UDP_OPT_FRAG:
		case ZSOCK_UDP_OPT_MDS:
		case ZSOCK_UDP_OPT_MRDS:
		case ZSOCK_UDP_OPT_REQ:
		case ZSOCK_UDP_OPT_RES:
		case ZSOCK_UDP_OPT_TIME:
		case ZSOCK_UDP_OPT_AUTH:
		case ZSOCK_UDP_OPT_EXP:
		case ZSOCK_UDP_OPT_UCMP:
		case ZSOCK_UDP_OPT_UENC:
		case ZSOCK_UDP_OPT_UEXP:
#if defined(CONFIG_NET_UDP_OPTIONS_DPLPMTUD)
		case ZSOCK_UDP_OPT_DPLPMTUD:
		case ZSOCK_UDP_OPT_DPLPMTUD_APP_RESPOND:
#endif /* CONFIG_NET_UDP_OPTIONS_DPLPMTUD */
			ret = net_context_set_option(ctx, udp_opt_to_net_opt(optname),
						     optval, optlen);
			if (ret < 0) {
				errno = -ret;
				return -1;
			}

			return 0;
#endif /* CONFIG_NET_UDP_OPTIONS */
		}

		break;
#endif /* CONFIG_NET_UDP_OPTIONS || CONFIG_NET_UDP_GSO */

	case NET_IPPROTO_TCP:
		switch (optname) {
		case ZSOCK_TCP_NODELAY:
			ret = net_tcp_set_option(ctx,
						 TCP_OPT_NODELAY, optval, optlen);
			if (ret < 0) {
				errno = -ret;
				return -1;
			}

			return 0;

		case ZSOCK_TCP_QUICKACK:
			ret = net_tcp_set_option(ctx, TCP_OPT_QUICKACK, optval, optlen);
			if (ret < 0) {
				errno = -ret;
				return -1;
			}

			return 0;

		case ZSOCK_TCP_KEEPIDLE:
			__fallthrough;
		case ZSOCK_TCP_KEEPINTVL:
			__fallthrough;
		case ZSOCK_TCP_KEEPCNT:
			if (IS_ENABLED(CONFIG_NET_TCP_KEEPALIVE)) {
				ret = net_tcp_set_option(ctx,
							 get_tcp_option(optname),
							 optval, optlen);
				if (ret < 0) {
					errno = -ret;
					return -1;
				}

				return 0;
			}

			break;
		}
		break;

	case NET_IPPROTO_IP:
		switch (optname) {
		case ZSOCK_IP_TOS:
			if (IS_ENABLED(CONFIG_NET_CONTEXT_DSCP_ECN)) {
				ret = net_context_set_option(ctx,
							     NET_OPT_DSCP_ECN,
							     optval,
							     optlen);
				if (ret < 0) {
					errno  = -ret;
					return -1;
				}

				return 0;
			}

			break;

		case ZSOCK_IP_PKTINFO:
			if (IS_ENABLED(CONFIG_NET_IPV4) &&
			    IS_ENABLED(CONFIG_NET_CONTEXT_RECV_PKTINFO)) {
				ret = net_context_set_option(ctx,
							     NET_OPT_RECV_PKTINFO,
							     optval,
							     optlen);
				if (ret < 0) {
					errno  = -ret;
					return -1;
				}

				return 0;
			}

			break;

		case ZSOCK_IP_RECVTTL:
			if (IS_ENABLED(CONFIG_NET_IPV4) &&
			    IS_ENABLED(CONFIG_NET_CONTEXT_RECV_HOPLIMIT)) {
				ret = net_context_set_option(ctx,
							     NET_OPT_RECV_HOPLIMIT,
							     optval,
							     optlen);
				if (ret < 0) {
					errno = -ret;
					return -1;
				}

				return 0;
			}

			break;

		case ZSOCK_IP_MULTICAST_IF:
			if (IS_ENABLED(CONFIG_NET_IPV4)) {
				return ipv4_multicast_if(ctx, optval, optlen, false);
			}

			break;

		case ZSOCK_IP_MULTICAST_TTL:
			ret = net_context_set_option(ctx, NET_OPT_MCAST_TTL,
						     optval, optlen);
			if (ret < 0) {
				errno  = -ret;
				return -1;
			}

			return 0;

		case ZSOCK_IP_TTL:
			ret = net_context_set_option(ctx, NET_OPT_TTL,
						     optval, optlen);
			if (ret < 0) {
				errno  = -ret;
				return -1;
			}

			return 0;

		case ZSOCK_IP_DONTFRAG:
			if (IS_ENABLED(CONFIG_NET_IPV4)) {
				ret = net_context_set_option(ctx,
							     NET_OPT_DONT_FRAGMENT,
							     optval, optlen);
				if (ret < 0) {
					errno  = -ret;
					return -1;
				}

				return 0;
			}

			break;

		case ZSOCK_IP_ADD_MEMBERSHIP:
			if (IS_ENABLED(CONFIG_NET_IPV4)) {
				return ipv4_multicast_group(ctx, optval,
							    optlen, true);
			}

			break;

		case ZSOCK_IP_DROP_MEMBERSHIP:
			if (IS_ENABLED(CONFIG_NET_IPV4)) {
				return ipv4_multicast_group(ctx, optval,
							    optlen, false);
			}

			break;

		case ZSOCK_IP_LOCAL_PORT_RANGE:
			if (IS_ENABLED(CONFIG_NET_CONTEXT_CLAMP_PORT_RANGE)) {
				ret = net_context_set_option(ctx,
							     NET_OPT_LOCAL_PORT_RANGE,
							     optval, optlen);
				if (ret < 0) {
					errno  = -ret;
					return -1;
				}

				return 0;
			}

			break;
#if defined(CONFIG_NET_IPV4)
		case ZSOCK_IP_MULTICAST_LOOP:
			ret = net_context_set_option(ctx,
						     NET_OPT_IPV4_MCAST_LOOP,
						     optval, optlen);
			if (ret < 0) {
				errno  = -ret;
				return -1;
			}

			return 0;
#endif
		}

		break;

	case NET_IPPROTO_IPV6:
		switch (optname) {
		case ZSOCK_IPV6_MTU:
			if (IS_ENABLED(CONFIG_NET_IPV6)) {
				ret = net_context_set_option(ctx, NET_OPT_MTU,
							     optval, optlen);
				if (ret < 0) {
					errno  = -ret;
					return -1;
				}

				return 0;
			}

			break;

		case ZSOCK_IPV6_DONTFRAG:
			if (IS_ENABLED(CONFIG_NET_IPV6)) {
				ret = net_context_set_option(ctx,
							     NET_OPT_DONT_FRAGMENT,
							     optval, optlen);
				if (ret < 0) {
					errno  = -ret;
					return -1;
				}

				return 0;
			}

			break;

		case ZSOCK_IPV6_V6ONLY:
			if (IS_ENABLED(CONFIG_NET_IPV4_MAPPING_TO_IPV6)) {
				ret = net_context_set_option(ctx,
							     NET_OPT_IPV6_V6ONLY,
							     optval,
							     optlen);
				if (ret < 0) {
					errno  = -ret;
					return -1;
				}
			}

			return 0;

		case ZSOCK_IPV6_RECVPKTINFO:
			if (IS_ENABLED(CONFIG_NET_IPV6) &&
			    IS_ENABLED(CONFIG_NET_CONTEXT_RECV_PKTINFO)) {
				ret = net_context_set_option(ctx,
							     NET_OPT_RECV_PKTINFO,
							     optval,
							     optlen);
				if (ret < 0) {
					errno  = -ret;
					return -1;
				}

				return 0;
			}

			break;

		case ZSOCK_IPV6_RECVHOPLIMIT:
			if (IS_ENABLED(CONFIG_NET_IPV6) &&
			    IS_ENABLED(CONFIG_NET_CONTEXT_RECV_HOPLIMIT)) {
				ret = net_context_set_option(ctx,
							     NET_OPT_RECV_HOPLIMIT,
							     optval,
							     optlen);
				if (ret < 0) {
					errno  = -ret;
					return -1;
				}

				return 0;
			}

			break;

		case ZSOCK_IPV6_ADDR_PREFERENCES:
			if (IS_ENABLED(CONFIG_NET_IPV6)) {
				ret = net_context_set_option(ctx,
							     NET_OPT_ADDR_PREFERENCES,
							     optval,
							     optlen);
				if (ret < 0) {
					errno  = -ret;
					return -1;
				}

				return 0;
			}

			break;

		case ZSOCK_IPV6_TCLASS:
			if (IS_ENABLED(CONFIG_NET_CONTEXT_DSCP_ECN)) {
				ret = net_context_set_option(ctx,
							     NET_OPT_DSCP_ECN,
							     optval,
							     optlen);
				if (ret < 0) {
					errno  = -ret;
					return -1;
				}

				return 0;
			}

			break;

		case ZSOCK_IPV6_UNICAST_HOPS:
			ret = net_context_set_option(ctx,
						     NET_OPT_UNICAST_HOP_LIMIT,
						     optval, optlen);
			if (ret < 0) {
				errno  = -ret;
				return -1;
			}

			return 0;

		case ZSOCK_IPV6_MULTICAST_IF:
			ret = net_context_set_option(ctx,
						     NET_OPT_MCAST_IFINDEX,
						     optval, optlen);
			if (ret < 0) {
				errno  = -ret;
				return -1;
			}

			return 0;

		case ZSOCK_IPV6_MULTICAST_HOPS:
			ret = net_context_set_option(ctx,
						     NET_OPT_MCAST_HOP_LIMIT,
						     optval, optlen);
			if (ret < 0) {
				errno  = -ret;
				return -1;
			}

			return 0;

		case ZSOCK_IPV6_ADD_MEMBERSHIP:
			if (IS_ENABLED(CONFIG_NET_IPV6)) {
				return ipv6_multicast_group(ctx, optval,
							    optlen, true);
			}

			break;

		case ZSOCK_IPV6_DROP_MEMBERSHIP:
			if (IS_ENABLED(CONFIG_NET_IPV6)) {
				return ipv6_multicast_group(ctx, optval,
							    optlen, false);
			}

			break;

		case ZSOCK_IPV6_MULTICAST_LOOP:
			ret = net_context_set_option(ctx,
						     NET_OPT_IPV6_MCAST_LOOP,
						     optval, optlen);
			if (ret < 0) {
				errno = -ret;
				return -1;
			}

			return 0;
		}

		break;
	}

	errno = ENOPROTOOPT;
	return -1;
}

int zsock_getpeername_ctx(struct net_context *ctx, struct net_sockaddr *addr,
			  net_socklen_t *addrlen)
{
	net_socklen_t newlen = 0;

	if (net_context_get_type(ctx) == NET_SOCK_RAW) {
		errno = EOPNOTSUPP;
		return -1;
	}

	if (addr == NULL || addrlen == NULL) {
		errno = EINVAL;
		return -1;
	}

	if (!(ctx->flags & NET_CONTEXT_REMOTE_ADDR_SET)) {
		errno = ENOTCONN;
		return -1;
	}

	if (net_context_get_type(ctx) == NET_SOCK_STREAM &&
	    net_context_get_state(ctx) != NET_CONTEXT_CONNECTED) {
		errno = ENOTCONN;
		return -1;
	}

	if (IS_ENABLED(CONFIG_NET_IPV4) && ctx->remote.sa_family == NET_AF_INET) {
		struct net_sockaddr_in addr4 = { 0 };

		addr4.sin_family = NET_AF_INET;
		addr4.sin_port = net_sin(&ctx->remote)->sin_port;
		memcpy(&addr4.sin_addr, &net_sin(&ctx->remote)->sin_addr,
		       sizeof(struct net_in_addr));
		newlen = sizeof(struct net_sockaddr_in);

		memcpy(addr, &addr4, MIN(*addrlen, newlen));
	} else if (IS_ENABLED(CONFIG_NET_IPV6) &&
		   ctx->remote.sa_family == NET_AF_INET6) {
		struct net_sockaddr_in6 addr6 = { 0 };

		addr6.sin6_family = NET_AF_INET6;
		addr6.sin6_port = net_sin6(&ctx->remote)->sin6_port;
		memcpy(&addr6.sin6_addr, &net_sin6(&ctx->remote)->sin6_addr,
		       sizeof(struct net_in6_addr));
		addr6.sin6_scope_id = net_sin6(&ctx->remote)->sin6_scope_id;
		newlen = sizeof(struct net_sockaddr_in6);

		memcpy(addr, &addr6, MIN(*addrlen, newlen));
	} else {
		errno = EINVAL;
		return -1;
	}

	*addrlen = newlen;

	return 0;
}

int zsock_getsockname_ctx(struct net_context *ctx, struct net_sockaddr *addr,
			  net_socklen_t *addrlen)
{
	net_socklen_t newlen = 0;
	int ret;

	if (IS_ENABLED(CONFIG_NET_IPV4) && ctx->local.sa_family == NET_AF_INET) {
		struct net_sockaddr_in addr4 = { 0 };

		if (!net_context_is_local_addr_set(ctx)) {
			errno = EINVAL;
			return -1;
		}

		newlen = sizeof(struct net_sockaddr_in);

		ret = net_context_get_local_addr(ctx,
						 (struct net_sockaddr *)&addr4,
						 &newlen);
		if (ret < 0) {
			errno = -ret;
			return -1;
		}

		memcpy(addr, &addr4, MIN(*addrlen, newlen));

	} else if (IS_ENABLED(CONFIG_NET_IPV6) && ctx->local.sa_family == NET_AF_INET6) {
		struct net_sockaddr_in6 addr6 = { 0 };

		if (!net_context_is_local_addr_set(ctx)) {
			errno = EINVAL;
			return -1;
		}

		newlen = sizeof(struct net_sockaddr_in6);

		ret = net_context_get_local_addr(ctx,
						 (struct net_sockaddr *)&addr6,
						 &newlen);
		if (ret < 0) {
			errno = -ret;
			return -1;
		}

		memcpy(addr, &addr6, MIN(*addrlen, newlen));
	} else {
		errno = EINVAL;
		return -1;
	}

	*addrlen = newlen;

	return 0;
}

static ssize_t sock_read_vmeth(void *obj, void *buffer, size_t count)
{
	return zsock_recvfrom_ctx(obj, buffer, count, 0, NULL, 0);
}

static ssize_t sock_write_vmeth(void *obj, const void *buffer, size_t count)
{
	return zsock_sendto_ctx(obj, buffer, count, 0, NULL, 0);
}

static void zsock_ctx_set_lock(struct net_context *ctx, struct k_mutex *lock)
{
	/* Not while a receive callback works on the queue without this lock */
	(void)k_mutex_lock(&zsock_no_fd_lock, K_FOREVER);
	ctx->cond.lock = lock;
	(void)k_mutex_unlock(&zsock_no_fd_lock);
}

static int sock_ioctl_vmeth(void *obj, unsigned int request, va_list args)
{
	switch (request) {

	/* In Zephyr, fcntl() is just an alias of ioctl(). */
	case ZVFS_F_GETFL:
		if (sock_is_nonblock(obj)) {
			return ZVFS_O_NONBLOCK;
		}

		return 0;

	case ZVFS_F_SETFL: {
		int flags;

		flags = va_arg(args, int);

		if (flags & ZVFS_O_NONBLOCK) {
			sock_set_flag(obj, SOCK_NONBLOCK, SOCK_NONBLOCK);
		} else {
			sock_set_flag(obj, SOCK_NONBLOCK, 0);
		}

		return 0;
	}

	case ZFD_IOCTL_SET_LOCK: {
		struct k_mutex *lock;

		lock = va_arg(args, struct k_mutex *);

		zsock_ctx_set_lock(obj, lock);
		return 0;
	}

	case ZFD_IOCTL_FIONBIO:
		sock_set_flag(obj, SOCK_NONBLOCK, SOCK_NONBLOCK);
		return 0;

	case ZFD_IOCTL_FIONREAD: {
		int *avail = va_arg(args, int *);

		*avail = zsock_fionread_ctx(obj);
		return 0;
	}

	case ZFD_IOCTL_FIONWRITE: {
		int *avail = va_arg(args, int *);
		int outq_bytes = zsock_fionwrite_ctx(obj);

		if (outq_bytes < 0) {
			errno = -outq_bytes;
			return -1;
		}

		*avail = outq_bytes;
		return 0;
	}

	default:
		errno = EOPNOTSUPP;
		return -1;
	}
}

static int sock_shutdown_vmeth(void *obj, int how)
{
	return zsock_shutdown_ctx(obj, how);
}

static int sock_bind_vmeth(void *obj, const struct net_sockaddr *addr,
			   net_socklen_t addrlen)
{
	return zsock_bind_ctx(obj, addr, addrlen);
}

static int sock_connect_vmeth(void *obj, const struct net_sockaddr *addr,
			      net_socklen_t addrlen)
{
	return zsock_connect_ctx(obj, addr, addrlen);
}

static int sock_listen_vmeth(void *obj, int backlog)
{
	return zsock_listen_ctx(obj, backlog);
}

static int sock_accept_vmeth(void *obj, struct net_sockaddr *addr,
			     net_socklen_t *addrlen)
{
	return zsock_accept_ctx(obj, addr, addrlen);
}

static ssize_t sock_sendto_vmeth(void *obj, const void *buf, size_t len,
				 int flags, const struct net_sockaddr *dest_addr,
				 net_socklen_t addrlen)
{
	return zsock_sendto_ctx(obj, buf, len, flags, dest_addr, addrlen);
}

static ssize_t sock_sendmsg_vmeth(void *obj, const struct net_msghdr *msg,
				  int flags)
{
	return zsock_sendmsg_ctx(obj, msg, flags);
}

static ssize_t sock_recvmsg_vmeth(void *obj, struct net_msghdr *msg, int flags)
{
	return zsock_recvmsg_ctx(obj, msg, flags);
}

static ssize_t sock_recvfrom_vmeth(void *obj, void *buf, size_t max_len,
				   int flags, struct net_sockaddr *src_addr,
				   net_socklen_t *addrlen)
{
	return zsock_recvfrom_ctx(obj, buf, max_len, flags,
				  src_addr, addrlen);
}

static int sock_getsockopt_vmeth(void *obj, int level, int optname,
				 void *optval, net_socklen_t *optlen)
{
	return zsock_getsockopt_ctx(obj, level, optname, optval, optlen);
}

static int sock_setsockopt_vmeth(void *obj, int level, int optname,
				 const void *optval, net_socklen_t optlen)
{
	return zsock_setsockopt_ctx(obj, level, optname, optval, optlen);
}

static int sock_close2_vmeth(void *obj, int fd)
{
	return zsock_close_ctx(obj, fd);
}
static int sock_getpeername_vmeth(void *obj, struct net_sockaddr *addr,
				  net_socklen_t *addrlen)
{
	return zsock_getpeername_ctx(obj, addr, addrlen);
}

static int sock_getsockname_vmeth(void *obj, struct net_sockaddr *addr,
				  net_socklen_t *addrlen)
{
	return zsock_getsockname_ctx(obj, addr, addrlen);
}

const struct socket_op_vtable sock_fd_op_vtable = {
	.fd_vtable = {
		.read = sock_read_vmeth,
		.write = sock_write_vmeth,
		.close2 = sock_close2_vmeth,
		.ioctl = sock_ioctl_vmeth,
		.poll_prepare = sock_poll_prepare_vmeth,
		.poll_update = sock_poll_update_vmeth,
	},
	.shutdown = sock_shutdown_vmeth,
	.bind = sock_bind_vmeth,
	.connect = sock_connect_vmeth,
	.listen = sock_listen_vmeth,
	.accept = sock_accept_vmeth,
	.sendto = sock_sendto_vmeth,
	.sendmsg = sock_sendmsg_vmeth,
	.recvmsg = sock_recvmsg_vmeth,
	.recvfrom = sock_recvfrom_vmeth,
	.getsockopt = sock_getsockopt_vmeth,
	.setsockopt = sock_setsockopt_vmeth,
	.getpeername = sock_getpeername_vmeth,
	.getsockname = sock_getsockname_vmeth,
};

static bool inet_is_supported(int family, int type, int proto)
{
	if (family != NET_AF_INET && family != NET_AF_INET6) {
		return false;
	}

	return true;
}

NET_SOCKET_REGISTER(af_inet46, NET_SOCKET_DEFAULT_PRIO, NET_AF_UNSPEC,
		    inet_is_supported, zsock_socket_internal);
