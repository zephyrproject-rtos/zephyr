/*
 * Copyright (c) 2022 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/init.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/socket.h>
#include <zephyr/net/net_log.h>

#include "zperf_internal.h"
#include "zperf_session.h"

LOG_MODULE_REGISTER(net_zperf, CONFIG_NET_ZPERF_LOG_LEVEL);

/* Get some useful debug routings from net_private.h, requires
 * that NET_LOG_ENABLED is set.
 */
#define NET_LOG_ENABLED 1
#include "net_private.h"

#include "ipv6.h" /* to get infinite lifetime */

static struct net_sockaddr_in6 ipv6_addr_my = {
	.sin6_family = NET_AF_INET6,
	.sin6_port = net_htons(MY_SRC_PORT),
};

static struct net_sockaddr_in ipv4_addr_my = {
	.sin_family = NET_AF_INET,
	.sin_port = net_htons(MY_SRC_PORT),
};

struct net_sockaddr_in6 *zperf_get_sin6(void)
{
	return &ipv6_addr_my;
}

struct net_sockaddr_in *zperf_get_sin(void)
{
	return &ipv4_addr_my;
}

#define ZPERF_WORK_Q_THREAD_PRIORITY					\
	CLAMP(CONFIG_ZPERF_WORK_Q_THREAD_PRIORITY,			\
	      K_HIGHEST_APPLICATION_THREAD_PRIO,			\
	      K_LOWEST_APPLICATION_THREAD_PRIO)

#if defined(CONFIG_ZPERF_SESSION_PER_THREAD)
static K_EVENT_DEFINE(start_event);

#define CREATE_WORK_Q(i, _)					       \
	static struct k_work_q zperf_work_q_##i;		       \
	static K_KERNEL_STACK_DEFINE(zperf_work_q_stack_##i,	       \
				     CONFIG_ZPERF_WORK_Q_STACK_SIZE)

/* Both UDP and TCP can have separate sessions so multiply by 2 */
#if defined(CONFIG_NET_UDP) && defined(CONFIG_NET_TCP)
#define MAX_SESSION_COUNT UTIL_X2(CONFIG_NET_ZPERF_MAX_SESSIONS)
#define SESSION_INDEX CONFIG_NET_ZPERF_MAX_SESSIONS
#else
#define MAX_SESSION_COUNT CONFIG_NET_ZPERF_MAX_SESSIONS
#define SESSION_INDEX 0
#endif

LISTIFY(MAX_SESSION_COUNT, CREATE_WORK_Q, (;), _);

#define SET_WORK_Q(i, _)			 \
	[i] = {					 \
		.queue = &zperf_work_q_##i,	 \
		.stack = zperf_work_q_stack_##i, \
		.stack_size = K_KERNEL_STACK_SIZEOF(zperf_work_q_stack_##i), \
	}

static struct zperf_work zperf_work_q[] = {
	LISTIFY(MAX_SESSION_COUNT, SET_WORK_Q, (,), _)
};

struct zperf_work *get_queue(enum session_proto proto, int session_id)
{
	if (session_id < 0 || session_id >= CONFIG_NET_ZPERF_MAX_SESSIONS) {
		return NULL;
	}

	if (proto < 0 || proto >= SESSION_PROTO_END) {
		return NULL;
	}

	NET_DBG("%s using queue %d for session %d\n",
		proto == SESSION_UDP ? "UDP" : "TCP",
		proto * SESSION_INDEX + session_id,
		session_id);


	return &zperf_work_q[proto * SESSION_INDEX + session_id];
}

void start_jobs(void)
{
	k_event_set(&start_event, START_EVENT);
}
#else /* CONFIG_ZPERF_SESSION_PER_THREAD */

K_KERNEL_STACK_DEFINE(zperf_work_q_stack, CONFIG_ZPERF_WORK_Q_STACK_SIZE);
static struct k_work_q zperf_work_q;

#endif /* CONFIG_ZPERF_SESSION_PER_THREAD */

int zperf_get_ipv6_addr(char *host, char *prefix_str, struct net_in6_addr *addr)
{
	struct net_if_ipv6_prefix *prefix;
	struct net_if_addr *ifaddr;
	struct net_if *iface;
	int prefix_len;
	int ret;

	if (!host) {
		return -EINVAL;
	}

	ret = net_addr_pton(NET_AF_INET6, host, addr);
	if (ret < 0) {
		return -EINVAL;
	}

	prefix_len = strtoul(prefix_str, NULL, 10);

	iface = net_if_get_default();
	if (!iface) {
		return -ENODEV;
	}

	ifaddr = net_if_ipv6_addr_add(iface,
				      addr, NET_ADDR_MANUAL, 0);
	if (!ifaddr) {
		NET_ERR("Cannot set IPv6 address %s", host);
		return -EINVAL;
	}

	prefix = net_if_ipv6_prefix_add(iface,
					addr, prefix_len,
					NET_IPV6_ND_INFINITE_LIFETIME);
	if (!prefix) {
		NET_ERR("Cannot set IPv6 prefix %s", prefix_str);
		return -EINVAL;
	}

	return 0;
}


int zperf_get_ipv4_addr(char *host, struct net_in_addr *addr)
{
	struct net_if_addr *ifaddr;
	struct net_if *iface;
	int ret;

	if (!host) {
		return -EINVAL;
	}

	ret = net_addr_pton(NET_AF_INET, host, addr);
	if (ret < 0) {
		return -EINVAL;
	}

	iface = net_if_get_default();
	if (!iface) {
		return -ENODEV;
	}

	ifaddr = net_if_ipv4_addr_add(iface,
				      addr, NET_ADDR_MANUAL, 0);
	if (!ifaddr) {
		NET_ERR("Cannot set IPv4 address %s", host);
		return -EINVAL;
	}

	return 0;
}

int zperf_prepare_upload_sock(const struct net_sockaddr *peer_addr, uint8_t tos,
			      int priority, int tcp_nodelay, int proto, const char *if_name)
{
	net_socklen_t addrlen = peer_addr->sa_family == NET_AF_INET6 ?
			    sizeof(struct net_sockaddr_in6) :
			    sizeof(struct net_sockaddr_in);
	int type = (proto == NET_IPPROTO_UDP) ? NET_SOCK_DGRAM : NET_SOCK_STREAM;
	int sock = -1;
	int ret;

	switch (peer_addr->sa_family) {
	case NET_AF_INET:
		if (!IS_ENABLED(CONFIG_NET_IPV4)) {
			NET_ERR("IPv4 not available.");
			return -EINVAL;
		}

		sock = zsock_socket(NET_AF_INET, type, proto);
		if (sock < 0) {
			NET_ERR("Cannot create IPv4 network socket (%d)",
				errno);
			return -errno;
		}

		if (tos > 0) {
			if (zsock_setsockopt(sock, NET_IPPROTO_IP, ZSOCK_IP_TOS,
					     &tos, sizeof(tos)) != 0) {
				NET_WARN("Failed to set IP_TOS socket option. "
					 "Please enable CONFIG_NET_CONTEXT_DSCP_ECN.");
			}
		}

		break;

	case NET_AF_INET6:
		if (!IS_ENABLED(CONFIG_NET_IPV6)) {
			NET_ERR("IPv6 not available.");
			return -EINVAL;
		}

		sock = zsock_socket(NET_AF_INET6, type, proto);
		if (sock < 0) {
			NET_ERR("Cannot create IPv6 network socket (%d)",
				errno);
			return -errno;
		}

		if (tos >= 0) {
			if (zsock_setsockopt(sock, NET_IPPROTO_IPV6, ZSOCK_IPV6_TCLASS,
					     &tos, sizeof(tos)) != 0) {
				NET_WARN("Failed to set IPV6_TCLASS socket option. "
					 "Please enable CONFIG_NET_CONTEXT_DSCP_ECN.");
			}
		}

		break;

	default:
		LOG_ERR("Invalid address family (%d)", peer_addr->sa_family);
		return -EINVAL;
	}

	if (IS_ENABLED(CONFIG_NET_CONTEXT_PRIORITY) && priority >= 0) {
		uint8_t prio = priority;

		if (!IS_ENABLED(CONFIG_NET_ALLOW_ANY_PRIORITY) &&
		    (prio >= NET_MAX_PRIORITIES)) {
			NET_ERR("Priority %d is too large, maximum allowed is %d",
				prio, NET_MAX_PRIORITIES - 1);
			ret = -EINVAL;
			goto error;
		}

		if (zsock_setsockopt(sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_PRIORITY,
				     &prio,
				     sizeof(prio)) != 0) {
			NET_WARN("Failed to set SOL_SOCKET - SO_PRIORITY socket option.");
			ret = -errno;
			goto error;
		}
	}

	if (proto == NET_IPPROTO_TCP && tcp_nodelay &&
	    zsock_setsockopt(sock, NET_IPPROTO_TCP, ZSOCK_TCP_NODELAY,
			     &tcp_nodelay,
			     sizeof(tcp_nodelay)) != 0) {
		NET_WARN("Failed to set NET_IPPROTO_TCP - TCP_NODELAY socket option.");
		ret = -errno;
		goto error;
	}

	if (if_name != NULL && if_name[0] != '\0') {
		struct net_ifreq req = { 0 };

		/* Before connecting, which is when a TCP socket picks its route */
		strncpy(req.ifr_name, if_name, sizeof(req.ifr_name) - 1);

		if (zsock_setsockopt(sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_BINDTODEVICE, &req,
				     sizeof(req)) != 0) {
			NET_WARN("setsockopt SO_BINDTODEVICE error (%d)", -errno);
		}
	}

	ret = zsock_connect(sock, peer_addr, addrlen);
	if (ret < 0) {
		NET_ERR("Connect failed (%d)", errno);
		ret = -errno;
		goto error;
	}

	return sock;

error:
	zsock_close(sock);
	return ret;
}

uint32_t zperf_packet_duration(uint32_t packet_size, uint32_t rate_in_kbps)
{
	/* A rate of 0 means send as fast as possible, matching iperf -b 0. */
	if (rate_in_kbps == 0U) {
		return 0U;
	}

	return (uint32_t)(((uint64_t)packet_size * 8U * USEC_PER_SEC) /
			  ((uint64_t)rate_in_kbps * 1024U));
}

#if defined(CONFIG_NET_UDP_GSO)
/* The datagrams of one send call, for one upload at a time */
static uint8_t udp_gso_block[CONFIG_NET_ZPERF_UDP_GSO_BUF_SIZE];
static atomic_t udp_gso_block_busy;
#endif

int zperf_udp_gso_setup(int sock, const struct zperf_upload_params *param,
			uint32_t packet_size, uint8_t **buf)
{
	uint32_t segments = param->options.udp_segments;
#if defined(CONFIG_NET_UDP_GSO)
	uint32_t max_segments;
	int segment_size;
#endif

	if (segments <= 1U) {
		return 1;
	}

#if defined(CONFIG_NET_UDP_GSO)
	max_segments = MIN(CONFIG_NET_ZPERF_UDP_GSO_BUF_SIZE / packet_size,
			   CONFIG_NET_UDP_GSO_MAX_SEGMENTS);
	if (segments > max_segments) {
		NET_WARN("%u datagrams per send do not fit, using %u", segments,
			 max_segments);
		segments = max_segments;
	}

	if (segments <= 1U) {
		return 1;
	}

	if (!atomic_cas(&udp_gso_block_busy, 0, 1)) {
		NET_ERR("Another upload sends several datagrams per call");
		return -EBUSY;
	}

	segment_size = (int)packet_size;

	if (zsock_setsockopt(sock, NET_IPPROTO_UDP, ZSOCK_UDP_SEGMENT, &segment_size,
			     sizeof(segment_size)) < 0) {
		int ret = -errno;

		NET_ERR("Cannot set UDP_SEGMENT (%d)", -ret);
		atomic_clear(&udp_gso_block_busy);
		return ret;
	}

	*buf = udp_gso_block;

	return (int)segments;
#else
	ARG_UNUSED(sock);
	ARG_UNUSED(packet_size);
	ARG_UNUSED(buf);

	NET_ERR("UDP segmentation is not supported");

	return -ENOTSUP;
#endif
}

void zperf_udp_gso_release(int segments)
{
#if defined(CONFIG_NET_UDP_GSO)
	if (segments > 1) {
		atomic_clear(&udp_gso_block_busy);
	}
#else
	ARG_UNUSED(segments);
#endif
}

void zperf_async_work_submit(enum session_proto proto, int session_id, struct k_work *work)
{
#if defined(CONFIG_ZPERF_SESSION_PER_THREAD)
	/* Raw TX doesn't support per-thread sessions, use first available queue */
	if (proto == SESSION_RAW || session_id < 0) {
		k_work_submit_to_queue(zperf_work_q[0].queue, work);
	} else {
		k_work_submit_to_queue(zperf_work_q[proto * SESSION_INDEX + session_id].queue,
				       work);
	}
#else
	ARG_UNUSED(proto);
	ARG_UNUSED(session_id);

	k_work_submit_to_queue(&zperf_work_q, work);
#endif
}

static int zperf_init(void)
{
#if defined(CONFIG_ZPERF_SESSION_PER_THREAD)

	ARRAY_FOR_EACH(zperf_work_q, i) {
		struct k_work_queue_config cfg = {
			.no_yield = false,
		};

		zperf_work_q[i].start_event = &start_event;

#define MAX_NAME_LEN sizeof("zperf_work_q[xxx]")
		char name[MAX_NAME_LEN];

		snprintk(name, sizeof(name), "zperf_work_q[%zd]", i);
		cfg.name = name;

		k_work_queue_init(zperf_work_q[i].queue);

		k_work_queue_start(zperf_work_q[i].queue,
				   zperf_work_q[i].stack,
				   zperf_work_q[i].stack_size,
				   ZPERF_WORK_Q_THREAD_PRIORITY,
				   &cfg);
	}

#else /* CONFIG_ZPERF_SESSION_PER_THREAD */

	k_work_queue_init(&zperf_work_q);
	k_work_queue_start(&zperf_work_q, zperf_work_q_stack,
			   K_KERNEL_STACK_SIZEOF(zperf_work_q_stack),
			   ZPERF_WORK_Q_THREAD_PRIORITY,
			   NULL);
	k_thread_name_set(zperf_work_q.thread_id, "zperf_work_q");

#endif /* CONFIG_ZPERF_SESSION_PER_THREAD */

	if (IS_ENABLED(CONFIG_NET_UDP)) {
		zperf_udp_uploader_init();
	}
	if (IS_ENABLED(CONFIG_NET_TCP)) {
		zperf_tcp_uploader_init();
	}
	if (IS_ENABLED(CONFIG_NET_ZPERF_RAW_TX)) {
		zperf_raw_uploader_init();
	}

	/* The session table belongs to the iperf2 receivers and uploaders */
	if (IS_ENABLED(CONFIG_NET_ZPERF_IPERF2) &&
	    (IS_ENABLED(CONFIG_NET_ZPERF_SERVER) ||
	     IS_ENABLED(CONFIG_ZPERF_SESSION_PER_THREAD))) {
		zperf_session_init();
	}

	if (IS_ENABLED(CONFIG_NET_SHELL)) {
		zperf_shell_init();
	}

	return 0;
}

SYS_INIT(zperf_init, APPLICATION, CONFIG_KERNEL_INIT_PRIORITY_DEFAULT);
