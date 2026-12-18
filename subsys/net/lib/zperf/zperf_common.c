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

	ifaddr = net_if_ipv6_addr_add(net_if_get_default(),
				      addr, NET_ADDR_MANUAL, 0);
	if (!ifaddr) {
		NET_ERR("Cannot set IPv6 address %s", host);
		return -EINVAL;
	}

	prefix = net_if_ipv6_prefix_add(net_if_get_default(),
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
	int ret;

	if (!host) {
		return -EINVAL;
	}

	ret = net_addr_pton(NET_AF_INET, host, addr);
	if (ret < 0) {
		return -EINVAL;
	}

	ifaddr = net_if_ipv4_addr_add(net_if_get_default(),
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

#if defined(CONFIG_NET_SOCKETS_ZEROCOPY)
#define ZC_BUF_COUNT CONFIG_NET_ZPERF_ZEROCOPY_BUF_COUNT

/* The clients build their headers in place, with 32-bit fields among them */
#define ZC_BUF_ALIGN __alignof__(z_max_align_t)
#define ZC_BUF_SIZE  ROUND_UP(PACKET_SIZE_MAX, ZC_BUF_ALIGN)

/* Sends whose completion has not been read yet, at most: one bit each in
 * zc_done
 */
#define ZC_ID_WINDOW NUM_BITS(zc_done)

/* How long to wait for the stack to be done with a send */
#define ZC_WAIT K_SECONDS(1)

/* The buffers of zero-copy sends, for one upload at a time. An upload fills
 * them in turn and sends each with one or more calls, as a TCP send can take
 * part of the data. A buffer is filled again only once every send up to the
 * last one from it has completed.
 */
static uint8_t zc_bufs[ZC_BUF_COUNT][ZC_BUF_SIZE] __aligned(ZC_BUF_ALIGN);
static uint32_t zc_buf_last_id[ZC_BUF_COUNT];
static bool zc_buf_used[ZC_BUF_COUNT];
static int zc_cur;

/* The socket counts its zero-copy sends from 0. Every send before
 * zc_done_id has completed, and bit n of zc_done is set when send
 * zc_done_id + n has.
 */
static uint32_t zc_next_id;
static uint32_t zc_done_id;
static uint64_t zc_done;

static uint32_t zc_copied;
static atomic_t zc_bufs_taken;

static void zc_complete(uint32_t first, uint32_t last)
{
	uint32_t id = first;

	while (true) {
		uint32_t bit = id - zc_done_id;

		if (bit < ZC_ID_WINDOW) {
			zc_done |= BIT64(bit);
		}

		if (id == last) {
			break;
		}

		id++;
	}

	while ((zc_done & BIT64(0)) != 0U) {
		zc_done >>= 1;
		zc_done_id++;
	}
}

/* Read the notifications in the error queue. Return the number read. */
static int zc_read_completions(int sock)
{
	uint8_t control[NET_CMSG_SPACE(sizeof(struct net_sock_extended_err) +
				       sizeof(struct net_sockaddr_in6))]
		__aligned(__alignof__(struct net_cmsghdr));
	int count = 0;

	while (true) {
		struct net_msghdr msg = { 0 };
		struct net_sock_extended_err ee;
		struct net_cmsghdr *cmsg;

		msg.msg_control = control;
		msg.msg_controllen = sizeof(control);

		if (zsock_recvmsg(sock, &msg, ZSOCK_MSG_ERRQUEUE) < 0) {
			break;
		}

		count++;

		cmsg = NET_CMSG_FIRSTHDR(&msg);
		if (cmsg == NULL || cmsg->cmsg_len < NET_CMSG_LEN(sizeof(ee))) {
			continue;
		}

		memcpy(&ee, NET_CMSG_DATA(cmsg), sizeof(ee));
		if (ee.ee_origin != ZSOCK_SO_EE_ORIGIN_ZEROCOPY || ee.ee_errno != 0U) {
			continue;
		}

		if (ee.ee_code == ZSOCK_SO_EE_CODE_ZEROCOPY_COPIED) {
			zc_copied += ee.ee_data - ee.ee_info + 1U;
		}

		zc_complete(ee.ee_info, ee.ee_data);
	}

	return count;
}

/* Wait until a notification is queued, or the time is up */
static void zc_poll(int sock, k_timepoint_t end)
{
	struct zsock_pollfd pfd = {
		.fd = sock,
		/* POLLERR is reported without asking for it */
		.events = 0,
	};
	k_timeout_t left = sys_timepoint_timeout(end);

	(void)zsock_poll(&pfd, 1, (int)k_ticks_to_ms_ceil32(left.ticks));
}

static bool zc_buf_free(int i)
{
	/* No send from it, or every send up to its last one has completed */
	return !zc_buf_used[i] || (int32_t)(zc_buf_last_id[i] - zc_done_id) < 0;
}

static bool zc_window_open(int unused)
{
	ARG_UNUSED(unused);

	return zc_next_id - zc_done_id < ZC_ID_WINDOW;
}

static bool zc_all_done(int unused)
{
	ARG_UNUSED(unused);

	return zc_done_id == zc_next_id;
}

/* Read completions until done(arg) holds. Return 0, or -ETIMEDOUT if it
 * does not within ZC_WAIT.
 */
static int zc_wait_for(int sock, bool (*done)(int arg), int arg)
{
	k_timepoint_t end = sys_timepoint_calc(ZC_WAIT);

	while (!done(arg)) {
		if (zc_read_completions(sock) > 0) {
			continue;
		}

		if (sys_timepoint_expired(end)) {
			return -ETIMEDOUT;
		}

		zc_poll(sock, end);
	}

	return 0;
}

int zperf_zc_setup(int sock, const struct zperf_upload_params *param, int proto)
{
	int one = 1;

	if (!param->options.zerocopy) {
		return 0;
	}

	if (proto == NET_IPPROTO_UDP && param->options.udp_segments > 1U) {
		NET_ERR("Zero copy cannot be combined with several datagrams per call");
		return -EINVAL;
	}

	if (!atomic_cas(&zc_bufs_taken, 0, 1)) {
		NET_ERR("Another upload sends with zero copy");
		return -EBUSY;
	}

	if (zsock_setsockopt(sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_ZEROCOPY, &one, sizeof(one)) < 0) {
		int ret = -errno;

		NET_ERR("Cannot set SO_ZEROCOPY (%d)", -ret);
		atomic_clear(&zc_bufs_taken);
		return ret;
	}

	(void)memset(zc_bufs, 'z', sizeof(zc_bufs));
	(void)memset(zc_buf_used, 0, sizeof(zc_buf_used));
	zc_cur = ZC_BUF_COUNT - 1;
	zc_next_id = 0U;
	zc_done_id = 0U;
	zc_done = 0U;
	zc_copied = 0U;

	return 1;
}

int zperf_zc_buf(int sock, uint8_t **buf)
{
	int next = (zc_cur + 1) % ZC_BUF_COUNT;
	int ret;

	ret = zc_wait_for(sock, zc_buf_free, next);
	if (ret < 0) {
		NET_ERR("Zero-copy sends before %u did not complete", zc_buf_last_id[next] + 1U);
		return ret;
	}

	zc_cur = next;
	zc_buf_used[next] = false;
	*buf = zc_bufs[next];

	return 0;
}

ssize_t zperf_zc_send(int sock, const uint8_t *buf, size_t len)
{
	k_timepoint_t end;
	ssize_t ret;

	if (zc_wait_for(sock, zc_window_open, 0) < 0) {
		NET_ERR("Zero-copy send %u did not complete", zc_done_id);
		errno = ETIMEDOUT;
		return -1;
	}

	end = sys_timepoint_calc(ZC_WAIT);

	while (true) {
		ret = zsock_send(sock, buf, len, ZSOCK_MSG_ZEROCOPY);
		if (ret >= 0) {
			zc_buf_last_id[zc_cur] = zc_next_id;
			zc_buf_used[zc_cur] = true;
			zc_next_id++;
			break;
		}

		/* ENOBUFS: every notification is taken, by sends in progress
		 * or by completions not read yet.
		 */
		if (errno != ENOBUFS || sys_timepoint_expired(end)) {
			break;
		}

		if (zc_read_completions(sock) == 0) {
			zc_poll(sock, end);
		}
	}

	return ret;
}

void zperf_zc_release(int sock, int zc)
{
	if (zc <= 0) {
		return;
	}

	(void)zc_wait_for(sock, zc_all_done, 0);

	if (zc_copied > 0U) {
		NET_WARN("The stack copied %u of %u zero-copy sends", zc_copied, zc_next_id);
	}

	if (!zc_all_done(0)) {
		/* The stack may still read them, so no other upload gets them */
		NET_ERR("%u zero-copy sends did not complete, the buffers stay taken",
			zc_next_id - zc_done_id);
		return;
	}

	atomic_clear(&zc_bufs_taken);
}
#else
int zperf_zc_setup(int sock, const struct zperf_upload_params *param, int proto)
{
	ARG_UNUSED(sock);
	ARG_UNUSED(proto);

	if (!param->options.zerocopy) {
		return 0;
	}

	NET_ERR("Zero-copy sends are not supported");

	return -ENOTSUP;
}

int zperf_zc_buf(int sock, uint8_t **buf)
{
	ARG_UNUSED(sock);
	ARG_UNUSED(buf);

	return -ENOTSUP;
}

ssize_t zperf_zc_send(int sock, const uint8_t *buf, size_t len)
{
	ARG_UNUSED(sock);
	ARG_UNUSED(buf);
	ARG_UNUSED(len);

	errno = ENOTSUP;

	return -1;
}

void zperf_zc_release(int sock, int zc)
{
	ARG_UNUSED(sock);
	ARG_UNUSED(zc);
}
#endif /* CONFIG_NET_SOCKETS_ZEROCOPY */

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
