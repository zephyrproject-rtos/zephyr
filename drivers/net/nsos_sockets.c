/**
 * Copyright (c) 2023-2024 Marcin Niestroj
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file
 *
 * Zephyr (top) side of NSOS (Native Simulator Offloaded Sockets).
 */

#undef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(nsos_sockets);

#include <soc.h>
#include <string.h>
#include <zephyr/net/conn_mgr_connectivity.h>
#include <zephyr/net/conn_mgr_connectivity_impl.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/net/net_ip.h>
#include <zephyr/net/offloaded_netdev.h>
#include <zephyr/net/socket_offload.h>
#include <zephyr/sys/fdtable.h>
#include <zephyr/sys/dlist.h>
#include <zephyr/spinlock.h>

#include "sockets_internal.h"
#include "nsos.h"
#include "nsi_errno.h"
#include "nsi_fcntl.h"
#include "nsos_netdb.h"
#include "nsos_socket.h"

#include "nsi_host_trampolines.h"

BUILD_ASSERT(K_HEAP_MEM_POOL_SIZE > 0);

#define NSOS_IRQ_FLAGS		(0)
#define NSOS_IRQ_PRIORITY	(2)

struct nsos_socket;

struct nsos_socket_poll {
	struct nsos_mid_pollfd mid;
	struct k_poll_signal signal;
	struct k_condvar *cond;
	struct nsos_socket *sock;

	sys_dnode_t node;
};

struct nsos_socket_wait {
	struct nsos_socket_poll poll;
	struct k_condvar cond;
};

struct nsos_socket {
	int fd;

	k_timeout_t recv_timeout;
	k_timeout_t send_timeout;

	struct nsos_socket_poll poll;
};

static sys_dlist_t nsos_polls = SYS_DLIST_STATIC_INIT(&nsos_polls);
static struct k_spinlock nsos_polls_lock;

static int nsos_socket_offload_init(const struct device *arg);

static DEVICE_API(offloaded_if, nsos_iface_offload_api);

NET_DEVICE_OFFLOAD_INIT(nsos_socket, "nsos_socket",
			nsos_socket_offload_init,
			NULL,
			NULL, NULL,
			0, &nsos_iface_offload_api, NET_ETH_MTU);

static int socket_family_to_nsos_mid(int family, int *family_mid)
{
	switch (family) {
	case NET_AF_UNSPEC:
		*family_mid = NSOS_MID_AF_UNSPEC;
		break;
	case NET_AF_INET:
		*family_mid = NSOS_MID_AF_INET;
		break;
	case NET_AF_INET6:
		*family_mid = NSOS_MID_AF_INET6;
		break;
	case NET_AF_UNIX:
		*family_mid = NSOS_MID_AF_UNIX;
		break;
	case NET_AF_PACKET:
		*family_mid = NSOS_MID_AF_PACKET;
		break;
	default:
		return -NSI_ERRNO_MID_EAFNOSUPPORT;
	}

	return 0;
}

static int socket_proto_to_nsos_mid(int proto, int *proto_mid)
{
	switch (proto) {
	case NET_IPPROTO_IP:
		*proto_mid = NSOS_MID_IPPROTO_IP;
		break;
	case NET_IPPROTO_ICMP:
		*proto_mid = NSOS_MID_IPPROTO_ICMP;
		break;
	case NET_IPPROTO_IGMP:
		*proto_mid = NSOS_MID_IPPROTO_IGMP;
		break;
	case NET_IPPROTO_IPIP:
		*proto_mid = NSOS_MID_IPPROTO_IPIP;
		break;
	case NET_IPPROTO_TCP:
		*proto_mid = NSOS_MID_IPPROTO_TCP;
		break;
	case NET_IPPROTO_UDP:
		*proto_mid = NSOS_MID_IPPROTO_UDP;
		break;
	case NET_IPPROTO_IPV6:
		*proto_mid = NSOS_MID_IPPROTO_IPV6;
		break;
	case NET_IPPROTO_ICMPV6:
		*proto_mid = NSOS_MID_IPPROTO_ICMPV6;
		break;
	case NET_IPPROTO_RAW:
		*proto_mid = NSOS_MID_IPPROTO_RAW;
		break;
	case net_htons(NET_IPPROTO_ETH_P_ALL):
		*proto_mid = NSOS_MID_IPPROTO_ETH_P_ALL;
		break;
	default:
		return -NSI_ERRNO_MID_EPROTONOSUPPORT;
	}

	return 0;
}

static int socket_type_to_nsos_mid(int type, int *type_mid)
{
	switch (type) {
	case NET_SOCK_STREAM:
		*type_mid = NSOS_MID_SOCK_STREAM;
		break;
	case NET_SOCK_DGRAM:
		*type_mid = NSOS_MID_SOCK_DGRAM;
		break;
	case NET_SOCK_RAW:
		*type_mid = NSOS_MID_SOCK_RAW;
		break;
	default:
		return -NSI_ERRNO_MID_ESOCKTNOSUPPORT;
	}

	return 0;
}

static int socket_flags_to_nsos_mid(int flags)
{
	int flags_mid = 0;

	nsos_socket_flag_convert(&flags, ZSOCK_MSG_PEEK,
				 &flags_mid, NSOS_MID_MSG_PEEK);
	nsos_socket_flag_convert(&flags, ZSOCK_MSG_TRUNC,
				 &flags_mid, NSOS_MID_MSG_TRUNC);
	nsos_socket_flag_convert(&flags, ZSOCK_MSG_DONTWAIT,
				 &flags_mid, NSOS_MID_MSG_DONTWAIT);
	nsos_socket_flag_convert(&flags, ZSOCK_MSG_WAITALL,
				 &flags_mid, NSOS_MID_MSG_WAITALL);

	if (flags != 0) {
		return -NSI_ERRNO_MID_EINVAL;
	}

	return flags_mid;
}

static const struct socket_op_vtable nsos_socket_fd_op_vtable;

static int nsos_socket_create(int family, int type, int proto)
{
	int fd;
	struct nsos_socket *sock;
	int family_mid;
	int type_mid;
	int proto_mid;
	int err;

	err = socket_family_to_nsos_mid(family, &family_mid);
	if (err) {
		errno = nsi_errno_from_mid(-err);
		return -1;
	}

	err = socket_type_to_nsos_mid(type, &type_mid);
	if (err) {
		errno = nsi_errno_from_mid(-err);
		return -1;
	}

	err = socket_proto_to_nsos_mid(proto, &proto_mid);
	if (err) {
		errno = nsi_errno_from_mid(-err);
		return -1;
	}

	fd = zvfs_reserve_fd();
	if (fd < 0) {
		return -1;
	}

	sock = nsi_host_calloc(1, sizeof(*sock));
	if (!sock) {
		errno = ENOMEM;
		goto free_fd;
	}

	sock->fd = fd;
	sock->recv_timeout = K_FOREVER;
	sock->send_timeout = K_FOREVER;

	sock->poll.mid.fd = nsos_adapt_socket(family_mid, type_mid, proto_mid);
	if (sock->poll.mid.fd < 0) {
		errno = nsi_errno_from_mid(-sock->poll.mid.fd);
		goto free_sock;
	}

	zvfs_finalize_typed_fd(fd, sock, &nsos_socket_fd_op_vtable.fd_vtable, ZVFS_MODE_IFSOCK);

	return fd;

free_sock:
	nsi_host_free(sock);

free_fd:
	zvfs_free_fd(fd);

	return -1;
}

static int nsos_adapt_get_zephyr_errno(void)
{
	return nsi_errno_from_mid(nsos_adapt_get_errno());
}

static ssize_t nsos_read(void *obj, void *buf, size_t sz)
{
	struct nsos_socket *sock = obj;
	int ret;

	ret = nsi_host_read(sock->poll.mid.fd, buf, sz);
	if (ret < 0) {
		errno = nsos_adapt_get_zephyr_errno();
	}

	return ret;
}

static ssize_t nsos_write(void *obj, const void *buf, size_t sz)
{
	struct nsos_socket *sock = obj;
	int ret;

	ret = nsi_host_write(sock->poll.mid.fd, buf, sz);
	if (ret < 0) {
		errno = nsos_adapt_get_zephyr_errno();
	}

	return ret;
}

static int nsos_close(void *obj)
{
	struct nsos_socket *sock = obj;
	struct nsos_socket_poll *poll, *next;
	k_spinlock_key_t key;
	int ret;

	/*
	 * Drop the pending polls before the host descriptor is closed: closing it
	 * removes it from epoll behind our back, the host can hand the same
	 * number to the next socket, and the socket memory is freed below.
	 */
	key = k_spin_lock(&nsos_polls_lock);

	SYS_DLIST_FOR_EACH_CONTAINER_SAFE(&nsos_polls, poll, next, node) {
		if (poll->sock != sock) {
			continue;
		}

		nsos_adapt_poll_remove(&poll->mid);
		sys_dlist_remove(&poll->node);

		if (poll != &sock->poll) {
			nsi_host_close(poll->mid.fd);
			poll->sock = NULL;
		}

		poll->mid.revents = ZSOCK_POLLHUP;
		poll->mid.cb(&poll->mid);
	}

	k_spin_unlock(&nsos_polls_lock, key);

	ret = nsi_host_close(sock->poll.mid.fd);
	if (ret < 0) {
		errno = nsos_adapt_get_zephyr_errno();
	}

	nsi_host_free(sock);

	return ret;
}

static void pollcb(struct nsos_mid_pollfd *mid)
{
	struct nsos_socket_poll *poll = CONTAINER_OF(mid, struct nsos_socket_poll, mid);

	if (poll->mid.cb == NULL) {
		return;
	}

	k_poll_signal_raise(&poll->signal, poll->mid.revents);

	if (poll->cond) {
		k_condvar_signal(poll->cond);
	}
}

static int nsos_poll_prepare(struct nsos_socket *sock, struct zsock_pollfd *pfd,
			     struct k_poll_event **pev, struct k_poll_event *pev_end,
			     struct nsos_socket_poll *poll)
{
	unsigned int signaled;
	k_spinlock_key_t key;
	int flags;

	poll->mid.events = pfd->events;
	poll->mid.revents = 0;
	poll->mid.cb = pollcb;
	poll->sock = sock;

	if (*pev == pev_end) {
		return -ENOMEM;
	}

	k_poll_signal_init(&poll->signal);
	k_poll_event_init(*pev, K_POLL_TYPE_SIGNAL, K_POLL_MODE_NOTIFY_ONLY, &poll->signal);
	key = k_spin_lock(&nsos_polls_lock);

	sys_dlist_append(&nsos_polls, &poll->node);

	nsos_adapt_poll_add(&poll->mid);

	k_spin_unlock(&nsos_polls_lock, key);

	/* Let other sockets use another k_poll_event */
	(*pev)++;

	signaled = 0;
	flags = 0;

	k_poll_signal_check(&poll->signal, &signaled, &flags);
	if (!signaled) {
		return 0;
	}

	/* Events are ready, don't wait */
	return -EALREADY;
}

static int nsos_poll_update(struct nsos_socket *sock, struct zsock_pollfd *pfd,
			    struct k_poll_event **pev, struct nsos_socket_poll *poll)
{
	unsigned int signaled;
	k_spinlock_key_t key;
	int flags;

	(*pev)++;

	signaled = 0;
	flags = 0;

	if (!sys_dnode_is_linked(&poll->node)) {
		nsos_adapt_poll_update(&poll->mid);
		pfd->revents = poll->mid.revents;
		return 0;
	}

	key = k_spin_lock(&nsos_polls_lock);

	poll->cond = NULL;
	poll->mid.cb = NULL;

	nsos_adapt_poll_remove(&poll->mid);
	sys_dlist_remove(&poll->node);

	k_spin_unlock(&nsos_polls_lock, key);

	k_poll_signal_check(&poll->signal, &signaled, &flags);
	if (!signaled) {
		nsos_adapt_poll_update(&poll->mid);
		pfd->revents = poll->mid.revents;
		return 0;
	}

	pfd->revents = flags;

	return 0;
}

static int nsos_poll_prepare_vmeth(void *obj, struct zvfs_pollfd *pfd,
				   struct k_poll_event **pev, struct k_poll_event *pev_end)
{
	struct nsos_socket *sock = obj;

	return nsos_poll_prepare(sock, pfd, pev, pev_end, &sock->poll);
}

static int nsos_poll_update_vmeth(void *obj, struct zvfs_pollfd *pfd, struct k_poll_event **pev)
{
	struct nsos_socket *sock = obj;

	return nsos_poll_update(sock, pfd, pev, &sock->poll);
}

static int nsos_ioctl(void *obj, unsigned int request, va_list args)
{
	struct nsos_socket *sock = obj;

	switch (request) {
	case ZVFS_F_GETFL: {
		int flags;

		flags = nsos_adapt_fcntl_getfl(sock->poll.mid.fd);

		return nsi_fcntl_from_mid(flags);
	}

	case ZVFS_F_SETFL: {
		int flags = va_arg(args, int);
		int flags_mid;
		int ret;

		flags_mid = nsi_fcntl_to_mid_strict(flags);
		if (flags_mid < 0) {
			return -nsi_errno_from_mid(-flags_mid);
		}

		ret = nsos_adapt_fcntl_setfl(sock->poll.mid.fd, flags_mid);

		return -nsi_errno_from_mid(-ret);
	}

	case ZFD_IOCTL_FIONREAD: {
		int *avail = va_arg(args, int *);
		int ret;

		ret = nsos_adapt_fionread(sock->poll.mid.fd, avail);

		return -nsi_errno_from_mid(-ret);
	}
	}

	return -EINVAL;
}

/* Only addresses with a scope narrower than global carry an interface index;
 * everything else must not carry one.
 */
static bool ipv6_addr_is_scoped(const uint8_t addr[16])
{
	/* fe80::/10 link-local unicast */
	if (addr[0] == 0xfe && (addr[1] & 0xc0) == 0x80) {
		return true;
	}

	/* ff01::/16 interface-local and ff02::/16 link-local multicast */
	if (addr[0] == 0xff && (addr[1] & 0x0f) <= 0x02) {
		return true;
	}

	return false;
}

static int nsos_host_ifindex(void);

/* net_if index of the single offloaded interface, captured at init. Used to
 * scope inbound IPv6 addresses back into the Zephyr namespace.
 */
static int nsos_zephyr_ifindex;

static int sockaddr_to_nsos_mid(const struct net_sockaddr *addr, net_socklen_t addrlen,
				struct nsos_mid_sockaddr **addr_mid, size_t *addrlen_mid)
{
	if (!addr || !addrlen) {
		*addr_mid = NULL;
		*addrlen_mid = 0;

		return 0;
	}

	switch (addr->sa_family) {
	case NET_AF_INET: {
		const struct net_sockaddr_in *addr_in =
			(const struct net_sockaddr_in *)addr;
		struct nsos_mid_sockaddr_in *addr_in_mid =
			(struct nsos_mid_sockaddr_in *)*addr_mid;

		if (addrlen < sizeof(*addr_in)) {
			return -NSI_ERRNO_MID_EINVAL;
		}

		addr_in_mid->sin_family = NSOS_MID_AF_INET;
		addr_in_mid->sin_port = addr_in->sin_port;
		addr_in_mid->sin_addr = addr_in->sin_addr.s_addr;

		*addrlen_mid = sizeof(*addr_in_mid);

		return 0;
	}
	case NET_AF_INET6: {
		const struct net_sockaddr_in6 *addr_in =
			(const struct net_sockaddr_in6 *)addr;
		struct nsos_mid_sockaddr_in6 *addr_in_mid =
			(struct nsos_mid_sockaddr_in6 *)*addr_mid;

		if (addrlen < sizeof(*addr_in)) {
			return -NSI_ERRNO_MID_EINVAL;
		}

		addr_in_mid->sin6_family = NSOS_MID_AF_INET6;
		addr_in_mid->sin6_port = addr_in->sin6_port;
		memcpy(addr_in_mid->sin6_addr, addr_in->sin6_addr.s6_addr,
		       sizeof(addr_in_mid->sin6_addr));
		/* A Zephyr net_if index means nothing to the host stack. The offloaded
		 * interface always represents the same host interface, so a scoped
		 * address can only ever refer to it.
		 */
		addr_in_mid->sin6_scope_id =
			ipv6_addr_is_scoped(addr_in_mid->sin6_addr) ? nsos_host_ifindex() : 0;

		*addrlen_mid = sizeof(*addr_in_mid);

		return 0;
	}
	case NET_AF_UNIX: {
		const struct net_sockaddr_un *addr_un =
			(const struct net_sockaddr_un *)addr;
		struct nsos_mid_sockaddr_un *addr_un_mid =
			(struct nsos_mid_sockaddr_un *)*addr_mid;

		if (addrlen < sizeof(*addr_un)) {
			return -NSI_ERRNO_MID_EINVAL;
		}

		addr_un_mid->sun_family = NSOS_MID_AF_UNIX;
		memcpy(addr_un_mid->sun_path, addr_un->sun_path,
		       sizeof(addr_un_mid->sun_path));

		*addrlen_mid = sizeof(*addr_un_mid);

		return 0;
	}
	case NET_AF_PACKET: {
		const struct net_sockaddr_ll *addr_ll =
			(const struct net_sockaddr_ll *)addr;
		struct nsos_mid_sockaddr_ll *addr_ll_mid =
			(struct nsos_mid_sockaddr_ll *)*addr_mid;

		if (addrlen < sizeof(*addr_ll)) {
			return -NSI_ERRNO_MID_EINVAL;
		}

		addr_ll_mid->sll_family = NSOS_MID_AF_PACKET;
		addr_ll_mid->sll_protocol = addr_ll->sll_protocol;
		addr_ll_mid->sll_ifindex = addr_ll->sll_ifindex;
		addr_ll_mid->sll_hatype = addr_ll->sll_hatype;
		addr_ll_mid->sll_pkttype = addr_ll->sll_pkttype;
		addr_ll_mid->sll_halen = addr_ll->sll_halen;
		memcpy(addr_ll_mid->sll_addr, addr_ll->sll_addr,
		       sizeof(addr_ll->sll_addr));

		*addrlen_mid = sizeof(*addr_ll_mid);

		return 0;
	}
	}

	return -NSI_ERRNO_MID_EINVAL;
}

static int sockaddr_from_nsos_mid(struct net_sockaddr *addr, net_socklen_t *addrlen,
				  const struct nsos_mid_sockaddr *addr_mid, size_t addrlen_mid)
{
	if (!addr || !addrlen) {
		return 0;
	}

	switch (addr_mid->sa_family) {
	case NSOS_MID_AF_INET: {
		const struct nsos_mid_sockaddr_in *addr_in_mid =
			(const struct nsos_mid_sockaddr_in *)addr_mid;
		struct net_sockaddr_in addr_in;

		addr_in.sin_family = NET_AF_INET;
		addr_in.sin_port = addr_in_mid->sin_port;
		addr_in.sin_addr.s_addr = addr_in_mid->sin_addr;

		memcpy(addr, &addr_in, MIN(*addrlen, sizeof(addr_in)));
		*addrlen = sizeof(addr_in);

		return 0;
	}
	case NSOS_MID_AF_INET6: {
		const struct nsos_mid_sockaddr_in6 *addr_in_mid =
			(const struct nsos_mid_sockaddr_in6 *)addr_mid;
		struct net_sockaddr_in6 addr_in;

		addr_in.sin6_family = NET_AF_INET6;
		addr_in.sin6_port = addr_in_mid->sin6_port;
		memcpy(addr_in.sin6_addr.s6_addr, addr_in_mid->sin6_addr,
		       sizeof(addr_in.sin6_addr.s6_addr));
		/* A host ifindex means nothing to the Zephyr stack so we map it to the
		 * Zephyr interface index.
		 */
		addr_in.sin6_scope_id =
			ipv6_addr_is_scoped(addr_in_mid->sin6_addr) ? nsos_zephyr_ifindex : 0;

		memcpy(addr, &addr_in, MIN(*addrlen, sizeof(addr_in)));
		*addrlen = sizeof(addr_in);

		return 0;
	}
	case NSOS_MID_AF_UNIX: {
		const struct nsos_mid_sockaddr_un *addr_un_mid =
			(const struct nsos_mid_sockaddr_un *)addr_mid;
		struct net_sockaddr_un addr_un;

		memset(&addr_un, 0, sizeof(addr_un));
		addr_un.sun_family = NET_AF_UNIX;
		memcpy(addr_un.sun_path, addr_un_mid->sun_path,
		       MIN(sizeof(addr_un.sun_path), sizeof(addr_un_mid->sun_path)));

		memcpy(addr, &addr_un, MIN(*addrlen, sizeof(addr_un)));
		*addrlen = sizeof(addr_un);

		return 0;
	}
	case NSOS_MID_AF_PACKET: {
		const struct nsos_mid_sockaddr_ll *addr_ll_mid =
			(const struct nsos_mid_sockaddr_ll *)addr_mid;
		struct net_sockaddr_ll addr_ll;

		addr_ll.sll_family = NET_AF_PACKET;
		addr_ll.sll_protocol = addr_ll_mid->sll_protocol;
		addr_ll.sll_ifindex = addr_ll_mid->sll_ifindex;
		addr_ll.sll_hatype = addr_ll_mid->sll_hatype;
		addr_ll.sll_pkttype = addr_ll_mid->sll_pkttype;
		addr_ll.sll_halen = addr_ll_mid->sll_halen;
		memcpy(addr_ll.sll_addr, addr_ll_mid->sll_addr, sizeof(addr_ll.sll_addr));

		memcpy(addr, &addr_ll, MIN(*addrlen, sizeof(addr_ll)));
		*addrlen = sizeof(addr_ll);

		return 0;
	}
	}

	return -NSI_ERRNO_MID_EINVAL;
}

static int nsos_wait_for_poll(struct nsos_socket *sock, int events,
			      k_timeout_t timeout)
{
	struct zsock_pollfd pfd = {
		.fd = sock->fd,
		.events = events,
	};
	struct k_poll_event poll_events[1];
	struct k_poll_event *pev = poll_events;
	struct k_poll_event *pev_end = poll_events + ARRAY_SIZE(poll_events);
	struct k_mutex *lock = NULL;
	struct nsos_socket_wait *wait;
	bool lock_acquired;
	int ret;

	lock_acquired = zvfs_get_obj_lock_and_cond(sock,
						   &nsos_socket_fd_op_vtable.fd_vtable,
						   &lock, NULL);
	__ASSERT(lock_acquired, "zvfs_get_obj_lock_and_cond() failed");
	__ASSERT_NO_MSG(lock != NULL);

	wait = nsi_host_calloc(1, sizeof(*wait));
	if (wait == NULL) {
		return -NSI_ERRNO_MID_ENOMEM;
	}

	k_condvar_init(&wait->cond);
	wait->poll.cond = &wait->cond;

	ret = nsos_adapt_dup(sock->poll.mid.fd);
	if (ret < 0) {
		nsi_host_free(wait);
		return ret;
	}

	wait->poll.mid.fd = ret;

	ret = nsos_poll_prepare(sock, &pfd, &pev, pev_end, &wait->poll);
	if (ret == -EALREADY) {
		ret = 0;
		goto poll_update;
	} else if (ret < 0) {
		goto close_dup;
	}

	ret = k_condvar_wait(&wait->cond, lock, timeout);
	if (wait->poll.sock == NULL) {
		ret = -EINTR;
		goto free_wait;
	}

	if (ret != 0 && ret != -EAGAIN && ret != -EINTR) {
		goto poll_update;
	}

	ret = 0;

poll_update:
	pev = poll_events;
	nsos_poll_update(sock, &pfd, &pev, &wait->poll);

close_dup:
	nsi_host_close(wait->poll.mid.fd);

free_wait:
	nsi_host_free(wait);

	if (ret < 0) {
		return -nsi_errno_to_mid(-ret);
	}

	return 0;
}

static int nsos_poll_if_blocking(struct nsos_socket *sock, int events,
				 k_timeout_t timeout, int flags)
{
	int sock_flags;
	bool non_blocking;

	if (flags & ZSOCK_MSG_DONTWAIT) {
		non_blocking = true;
	} else {
		sock_flags = nsos_adapt_fcntl_getfl(sock->poll.mid.fd);
		non_blocking = sock_flags & NSI_FCNTL_MID_O_NONBLOCK;
	}

	if (!non_blocking) {
		return nsos_wait_for_poll(sock, events, timeout);
	}

	return 0;
}

/* The single offloaded interface represents one host interface; resolve and
 * cache its host ifindex for pinning multicast egress, joins and IPv6 scope.
 * Resolved once for the process lifetime and accessed single-threaded at iface
 * enable and socket setup, so the unlocked static needs no protection.
 */
static int nsos_host_ifindex(void)
{
	static int cached; /* 0 unresolved, -1 resolved-none, >0 host ifindex */

	if (cached == 0) {
		int ret = nsos_adapt_host_ifindex(CONFIG_NET_NATIVE_OFFLOADED_SOCKETS_HOST_IF_NAME);

		if (ret > 0) {
			cached = ret;
		} else {
			cached = -1;
			LOG_WRN("Cannot resolve represented host interface \"%s\" (%d); host "
				"addresses "
				"are not mirrored and scoped IPv6 binds fall back to host route "
				"selection",
				CONFIG_NET_NATIVE_OFFLOADED_SOCKETS_HOST_IF_NAME, ret);
		}
	}

	return (cached > 0) ? cached : 0;
}

static int nsos_bind(void *obj, const struct net_sockaddr *addr, net_socklen_t addrlen)
{
	struct nsos_socket *sock = obj;
	struct nsos_mid_sockaddr_storage addr_storage_mid;
	struct nsos_mid_sockaddr *addr_mid = (struct nsos_mid_sockaddr *)&addr_storage_mid;
	size_t addrlen_mid;
	int ret;

	ret = sockaddr_to_nsos_mid(addr, addrlen, &addr_mid, &addrlen_mid);
	if (ret < 0) {
		goto return_ret;
	}

	ret = nsos_adapt_bind(sock->poll.mid.fd, addr_mid, addrlen_mid);

return_ret:
	if (ret < 0) {
		errno = nsi_errno_from_mid(-ret);
		return -1;
	}

	return ret;
}

static int nsos_connect_blocking(struct nsos_socket *sock,
				 struct nsos_mid_sockaddr *addr_mid,
				 size_t addrlen_mid,
				 int fcntl_flags)
{
	int clear_nonblock_ret;
	int ret; /* As a mid errno */

	ret = nsos_adapt_fcntl_setfl(sock->poll.mid.fd, fcntl_flags | NSI_FCNTL_MID_O_NONBLOCK);
	if (ret < 0) {
		return ret;
	}

	ret = nsos_adapt_connect(sock->poll.mid.fd, addr_mid, addrlen_mid);
	if (ret == -NSI_ERRNO_MID_EINPROGRESS) {
		int so_err;
		size_t so_err_len = sizeof(so_err);

		ret = nsos_wait_for_poll(sock, ZSOCK_POLLOUT, sock->send_timeout);
		if (ret == -NSI_ERRNO_MID_EINTR) {
			return ret;
		}

		if (ret < 0) {
			goto clear_nonblock;
		}

		ret = nsos_adapt_getsockopt(sock->poll.mid.fd, NSOS_MID_SOL_SOCKET,
					    NSOS_MID_SO_ERROR, &so_err, &so_err_len);
		if (ret < 0) {
			goto clear_nonblock;
		}

		ret = -so_err;
	}

clear_nonblock:
	clear_nonblock_ret = nsos_adapt_fcntl_setfl(sock->poll.mid.fd, fcntl_flags);
	if (clear_nonblock_ret < 0) {
		LOG_ERR("Failed to clear O_NONBLOCK: %d", clear_nonblock_ret);
	}

	return ret;
}

static int nsos_connect(void *obj, const struct net_sockaddr *addr, net_socklen_t addrlen)
{
	struct net_if *iface = NET_IF_GET(nsos_socket, 0);
	struct nsos_socket *sock = obj;
	struct nsos_mid_sockaddr_storage addr_storage_mid;
	struct nsos_mid_sockaddr *addr_mid = (struct nsos_mid_sockaddr *)&addr_storage_mid;
	size_t addrlen_mid;
	int flags;
	int ret;

	ret = sockaddr_to_nsos_mid(addr, addrlen, &addr_mid, &addrlen_mid);
	if (ret < 0) {
		goto return_ret;
	}

	flags = nsos_adapt_fcntl_getfl(sock->poll.mid.fd);

	if (flags & NSI_FCNTL_MID_O_NONBLOCK) {
		ret = nsos_adapt_connect(sock->poll.mid.fd, addr_mid, addrlen_mid);
	} else {
		ret = nsos_connect_blocking(sock, addr_mid, addrlen_mid, flags);
	}

return_ret:
	if (ret < 0) {
		errno = nsi_errno_from_mid(-ret);
		return -1;
	}
	conn_mgr_if_used(iface);

	return ret;
}

static int nsos_listen(void *obj, int backlog)
{
	struct nsos_socket *sock = obj;
	int ret;

	ret = nsos_adapt_listen(sock->poll.mid.fd, backlog);
	if (ret < 0) {
		errno = nsi_errno_from_mid(-ret);
		return -1;
	}

	return ret;
}

static int nsos_accept(void *obj, struct net_sockaddr *addr, net_socklen_t *addrlen)
{
	struct net_if *iface = NET_IF_GET(nsos_socket, 0);
	struct nsos_socket *accept_sock = obj;
	struct nsos_mid_sockaddr_storage addr_storage_mid;
	struct nsos_mid_sockaddr *addr_mid = (struct nsos_mid_sockaddr *)&addr_storage_mid;
	size_t addrlen_mid = sizeof(addr_storage_mid);
	int adapt_fd;
	int zephyr_fd;
	struct nsos_socket *conn_sock;
	int ret;

	ret = nsos_poll_if_blocking(accept_sock, ZSOCK_POLLIN,
				    accept_sock->recv_timeout, 0);
	if (ret < 0) {
		goto return_ret;
	}

	ret = nsos_adapt_accept(accept_sock->poll.mid.fd, addr_mid, &addrlen_mid);
	if (ret < 0) {
		goto return_ret;
	}

	adapt_fd = ret;

	ret = sockaddr_from_nsos_mid(addr, addrlen, addr_mid, addrlen_mid);
	if (ret < 0) {
		goto close_adapt_fd;
	}

	zephyr_fd = zvfs_reserve_fd();
	if (zephyr_fd < 0) {
		ret = -nsi_errno_to_mid(-zephyr_fd);
		goto close_adapt_fd;
	}

	conn_sock = nsi_host_calloc(1, sizeof(*conn_sock));
	if (!conn_sock) {
		ret = -NSI_ERRNO_MID_ENOMEM;
		goto free_zephyr_fd;
	}

	conn_sock->fd = zephyr_fd;
	conn_sock->poll.mid.fd = adapt_fd;
	conn_sock->recv_timeout = K_FOREVER;
	conn_sock->send_timeout = K_FOREVER;

	zvfs_finalize_typed_fd(zephyr_fd, conn_sock, &nsos_socket_fd_op_vtable.fd_vtable,
			       ZVFS_MODE_IFSOCK);
	conn_mgr_if_used(iface);

	return zephyr_fd;

free_zephyr_fd:
	zvfs_free_fd(zephyr_fd);

close_adapt_fd:
	nsi_host_close(adapt_fd);

return_ret:
	errno = nsi_errno_from_mid(-ret);
	return -1;
}

static ssize_t nsos_sendto(void *obj, const void *buf, size_t len, int flags,
			   const struct net_sockaddr *addr, net_socklen_t addrlen)
{
	struct net_if *iface = NET_IF_GET(nsos_socket, 0);
	struct nsos_socket *sock = obj;
	struct nsos_mid_sockaddr_storage addr_storage_mid;
	struct nsos_mid_sockaddr *addr_mid = (struct nsos_mid_sockaddr *)&addr_storage_mid;
	size_t addrlen_mid = sizeof(addr_storage_mid);
	int flags_mid;
	int ret;

	ret = socket_flags_to_nsos_mid(flags);
	if (ret < 0) {
		goto return_ret;
	}

	flags_mid = ret;

	ret = sockaddr_to_nsos_mid(addr, addrlen, &addr_mid, &addrlen_mid);
	if (ret < 0) {
		goto return_ret;
	}

	ret = nsos_poll_if_blocking(sock, ZSOCK_POLLOUT, sock->send_timeout, flags);
	if (ret < 0) {
		goto return_ret;
	}

	ret = nsos_adapt_sendto(sock->poll.mid.fd, buf, len, flags_mid,
				addr_mid, addrlen_mid);

return_ret:
	if (ret < 0) {
		errno = nsi_errno_from_mid(-ret);
		return -1;
	}

	conn_mgr_if_used(iface);
	return ret;
}

static ssize_t nsos_sendmsg(void *obj, const struct net_msghdr *msg, int flags)
{
	struct net_if *iface = NET_IF_GET(nsos_socket, 0);
	struct nsos_socket *sock = obj;
	struct nsos_mid_sockaddr_storage addr_storage_mid;
	struct nsos_mid_sockaddr *addr_mid = (struct nsos_mid_sockaddr *)&addr_storage_mid;
	size_t addrlen_mid = sizeof(addr_storage_mid);
	struct nsos_mid_msghdr msg_mid;
	struct nsos_mid_iovec *msg_iov;
	int flags_mid;
	int ret;

	ret = socket_flags_to_nsos_mid(flags);
	if (ret < 0) {
		goto return_ret;
	}

	flags_mid = ret;

	ret = sockaddr_to_nsos_mid(msg->msg_name, msg->msg_namelen, &addr_mid, &addrlen_mid);
	if (ret < 0) {
		goto return_ret;
	}

	msg_iov = nsi_host_calloc(msg->msg_iovlen, sizeof(*msg_iov));
	if (!msg_iov) {
		ret = -NSI_ERRNO_MID_ENOMEM;
		goto return_ret;
	}

	for (size_t i = 0; i < msg->msg_iovlen; i++) {
		msg_iov[i].iov_base = msg->msg_iov[i].iov_base;
		msg_iov[i].iov_len = msg->msg_iov[i].iov_len;
	}

	msg_mid.msg_name = addr_mid;
	msg_mid.msg_namelen = addrlen_mid;
	msg_mid.msg_iov = msg_iov;
	msg_mid.msg_iovlen = msg->msg_iovlen;
	msg_mid.msg_control = NULL;
	msg_mid.msg_controllen = 0;
	msg_mid.msg_flags = 0;

	ret = nsos_poll_if_blocking(sock, ZSOCK_POLLOUT, sock->send_timeout, flags);
	if (ret < 0) {
		goto free_msg_iov;
	}

	ret = nsos_adapt_sendmsg(sock->poll.mid.fd, &msg_mid, flags_mid);

free_msg_iov:
	nsi_host_free(msg_iov);

return_ret:
	if (ret < 0) {
		errno = nsi_errno_from_mid(-ret);
		return -1;
	}

	conn_mgr_if_used(iface);
	return ret;
}

static ssize_t nsos_recvfrom(void *obj, void *buf, size_t len, int flags,
			     struct net_sockaddr *addr, net_socklen_t *addrlen)
{
	struct nsos_socket *sock = obj;
	struct nsos_mid_sockaddr_storage addr_storage_mid;
	struct nsos_mid_sockaddr *addr_mid = (struct nsos_mid_sockaddr *)&addr_storage_mid;
	size_t addrlen_mid = sizeof(addr_storage_mid);
	int flags_mid;
	int ret;

	ret = socket_flags_to_nsos_mid(flags);
	if (ret < 0) {
		goto return_ret;
	}

	flags_mid = ret;

	ret = nsos_poll_if_blocking(sock, ZSOCK_POLLIN, sock->recv_timeout, flags);
	if (ret < 0) {
		goto return_ret;
	}

	ret = nsos_adapt_recvfrom(sock->poll.mid.fd, buf, len, flags_mid,
				  addr_mid, &addrlen_mid);
	if (ret < 0) {
		goto return_ret;
	}

	if (addr != NULL && addrlen != NULL) {
		if (addrlen_mid == 0) {
			*addrlen = 0;
		} else if (sockaddr_from_nsos_mid(addr, addrlen, addr_mid, addrlen_mid) < 0) {
			*addrlen = 0;
		} else {
			/* Peer address converted. */
		}
	}

return_ret:
	if (ret < 0) {
		errno = nsi_errno_from_mid(-ret);
		return -1;
	}

	return ret;
}

static ssize_t nsos_recvmsg(void *obj, struct net_msghdr *msg, int flags)
{
	struct nsos_socket *sock = obj;
	struct nsos_mid_sockaddr_storage addr_storage_mid;
	struct nsos_mid_sockaddr *addr_mid = (struct nsos_mid_sockaddr *)&addr_storage_mid;
	struct nsos_mid_msghdr msg_mid;
	struct nsos_mid_iovec *msg_iov;
	int flags_mid;
	int ret;

	ret = socket_flags_to_nsos_mid(flags);
	if (ret < 0) {
		goto return_ret;
	}

	flags_mid = ret;

	msg_iov = nsi_host_calloc(msg->msg_iovlen, sizeof(*msg_iov));
	if (msg_iov == NULL) {
		ret = -NSI_ERRNO_MID_ENOMEM;
		goto return_ret;
	}

	for (size_t i = 0; i < msg->msg_iovlen; i++) {
		msg_iov[i].iov_base = msg->msg_iov[i].iov_base;
		msg_iov[i].iov_len = msg->msg_iov[i].iov_len;
	}

	msg_mid.msg_name = (msg->msg_name != NULL) ? addr_mid : NULL;
	msg_mid.msg_namelen = (msg->msg_name != NULL) ? sizeof(addr_storage_mid) : 0U;
	msg_mid.msg_iov = msg_iov;
	msg_mid.msg_iovlen = msg->msg_iovlen;
	msg_mid.msg_control = NULL;
	msg_mid.msg_controllen = 0;
	msg_mid.msg_flags = 0;

	ret = nsos_poll_if_blocking(sock, ZSOCK_POLLIN, sock->recv_timeout, flags);
	if (ret < 0) {
		goto free_msg_iov;
	}

	ret = nsos_adapt_recvmsg(sock->poll.mid.fd, &msg_mid, flags_mid);
	if (ret < 0) {
		goto free_msg_iov;
	}

	if (msg->msg_name != NULL) {
		if (msg_mid.msg_namelen == 0) {
			msg->msg_namelen = 0;
		} else if (sockaddr_from_nsos_mid(msg->msg_name, &msg->msg_namelen,
						  addr_mid, msg_mid.msg_namelen) < 0) {
			msg->msg_namelen = 0;
		} else {
			/* Peer address converted. */
		}
	}

	/* No ancillary data comes from the host. */
	msg->msg_controllen = 0;
	msg->msg_flags = ((msg_mid.msg_flags & NSOS_MID_MSG_TRUNC) != 0) ? ZSOCK_MSG_TRUNC : 0;

free_msg_iov:
	nsi_host_free(msg_iov);

return_ret:
	if (ret < 0) {
		errno = nsi_errno_from_mid(-ret);
		return -1;
	}

	return ret;
}

static int socket_type_from_nsos_mid(int type_mid, int *type)
{
	switch (type_mid) {
	case NSOS_MID_SOCK_STREAM:
		*type = NET_SOCK_STREAM;
		break;
	case NSOS_MID_SOCK_DGRAM:
		*type = NET_SOCK_DGRAM;
		break;
	case NSOS_MID_SOCK_RAW:
		*type = NET_SOCK_RAW;
		break;
	default:
		return -NSI_ERRNO_MID_ESOCKTNOSUPPORT;
	}

	return 0;
}

static int socket_proto_from_nsos_mid(int proto_mid, int *proto)
{
	switch (proto_mid) {
	case NSOS_MID_IPPROTO_IP:
		*proto = NET_IPPROTO_IP;
		break;
	case NSOS_MID_IPPROTO_ICMP:
		*proto = NET_IPPROTO_ICMP;
		break;
	case NSOS_MID_IPPROTO_IGMP:
		*proto = NET_IPPROTO_IGMP;
		break;
	case NSOS_MID_IPPROTO_IPIP:
		*proto = NET_IPPROTO_IPIP;
		break;
	case NSOS_MID_IPPROTO_TCP:
		*proto = NET_IPPROTO_TCP;
		break;
	case NSOS_MID_IPPROTO_UDP:
		*proto = NET_IPPROTO_UDP;
		break;
	case NSOS_MID_IPPROTO_IPV6:
		*proto = NET_IPPROTO_IPV6;
		break;
	case NSOS_MID_IPPROTO_ICMPV6:
		*proto = NET_IPPROTO_ICMPV6;
		break;
	case NSOS_MID_IPPROTO_RAW:
		*proto = NET_IPPROTO_RAW;
		break;
	case NSOS_MID_IPPROTO_ETH_P_ALL:
		*proto = net_htons(NET_IPPROTO_ETH_P_ALL);
		break;
	default:
		return -NSI_ERRNO_MID_EPROTONOSUPPORT;
	}

	return 0;
}

static int socket_family_from_nsos_mid(int family_mid, int *family)
{
	switch (family_mid) {
	case NSOS_MID_AF_UNSPEC:
		*family = NET_AF_UNSPEC;
		break;
	case NSOS_MID_AF_INET:
		*family = NET_AF_INET;
		break;
	case NSOS_MID_AF_INET6:
		*family = NET_AF_INET6;
		break;
	case NSOS_MID_AF_UNIX:
		*family = NET_AF_UNIX;
		break;
	case NSOS_MID_AF_PACKET:
		*family = NET_AF_PACKET;
		break;
	default:
		return -NSI_ERRNO_MID_EAFNOSUPPORT;
	}

	return 0;
}

static int nsos_getsockopt_int(struct nsos_socket *sock, int nsos_mid_level, int nsos_mid_optname,
			       void *optval, net_socklen_t *optlen)
{
	size_t nsos_mid_optlen = sizeof(int);
	int err;

	if (*optlen != sizeof(int)) {
		errno = EINVAL;
		return -1;
	}

	err = nsos_adapt_getsockopt(sock->poll.mid.fd, nsos_mid_level,
				    nsos_mid_optname, optval, &nsos_mid_optlen);
	if (err) {
		errno = nsi_errno_from_mid(-err);
		return -1;
	}

	*optlen = nsos_mid_optlen;

	return 0;
}

static int nsos_getsockopt(void *obj, int level, int optname,
			   void *optval, net_socklen_t *optlen)
{
	struct nsos_socket *sock = obj;

	switch (level) {
	case ZSOCK_SOL_SOCKET:
		switch (optname) {
		case ZSOCK_SO_ERROR: {
			int nsos_mid_err;
			int err;

			if (*optlen != sizeof(int)) {
				errno = EINVAL;
				return -1;
			}

			err = nsos_adapt_getsockopt(sock->poll.mid.fd, NSOS_MID_SOL_SOCKET,
						    NSOS_MID_SO_ERROR, &nsos_mid_err, NULL);
			if (err) {
				errno = nsi_errno_from_mid(-err);
				return -1;
			}

			*(int *)optval = nsi_errno_from_mid(nsos_mid_err);

			return 0;
		}
		case ZSOCK_SO_TYPE: {
			int nsos_mid_type;
			int err;

			if (*optlen != sizeof(nsos_mid_type)) {
				errno = EINVAL;
				return -1;
			}

			err = nsos_adapt_getsockopt(sock->poll.mid.fd, NSOS_MID_SOL_SOCKET,
						    NSOS_MID_SO_TYPE, &nsos_mid_type, NULL);
			if (err) {
				errno = nsi_errno_from_mid(-err);
				return -1;
			}

			err = socket_type_from_nsos_mid(nsos_mid_type, optval);
			if (err) {
				errno = nsi_errno_from_mid(-err);
				return -1;
			}

			return 0;
		}
		case ZSOCK_SO_PROTOCOL: {
			int nsos_mid_proto;
			int err;

			if (*optlen != sizeof(nsos_mid_proto)) {
				errno = EINVAL;
				return -1;
			}

			err = nsos_adapt_getsockopt(sock->poll.mid.fd, NSOS_MID_SOL_SOCKET,
						    NSOS_MID_SO_PROTOCOL, &nsos_mid_proto, NULL);
			if (err) {
				errno = nsi_errno_from_mid(-err);
				return -1;
			}

			err = socket_proto_from_nsos_mid(nsos_mid_proto, optval);
			if (err) {
				errno = nsi_errno_from_mid(-err);
				return -1;
			}

			return 0;
		}
		case ZSOCK_SO_DOMAIN: {
			int nsos_mid_family;
			int err;

			if (*optlen != sizeof(nsos_mid_family)) {
				errno = EINVAL;
				return -1;
			}

			err = nsos_adapt_getsockopt(sock->poll.mid.fd, NSOS_MID_SOL_SOCKET,
						    NSOS_MID_SO_DOMAIN, &nsos_mid_family, NULL);
			if (err) {
				errno = nsi_errno_from_mid(-err);
				return -1;
			}

			err = socket_family_from_nsos_mid(nsos_mid_family, optval);
			if (err) {
				errno = nsi_errno_from_mid(-err);
				return -1;
			}

			return 0;
		}
		case ZSOCK_SO_RCVBUF:
			return nsos_getsockopt_int(sock,
						   NSOS_MID_SOL_SOCKET, NSOS_MID_SO_RCVBUF,
						   optval, optlen);
		case ZSOCK_SO_SNDBUF:
			return nsos_getsockopt_int(sock,
						   NSOS_MID_SOL_SOCKET, NSOS_MID_SO_SNDBUF,
						   optval, optlen);
		case ZSOCK_SO_REUSEADDR:
			return nsos_getsockopt_int(sock,
						   NSOS_MID_SOL_SOCKET, NSOS_MID_SO_REUSEADDR,
						   optval, optlen);
		case ZSOCK_SO_REUSEPORT:
			return nsos_getsockopt_int(sock,
						   NSOS_MID_SOL_SOCKET, NSOS_MID_SO_REUSEPORT,
						   optval, optlen);
		case ZSOCK_SO_BROADCAST:
			return nsos_getsockopt_int(sock,
						   NSOS_MID_SOL_SOCKET, NSOS_MID_SO_BROADCAST,
						   optval, optlen);
		case ZSOCK_SO_KEEPALIVE:
			return nsos_getsockopt_int(sock,
						   NSOS_MID_SOL_SOCKET, NSOS_MID_SO_KEEPALIVE,
						   optval, optlen);
		}
		break;

	case NET_IPPROTO_TCP:
		switch (optname) {
		case ZSOCK_TCP_NODELAY:
			return nsos_getsockopt_int(sock,
						   NSOS_MID_IPPROTO_TCP, NSOS_MID_TCP_NODELAY,
						   optval, optlen);
		case ZSOCK_TCP_KEEPIDLE:
			return nsos_getsockopt_int(sock,
						   NSOS_MID_IPPROTO_TCP, NSOS_MID_TCP_KEEPIDLE,
						   optval, optlen);
		case ZSOCK_TCP_KEEPINTVL:
			return nsos_getsockopt_int(sock,
						   NSOS_MID_IPPROTO_TCP, NSOS_MID_TCP_KEEPINTVL,
						   optval, optlen);
		case ZSOCK_TCP_KEEPCNT:
			return nsos_getsockopt_int(sock,
						   NSOS_MID_IPPROTO_TCP, NSOS_MID_TCP_KEEPCNT,
						   optval, optlen);
		}
		break;

	case NET_IPPROTO_IPV6:
		switch (optname) {
		case ZSOCK_IPV6_V6ONLY:
			return nsos_getsockopt_int(sock,
						   NSOS_MID_IPPROTO_IPV6, NSOS_MID_IPV6_V6ONLY,
						   optval, optlen);
		}
		break;
	}

	errno = EOPNOTSUPP;
	return -1;
}

static int nsos_setsockopt_raw(struct nsos_socket *sock, int nsos_mid_level, int nsos_mid_optname,
			       const void *optval, net_socklen_t optlen)
{
	int err;

	err = nsos_adapt_setsockopt(sock->poll.mid.fd, nsos_mid_level, nsos_mid_optname, optval,
				    optlen);
	if (err) {
		errno = nsi_errno_from_mid(-err);
		return -1;
	}

	return 0;
}

static int nsos_setsockopt_int(struct nsos_socket *sock, int nsos_mid_level, int nsos_mid_optname,
			       const void *optval, net_socklen_t optlen)
{
	if (optlen != sizeof(int)) {
		errno = EINVAL;
		return -1;
	}

	return nsos_setsockopt_raw(sock, nsos_mid_level, nsos_mid_optname, optval, optlen);
}

static int nsos_setsockopt(void *obj, int level, int optname, const void *optval,
			   net_socklen_t optlen)
{
	struct nsos_socket *sock = obj;

	switch (level) {
	case ZSOCK_SOL_SOCKET:
		switch (optname) {
		case ZSOCK_SO_PRIORITY: {
			int nsos_mid_priority;
			int err;

			if (optlen != sizeof(uint8_t)) {
				errno = EINVAL;
				return -1;
			}

			nsos_mid_priority = *(uint8_t *)optval;

			err = nsos_adapt_setsockopt(sock->poll.mid.fd, NSOS_MID_SOL_SOCKET,
						    NSOS_MID_SO_PRIORITY, &nsos_mid_priority,
						    sizeof(nsos_mid_priority));
			if (err) {
				errno = nsi_errno_from_mid(-err);
				return -1;
			}

			return 0;
		}
		case ZSOCK_SO_RCVTIMEO: {
			const struct zsock_timeval *tv = optval;
			struct nsos_mid_timeval nsos_mid_tv;
			int err;

			if (optlen != sizeof(struct zsock_timeval)) {
				errno = EINVAL;
				return -1;
			}

			nsos_mid_tv.tv_sec = tv->tv_sec;
			nsos_mid_tv.tv_usec = tv->tv_usec;

			err = nsos_adapt_setsockopt(sock->poll.mid.fd, NSOS_MID_SOL_SOCKET,
						    NSOS_MID_SO_RCVTIMEO, &nsos_mid_tv,
						    sizeof(nsos_mid_tv));
			if (err) {
				errno = nsi_errno_from_mid(-err);
				return -1;
			}

			if (tv->tv_sec == 0 && tv->tv_usec == 0) {
				sock->recv_timeout = K_FOREVER;
			} else {
				sock->recv_timeout = K_USEC(tv->tv_sec * 1000000LL + tv->tv_usec);
			}

			return 0;
		}
		case ZSOCK_SO_SNDTIMEO: {
			const struct zsock_timeval *tv = optval;
			struct nsos_mid_timeval nsos_mid_tv;
			int err;

			if (optlen != sizeof(struct zsock_timeval)) {
				errno = EINVAL;
				return -1;
			}

			nsos_mid_tv.tv_sec = tv->tv_sec;
			nsos_mid_tv.tv_usec = tv->tv_usec;

			err = nsos_adapt_setsockopt(sock->poll.mid.fd, NSOS_MID_SOL_SOCKET,
						    NSOS_MID_SO_SNDTIMEO, &nsos_mid_tv,
						    sizeof(nsos_mid_tv));
			if (err) {
				errno = nsi_errno_from_mid(-err);
				return -1;
			}

			if (tv->tv_sec == 0 && tv->tv_usec == 0) {
				sock->send_timeout = K_FOREVER;
			} else {
				sock->send_timeout = K_USEC(tv->tv_sec * 1000000LL + tv->tv_usec);
			}

			return 0;
		}
		case ZSOCK_SO_RCVBUF:
			return nsos_setsockopt_int(sock,
						   NSOS_MID_SOL_SOCKET, NSOS_MID_SO_RCVBUF,
						   optval, optlen);
		case ZSOCK_SO_SNDBUF:
			return nsos_setsockopt_int(sock,
						   NSOS_MID_SOL_SOCKET, NSOS_MID_SO_SNDBUF,
						   optval, optlen);
		case ZSOCK_SO_REUSEADDR:
			return nsos_setsockopt_int(sock,
						   NSOS_MID_SOL_SOCKET, NSOS_MID_SO_REUSEADDR,
						   optval, optlen);
		case ZSOCK_SO_REUSEPORT:
			return nsos_setsockopt_int(sock,
						   NSOS_MID_SOL_SOCKET, NSOS_MID_SO_REUSEPORT,
						   optval, optlen);
		case ZSOCK_SO_BROADCAST:
			return nsos_setsockopt_int(sock,
						   NSOS_MID_SOL_SOCKET, NSOS_MID_SO_BROADCAST,
						   optval, optlen);
		case ZSOCK_SO_LINGER:
			return nsos_setsockopt_int(sock,
						   NSOS_MID_SOL_SOCKET, NSOS_MID_SO_LINGER,
						   optval, optlen);
		case ZSOCK_SO_KEEPALIVE:
			return nsos_setsockopt_int(sock,
						   NSOS_MID_SOL_SOCKET, NSOS_MID_SO_KEEPALIVE,
						   optval, optlen);
		}
		break;

	case NET_IPPROTO_TCP:
		switch (optname) {
		case ZSOCK_TCP_NODELAY:
			return nsos_setsockopt_int(sock,
						   NSOS_MID_IPPROTO_TCP, NSOS_MID_TCP_NODELAY,
						   optval, optlen);
		case ZSOCK_TCP_KEEPIDLE:
			return nsos_setsockopt_int(sock,
						   NSOS_MID_IPPROTO_TCP, NSOS_MID_TCP_KEEPIDLE,
						   optval, optlen);
		case ZSOCK_TCP_KEEPINTVL:
			return nsos_setsockopt_int(sock,
						   NSOS_MID_IPPROTO_TCP, NSOS_MID_TCP_KEEPINTVL,
						   optval, optlen);
		case ZSOCK_TCP_KEEPCNT:
			return nsos_setsockopt_int(sock,
						   NSOS_MID_IPPROTO_TCP, NSOS_MID_TCP_KEEPCNT,
						   optval, optlen);
		}
		break;

	case NET_IPPROTO_IP:
		switch (optname) {
		case ZSOCK_IP_MULTICAST_TTL:
			return nsos_setsockopt_int(sock, NSOS_MID_IPPROTO_IP,
						   NSOS_MID_IP_MULTICAST_TTL, optval, optlen);
		case ZSOCK_IP_MULTICAST_LOOP:
			return nsos_setsockopt_int(sock, NSOS_MID_IPPROTO_IP,
						   NSOS_MID_IP_MULTICAST_LOOP, optval, optlen);
		case ZSOCK_IP_ADD_MEMBERSHIP: {
			struct nsos_mid_ip_mreqn mreqn = {0};

			if (optval == NULL || (optlen != sizeof(struct net_ip_mreqn) &&
					       optlen != sizeof(struct net_ip_mreq))) {
				errno = EINVAL;
				return -1;
			}

			if (optlen == sizeof(struct net_ip_mreqn)) {
				const struct net_ip_mreqn *zmreqn = optval;

				memcpy(mreqn.imr_multiaddr, &zmreqn->imr_multiaddr,
				       sizeof(mreqn.imr_multiaddr));
				memcpy(mreqn.imr_address, &zmreqn->imr_address,
				       sizeof(mreqn.imr_address));
			} else {
				const struct net_ip_mreq *zmreq = optval;

				memcpy(mreqn.imr_multiaddr, &zmreq->imr_multiaddr,
				       sizeof(mreqn.imr_multiaddr));
				memcpy(mreqn.imr_address, &zmreq->imr_interface,
				       sizeof(mreqn.imr_address));
			}
			/* Pin the join to the represented host interface. */
			mreqn.imr_ifindex = nsos_host_ifindex();

			return nsos_setsockopt_raw(sock, NSOS_MID_IPPROTO_IP,
						   NSOS_MID_IP_ADD_MEMBERSHIP, &mreqn,
						   sizeof(mreqn));
		}
		case ZSOCK_IP_MULTICAST_IF: {
			struct nsos_mid_ip_mreqn mreqn = {0};

			if (optval == NULL || (optlen != sizeof(struct net_ip_mreqn) &&
					       optlen != sizeof(struct net_ip_mreq) &&
					       optlen != sizeof(struct net_in_addr))) {
				errno = EINVAL;
				return -1;
			}

			/* Egress interface is the represented host interface,
			 * regardless of the Zephyr ifindex passed in.
			 */
			mreqn.imr_ifindex = nsos_host_ifindex();

			return nsos_setsockopt_raw(sock, NSOS_MID_IPPROTO_IP,
						   NSOS_MID_IP_MULTICAST_IF, &mreqn, sizeof(mreqn));
		}
		}
		break;

	case NET_IPPROTO_IPV6:
		switch (optname) {
		case ZSOCK_IPV6_MULTICAST_HOPS:
			return nsos_setsockopt_int(sock, NSOS_MID_IPPROTO_IPV6,
						   NSOS_MID_IPV6_MULTICAST_HOPS, optval, optlen);
		case ZSOCK_IPV6_MULTICAST_LOOP:
			return nsos_setsockopt_int(sock, NSOS_MID_IPPROTO_IPV6,
						   NSOS_MID_IPV6_MULTICAST_LOOP, optval, optlen);
		case ZSOCK_IPV6_ADD_MEMBERSHIP: {
			const struct net_ipv6_mreq *zmreq = optval;
			struct nsos_mid_ipv6_mreq mreq = {0};

			if (optlen != sizeof(*zmreq)) {
				errno = EINVAL;
				return -1;
			}

			memcpy(mreq.ipv6mr_multiaddr, &zmreq->ipv6mr_multiaddr,
			       sizeof(mreq.ipv6mr_multiaddr));
			/* Pin the join to the represented host interface. */
			mreq.ipv6mr_ifindex = nsos_host_ifindex();

			return nsos_setsockopt_raw(sock, NSOS_MID_IPPROTO_IPV6,
						   NSOS_MID_IPV6_ADD_MEMBERSHIP, &mreq,
						   sizeof(mreq));
		}
		case ZSOCK_IPV6_MULTICAST_IF: {
			int mid_ifindex = nsos_host_ifindex();

			if (optval == NULL || optlen != sizeof(int)) {
				errno = EINVAL;
				return -1;
			}

			return nsos_setsockopt_raw(sock, NSOS_MID_IPPROTO_IPV6,
						   NSOS_MID_IPV6_MULTICAST_IF, &mid_ifindex,
						   sizeof(mid_ifindex));
		}
		case ZSOCK_IPV6_V6ONLY:
			return nsos_setsockopt_int(sock,
						   NSOS_MID_IPPROTO_IPV6, NSOS_MID_IPV6_V6ONLY,
						   optval, optlen);
		}
		break;
	}

	errno = EOPNOTSUPP;
	return -1;
}

static int nsos_getpeername(void *obj, struct net_sockaddr *addr, net_socklen_t *addrlen)
{
	struct nsos_socket *sock = obj;
	struct nsos_mid_sockaddr_storage addr_storage_mid;
	struct nsos_mid_sockaddr *addr_mid = (struct nsos_mid_sockaddr *)&addr_storage_mid;
	size_t addrlen_mid = sizeof(addr_storage_mid);
	int ret;

	ret = nsos_adapt_getpeername(sock->poll.mid.fd, addr_mid, &addrlen_mid);
	if (ret < 0) {
		errno = nsi_errno_from_mid(-ret);
		return -1;
	}

	ret = sockaddr_from_nsos_mid(addr, addrlen, addr_mid, addrlen_mid);
	if (ret < 0) {
		errno = nsi_errno_from_mid(-ret);
		return -1;
	}

	return 0;
}

static int nsos_getsockname(void *obj, struct net_sockaddr *addr, net_socklen_t *addrlen)
{
	struct nsos_socket *sock = obj;
	struct nsos_mid_sockaddr_storage addr_storage_mid;
	struct nsos_mid_sockaddr *addr_mid = (struct nsos_mid_sockaddr *)&addr_storage_mid;
	size_t addrlen_mid = sizeof(addr_storage_mid);
	int ret;

	ret = nsos_adapt_getsockname(sock->poll.mid.fd, addr_mid, &addrlen_mid);
	if (ret < 0) {
		errno = nsi_errno_from_mid(-ret);
		return -1;
	}

	ret = sockaddr_from_nsos_mid(addr, addrlen, addr_mid, addrlen_mid);
	if (ret < 0) {
		errno = nsi_errno_from_mid(-ret);
		return -1;
	}

	return 0;
}

static const struct socket_op_vtable nsos_socket_fd_op_vtable = {
	.fd_vtable = {
		.read = nsos_read,
		.write = nsos_write,
		.close = nsos_close,
		.ioctl = nsos_ioctl,
		.poll_prepare = nsos_poll_prepare_vmeth,
		.poll_update = nsos_poll_update_vmeth,
	},
	.bind = nsos_bind,
	.connect = nsos_connect,
	.listen = nsos_listen,
	.accept = nsos_accept,
	.sendto = nsos_sendto,
	.sendmsg = nsos_sendmsg,
	.recvfrom = nsos_recvfrom,
	.recvmsg = nsos_recvmsg,
	.getsockopt = nsos_getsockopt,
	.setsockopt = nsos_setsockopt,
	.getpeername = nsos_getpeername,
	.getsockname = nsos_getsockname,
};

static bool nsos_is_supported(int family, int type, int proto)
{
	int dummy;
	int err;

	err = socket_family_to_nsos_mid(family, &dummy);
	if (err) {
		return false;
	}

	err = socket_type_to_nsos_mid(type, &dummy);
	if (err) {
		return false;
	}

	err = socket_proto_to_nsos_mid(proto, &dummy);
	if (err) {
		return false;
	}

	return true;
}

NET_SOCKET_OFFLOAD_REGISTER(nsos, CONFIG_NET_SOCKETS_OFFLOAD_PRIORITY, NET_AF_UNSPEC,
			    nsos_is_supported, nsos_socket_create);

struct zsock_addrinfo_wrap {
	struct zsock_addrinfo addrinfo;
	struct net_sockaddr_storage addr_storage;
	struct nsos_mid_addrinfo *addrinfo_mid;
};

/*
 * (Zephyr)
 * zsock_addrinfo_wrap
 * -----------------------
 * | zsock_addrinfo      |
 * -----------------------    (trampoline)
 * | sockaddr_storage    |    nsos_addrinfo_wrap
 * -----------------------    -----------------------------
 * | nsos_mid_addrinfo * | -> | nsos_mid_addrinfo         |
 * -----------------------    -----------------------------
 *                            | nsos_mid_sockaddr_storage |
 *                            -----------------------------    (Linux host)
 *                            | addrinfo *                | -> addrinfo
 *                            -----------------------------
 */

static int addrinfo_from_nsos_mid(struct nsos_mid_addrinfo *nsos_res,
				  struct zsock_addrinfo **res)
{
	struct zsock_addrinfo_wrap *res_wraps;
	size_t idx_res = 0;
	size_t n_res = 0;
	int ret;

	for (struct nsos_mid_addrinfo *res_p = nsos_res; res_p; res_p = res_p->ai_next) {
		n_res++;
	}

	if (n_res == 0) {
		return 0;
	}

	res_wraps = nsi_host_calloc(n_res, sizeof(*res_wraps));
	if (!res_wraps) {
		return -ENOMEM;
	}

	for (struct nsos_mid_addrinfo *res_p = nsos_res; res_p; res_p = res_p->ai_next, idx_res++) {
		struct zsock_addrinfo_wrap *wrap = &res_wraps[idx_res];
		int err;

		wrap->addrinfo_mid = res_p;

		err = addrinfo_flags_from_nsos_mid(res_p->ai_flags,
						   &wrap->addrinfo.ai_flags);
		if (err) {
			ret = -nsi_errno_from_mid(-err);
			goto free_wraps;
		}

		err = socket_family_from_nsos_mid(res_p->ai_family,
						  &wrap->addrinfo.ai_family);
		if (err) {
			ret = -nsi_errno_from_mid(-err);
			goto free_wraps;
		}

		err = socket_type_from_nsos_mid(res_p->ai_socktype,
						&wrap->addrinfo.ai_socktype);
		if (err) {
			ret = -nsi_errno_from_mid(-err);
			goto free_wraps;
		}

		err = socket_proto_from_nsos_mid(res_p->ai_protocol,
						 &wrap->addrinfo.ai_protocol);
		if (err) {
			ret = -nsi_errno_from_mid(-err);
			goto free_wraps;
		}

		wrap->addrinfo.ai_addr =
			(struct net_sockaddr *)&wrap->addr_storage;
		wrap->addrinfo.ai_addrlen = sizeof(wrap->addr_storage);

		sockaddr_from_nsos_mid(wrap->addrinfo.ai_addr, &wrap->addrinfo.ai_addrlen,
				       res_p->ai_addr, res_p->ai_addrlen);

		wrap->addrinfo.ai_canonname =
			res_p->ai_canonname ? nsi_host_strdup(res_p->ai_canonname) : NULL;
		wrap->addrinfo.ai_next = &wrap[1].addrinfo;
	}

	res_wraps[n_res - 1].addrinfo.ai_next = NULL;

	*res = &res_wraps->addrinfo;

	return 0;

free_wraps:
	for (size_t i = 0; i < idx_res; i++) {
		nsi_host_free(res_wraps[i].addrinfo.ai_canonname);
	}

	nsi_host_free(res_wraps);

	return ret;
}

static int nsos_getaddrinfo(const char *node, const char *service,
			    const struct zsock_addrinfo *hints,
			    struct zsock_addrinfo **res)
{
	struct net_if *iface = NET_IF_GET(nsos_socket, 0);
	struct nsos_mid_addrinfo hints_mid;
	struct nsos_mid_addrinfo *res_mid;
	int system_errno;
	int ret;

	if (!res) {
		return -EINVAL;
	}

	if (hints) {
		ret = addrinfo_flags_to_nsos_mid(hints->ai_flags,
						 &hints_mid.ai_flags);
		if (ret < 0) {
			return DNS_EAI_BADFLAGS;
		}

		ret = socket_family_to_nsos_mid(hints->ai_family,
						&hints_mid.ai_family);
		if (ret < 0) {
			return DNS_EAI_FAMILY;
		}

		ret = socket_type_to_nsos_mid(hints->ai_socktype,
					      &hints_mid.ai_socktype);
		if (ret < 0) {
			return DNS_EAI_SOCKTYPE;
		}

		ret = socket_proto_to_nsos_mid(hints->ai_protocol,
					       &hints_mid.ai_protocol);
		if (ret < 0) {
			errno = nsi_errno_from_mid(-ret);
			return DNS_EAI_SYSTEM;
		}
	}

	ret = nsos_adapt_getaddrinfo(node, service,
				     hints ? &hints_mid : NULL,
				     &res_mid,
				     &system_errno);
	if (ret < 0) {
		if (ret == NSOS_MID_EAI_SYSTEM) {
			errno = nsi_errno_from_mid(system_errno);
		}

		return eai_from_nsos_mid(ret);
	}

	ret = addrinfo_from_nsos_mid(res_mid, res);
	if (ret < 0) {
		errno = -ret;
		return DNS_EAI_SYSTEM;
	}
	conn_mgr_if_used(iface);

	return ret;
}

static void nsos_freeaddrinfo(struct zsock_addrinfo *res)
{
	struct zsock_addrinfo_wrap *wrap =
		CONTAINER_OF(res, struct zsock_addrinfo_wrap, addrinfo);

	for (struct zsock_addrinfo *res_p = res; res_p; res_p = res_p->ai_next) {
		nsi_host_free(res_p->ai_canonname);
	}

	nsos_adapt_freeaddrinfo(wrap->addrinfo_mid);
	nsi_host_free(wrap);
}

static const struct socket_dns_offload nsos_dns_ops = {
	.getaddrinfo = nsos_getaddrinfo,
	.freeaddrinfo = nsos_freeaddrinfo,
};

static void nsos_isr(const void *obj)
{
	struct nsos_socket_poll *poll;
	k_spinlock_key_t key;

	ARG_UNUSED(obj);
	key = k_spin_lock(&nsos_polls_lock);

	SYS_DLIST_FOR_EACH_CONTAINER(&nsos_polls, poll, node) {
		if (poll->mid.revents) {
			poll->mid.cb(&poll->mid);
		}
	}

	k_spin_unlock(&nsos_polls_lock, key);
}

static int nsos_socket_offload_init(const struct device *arg)
{
	ARG_UNUSED(arg);

	IRQ_CONNECT(NSOS_IRQ, NSOS_IRQ_PRIORITY,
		    nsos_isr, NULL, NSOS_IRQ_FLAGS);
	irq_enable(NSOS_IRQ);

	return 0;
}

static void nsos_iface_api_init(struct net_if *iface)
{
	nsos_zephyr_ifindex = net_if_get_by_iface(iface);

	net_if_socket_offload_set(iface, nsos_socket_create);

	socket_offload_dns_register(&nsos_dns_ops);

	if (IS_ENABLED(CONFIG_NET_IPV6)) {
		/* The host stack owns ND/DAD. Without this, mirrored addresses stay
		 * TENTATIVE forever and responders (e.g. mDNS) skip them.
		 */
		net_if_flag_set(iface, NET_IF_IPV6_NO_ND);
	}

	if (IS_ENABLED(CONFIG_NET_NATIVE_OFFLOADED_SOCKETS_NO_AUTO_START)) {
		net_if_flag_set(iface, NET_IF_NO_AUTO_START);
	}
}

/* The offloaded interface has no Zephyr-side addresses because the host stack
 * owns them. mDNS and other responders answer from addresses registered on the
 * Zephyr net_if, so mirror the host interface addresses onto it.
 *
 * The snapshot is taken once when the interface comes up; host address changes
 * (DHCP renew, add or remove) are not reflected afterwards.
 */
static void nsos_iface_add_host_addrs(struct net_if *iface)
{
	struct nsos_mid_ifaddr addrs[MAX(NET_IF_MAX_IPV4_ADDR + NET_IF_MAX_IPV6_ADDR, 1)];
	size_t count = ARRAY_SIZE(addrs);
	int host_ifindex;
	int ret;

	if (!IS_ENABLED(CONFIG_NET_IPV4) && !IS_ENABLED(CONFIG_NET_IPV6)) {
		return;
	}

	host_ifindex = nsos_host_ifindex();
	if (host_ifindex == 0) {
		LOG_DBG("Cannot mirror host addresses. Represented host interface unresolved");
		return;
	}

	ret = nsos_adapt_get_ifaddrs(host_ifindex, addrs, &count);
	if (ret < 0) {
		LOG_DBG("Cannot get host interface addresses (%d)", ret);
		return;
	}

	if (count > ARRAY_SIZE(addrs)) {
		LOG_WRN("Host interface has %zu addresses, only %zu mirrored; increase "
			"CONFIG_NET_IF_UNICAST_IPV4_ADDR_COUNT / IPV6_ADDR_COUNT",
			count, ARRAY_SIZE(addrs));
		count = ARRAY_SIZE(addrs);
	}

	for (size_t i = 0; i < count; i++) {
		if (IS_ENABLED(CONFIG_NET_IPV4) && addrs[i].family == NSOS_MID_AF_INET) {
			struct net_in_addr addr;
			struct net_in_addr netmask;

			memcpy(&addr, addrs[i].addr, sizeof(addr));
			if (net_if_ipv4_addr_lookup(&addr, NULL) != NULL) {
				continue;
			}

			if (net_if_ipv4_addr_add(iface, &addr, NET_ADDR_MANUAL, 0) == NULL) {
				LOG_WRN("Cannot mirror host IPv4 address to offloaded iface. "
					"Increase CONFIG_NET_IF_UNICAST_IPV4_ADDR_COUNT");
				continue;
			}

			netmask.s_addr = (addrs[i].prefix_len == 0)
						 ? 0
						 : net_htonl(~0U << (32 - addrs[i].prefix_len));
			net_if_ipv4_set_netmask_by_addr(iface, &addr, &netmask);
		} else if (IS_ENABLED(CONFIG_NET_IPV6) && addrs[i].family == NSOS_MID_AF_INET6) {
			struct net_in6_addr addr;

			memcpy(&addr, addrs[i].addr, sizeof(addr));
			if (net_if_ipv6_addr_lookup(&addr, NULL) != NULL) {
				continue;
			}

			if (net_if_ipv6_addr_add(iface, &addr, NET_ADDR_MANUAL, 0) == NULL) {
				LOG_WRN("Cannot mirror host IPv6 address to offloaded iface. "
					"Increase CONFIG_NET_IF_UNICAST_IPV6_ADDR_COUNT");
			}
		}
	}
}

static int nsos_iface_enable(const struct net_if *iface, bool enabled)
{
	if (enabled) {
		nsos_iface_add_host_addrs((struct net_if *)iface);
	}

	return 0;
}

static DEVICE_API(offloaded_if, nsos_iface_offload_api) = {
	.iface_api.init = nsos_iface_api_init,
	.enable = nsos_iface_enable,
};

#ifdef CONFIG_NET_NATIVE_OFFLOADED_SOCKETS_CONNECTIVITY_SIM

struct nsos_conn_data {
	struct k_work_delayable work;
	struct net_if *iface;
	k_timeout_t connect_delay;
};

#define NSOS_NET_IF_CTX_TYPE struct nsos_conn_data

static void nsos_delayed_connect_fn(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct nsos_conn_data *data = CONTAINER_OF(dwork, struct nsos_conn_data, work);

	LOG_INF("NSOS: active");
	net_if_dormant_off(data->iface);
}

static void nsos_net_if_init(struct conn_mgr_conn_binding *binding)
{
	struct nsos_conn_data *data = binding->ctx;

	LOG_DBG("");

	/* Setup connection worker */
	k_work_init_delayable(&data->work, nsos_delayed_connect_fn);
	data->iface = binding->iface;

	/* Set default auto connect state */
	if (!IS_ENABLED(CONFIG_NET_NATIVE_OFFLOADED_SOCKETS_CONNECTIVITY_SIM_AUTO_CONNECT)) {
		conn_mgr_binding_set_flag(binding, CONN_MGR_IF_NO_AUTO_CONNECT, true);
	}

	/* Default delay */
	data->connect_delay = K_SECONDS(1);

	/* Mark the interface as dormant */
	net_if_dormant_on(binding->iface);
}

static int nsos_net_connect(struct conn_mgr_conn_binding *const binding)
{
	struct nsos_conn_data *data = binding->ctx;

	LOG_INF("NSOS: connecting");
	k_work_reschedule(&data->work, data->connect_delay);
	return 0;
}

static int nsos_net_if_disconnect(struct conn_mgr_conn_binding *const binding)
{
	struct nsos_conn_data *data = binding->ctx;

	LOG_INF("NSOS: dormant");
	k_work_cancel_delayable(&data->work);
	net_if_dormant_on(binding->iface);

	if (conn_mgr_binding_get_flag(binding, CONN_MGR_IF_PERSISTENT) &&
	    !conn_mgr_binding_get_flag(binding, CONN_MGR_IF_DISCONNECTING)) {
		/* Interface marked as persistent, application didn't request the disconnect */
		LOG_INF("NSOS: reconnecting");
		k_work_reschedule(&data->work, data->connect_delay);
	}

	return 0;
}

int nsos_net_if_get_opt(struct conn_mgr_conn_binding *const binding, int optname,
			void *optval, size_t *optlen)
{
	struct nsos_conn_data *data = binding->ctx;

	if (optname != 0) {
		return -EINVAL;
	}
	if (*optlen < sizeof(k_timeout_t)) {
		return -EINVAL;
	}
	memcpy(optval, &data->connect_delay, sizeof(data->connect_delay));
	*optlen = sizeof(data->connect_delay);
	return 0;
}

int nsos_net_if_set_opt(struct conn_mgr_conn_binding *const binding, int optname,
			const void *optval, size_t optlen)
{
	struct nsos_conn_data *data = binding->ctx;
	const k_timeout_t *opt = optval;

	if (optname != 0) {
		return -EINVAL;
	}
	if (optlen != sizeof(k_timeout_t)) {
		return -EINVAL;
	}
	data->connect_delay = *opt;
	return 0;
}

static struct conn_mgr_conn_api nsos_conn_mgr_api = {
	.init = nsos_net_if_init,
	.connect = nsos_net_connect,
	.disconnect = nsos_net_if_disconnect,
	.get_opt = nsos_net_if_get_opt,
	.set_opt = nsos_net_if_set_opt,
};

CONN_MGR_CONN_DEFINE(NSOS_NET_IF, &nsos_conn_mgr_api);
CONN_MGR_BIND_CONN(nsos_socket, NSOS_NET_IF);

#endif /* CONFIG_NET_NATIVE_OFFLOADED_SOCKETS_CONNECTIVITY_SIM */
