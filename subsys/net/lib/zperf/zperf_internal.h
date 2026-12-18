/*
 * Copyright (c) 2016 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef __ZPERF_INTERNAL_H
#define __ZPERF_INTERNAL_H

#include <limits.h>
#include <zephyr/net/net_ip.h>
#include <zephyr/net/zperf.h>
#include <zephyr/shell/shell.h>
#include <zephyr/sys/__assert.h>

#define IP6PREFIX_STR2(s) #s
#define IP6PREFIX_STR(p) IP6PREFIX_STR2(p)

#define MY_PREFIX_LEN 64
#define MY_PREFIX_LEN_STR IP6PREFIX_STR(MY_PREFIX_LEN)

/* Note that you can set local endpoint address in config file */
#if defined(CONFIG_NET_IPV6) && defined(CONFIG_NET_CONFIG_SETTINGS)
#define MY_IP6ADDR CONFIG_NET_CONFIG_MY_IPV6_ADDR
#define DST_IP6ADDR CONFIG_NET_CONFIG_PEER_IPV6_ADDR
#define MY_IP6ADDR_SET
#else
#define MY_IP6ADDR NULL
#define DST_IP6ADDR NULL
#endif

#if defined(CONFIG_NET_IPV4) && defined(CONFIG_NET_CONFIG_SETTINGS)
#define MY_IP4ADDR CONFIG_NET_CONFIG_MY_IPV4_ADDR
#define DST_IP4ADDR CONFIG_NET_CONFIG_PEER_IPV4_ADDR
#define MY_IP4ADDR_SET
#else
#define MY_IP4ADDR NULL
#define DST_IP4ADDR NULL
#endif

#define PACKET_SIZE_MAX CONFIG_NET_ZPERF_MAX_PACKET_SIZE

#define MY_SRC_PORT 50000
/* The port each iperf version listens on by default */
#if defined(CONFIG_NET_ZPERF_IPERF3)
#define DEF_PORT 5201
#define ZPERF_PROTOCOL "iperf3"
#else
#define DEF_PORT 5001
#define ZPERF_PROTOCOL "iperf2"
#endif
#define DEF_PORT_STR STRINGIFY(DEF_PORT)

/* Upload defaults */
#define DEF_DURATION_SECONDS 1
#define DEF_DURATION_SECONDS_STR STRINGIFY(DEF_DURATION_SECONDS)
#define DEF_PACKET_SIZE 256
#define DEF_PACKET_SIZE_STR STRINGIFY(DEF_PACKET_SIZE)
#define DEF_RATE_KBPS 10
#define DEF_RATE_KBPS_STR STRINGIFY(DEF_RATE_KBPS)

#define ZPERF_VERSION "1.1"

enum session_proto {
	SESSION_UDP = 0,
	SESSION_TCP = 1,
	SESSION_RAW = 2,
	SESSION_PROTO_END
};

struct zperf_udp_datagram {
	uint32_t id;
	uint32_t tv_sec;
	uint32_t tv_usec;
#ifndef CONFIG_NET_ZPERF_LEGACY_HEADER_COMPAT
	uint32_t id2;
#endif
} __packed;

BUILD_ASSERT(sizeof(struct zperf_udp_datagram) <= PACKET_SIZE_MAX, "Invalid PACKET_SIZE_MAX");

#define ZPERF_FLAGS_VERSION1      0x80000000
#define ZPERF_FLAGS_EXTEND        0x40000000
#define ZPERF_FLAGS_UDPTESTS      0x20000000
#define ZPERF_FLAGS_SEQNO64B      0x08000000

struct zperf_client_hdr_v1 {
	int32_t flags;
	int32_t num_of_threads;
	int32_t port;
	int32_t buffer_len;
	int32_t bandwidth;
	int32_t num_of_bytes;
};

struct zperf_server_hdr {
	int32_t flags;
	int32_t total_len1;
	int32_t total_len2;
	int32_t stop_sec;
	int32_t stop_usec;
	int32_t error_cnt;
	int32_t outorder_cnt;
	int32_t datagrams;
	int32_t jitter1;
	int32_t jitter2;
};

struct zperf_async_upload_context {
	struct k_work work;
	struct zperf_upload_params param;
	zperf_callback callback;
	void *user_data;
};

static inline uint32_t time_delta(uint32_t ts, uint32_t t)
{
	return (t >= ts) ? (t - ts) : (ULONG_MAX - ts + t);
}

int zperf_get_ipv6_addr(char *host, char *prefix_str, struct net_in6_addr *addr);
struct net_sockaddr_in6 *zperf_get_sin6(void);

int zperf_get_ipv4_addr(char *host, struct net_in_addr *addr);
struct net_sockaddr_in *zperf_get_sin(void);

extern void connect_ap(char *ssid);

struct zperf_work {
	struct k_work_q *queue;
	struct z_thread_stack_element *stack;
	struct k_event *start_event;
	size_t stack_size;
};

#define START_EVENT 0x0001
extern void start_jobs(void);
extern struct zperf_work *get_queue(enum session_proto proto, int session_id);

/* if_name, when not NULL or empty, is the interface to bind the socket to
 * before it is connected.
 */
int zperf_prepare_upload_sock(const struct net_sockaddr *peer_addr, uint8_t tos,
			      int priority, int tcp_nodelay, int proto, const char *if_name);

uint32_t zperf_packet_duration(uint32_t packet_size, uint32_t rate_in_kbps);

/* Set up a UDP upload socket for the number of datagrams per send call the
 * upload asks for. Return that number, limited to what the send buffer and
 * the stack take, 1 when each call sends one datagram, or a negative error.
 * With more than one, *buf is set to the send buffer, which only one upload
 * uses at a time: -EBUSY if another upload has it. The caller hands it back
 * with zperf_udp_gso_release().
 */
int zperf_udp_gso_setup(int sock, const struct zperf_upload_params *param,
			uint32_t packet_size, uint8_t **buf);

/* Release the send buffer of an upload that zperf_udp_gso_setup() set up
 * for segments datagrams per call.
 */
void zperf_udp_gso_release(int segments);

/* Set up an upload socket of protocol proto for zero-copy sends if the
 * upload asks for them. Return 1 if it does, 0 if not, or a negative error:
 * -EBUSY if another upload sends with zero copy, -EINVAL if a UDP upload
 * also asks for several datagrams per call, -ENOTSUP without zero-copy
 * support. With 1, the caller fills each buffer it gets from zperf_zc_buf(),
 * sends it with zperf_zc_send() and ends with zperf_zc_release().
 */
int zperf_zc_setup(int sock, const struct zperf_upload_params *param, int proto);

/* Get the next buffer to fill, once the stack is done with the sends from
 * it. The buffer is aligned for any object. Return 0, or -ETIMEDOUT if the
 * sends do not complete within a second.
 */
int zperf_zc_buf(int sock, uint8_t **buf);

/* Send data from the buffer that zperf_zc_buf() gave last, without copying
 * it. Several calls may send parts of it. Return as zsock_send() does.
 */
ssize_t zperf_zc_send(int sock, const uint8_t *buf, size_t len);

/* Wait for the sends in progress of an upload that zperf_zc_setup() set up
 * as zc, and release the buffers.
 */
void zperf_zc_release(int sock, int zc);

void zperf_async_work_submit(enum session_proto proto, int session_id, struct k_work *work);

/* What zperf_api.c calls to do the work of the public functions of the same
 * names. It has checked the arguments.
 */
int zperf_iperf2_udp_upload(const struct zperf_upload_params *param,
			    struct zperf_results *result);
int zperf_iperf2_tcp_upload(const struct zperf_upload_params *param,
			    struct zperf_results *result);
int zperf_iperf2_udp_upload_async(const struct zperf_upload_params *param,
				  zperf_callback callback, void *user_data);
int zperf_iperf2_tcp_upload_async(const struct zperf_upload_params *param,
				  zperf_callback callback, void *user_data);
int zperf_iperf2_udp_download(const struct zperf_download_params *param,
			      zperf_callback callback, void *user_data);
int zperf_iperf2_tcp_download(const struct zperf_download_params *param,
			      zperf_callback callback, void *user_data);
int zperf_iperf2_udp_download_stop(void);
int zperf_iperf2_tcp_download_stop(void);

int zperf_iperf3_udp_upload(const struct zperf_upload_params *param,
			    struct zperf_results *result);
int zperf_iperf3_tcp_upload(const struct zperf_upload_params *param,
			    struct zperf_results *result);
int zperf_iperf3_udp_upload_async(const struct zperf_upload_params *param,
				  zperf_callback callback, void *user_data);
int zperf_iperf3_tcp_upload_async(const struct zperf_upload_params *param,
				  zperf_callback callback, void *user_data);
int zperf_iperf3_udp_download(const struct zperf_download_params *param,
			      zperf_callback callback, void *user_data);
int zperf_iperf3_tcp_download(const struct zperf_download_params *param,
			      zperf_callback callback, void *user_data);
int zperf_iperf3_udp_download_stop(void);
int zperf_iperf3_tcp_download_stop(void);

void zperf_udp_uploader_init(void);
void zperf_tcp_uploader_init(void);
void zperf_raw_uploader_init(void);

void zperf_shell_init(void);

#endif /* __ZPERF_INTERNAL_H */
