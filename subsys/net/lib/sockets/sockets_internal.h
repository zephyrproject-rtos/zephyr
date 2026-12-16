/*
 * Copyright (c) 2017 Linaro Limited
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef _SOCKETS_INTERNAL_H_
#define _SOCKETS_INTERNAL_H_

#include <errno.h>
#include <zephyr/sys/fdtable.h>
#include <zephyr/net/net_context.h>
#include <zephyr/net/socket.h>

#define SOCK_EOF 1
#define SOCK_NONBLOCK 2
#define SOCK_ERROR 4
#define SOCK_ERROR_WAKE 8

/* Must stay different from the TLS_POLL_TAG_* values in sockets_tls.c */
#define ZSOCK_POLL_TAG_ERROR 4

int zsock_close_ctx(struct net_context *ctx, int sock);
int zsock_poll_internal(struct zsock_pollfd *fds, int nfds, k_timeout_t timeout);

int zsock_wait_data(struct net_context *ctx, k_timeout_t *timeout);

#if defined(CONFIG_NET_NATIVE)
/* Native IP sockets all share this vtable; used to tell them apart from
 * offloaded sockets by the vtable installed on an fd.
 */
extern const struct socket_op_vtable sock_fd_op_vtable;
#endif

extern struct k_spinlock zsock_flag_lock;

static inline void sock_set_flag_locked(struct net_context *ctx, uintptr_t mask,
					uintptr_t flag)
{
	uintptr_t val = POINTER_TO_UINT(ctx->socket_data);

	val = (val & ~mask) | flag;
	(ctx)->socket_data = UINT_TO_POINTER(val);
}

static inline void sock_set_flag(struct net_context *ctx, uintptr_t mask,
				 uintptr_t flag)
{
	k_spinlock_key_t key = k_spin_lock(&zsock_flag_lock);

	sock_set_flag_locked(ctx, mask, flag);
	k_spin_unlock(&zsock_flag_lock, key);
}

static inline uintptr_t sock_get_flag(struct net_context *ctx, uintptr_t mask)
{
	return POINTER_TO_UINT(ctx->socket_data) & mask;
}

void net_socket_update_tc_rx_time(struct net_pkt *pkt, uint32_t end_tick);

#if defined(CONFIG_NET_SOCKETS_SOCKOPT_TLS)
bool net_socket_is_tls(void *obj);
#else
static inline bool net_socket_is_tls(void *obj)
{
	ARG_UNUSED(obj);

	return false;
}
#endif

/* Offloaded sockets bind their local port in the offload engine, outside the
 * net_context list. socket_offload.c tracks those bindings; the socket layer
 * records one here after every successful bind() so net_socket_port_in_use()
 * covers native and offloaded sockets alike.
 */
#if defined(CONFIG_NET_SOCKETS_OFFLOAD_PORT_TRACKING)
void net_socket_offloaded_port_bind(int fd, const struct net_sockaddr *addr);
void net_socket_offloaded_port_untrack(int fd);
#else
static inline void net_socket_offloaded_port_bind(int fd, const struct net_sockaddr *addr)
{
	ARG_UNUSED(fd);
	ARG_UNUSED(addr);
}

static inline void net_socket_offloaded_port_untrack(int fd)
{
	ARG_UNUSED(fd);
}
#endif /* CONFIG_NET_SOCKETS_OFFLOAD_PORT_TRACKING */

static inline bool sock_is_eof(struct net_context *ctx)
{
	return sock_get_flag(ctx, SOCK_EOF) != 0U;
}

#define sock_set_eof(ctx) sock_set_flag(ctx, SOCK_EOF, SOCK_EOF)

static inline bool sock_is_nonblock(struct net_context *ctx)
{
	return sock_get_flag(ctx, SOCK_NONBLOCK) != 0U;
}

static inline bool sock_is_error(struct net_context *ctx)
{
	return sock_get_flag(ctx, SOCK_ERROR) != 0U;
}

/* Record a pending socket error (positive errno) and flag the context.
 * The value is stored in a dedicated net_context field rather than being
 * stashed in user_data, which the stack also uses to carry the parent
 * context pointer for accept callbacks.
 */
static inline void sock_set_error(struct net_context *ctx, int err)
{
	k_spinlock_key_t key = k_spin_lock(&zsock_flag_lock);

	ctx->sock_error = err;
	sock_set_flag_locked(ctx, SOCK_ERROR, SOCK_ERROR);
	k_spin_unlock(&zsock_flag_lock, key);
}

/* Retrieve the pending socket error (positive errno) previously recorded
 * by sock_set_error(). Only meaningful while sock_is_error() is true.
 */
static inline int sock_get_error(struct net_context *ctx)
{
	return ctx->sock_error;
}

static inline int sock_take_error(struct net_context *ctx)
{
	k_spinlock_key_t key = k_spin_lock(&zsock_flag_lock);
	int err = 0;

	if (sock_get_flag(ctx, SOCK_ERROR) != 0U) {
		err = ctx->sock_error;
	}

	ctx->sock_error = 0;
	sock_set_flag_locked(ctx, SOCK_ERROR, 0);
	k_spin_unlock(&zsock_flag_lock, key);

	return err;
}

size_t msghdr_non_empty_iov_count(const struct net_msghdr *msg);

#if defined(CONFIG_NET_SOCKETS_OBJ_CORE)
int sock_obj_core_alloc(int sock, struct net_socket_register *reg,
			int family, int type, int proto);
int sock_obj_core_alloc_find(int sock, int new_sock, int type);
int sock_obj_core_dealloc(int sock);
void sock_obj_core_update_send_stats(int sock, int bytes);
void sock_obj_core_update_recv_stats(int sock, int bytes);
#else
static inline int sock_obj_core_alloc(int sock,
				      struct net_socket_register *reg,
				      int family, int type, int proto)
{
	ARG_UNUSED(sock);
	ARG_UNUSED(reg);
	ARG_UNUSED(family);
	ARG_UNUSED(type);
	ARG_UNUSED(proto);

	return -ENOTSUP;
}

static inline int sock_obj_core_alloc_find(int sock, int new_sock, int type)
{
	ARG_UNUSED(sock);
	ARG_UNUSED(new_sock);
	ARG_UNUSED(type);

	return -ENOTSUP;
}

static inline int sock_obj_core_dealloc(int sock)
{
	ARG_UNUSED(sock);

	return -ENOTSUP;
}

static inline void sock_obj_core_update_send_stats(int sock, int bytes)
{
	ARG_UNUSED(sock);
	ARG_UNUSED(bytes);
}

static inline void sock_obj_core_update_recv_stats(int sock, int bytes)
{
	ARG_UNUSED(sock);
	ARG_UNUSED(bytes);
}
#endif /* CONFIG_NET_SOCKETS_OBJ_CORE */

#if defined(CONFIG_NET_SOCKETS_OFFLOAD_DISPATCHER)
/* If the socket is not dispatched yet, leave the error queue out of the socket
 * it is dispatched to. Returns false if it is not a dispatcher socket.
 */
bool sock_dispatch_exclude_errqueue(void *obj, const struct fd_op_vtable *vtable);
#else
static inline bool sock_dispatch_exclude_errqueue(void *obj, const struct fd_op_vtable *vtable)
{
	ARG_UNUSED(obj);
	ARG_UNUSED(vtable);

	return false;
}
#endif /* CONFIG_NET_SOCKETS_OFFLOAD_DISPATCHER */

/* Number of bytes in the data buffers of msg */
static inline size_t zsock_msg_data_len(const struct net_msghdr *msg)
{
	size_t len = 0U;

	if (msg == NULL || msg->msg_iov == NULL) {
		return 0U;
	}

	for (size_t i = 0; i < msg->msg_iovlen; i++) {
		len += msg->msg_iov[i].iov_len;
	}

	return len;
}

/* Set by the system call verifiers on a MSG_ZEROCOPY send from user mode,
 * whose data is always copied.
 */
#define ZSOCK_MSG_ZEROCOPY_USER BIT(30)

/* A notification on the error queue of a socket: the zero-copy sends with the
 * ids from lo to hi, both included, are complete. copied is set when their
 * data was copied after all. Until then, it tracks one send in progress.
 */
struct zsock_zc_notif {
	sys_snode_t node;
	uint32_t lo;
	uint32_t hi;
	bool copied;
#if defined(CONFIG_NET_SOCKETS_ZEROCOPY)
	/* The send in progress, which holds a reference to ctx */
	struct net_zc_send send;
	struct net_context *ctx;
	bool failed;
#endif
};

#if defined(CONFIG_NET_SOCKETS_ZEROCOPY)
void zsock_errqueue_init(struct net_context *ctx);
void zsock_errqueue_inherit(struct net_context *child, struct net_context *parent);
void zsock_errqueue_exclude(int sock);
void zsock_errqueue_flush(struct net_context *ctx);
int zsock_errqueue_set_zerocopy(struct net_context *ctx, const void *optval, net_socklen_t optlen);
int zsock_errqueue_get_zerocopy(struct net_context *ctx, void *optval, net_socklen_t *optlen);
ssize_t zsock_errqueue_recv(struct net_context *ctx, struct net_msghdr *msg);
int zsock_errqueue_poll_prepare(struct net_context *ctx, struct k_poll_event **pev,
				struct k_poll_event *pev_end);
struct k_poll_event *zsock_errqueue_poll_event(struct net_context *ctx, struct k_poll_event **pev);
int zsock_errqueue_poll_update(struct net_context *ctx, struct zsock_pollfd *pfd,
			       struct k_poll_event *ev);

/* A free notification, or NULL when all are in use */
struct zsock_zc_notif *zsock_zc_notif_alloc(void);
void zsock_zc_notif_free(struct zsock_zc_notif *notif);

/* Queue a notification on the socket, which takes it over. The caller makes
 * sure the context is not released meanwhile.
 */
void zsock_errqueue_put(struct net_context *ctx, struct zsock_zc_notif *notif);

/* Start a send of len bytes with the given flags. It is a zero-copy send when
 * the flags and the socket ask for one, and *notif then tracks it. Returns
 * -ENOBUFS when no notification is free.
 */
int zsock_zc_send_begin(struct net_context *ctx, int flags, size_t len,
			struct zsock_zc_notif **notif);

/* End a send started with zsock_zc_send_begin(), which returned ret */
void zsock_zc_send_end(struct net_context *ctx, struct zsock_zc_notif *notif, ssize_t ret);
#else
static inline void zsock_errqueue_init(struct net_context *ctx)
{
	ARG_UNUSED(ctx);
}

static inline void zsock_errqueue_inherit(struct net_context *child, struct net_context *parent)
{
	ARG_UNUSED(child);
	ARG_UNUSED(parent);
}

static inline void zsock_errqueue_exclude(int sock)
{
	ARG_UNUSED(sock);
}

static inline void zsock_errqueue_flush(struct net_context *ctx)
{
	ARG_UNUSED(ctx);
}

static inline int zsock_errqueue_set_zerocopy(struct net_context *ctx, const void *optval,
					      net_socklen_t optlen)
{
	ARG_UNUSED(ctx);
	ARG_UNUSED(optval);
	ARG_UNUSED(optlen);

	return -ENOPROTOOPT;
}

static inline int zsock_errqueue_get_zerocopy(struct net_context *ctx, void *optval,
					      net_socklen_t *optlen)
{
	ARG_UNUSED(ctx);
	ARG_UNUSED(optval);
	ARG_UNUSED(optlen);

	return -ENOPROTOOPT;
}

/* Nothing is ever queued */
static inline ssize_t zsock_errqueue_recv(struct net_context *ctx, struct net_msghdr *msg)
{
	ARG_UNUSED(ctx);
	ARG_UNUSED(msg);

	errno = EAGAIN;

	return -1;
}

static inline int zsock_errqueue_poll_prepare(struct net_context *ctx, struct k_poll_event **pev,
					      struct k_poll_event *pev_end)
{
	ARG_UNUSED(ctx);
	ARG_UNUSED(pev);
	ARG_UNUSED(pev_end);

	return 0;
}

static inline struct k_poll_event *zsock_errqueue_poll_event(struct net_context *ctx,
							     struct k_poll_event **pev)
{
	ARG_UNUSED(ctx);
	ARG_UNUSED(pev);

	return NULL;
}

static inline int zsock_errqueue_poll_update(struct net_context *ctx, struct zsock_pollfd *pfd,
					     struct k_poll_event *ev)
{
	ARG_UNUSED(ctx);
	ARG_UNUSED(pfd);
	ARG_UNUSED(ev);

	return 0;
}

static inline int zsock_zc_send_begin(struct net_context *ctx, int flags, size_t len,
				      struct zsock_zc_notif **notif)
{
	ARG_UNUSED(ctx);
	ARG_UNUSED(flags);
	ARG_UNUSED(len);

	*notif = NULL;

	return 0;
}

static inline void zsock_zc_send_end(struct net_context *ctx, struct zsock_zc_notif *notif,
				     ssize_t ret)
{
	ARG_UNUSED(ctx);
	ARG_UNUSED(notif);
	ARG_UNUSED(ret);
}
#endif /* CONFIG_NET_SOCKETS_ZEROCOPY */

#endif /* _SOCKETS_INTERNAL_H_ */
