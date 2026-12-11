/** @file
 @brief Network stack private header

 This is not to be included by the application.
 */

/*
 * Copyright (c) 2016 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_SUBSYS_NET_IP_NET_PRIVATE_H_
#define ZEPHYR_SUBSYS_NET_IP_NET_PRIVATE_H_

#include <errno.h>
#include <zephyr/sys/printk.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/net/net_context.h>
#include <zephyr/net/net_pkt.h>
#include <zephyr/net/icmp.h>
#include <zephyr/net/net_core.h>
#include <zephyr/kernel/dedicated_workq.h>

/* The network stack submits its timers and deferred work with
 * net_work_submit(), net_work_schedule() and net_work_reschedule(). They use
 * a dedicated networking work queue if CONFIG_NET_DEDICATED_WORKQUEUE is
 * enabled and the system work queue otherwise.
 */
K_DEDICATED_WORK_QUEUE_DECLARE(net, NET);

#ifdef CONFIG_NET_MGMT_EVENT_INFO

#include <zephyr/net/net_event.h>

#ifdef CONFIG_NET_L2_WIFI_MGMT
/* For struct wifi_scan_result */
#include <zephyr/net/wifi_mgmt.h>
#endif /* CONFIG_NET_L2_WIFI_MGMT */

#define DEFAULT_NET_EVENT_INFO_SIZE CONFIG_NET_MGMT_EVENT_INFO_DEFAULT_DATA_SIZE
/* NOTE: Update this union with all *big* event info structs */
union net_mgmt_events {
#if defined(CONFIG_NET_DHCPV4)
	struct net_if_dhcpv4 dhcpv4;
#endif /* CONFIG_NET_DHCPV4 */
#if defined(CONFIG_NET_DHCPV6)
	struct net_if_dhcpv6 dhcpv6;
#endif /* CONFIG_NET_DHCPV6 */
#if defined(CONFIG_NET_L2_WIFI_MGMT)
	union wifi_mgmt_events wifi;
#endif /* CONFIG_NET_L2_WIFI_MGMT */
#if defined(CONFIG_NET_IPV6)
	struct net_event_ipv6_prefix ipv6_prefix;
#if defined(CONFIG_NET_IPV6_ROUTE)
	struct net_event_ipv6_route ipv6_route;
#endif /* CONFIG_NET_IPV6_ROUTE */
#endif /* CONFIG_NET_IPV6 */
#if defined(CONFIG_NET_IPV4_ROUTE)
	struct net_event_ipv4_route ipv4_route;
#endif /* CONFIG_NET_IPV4_ROUTE */
#if defined(CONFIG_NET_HOSTNAME_ENABLE)
	struct net_event_l4_hostname hostname;
#endif /* CONFIG_NET_HOSTNAME_ENABLE */
	char default_event[DEFAULT_NET_EVENT_INFO_SIZE];
};

#define NET_EVENT_INFO_MAX_SIZE sizeof(union net_mgmt_events)

#endif

#include "connection.h"

/*
 * Wait for an event like net_mgmt_event_wait() or, when iface is not NULL,
 * net_mgmt_event_wait_on_iface(), and copy the event info to buf before the
 * waiter is woken. On input *length is the size of buf, on output the length
 * of the event info, which can be larger than the part copied to buf.
 */
int net_mgmt_event_wait_copy(struct net_if *iface, uint64_t mgmt_event_mask, uint64_t *raised_event,
			     struct net_if **event_iface, void *buf, size_t *length,
			     k_timeout_t timeout);

extern void net_if_init(void);
extern void net_if_post_init(void);
extern void net_if_stats_reset(struct net_if *iface);
extern void net_if_stats_reset_all(void);
extern const char *net_if_oper_state2str(enum net_if_oper_state state);
extern void net_process_rx_packet(struct net_pkt *pkt);
struct net_gro;
extern void net_process_rx_packet_gro(struct net_pkt *pkt, struct net_gro *gro);
extern void net_core_gro_ip_input(struct net_pkt *pkt);
extern void net_process_tx_packet(struct net_pkt *pkt);
extern bool net_if_users_get(struct net_if *iface);
extern void net_if_users_put(struct net_if *iface);
extern void net_if_users_wait(struct net_if *iface);

/* Close the TCP connections of an interface that is being removed and detach
 * the other contexts from it. A context bound to the interface fails with
 * -ENODEV afterwards, any other context uses the default interface until it
 * selects one again. Call it after the default interface was changed.
 */
extern void net_context_iface_removed(struct net_if *iface);

extern struct net_if_addr *net_if_ipv4_addr_get_first_by_index(int ifindex);

extern enum net_verdict net_icmp_call_ipv4_handlers(struct net_pkt *pkt,
						    struct net_ipv4_hdr *ipv4_hdr,
						    struct net_icmp_hdr *icmp_hdr);
extern enum net_verdict net_icmp_call_ipv6_handlers(struct net_pkt *pkt,
						    struct net_ipv6_hdr *ipv6_hdr,
						    struct net_icmp_hdr *icmp_hdr);

extern struct net_if *net_ipip_get_virtual_interface(struct net_if *input_iface);

/* True in a net_mgmt event callback or on the work queue delivering net_mgmt events */
extern bool net_mgmt_is_event_context(void);

/* Wait until the events posted before the call have been delivered to the
 * callbacks. It blocks, so it needs a thread, and it must not be called with a
 * lock held that a callback takes. Without CONFIG_NET_MGMT_EVENT_QUEUE only a
 * batch of callbacks that is already running is waited for. It returns
 * -EDEADLK from a callback or from the work queue delivering the events, which
 * is the system work queue with CONFIG_NET_MGMT_EVENT_SYSTEM_WORKQUEUE.
 */
extern int net_mgmt_event_barrier(void);

/* Stop the DHCPv6 client of an interface that is being removed. In contrast
 * to net_dhcpv6_stop() it keeps the setting that decides whether a Router
 * Advertisement may start the client, so the client can start again when the
 * interface is registered the next time.
 */
extern void net_dhcpv6_iface_removed(struct net_if *iface);

/* Stop the DHCPv4 client of an interface that is being removed and forget its
 * address. net_dhcpv4_stop() keeps the address, so that the client can ask for
 * it again when it is started, but a removed interface may come back in
 * another network.
 */
extern void net_dhcpv4_iface_removed(struct net_if *iface);

/* Leave the promiscuous mode of an interface that is being removed. In
 * contrast to net_promisc_mode_off() the device is not asked to change its
 * mode, as it may be gone.
 */
extern void net_promisc_iface_removed(struct net_if *iface);

#if defined(CONFIG_NET_STATISTICS_VIA_PROMETHEUS)
extern void net_stats_prometheus_init(struct net_if *iface);
#else
static inline void net_stats_prometheus_init(struct net_if *iface)
{
	ARG_UNUSED(iface);
}
#endif /* CONFIG_NET_STATISTICS_VIA_PROMETHEUS */

#if defined(CONFIG_NET_SOCKETS_SERVICE)
extern void socket_service_init(void);
#else
static inline void socket_service_init(void) { }
#endif

#if defined(CONFIG_NET_NATIVE) || defined(CONFIG_NET_OFFLOAD)
extern void net_pkt_init(void);
#else
static inline void net_pkt_init(void) { }
#endif

/**
 * @brief Get views of a part of the data of a packet.
 *
 * Each view is a buffer without data of its own that points into one buffer
 * of @p src and holds a reference on it, so the data stays allocated until
 * the view is freed, even after @p src drops the buffer. The data must not be
 * written through a view, and the views have no headroom or tailroom.
 * Neither @p src nor its cursor change.
 *
 * @param src Packet whose data the views point into.
 * @param pos Offset of the first byte in the data of @p src.
 * @param len Number of bytes, more than zero.
 * @param max_frags Largest number of views to return.
 *
 * @return Frag chain of views covering @p len bytes from @p pos, or NULL
 *         when the range needs more than @p max_frags views, a buffer of
 *         @p src holds too many references already, @p src is too short or
 *         no view is free. Nothing stays allocated when NULL is returned.
 */
struct net_buf *net_pkt_get_view(struct net_pkt *src, size_t pos, size_t len, size_t max_frags);

/* How long the allocation of one segment may wait at most, as long as a
 * separate datagram waits in net_context.
 */
#define NET_GSO_BUF_TIMEOUT K_SECONDS(1)

/* As net_if_try_send_data(). If a block could not be split at all, the
 * verdict is NET_DROP and err is set to the reason. err is not changed
 * otherwise.
 */
extern enum net_verdict net_if_try_send_data_err(struct net_if *iface, struct net_pkt *pkt,
						 k_timeout_t timeout, int *err);

#if defined(CONFIG_NET_GSO)
/* Length of the headers every segment of the block pkt starts with: the IP
 * header with its options or extension headers and the UDP or TCP header,
 * TCP options included. 0 if pkt is not a block or too short.
 */
extern size_t net_gso_hdr_len(struct net_pkt *pkt);

/* Length of the largest segment of a block, IP header included */
static inline size_t net_gso_max_segment_len(struct net_pkt *pkt)
{
	return net_gso_hdr_len(pkt) + net_pkt_gso_size(pkt);
}

/* Copy the attributes a clone gets, but not the data, from pkt to dst */
extern void net_pkt_copy_attributes(struct net_pkt *pkt, struct net_pkt *dst);

/* Append buffers for size bytes, which take exactly size bytes of writes */
extern int net_pkt_alloc_buffer_exact(struct net_pkt *pkt, size_t size, k_timeout_t timeout);

/* Called for every segment made from a block. The callback owns the
 * segment.
 */
typedef void (*net_gso_deliver_t)(struct net_pkt *seg, void *user_data);

/* Number of segments pkt stands for, 1 if it is not a block. */
extern uint16_t net_gso_segment_count(struct net_pkt *pkt);

/* Is pkt a block that iface cannot take as it is? */
extern bool net_gso_needs_split(struct net_if *iface, struct net_pkt *pkt);

/* Count count datagrams of the family of pkt as IP sent on its interface */
extern void net_gso_update_sent_stats(struct net_pkt *pkt, size_t count);

/* Count count datagrams of the family of blk as IP drops on its interface */
extern void net_gso_update_drop_stats(struct net_pkt *blk, size_t count);

/* Split the block blk into segments and pass each to deliver. timeout limits
 * the waiting for packets and buffers in the whole split, and
 * NET_GSO_BUF_TIMEOUT the waiting for one segment.
 *
 * Without keep_block, payload buffers are moved to the segments when a
 * segment starts and ends on buffer boundaries, and copied otherwise.
 * Returns 0 when the block was consumed. If a segment could not be made, the
 * ones before it stay delivered and the rest are counted as IP drops. If it
 * was the first one, a negative errno is returned, nothing is counted and
 * the caller still owns the block, which is then only good for freeing.
 *
 * With keep_block, the block is never freed and its data and cursor are left
 * unchanged. Returns a negative errno if a segment could not be made.
 */
extern int net_gso_segment(struct net_pkt *blk, bool keep_block, k_timeout_t timeout,
			   net_gso_deliver_t deliver, void *user_data);
#else
static inline size_t net_gso_max_segment_len(struct net_pkt *pkt)
{
	ARG_UNUSED(pkt);

	return 0U;
}

typedef void (*net_gso_deliver_t)(struct net_pkt *seg, void *user_data);

static inline uint16_t net_gso_segment_count(struct net_pkt *pkt)
{
	ARG_UNUSED(pkt);

	return 1U;
}

static inline bool net_gso_needs_split(struct net_if *iface, struct net_pkt *pkt)
{
	ARG_UNUSED(iface);
	ARG_UNUSED(pkt);

	return false;
}

static inline void net_gso_update_sent_stats(struct net_pkt *pkt, size_t count)
{
	ARG_UNUSED(pkt);
	ARG_UNUSED(count);
}

static inline void net_gso_update_drop_stats(struct net_pkt *blk, size_t count)
{
	ARG_UNUSED(blk);
	ARG_UNUSED(count);
}

static inline int net_gso_segment(struct net_pkt *blk, bool keep_block, k_timeout_t timeout,
				  net_gso_deliver_t deliver, void *user_data)
{
	ARG_UNUSED(blk);
	ARG_UNUSED(keep_block);
	ARG_UNUSED(timeout);
	ARG_UNUSED(deliver);
	ARG_UNUSED(user_data);

	return -ENOTSUP;
}
#endif /* CONFIG_NET_GSO */

#if defined(CONFIG_NET_CONTEXT)
extern const char *net_context_state(struct net_context *context);
extern bool net_context_is_reuseaddr_set(struct net_context *context);
extern bool net_context_is_reuseport_set(struct net_context *context);
extern bool net_context_is_v6only_set(struct net_context *context);
extern bool net_context_is_recv_pktinfo_set(struct net_context *context);
extern bool net_context_is_recv_hoplimit_set(struct net_context *context);
extern bool net_context_is_timestamping_set(struct net_context *context);
int net_context_get_local_addr(struct net_context *context,
			       struct net_sockaddr *addr,
			       net_socklen_t *addrlen);
#else
static inline const char *net_context_state(struct net_context *context)
{
	ARG_UNUSED(context);
	return NULL;
}
static inline bool net_context_is_reuseaddr_set(struct net_context *context)
{
	ARG_UNUSED(context);
	return false;
}
static inline bool net_context_is_reuseport_set(struct net_context *context)
{
	ARG_UNUSED(context);
	return false;
}
static inline bool net_context_is_v6only_set(struct net_context *context)
{
	ARG_UNUSED(context);
	return !IS_ENABLED(CONFIG_NET_IPV4_MAPPING_TO_IPV6);
}
static inline bool net_context_is_recv_pktinfo_set(struct net_context *context)
{
	ARG_UNUSED(context);
	return false;
}
static inline bool net_context_is_recv_hoplimit_set(struct net_context *context)
{
	ARG_UNUSED(context);
	return false;
}
static inline bool net_context_is_timestamping_set(struct net_context *context)
{
	ARG_UNUSED(context);
	return false;
}

static inline int net_context_get_local_addr(struct net_context *context,
					     struct net_sockaddr *addr,
					     net_socklen_t *addrlen)
{
	ARG_UNUSED(context);
	ARG_UNUSED(addr);
	ARG_UNUSED(addrlen);

	return -ENOTSUP;
}
#endif

#if defined(CONFIG_MDNS_RESPONDER)
extern void mdns_init_responder(void);
#else
static inline void mdns_init_responder(void) { }
#endif /* CONFIG_MDNS_RESPONDER */

#if defined(CONFIG_DNS_RESOLVER)
#include <zephyr/net/dns_resolve.h>
extern int dns_resolve_name_internal(struct dns_resolve_context *ctx,
				     const char *query,
				     enum dns_query_type type,
				     uint16_t *dns_id,
				     dns_resolve_cb_t cb,
				     void *user_data,
				     int32_t timeout,
				     bool use_cache);
#include <zephyr/net/socket_service.h>
extern int dns_resolve_init_with_svc(struct dns_resolve_context *ctx,
				     const char *servers[],
				     const struct net_sockaddr *servers_sa[],
				     const struct net_socket_service_desc *svc,
				     uint16_t port, int interfaces[]);
#endif /* CONFIG_DNS_RESOLVER */

#if defined(CONFIG_NET_TEST)
extern void loopback_enable_address_swap(bool swap_addresses);
#endif /* CONFIG_NET_TEST */

#if defined(CONFIG_NET_NATIVE)
enum net_verdict net_ipv4_input(struct net_pkt *pkt);
enum net_verdict net_ipv6_input(struct net_pkt *pkt);
extern void net_tc_tx_init(void);
extern void net_tc_rx_init(void);
#else
static inline enum net_verdict net_ipv4_input(struct net_pkt *pkt)
{
	ARG_UNUSED(pkt);

	return NET_CONTINUE;
}

static inline enum net_verdict net_ipv6_input(struct net_pkt *pkt)
{
	ARG_UNUSED(pkt);

	return NET_CONTINUE;
}

static inline void net_tc_tx_init(void) { }
static inline void net_tc_rx_init(void) { }
#endif
enum net_verdict net_tc_try_submit_to_tx_queue(uint8_t tc, struct net_pkt *pkt,
					       k_timeout_t timeout);
extern enum net_verdict net_tc_submit_to_rx_queue(uint8_t tc, struct net_pkt *pkt);
extern int net_tc_tx_thread_priority(int tc);
extern int net_tc_rx_thread_priority(int tc);
static inline bool net_tc_tx_is_immediate(int tc, int prio)
{
	ARG_UNUSED(prio);
	bool high_prio = (tc == NET_TC_TX_EFFECTIVE_COUNT - 1);
	bool skipping = IS_ENABLED(CONFIG_NET_TC_TX_SKIP_FOR_HIGH_PRIO);
	bool no_queues = (0 == NET_TC_TX_COUNT);

	return no_queues || (high_prio && skipping);
}
static inline bool net_tc_rx_is_immediate(int tc, int prio)
{
	ARG_UNUSED(prio);
	bool high_prio = (tc == NET_TC_RX_EFFECTIVE_COUNT - 1);
	bool skipping = IS_ENABLED(CONFIG_NET_TC_RX_SKIP_FOR_HIGH_PRIO);
	bool no_queues = (0 == NET_TC_RX_COUNT);

	return no_queues || (high_prio && skipping);
}
extern enum net_verdict net_promisc_mode_input(struct net_pkt *pkt);

char *net_sprint_addr(net_sa_family_t af, const void *addr);

#define net_sprint_ipv4_addr(_addr) net_sprint_addr(NET_AF_INET, _addr)

#define net_sprint_ipv6_addr(_addr) net_sprint_addr(NET_AF_INET6, _addr)

#if defined(CONFIG_COAP)
/**
 * @brief CoAP init function declaration. It belongs here because we don't want
 * to expose it as a public API -- it should only be called once, and only by
 * net_core.
 */
extern void net_coap_init(void);
#else
static inline void net_coap_init(void)
{
	return;
}
#endif

#if defined(CONFIG_QUIC)
/**
 * @brief QUIC init function declaration. It belongs here because we don't want
 * to expose it as a public API -- it should only be called once, and only by
 * net_core.
 */
extern void net_quic_init(void);
#else
#define net_quic_init()
#endif

#if defined(CONFIG_NET_SOCKETS_OBJ_CORE)
struct sock_obj_type_raw_stats {
	uint64_t sent;
	uint64_t received;
};

struct sock_obj {
	struct net_socket_register *reg;
	uint64_t create_time; /* in ticks */
	k_tid_t creator;
	int fd;
	int socket_family;
	int socket_type;
	int socket_proto;
	bool init_done;
	struct k_obj_core obj_core;
	struct sock_obj_type_raw_stats stats;
};
#endif /* CONFIG_NET_SOCKETS_OBJ_CORE */

#if defined(CONFIG_NET_NATIVE_IPV6)
/* Make the lifetime of an IPv6 address infinite and stop its lifetime timer. */
void net_if_ipv6_addr_infinite_lifetime(struct net_if_addr *ifaddr);

/* Deprecate an IPv6 address when its preferred lifetime ends, or make it
 * preferred again when it gets a new one. The address keeps its valid lifetime.
 */
void net_if_ipv6_addr_set_deprecated(struct net_if_addr *ifaddr, bool deprecated);

/* Same as net_if_ipv6_addr_set_deprecated() for a caller that already holds
 * the lock of the interface owning the address.
 */
void net_if_ipv6_addr_set_deprecated_locked(struct net_if *iface, struct net_if_addr *ifaddr,
					    bool deprecated);

/* Time out an IPv6 prefix of the interface if it is there, the addresses with
 * the prefix are left alone.
 */
void net_if_ipv6_prefix_timeout(struct net_if *iface, const struct net_in6_addr *prefix,
				uint8_t len);
#endif

#if defined(CONFIG_NET_IPV6_PE)
/* This is needed by ipv6_pe.c when privacy extension support is enabled */
void net_if_ipv6_start_dad(struct net_if *iface,
			   struct net_if_addr *ifaddr);

/* Same as net_if_ipv6_addr_update_lifetime() for a caller that already
 * holds the lock of the interface owning the address.
 */
void net_if_ipv6_addr_update_lifetime_locked(struct net_if_addr *ifaddr,
					     uint32_t vlifetime);
#endif

#if defined(CONFIG_NET_IPV4_FRAGMENT)
int net_ipv4_send_fragmented_pkt(struct net_if *iface, struct net_pkt *pkt,
				 uint16_t pkt_len, uint16_t mtu);
#endif

#if defined(CONFIG_NET_IPV6_FRAGMENT)
int net_ipv6_send_fragmented_pkt(struct net_if *iface, struct net_pkt *pkt,
				 uint16_t pkt_len, uint16_t mtu);
#endif

extern const char *net_verdict2str(enum net_verdict verdict);
extern const char *net_proto2str(int family, int proto);
extern char *net_byte_to_hex(char *ptr, uint8_t byte, char base, bool pad);
extern char *net_sprint_ll_addr_buf(const uint8_t *ll, uint8_t ll_len,
				    char *buf, int buflen);
extern uint16_t calc_chksum(uint16_t sum_in, const uint8_t *data, size_t len);
extern int net_calc_chksum(struct net_pkt *pkt, uint8_t proto, uint16_t *out_chksum);

/* For the check of a received packet only: a reassembled IPv4 packet with a
 * payload sum is checked from that sum, any other packet as net_calc_chksum().
 */
#if defined(CONFIG_NET_PKT_RX_PAYLOAD_SUM)
extern int net_calc_verify_chksum(struct net_pkt *pkt, uint8_t proto, uint16_t *out_chksum);
#else
static inline int net_calc_verify_chksum(struct net_pkt *pkt, uint8_t proto, uint16_t *out_chksum)
{
	return net_calc_chksum(pkt, proto, out_chksum);
}
#endif /* CONFIG_NET_PKT_RX_PAYLOAD_SUM */

/**
 * @brief Deliver the incoming packet through the recv_cb of the net_context
 *        to the upper layers
 *
 * @param conn		Network connection
 * @param pkt		Network packet
 * @param ip_hdr	Pointer to IP header, optional
 * @param proto_hdr	Pointer to transport layer protocol header, optional
 * @param user_data	User data passed as an argument
 *
 * @return NET_OK	if the packet is consumed through the recv_cb
 *         NET_DROP	if the recv_cb isn't set
 */
enum net_verdict net_context_packet_received(struct net_conn *conn,
					     struct net_pkt *pkt,
					     union net_ip_header *ip_hdr,
					     union net_proto_header *proto_hdr,
					     void *user_data);

#if defined(CONFIG_NET_IPV4)
int net_calc_chksum_ipv4(struct net_pkt *pkt, uint16_t *out_chksum);
#else
#define net_calc_chksum_ipv4(pkt, out_chksum) -ENOTSUP
#endif /* CONFIG_NET_IPV4 */

#if defined(CONFIG_NET_IPV4_IGMP)
/**
 * @brief Initialise the IGMP module for a given interface
 *
 * @param iface		Interface to init IGMP
 */
void net_ipv4_igmp_init(struct net_if *iface);
#endif /* CONFIG_NET_IPV4_IGMP */

#if defined(CONFIG_NET_IPV4_IGMP)
int net_calc_chksum_igmp(struct net_pkt *pkt, uint16_t *out_chksum);
#else
#define net_calc_chksum_igmp(pkt, out_chksum) -ENOTSUP
#endif /* CONFIG_NET_IPV4_IGMP */

static inline int net_calc_chksum_icmpv6(struct net_pkt *pkt, uint16_t *out_chksum)
{
	return net_calc_chksum(pkt, NET_IPPROTO_ICMPV6, out_chksum);
}

static inline int net_calc_chksum_icmpv4(struct net_pkt *pkt, uint16_t *out_chksum)
{
	return net_calc_chksum(pkt, NET_IPPROTO_ICMP, out_chksum);
}

static inline int net_calc_verify_chksum_icmpv4(struct net_pkt *pkt, uint16_t *out_chksum)
{
	return net_calc_verify_chksum(pkt, NET_IPPROTO_ICMP, out_chksum);
}

static inline int net_calc_chksum_udp(struct net_pkt *pkt, uint16_t *out_chksum)
{
	uint16_t chksum = 0;
	int ret;

	ret = net_calc_chksum(pkt, NET_IPPROTO_UDP, &chksum);
	if (ret < 0) {
		return ret;
	}

	if (out_chksum) {
		*out_chksum = (chksum == 0U) ? 0xffff : chksum;
	}

	return 0;
}

static inline int net_calc_verify_chksum_udp(struct net_pkt *pkt, uint16_t *out_chksum)
{
	return net_calc_verify_chksum(pkt, NET_IPPROTO_UDP, out_chksum);
}

static inline int net_calc_chksum_tcp(struct net_pkt *pkt, uint16_t *out_chksum)
{
	return net_calc_chksum(pkt, NET_IPPROTO_TCP, out_chksum);
}

static inline char *net_sprint_ll_addr(const uint8_t *ll, uint8_t ll_len)
{
	static char buf[sizeof("xx:xx:xx:xx:xx:xx:xx:xx")];

	return net_sprint_ll_addr_buf(ll, ll_len, (char *)buf, sizeof(buf));
}

static inline void net_hexdump(const char *str,
			       const uint8_t *packet, size_t length)
{
	if (!length) {
		LOG_DBG("%s zero-length packet", str);
		return;
	}

	LOG_HEXDUMP_DBG(packet, length, str);
}


/* Hexdump from all fragments */
static inline void net_pkt_hexdump(struct net_pkt *pkt, const char *str)
{
	struct net_buf *buf = pkt->buffer;
	char pkt_str[sizeof("0x") + sizeof(intptr_t) * 2];

	if (str && str[0]) {
		LOG_DBG("%s", str);
	}

	snprintk(pkt_str, sizeof(pkt_str), "%p", pkt);

	while (buf) {
		LOG_HEXDUMP_DBG(buf->data, buf->len, pkt_str);
		buf = buf->frags;
	}
}

static inline void net_pkt_print_buffer_info(struct net_pkt *pkt, const char *str)
{
	struct net_buf *buf = pkt->buffer;

	if (str) {
		printk("%s", str);
	}

	printk("%p[%ld]", pkt, atomic_get(&pkt->atomic_ref));

	if (buf) {
		printk("->");
	}

	while (buf) {
		printk("%p[%ld/%u (%zu/%u)]", buf, atomic_get(&pkt->atomic_ref),
		       buf->len, net_buf_tailroom(buf), buf->size);

		buf = buf->frags;
		if (buf) {
			printk("->");
		}
	}

	printk("\n");
}

/**
 * Initialize externally allocated TX packet.
 *
 * @param pkt The network packet to initialize.
 */
void net_pkt_tx_init(struct net_pkt *pkt);

/** Rejoin IGMP mcast group w/o registering address, for internal use only. */
#if defined(CONFIG_NET_IPV4_IGMP)
int net_ipv4_igmp_rejoin(struct net_if *iface, struct net_if_mcast_addr *addr);
#else
#define net_ipv4_igmp_rejoin(...) -ENOSYS
#endif

/** Rejoin MLD mcast group w/o registering address, for internal use only. */
#if defined(CONFIG_NET_IPV6_MLD)
int net_ipv6_mld_rejoin(struct net_if *iface, struct net_if_mcast_addr *addr);
#else
#define net_ipv6_mld_rejoin(...) -ENOSYS
#endif

#if defined(CONFIG_NET_IPV4_IGMP)
void net_ipv4_igmp_send_leave(struct net_if *iface, const struct net_if_mcast_addr *addr);
#else
static inline void net_ipv4_igmp_send_leave(struct net_if *iface __unused,
					    const struct net_if_mcast_addr *addr __unused)
{
}
#endif

#if defined(CONFIG_NET_IPV6_MLD)
void net_ipv6_mld_send_leave(struct net_if *iface, const struct net_if_mcast_addr *addr);
#else
static inline void net_ipv6_mld_send_leave(struct net_if *iface __unused,
					   const struct net_if_mcast_addr *addr __unused)
{
}
#endif /* CONFIG_NET_IPV6_MLD */

#endif /* ZEPHYR_SUBSYS_NET_IP_NET_PRIVATE_H_ */
