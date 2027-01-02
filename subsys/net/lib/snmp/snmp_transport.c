/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/logging/log.h>
LOG_MODULE_DECLARE(net_snmp, CONFIG_SNMP_LOG_LEVEL);

#include <errno.h>
#include <stdbool.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_ip.h>
#include <zephyr/net/snmp.h>
#include <zephyr/net/socket.h>
#include <zephyr/net/socket_service.h>

#include "mib2_snmp.h"
#include "snmp_agent.h"
#include "snmp_engine.h"
#include "snmp_notify.h"
#include "snmp_storage.h"
#include "snmp_transport.h"

/* One listening socket per enabled address family. The IPv6 socket sets
 * IPV6_V6ONLY so that it does not collide with the IPv4 one.
 */
#define SOCKET_COUNT (IS_ENABLED(CONFIG_NET_IPV4) + IS_ENABLED(CONFIG_NET_IPV6))

static struct zsock_pollfd fds[SOCKET_COUNT];
static int fd_count;
static int sock_v4 = -1;
static int sock_v6 = -1;
/* Whether each socket delivers the packet information of a request. */
static bool pktinfo_v4;
static bool pktinfo_v6;
static bool running;
/* Stops so far: a response goes out only if none came since its request. */
static unsigned int stop_count;
static int64_t start_uptime;
static K_MUTEX_DEFINE(agent_lock);

/* Address family of the agent's open socket fd, or NET_AF_UNSPEC when fd is
 * not one of them; agent_lock must be held.
 */
static net_sa_family_t socket_family(int fd)
{
	if (!running) {
		return NET_AF_UNSPEC;
	}

	if (fd == sock_v6) {
		return NET_AF_INET6;
	}

	return (fd == sock_v4) ? NET_AF_INET : NET_AF_UNSPEC;
}

/* Room for the packet information of either address family. */
#define CMSG_BUF_LEN                                                                               \
	MAX(NET_CMSG_SPACE(sizeof(struct net_in_pktinfo)),                                         \
	    NET_CMSG_SPACE(sizeof(struct net_in6_pktinfo)))

/*
 * Note the local address a request arrived on, so that the response leaves
 * from the same one as RFC 1157 section 4.1 requires. A multicast or
 * broadcast destination is not usable as a source and is left unset.
 */
static void local_address_from_cmsg(const struct net_msghdr *msg,
				    struct net_sockaddr_storage *local)
{
	struct net_cmsghdr *cmsg;

	local->ss_family = NET_AF_UNSPEC;

	for (cmsg = NET_CMSG_FIRSTHDR(msg); cmsg != NULL; cmsg = NET_CMSG_NXTHDR(msg, cmsg)) {
		if (IS_ENABLED(CONFIG_NET_IPV6) && cmsg->cmsg_level == NET_IPPROTO_IPV6 &&
		    cmsg->cmsg_type == ZSOCK_IPV6_PKTINFO &&
		    cmsg->cmsg_len == NET_CMSG_LEN(sizeof(struct net_in6_pktinfo))) {
			const struct net_in6_pktinfo *info = (void *)NET_CMSG_DATA(cmsg);
			struct net_sockaddr_in6 *addr6 = net_sin6(net_sad(local));

			if (!net_ipv6_is_addr_mcast(&info->ipi6_addr)) {
				addr6->sin6_family = NET_AF_INET6;
				addr6->sin6_addr = info->ipi6_addr;
			}
		} else if (IS_ENABLED(CONFIG_NET_IPV4) && cmsg->cmsg_level == NET_IPPROTO_IP &&
			   cmsg->cmsg_type == ZSOCK_IP_PKTINFO &&
			   cmsg->cmsg_len == NET_CMSG_LEN(sizeof(struct net_in_pktinfo))) {
			const struct net_in_pktinfo *info = (void *)NET_CMSG_DATA(cmsg);
			struct net_sockaddr_in *addr4 = net_sin(net_sad(local));
			struct net_if *iface = net_if_get_by_index((int)info->ipi_ifindex);

			if (!net_ipv4_is_addr_mcast(&info->ipi_addr) &&
			    !net_ipv4_is_addr_bcast(iface, &info->ipi_addr)) {
				addr4->sin_family = NET_AF_INET;
				addr4->sin_addr = info->ipi_addr;
			}
		} else {
			/* Not the destination address */
		}
	}
}

/*
 * On a socket that delivers packet information, send with sendmsg() from
 * local when one is known. Otherwise, or when the driver turns out to have no
 * sendmsg(), let the stack choose the source and use sendto() for good.
 */
static int send_response(int sock, const void *data, size_t len, const struct net_sockaddr *dst,
			 net_socklen_t dst_len, const struct net_sockaddr_storage *local,
			 bool *has_pktinfo)
{
	union {
		struct net_cmsghdr hdr;
		uint8_t buf[CMSG_BUF_LEN];
	} cmsg_storage = {0};
	struct net_cmsghdr *cmsg = &cmsg_storage.hdr;
	struct net_iovec iov = {.iov_base = (void *)data, .iov_len = len};
	struct net_msghdr msg = {
		.msg_name = (void *)dst,
		.msg_namelen = dst_len,
		.msg_iov = &iov,
		.msg_iovlen = 1,
		.msg_control = cmsg_storage.buf,
		.msg_controllen = sizeof(cmsg_storage.buf),
	};
	ssize_t ret;

	if (!*has_pktinfo) {
		return zsock_sendto(sock, data, len, 0, dst, dst_len);
	}

	if (IS_ENABLED(CONFIG_NET_IPV6) && local->ss_family == NET_AF_INET6) {
		struct net_in6_pktinfo info = {
			.ipi6_addr = net_sin6(net_sad(local))->sin6_addr,
		};

		cmsg->cmsg_level = NET_IPPROTO_IPV6;
		cmsg->cmsg_type = ZSOCK_IPV6_PKTINFO;
		cmsg->cmsg_len = NET_CMSG_LEN(sizeof(info));
		memcpy(NET_CMSG_DATA(cmsg), &info, sizeof(info));
	} else if (IS_ENABLED(CONFIG_NET_IPV4) && local->ss_family == NET_AF_INET) {
		struct net_in_pktinfo info = {
			.ipi_spec_dst = net_sin(net_sad(local))->sin_addr,
		};

		cmsg->cmsg_level = NET_IPPROTO_IP;
		cmsg->cmsg_type = ZSOCK_IP_PKTINFO;
		cmsg->cmsg_len = NET_CMSG_LEN(sizeof(info));
		memcpy(NET_CMSG_DATA(cmsg), &info, sizeof(info));
	} else {
		/* No local address known: sendmsg() without control data. */
		msg.msg_controllen = 0;
	}

	ret = zsock_sendmsg(sock, &msg, 0);
	if (ret < 0 && (errno == EOPNOTSUPP || errno == ENOTSUP)) {
		LOG_WRN("Socket %d has no sendmsg(), responses use the default source address",
			sock);
		*has_pktinfo = false;
		return zsock_sendto(sock, data, len, 0, dst, dst_len);
	}

	return ret;
}

/*
 * Read one request, with its packet information when the socket delivers it.
 * A socket whose driver accepted the option but has no recvmsg() is demoted
 * to recvfrom() for good.
 *
 * The read never waits, since the caller holds agent_lock: an event from
 * before a restart of the agent can report a socket that has nothing queued.
 */
static ssize_t receive(int sock, struct net_msghdr *msg, bool *has_pktinfo)
{
	ssize_t ret;

	if (*has_pktinfo) {
		ret = zsock_recvmsg(sock, msg, ZSOCK_MSG_DONTWAIT);
		if (ret >= 0 || (errno != EOPNOTSUPP && errno != ENOTSUP)) {
			return ret;
		}

		LOG_WRN("Socket %d has no recvmsg(), responses use the default source address",
			sock);
		*has_pktinfo = false;
	}

	msg->msg_controllen = 0;

	return zsock_recvfrom(sock, msg->msg_iov[0].iov_base, msg->msg_iov[0].iov_len,
			      ZSOCK_MSG_DONTWAIT, msg->msg_name, &msg->msg_namelen);
}

/* The address a message came from, or NULL unless the receive reported a
 * complete one of a family the agent has a socket for.
 */
static const struct net_sockaddr *sender(const struct net_sockaddr_storage *addr,
					 net_socklen_t addrlen)
{
	size_t len = 0U;

	if (IS_ENABLED(CONFIG_NET_IPV4) && addr->ss_family == NET_AF_INET) {
		len = sizeof(struct net_sockaddr_in);
	} else if (IS_ENABLED(CONFIG_NET_IPV6) && addr->ss_family == NET_AF_INET6) {
		len = sizeof(struct net_sockaddr_in6);
	} else {
		/* Not known */
	}

	if (len == 0U || addrlen < len) {
		return NULL;
	}

	return (const struct net_sockaddr *)addr;
}

static void snmp_service_handler(struct net_socket_service_event *pev)
{
	/* Static: only the socket service thread gets here. The receive buffer
	 * has room for one byte more than the largest message, so that a
	 * larger one is received as such and dropped.
	 */
	static uint8_t rx_buf[CONFIG_SNMP_MAX_MSG_SIZE + 1];
	static uint8_t tx_buf[CONFIG_SNMP_MAX_MSG_SIZE];
	struct zsock_pollfd *pfd = &pev->event;
	/* Zeroed: a receive that reports no address leaves no stale one */
	struct net_sockaddr_storage addr = {0};
	struct net_sockaddr_storage local;
	/* The stack places the packet information in the first zeroed slot and
	 * reads back whatever headers it finds, so the buffer must start out
	 * clear and be aligned for struct net_cmsghdr.
	 */
	union {
		struct net_cmsghdr hdr;
		uint8_t buf[CMSG_BUF_LEN];
	} cmsg_storage = {0};
	struct net_iovec iov = {.iov_base = rx_buf, .iov_len = sizeof(rx_buf)};
	struct net_msghdr msg = {
		.msg_name = &addr,
		.msg_namelen = sizeof(addr),
		.msg_iov = &iov,
		.msg_iovlen = 1,
		.msg_control = cmsg_storage.buf,
		.msg_controllen = sizeof(cmsg_storage.buf),
	};
	size_t rsp_start, rsp_len;
	unsigned int stops;
	net_sa_family_t family;
	bool *has_pktinfo;
	ssize_t received;
	int ret;

	k_mutex_lock(&agent_lock, K_FOREVER);

	/* The service learns of a stop only at its next poll, so an event
	 * for a socket that was closed meanwhile can still arrive.
	 */
	family = socket_family(pfd->fd);
	if (family == NET_AF_UNSPEC) {
		k_mutex_unlock(&agent_lock);
		LOG_DBG("Ignoring event for closed socket %d", pfd->fd);
		return;
	}

	/* Reading SO_ERROR clears an error on a datagram socket, but not a
	 * hangup, which would be reported again at once. Stop instead of
	 * spinning on it; the application can restart the agent.
	 */
	if ((pfd->revents & (ZSOCK_POLLERR | ZSOCK_POLLHUP | ZSOCK_POLLNVAL)) != 0) {
		int sock_err = 0;
		net_socklen_t optlen = sizeof(sock_err);

		(void)zsock_getsockopt(pfd->fd, ZSOCK_SOL_SOCKET, ZSOCK_SO_ERROR, &sock_err,
				       &optlen);
		k_mutex_unlock(&agent_lock);
		LOG_ERR("Socket %d failed, revents 0x%x error %d, stopping the agent", pfd->fd,
			pfd->revents, sock_err);
		(void)snmp_agent_stop();
		return;
	}

	if ((pfd->revents & ZSOCK_POLLIN) == 0) {
		k_mutex_unlock(&agent_lock);
		return;
	}

	has_pktinfo = (family == NET_AF_INET6) ? &pktinfo_v6 : &pktinfo_v4;
	stops = stop_count;
	received = receive(pfd->fd, &msg, has_pktinfo);

	/* The lock is never held while a request is processed, because that
	 * may send a notification, which takes the lock of the notifications
	 * before this one.
	 */
	k_mutex_unlock(&agent_lock);
	if (received < 0) {
		if (errno == EAGAIN) {
			LOG_DBG("Nothing to read on socket %d", pfd->fd);
		} else {
			LOG_ERR("Receive error %d", errno);
		}

		return;
	}

	if (received > CONFIG_SNMP_MAX_MSG_SIZE) {
		snmp_stats.in_pkts++;
		LOG_DBG("Dropping message larger than %d bytes", CONFIG_SNMP_MAX_MSG_SIZE);
		return;
	}

	local_address_from_cmsg(&msg, &local);

	rsp_len = snmp_process_message(sender(&addr, msg.msg_namelen), rx_buf, (size_t)received,
				       tx_buf, sizeof(tx_buf), &rsp_start);
	if (rsp_len == 0U) {
		return;
	}

	k_mutex_lock(&agent_lock, K_FOREVER);

	/* The agent may have been stopped meanwhile, and after a restart the
	 * descriptor can name a socket of the new start.
	 */
	if (stop_count == stops) {
		ret = send_response(pfd->fd, &tx_buf[rsp_start], rsp_len, net_sad(&addr),
				    msg.msg_namelen, &local, has_pktinfo);
		if (ret < 0) {
			LOG_ERR("Send error %d", errno);
		}
	} else {
		LOG_DBG("Agent stopped, dropping response");
	}

	k_mutex_unlock(&agent_lock);
}

NET_SOCKET_SERVICE_SYNC_DEFINE_STATIC(snmp_service, snmp_service_handler, SOCKET_COUNT);

/*
 * The family is passed separately: addr points at the sockaddr of that family, and
 * reading it through the generic view is out of bounds when the generic struct is
 * the larger one.
 */
static int open_socket(net_sa_family_t family, const struct net_sockaddr *addr,
		       net_socklen_t addrlen, bool *has_pktinfo)
{
	int on = 1;
	int sock, ret;

	sock = zsock_socket(family, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
	if (sock < 0) {
		ret = -errno;
		LOG_ERR("Socket error %d", ret);
		return ret;
	}

	if (family == NET_AF_INET6 &&
	    zsock_setsockopt(sock, NET_IPPROTO_IPV6, ZSOCK_IPV6_V6ONLY, &on, sizeof(on)) < 0) {
		LOG_WRN("IPV6_V6ONLY unavailable %d", -errno);
	}

	if (zsock_bind(sock, addr, addrlen) < 0) {
		ret = -errno;
		LOG_ERR("Bind error %d", ret);
		(void)zsock_close(sock);
		return ret;
	}

	/* Ask for the destination address of each request; without it the
	 * stack picks the source of the response. Offloaded sockets commonly
	 * refuse the option, and are then read with recvfrom().
	 */
	if (family == NET_AF_INET6) {
		ret = zsock_setsockopt(sock, NET_IPPROTO_IPV6, ZSOCK_IPV6_RECVPKTINFO, &on,
				       sizeof(on));
	} else {
		ret = zsock_setsockopt(sock, NET_IPPROTO_IP, ZSOCK_IP_PKTINFO, &on, sizeof(on));
	}

	*has_pktinfo = (ret == 0);
	if (ret < 0) {
		LOG_WRN("Packet info unavailable, responses use the default source address");
	}

	return sock;
}

int snmp_agent_start(void)
{
	int count = 0;
	int ret;

	k_mutex_lock(&agent_lock, K_FOREVER);

	if (running) {
		ret = -EALREADY;
		goto out;
	}

	if (IS_ENABLED(CONFIG_NET_IPV4)) {
		struct net_sockaddr_in addr4 = {
			.sin_family = NET_AF_INET,
			.sin_addr = NET_INADDR_ANY_INIT,
			.sin_port = net_htons(CONFIG_SNMP_PORT),
		};

		ret = open_socket(NET_AF_INET, (struct net_sockaddr *)&addr4, sizeof(addr4),
				  &pktinfo_v4);
		if (ret < 0) {
			goto cleanup;
		}

		sock_v4 = ret;
		fds[count++] = (struct zsock_pollfd){.fd = ret, .events = ZSOCK_POLLIN};
	}

	if (IS_ENABLED(CONFIG_NET_IPV6)) {
		struct net_sockaddr_in6 addr6 = {
			.sin6_family = NET_AF_INET6,
			.sin6_addr = NET_IN6ADDR_ANY_INIT,
			.sin6_port = net_htons(CONFIG_SNMP_PORT),
		};

		ret = open_socket(NET_AF_INET6, (struct net_sockaddr *)&addr6, sizeof(addr6),
				  &pktinfo_v6);
		if (ret < 0) {
			goto cleanup;
		}

		sock_v6 = ret;
		fds[count++] = (struct zsock_pollfd){.fd = ret, .events = ZSOCK_POLLIN};
	}

	/* The engine is re-initialized once the sockets are open, so that a
	 * start that fails at them counts no boot. Nothing is received before
	 * the sockets are registered below.
	 */
	if (IS_ENABLED(CONFIG_SNMP_FRAMEWORK_MIB)) {
		ret = snmp_engine_start();
		if (ret < 0) {
			goto cleanup;
		}
	}

	ret = net_socket_service_register(&snmp_service, fds, count, NULL);
	if (ret < 0) {
		LOG_ERR("Socket service registration failed %d", ret);
		goto cleanup;
	}

	snmp_mib2_snmp_restart();
	fd_count = count;
	running = true;
	start_uptime = k_uptime_get();
	LOG_DBG("Agent listening on port %d", CONFIG_SNMP_PORT);
	k_mutex_unlock(&agent_lock);

	/* RFC 3418: the agent announces its (re)initialization. */
	if (IS_ENABLED(CONFIG_SNMP_NOTIFICATIONS)) {
		snmp_notify_cold_start();
	}

	return 0;

cleanup:
	for (int i = 0; i < count; i++) {
		(void)zsock_close(fds[i].fd);
	}

	sock_v4 = -1;
	sock_v6 = -1;

out:
	k_mutex_unlock(&agent_lock);

	return ret;
}

int snmp_transport_send(const struct net_sockaddr *dst, net_socklen_t dst_len, const void *data,
			size_t len)
{
	int sock;
	int ret = 0;

	k_mutex_lock(&agent_lock, K_FOREVER);

	if (!running) {
		ret = -ENOTCONN;
		goto out;
	}

	sock = (dst->sa_family == NET_AF_INET6) ? sock_v6 : sock_v4;
	if (zsock_sendto(sock, data, len, 0, dst, dst_len) < 0) {
		ret = -errno;
	}

out:
	k_mutex_unlock(&agent_lock);

	return ret;
}

int64_t snmp_agent_start_uptime(void)
{
	return start_uptime;
}

int snmp_agent_stop(void)
{
	int ret = 0;
	int err;

	k_mutex_lock(&agent_lock, K_FOREVER);

	if (!running) {
		ret = -EALREADY;
		goto out;
	}

	/* Unregister first, then close here rather than through the service,
	 * which would do so asynchronously: the port must be free again when
	 * this returns so that the agent can be restarted at once.
	 */
	err = net_socket_service_unregister(&snmp_service);
	if (err < 0) {
		/* The sockets are closed all the same, so the agent is stopped. */
		LOG_ERR("Socket service unregister failed %d", err);
	}

	for (int i = 0; i < fd_count; i++) {
		(void)zsock_close(fds[i].fd);
	}

	fd_count = 0;
	sock_v4 = -1;
	sock_v6 = -1;
	running = false;
	stop_count++;

out:
	k_mutex_unlock(&agent_lock);

	return ret;
}

int snmp_agent_set_storage(const struct snmp_storage *storage)
{
	int ret = 0;

	if (storage != NULL && (storage->load == NULL || storage->store == NULL)) {
		return -EINVAL;
	}

	k_mutex_lock(&agent_lock, K_FOREVER);

	if (running) {
		ret = -EBUSY;
	} else {
		snmp_storage_set(storage);
	}

	k_mutex_unlock(&agent_lock);

	return ret;
}

#if defined(CONFIG_SNMP_FRAMEWORK_MIB)
int snmp_agent_set_engine_id(const uint8_t *id, size_t len)
{
	int ret = 0;

	if (id != NULL && !snmp_engine_id_valid(id, len)) {
		return -EINVAL;
	}

	k_mutex_lock(&agent_lock, K_FOREVER);

	if (running) {
		ret = -EBUSY;
	} else {
		snmp_engine_set_id(id, len);
	}

	k_mutex_unlock(&agent_lock);

	return ret;
}
#endif /* CONFIG_SNMP_FRAMEWORK_MIB */
