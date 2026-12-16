/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

/* Error queue of TCP, UDP and packet sockets, which reports completed
 * zero-copy sends as Linux does: recvmsg() with ZSOCK_MSG_ERRQUEUE returns
 * one notification as ancillary data, and poll() reports ZSOCK_POLLERR while
 * one is queued.
 */

#include <zephyr/logging/log.h>
LOG_MODULE_DECLARE(net_sock, CONFIG_NET_SOCKETS_LOG_LEVEL);

#include <string.h>
#include <zephyr/kernel.h>
#include <zephyr/net/net_context.h>
#include <zephyr/net/socket.h>
#include <zephyr/sys/fdtable.h>
#include <zephyr/sys/slist.h>

#include "sockets_internal.h"
#include "../../ip/net_private.h"

K_MEM_SLAB_DEFINE_STATIC(zc_notif_slab, sizeof(struct zsock_zc_notif),
			 CONFIG_NET_SOCKETS_ZEROCOPY_NOTIF_COUNT,
			 __alignof__(struct zsock_zc_notif));

/* Guards the error queues of all sockets. Notifications may be queued from
 * any context.
 */
static struct k_spinlock errqueue_lock;

static bool errqueue_supported(struct net_context *ctx)
{
	net_sa_family_t family = net_context_get_family(ctx);
	enum net_sock_type type = net_context_get_type(ctx);
	uint16_t proto = net_context_get_proto(ctx);

	if (ctx->errqueue.excluded) {
		return false;
	}

	if (family == NET_AF_INET || family == NET_AF_INET6) {
		return (type == NET_SOCK_STREAM && proto == NET_IPPROTO_TCP) ||
		       (type == NET_SOCK_DGRAM && proto == NET_IPPROTO_UDP);
	}

	return IS_ENABLED(CONFIG_NET_SOCKETS_PACKET) && family == NET_AF_PACKET;
}

static bool errqueue_pending(struct net_context *ctx)
{
	k_spinlock_key_t key = k_spin_lock(&errqueue_lock);
	bool pending = !sys_slist_is_empty(&ctx->errqueue.queue);

	k_spin_unlock(&errqueue_lock, key);

	return pending;
}

void zsock_errqueue_init(struct net_context *ctx)
{
	sys_slist_init(&ctx->errqueue.queue);
	k_poll_signal_init(&ctx->errqueue.wake);
	ctx->errqueue.zerocopy = false;
	ctx->errqueue.excluded = false;
	ctx->errqueue.closed = false;
	ctx->errqueue.next_id = 0U;
	ctx->errqueue.send = NULL;
}

/* A connection returned by accept() takes the options of its listener */
void zsock_errqueue_inherit(struct net_context *child, struct net_context *parent)
{
	child->errqueue.zerocopy = parent->errqueue.zerocopy;
	child->errqueue.excluded = parent->errqueue.excluded;
}

/* The TLS socket layer polls its underlying socket for exactly one event, and
 * it has no error queue of its own, so the underlying socket goes without.
 * Called before the socket is visible to the application.
 */
void zsock_errqueue_exclude(int sock)
{
	const struct fd_op_vtable *vtable = NULL;
	struct net_context *ctx;
	void *obj;

	obj = zvfs_get_fd_obj_and_vtable(sock, &vtable, NULL);
	if (obj == NULL || sock_dispatch_exclude_errqueue(obj, vtable) ||
	    vtable != (const struct fd_op_vtable *)&sock_fd_op_vtable) {
		return;
	}

	ctx = obj;
	ctx->errqueue.excluded = true;
}

void zsock_errqueue_flush(struct net_context *ctx)
{
	struct zsock_zc_notif *notif;
	struct zsock_zc_notif *next;
	k_spinlock_key_t key;
	sys_slist_t queue;

	key = k_spin_lock(&errqueue_lock);
	queue = ctx->errqueue.queue;
	sys_slist_init(&ctx->errqueue.queue);
	ctx->errqueue.zerocopy = false;
	ctx->errqueue.closed = true;
	k_spin_unlock(&errqueue_lock, key);

	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&queue, notif, next, node) {
		zsock_zc_notif_free(notif);
	}
}

int zsock_errqueue_set_zerocopy(struct net_context *ctx, const void *optval, net_socklen_t optlen)
{
	int val;

	if (optval == NULL || optlen < sizeof(int)) {
		return -EINVAL;
	}

	if (!errqueue_supported(ctx)) {
		return -EOPNOTSUPP;
	}

	val = *(const int *)optval;
	if (val != 0 && val != 1) {
		return -EINVAL;
	}

	ctx->errqueue.zerocopy = (val == 1);

	return 0;
}

int zsock_errqueue_get_zerocopy(struct net_context *ctx, void *optval, net_socklen_t *optlen)
{
	if (optval == NULL || optlen == NULL || *optlen < sizeof(int)) {
		return -EINVAL;
	}

	*(int *)optval = ctx->errqueue.zerocopy ? 1 : 0;
	*optlen = sizeof(int);

	return 0;
}

/* Return the notification as the only ancillary message, in the layout of
 * Linux: the extended error, followed by a zero address for IPv4 and IPv6.
 * A message that does not fit is dropped and ZSOCK_MSG_CTRUNC set.
 */
static void errqueue_msg_fill(struct net_context *ctx, struct net_msghdr *msg,
			      const struct zsock_zc_notif *notif)
{
	struct {
		struct net_sock_extended_err ee;
		union {
			struct net_sockaddr_in v4;
			struct net_sockaddr_in6 v6;
		} offender;
	} data = {0};
	net_sa_family_t family = net_context_get_family(ctx);
	struct net_cmsghdr *cmsg;
	size_t len = sizeof(data.ee);
	int level;
	int type;

	data.ee.ee_origin = ZSOCK_SO_EE_ORIGIN_ZEROCOPY;
	data.ee.ee_code = notif->copied ? ZSOCK_SO_EE_CODE_ZEROCOPY_COPIED : 0U;
	data.ee.ee_info = notif->lo;
	data.ee.ee_data = notif->hi;

	if (family == NET_AF_INET) {
		level = NET_IPPROTO_IP;
		type = ZSOCK_IP_RECVERR;
		len += sizeof(data.offender.v4);
	} else if (family == NET_AF_INET6) {
		level = NET_IPPROTO_IPV6;
		type = ZSOCK_IPV6_RECVERR;
		len += sizeof(data.offender.v6);
	} else {
		level = ZSOCK_SOL_PACKET;
		type = ZSOCK_PACKET_TX_TIMESTAMP;
	}

	msg->msg_flags = ZSOCK_MSG_ERRQUEUE;
	msg->msg_namelen = 0;

	if (msg->msg_control == NULL || msg->msg_controllen < NET_CMSG_LEN(len)) {
		msg->msg_flags |= ZSOCK_MSG_CTRUNC;
		msg->msg_controllen = 0;
		return;
	}

	cmsg = NET_CMSG_FIRSTHDR(msg);
	cmsg->cmsg_len = NET_CMSG_LEN(len);
	cmsg->cmsg_level = level;
	cmsg->cmsg_type = type;
	memcpy(NET_CMSG_DATA(cmsg), &data, len);

	msg->msg_controllen = MIN(NET_CMSG_SPACE(len), msg->msg_controllen);
}

ssize_t zsock_errqueue_recv(struct net_context *ctx, struct net_msghdr *msg)
{
	struct zsock_zc_notif *notif;
	k_spinlock_key_t key;
	sys_snode_t *node;

	key = k_spin_lock(&errqueue_lock);

	node = sys_slist_get(&ctx->errqueue.queue);
	if (node != NULL && sys_slist_is_empty(&ctx->errqueue.queue)) {
		k_poll_signal_reset(&ctx->errqueue.wake);
	}

	k_spin_unlock(&errqueue_lock, key);

	if (node == NULL) {
		errno = EAGAIN;
		return -1;
	}

	notif = CONTAINER_OF(node, struct zsock_zc_notif, node);

	if (msg != NULL) {
		errqueue_msg_fill(ctx, msg, notif);
	}

	zsock_zc_notif_free(notif);

	return 0;
}

/* Wait for the error queue first, so that zsock_errqueue_poll_event() finds
 * the event at the same place. Whether a socket has the event never changes.
 */
int zsock_errqueue_poll_prepare(struct net_context *ctx, struct k_poll_event **pev,
				struct k_poll_event *pev_end)
{
	if (!errqueue_supported(ctx)) {
		return 0;
	}

	if (*pev == pev_end) {
		return -ENOMEM;
	}

	k_poll_event_init(*pev, K_POLL_TYPE_SIGNAL, K_POLL_MODE_NOTIFY_ONLY, &ctx->errqueue.wake);
	(*pev)++;

	if (errqueue_pending(ctx)) {
		return -EALREADY;
	}

	return 0;
}

struct k_poll_event *zsock_errqueue_poll_event(struct net_context *ctx, struct k_poll_event **pev)
{
	struct k_poll_event *ev;

	if (!errqueue_supported(ctx)) {
		return NULL;
	}

	ev = *pev;
	(*pev)++;

	return ev;
}

/* Called after the other events of the socket are checked */
int zsock_errqueue_poll_update(struct net_context *ctx, struct zsock_pollfd *pfd,
			       struct k_poll_event *ev)
{
	bool stale = false;
	k_spinlock_key_t key;
	bool pending;

	if (ev == NULL) {
		return 0;
	}

	key = k_spin_lock(&errqueue_lock);

	pending = !sys_slist_is_empty(&ctx->errqueue.queue);
	if (!pending && ev->state != K_POLL_STATE_NOT_READY) {
		/* Raised for a notification that was read before poll() got
		 * here, so wait again.
		 */
		k_poll_signal_reset(&ctx->errqueue.wake);
		ev->state = K_POLL_STATE_NOT_READY;
		stale = true;
	}

	k_spin_unlock(&errqueue_lock, key);

	if (pending) {
		pfd->revents |= ZSOCK_POLLERR;
	} else if (stale && pfd->revents == 0) {
		return -EAGAIN;
	}

	return 0;
}

struct zsock_zc_notif *zsock_zc_notif_alloc(void)
{
	void *mem;

	if (k_mem_slab_alloc(&zc_notif_slab, &mem, K_NO_WAIT) != 0) {
		return NULL;
	}

	(void)memset(mem, 0, sizeof(struct zsock_zc_notif));

	return mem;
}

void zsock_zc_notif_free(struct zsock_zc_notif *notif)
{
	k_mem_slab_free(&zc_notif_slab, notif);
}

/* Linux merges a notification into the one at the tail of the queue when its
 * ids follow on, as long as the range stays below 2^32 ids. Notifications
 * that differ in whether the data was copied are kept apart here, so that
 * the application learns about every copy.
 */
static bool zc_notif_extend(struct zsock_zc_notif *tail, const struct zsock_zc_notif *notif)
{
	uint64_t len;

	if (notif->lo != tail->hi + 1U || notif->copied != tail->copied) {
		return false;
	}

	len = (uint64_t)(tail->hi - tail->lo) + 1U + (uint64_t)(notif->hi - notif->lo) + 1U;
	if (len >= BIT64(32)) {
		return false;
	}

	tail->hi = notif->hi;

	return true;
}

void zsock_errqueue_put(struct net_context *ctx, struct zsock_zc_notif *notif)
{
	struct zsock_zc_notif *tail;
	bool queued = false;
	k_spinlock_key_t key;
	sys_snode_t *node;

	__ASSERT_NO_MSG(errqueue_supported(ctx));

	key = k_spin_lock(&errqueue_lock);

	if (!ctx->errqueue.closed) {
		node = sys_slist_peek_tail(&ctx->errqueue.queue);
		tail = (node != NULL) ? CONTAINER_OF(node, struct zsock_zc_notif, node) : NULL;

		if (tail == NULL || !zc_notif_extend(tail, notif)) {
			sys_slist_append(&ctx->errqueue.queue, &notif->node);
			queued = true;
		}
	}

	k_spin_unlock(&errqueue_lock, key);

	if (!queued) {
		/* Merged into the tail, or the socket is closed */
		zsock_zc_notif_free(notif);
		return;
	}

	(void)k_poll_signal_raise(&ctx->errqueue.wake, 0);
}

/* All buffers of the send are gone. Runs in the networking work queue. */
static void zc_send_done(struct net_zc_send *send)
{
	struct zsock_zc_notif *notif = CONTAINER_OF(send, struct zsock_zc_notif, send);
	struct net_context *ctx = notif->ctx;

	if (notif->failed) {
		/* A failed send has no id and is not reported */
		zsock_zc_notif_free(notif);
	} else {
		notif->copied = net_zc_send_is_copied(send);
		zsock_errqueue_put(ctx, notif);
	}

	(void)net_context_unref(ctx);
}

int zsock_zc_send_begin(struct net_context *ctx, int flags, size_t len,
			struct zsock_zc_notif **notif)
{
	struct zsock_zc_notif *zc;

	*notif = NULL;

	/* As on Linux, the flag does nothing without the option, and a send
	 * of nothing is not counted.
	 */
	if ((flags & ZSOCK_MSG_ZEROCOPY) == 0 || !ctx->errqueue.zerocopy || len == 0U) {
		return 0;
	}

	zc = zsock_zc_notif_alloc();
	if (zc == NULL) {
		return -ENOBUFS;
	}

	net_zc_send_init(&zc->send, zc_send_done);

	/* The data of a user mode caller may change or go away */
	if ((flags & ZSOCK_MSG_ZEROCOPY_USER) != 0) {
		net_zc_send_set_copied(&zc->send);
	}

	/* Notifications are queued on the context after the socket is gone */
	(void)net_context_ref(ctx);
	zc->ctx = ctx;

	/* Calls on a socket are serialised, so no other send uses this */
	ctx->errqueue.send = &zc->send;
	*notif = zc;

	return 0;
}

void zsock_zc_send_end(struct net_context *ctx, struct zsock_zc_notif *notif, ssize_t ret)
{
	if (notif == NULL) {
		return;
	}

	ctx->errqueue.send = NULL;

	/* One id per call that succeeded, however often it was retried */
	if (ret < 0) {
		notif->failed = true;
	} else {
		notif->lo = ctx->errqueue.next_id;
		notif->hi = notif->lo;
		ctx->errqueue.next_id++;
	}

	/* The sender's reference, which may complete the send */
	net_zc_send_unref(&notif->send);
}
