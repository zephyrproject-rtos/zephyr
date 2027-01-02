/** @file
 * @brief mDNS responder
 *
 * This listens to mDNS queries and responds to them.
 */

/*
 * Copyright (c) 2017 Intel Corporation
 * Copyright (c) 2020 Friedt Professional Engineering Services, Inc
 * Copyright (c) 2024 Nordic Semiconductor ASA
 * Copyright (c) 2025 SynchronicIT BV
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(net_mdns_responder, CONFIG_MDNS_RESPONDER_LOG_LEVEL);

#include <zephyr/kernel.h>
#include <zephyr/init.h>
#include <string.h>
#include <strings.h>
#include <errno.h>
#include <stdlib.h>
#include <limits.h>

#include <zephyr/random/random.h>
#include <zephyr/sys/crc.h>
#include <zephyr/net/mld.h>
#include <zephyr/net/net_core.h>
#include <zephyr/net/net_ip.h>
#include <zephyr/net/net_log.h>
#include <zephyr/net/net_pkt.h>
#include <zephyr/net/dns_resolve.h>
#include <zephyr/net/socket_service.h>
#include <zephyr/net/igmp.h>
#include <zephyr/net/mdns_responder.h>

#include "dns_sd.h"
#include "dns_pack.h"
#include "dns_internal.h"
#include "ipv6.h"
#include "../../ip/net_stats.h"

#include "net_private.h"

static const char IPV4_PTR_SUFFIX[] = "in-addr.arpa";
static const char IPV6_PTR_SUFFIX[] = "ip6.arpa";

/*
 * GCC complains about struct net_sockaddr accesses due to the various
 * address-family-specific variants being of differing sizes. Let's not
 * mess with code (which looks correct), just silence the compiler.
 */
TOOLCHAIN_DISABLE_GCC_WARNING(TOOLCHAIN_WARNING_ARRAY_BOUNDS);
TOOLCHAIN_DISABLE_GCC_WARNING(TOOLCHAIN_WARNING_STRINGOP_OVERREAD);

extern void dns_dispatcher_svc_handler(struct net_socket_service_event *pev);

#define MDNS_LISTEN_PORT 5353

#define MDNS_TTL CONFIG_MDNS_RESPONDER_TTL /* In seconds */

/* RFC 6762 6.7: an answer to a legacy unicast query may be cached by something
 * that knows nothing about multicast DNS, so it is given a short life.
 */
#define MDNS_LEGACY_TTL 10 /* In seconds */

#if defined(CONFIG_NET_INTERFACE_NAME_LEN)
#define INTERFACE_NAME_LEN CONFIG_NET_INTERFACE_NAME_LEN
#else
#define INTERFACE_NAME_LEN 0
#endif

#define MDNS_MAX_IFACE_COUNT MAX(MAX_IPV4_IFACE_COUNT, MAX_IPV6_IFACE_COUNT)

#if defined(CONFIG_MDNS_RESPONDER_IFACE_POLICY_ALL)
static inline bool mdns_iface_policy_allows(struct net_if *iface)
{
	ARG_UNUSED(iface);

	return true;
}
#else
/* Return true if the given interface name is found in the configured comma
 * separated interface list. Leading and trailing whitespace around each list
 * entry is ignored.
 */
static bool iface_name_in_list(const char *name)
{
	const char *p = CONFIG_MDNS_RESPONDER_IFACE_LIST;
	size_t name_len = strlen(name);

	while (*p != '\0') {
		const char *start;
		size_t len;

		/* Skip leading whitespace */
		while (*p == ' ' || *p == '\t') {
			p++;
		}

		start = p;

		/* Find the end of this entry */
		while (*p != '\0' && *p != ',') {
			p++;
		}

		len = p - start;

		/* Trim trailing whitespace */
		while (len > 0 &&
		       (start[len - 1] == ' ' || start[len - 1] == '\t')) {
			len--;
		}

		if (len == name_len && strncmp(start, name, len) == 0) {
			return true;
		}

		/* Skip the comma separator */
		if (*p == ',') {
			p++;
		}
	}

	return false;
}

/* Decide whether the build-time interface policy allows the mDNS responder to
 * operate on the given interface.
 */
static bool mdns_iface_policy_allows(struct net_if *iface)
{
	char name[INTERFACE_NAME_LEN + 1];
	bool in_list;

	if (iface == NULL) {
		return false;
	}

	if (net_if_get_name(iface, name, sizeof(name)) < 0) {
		in_list = false;
	} else {
		in_list = iface_name_in_list(name);
	}

	if (IS_ENABLED(CONFIG_MDNS_RESPONDER_IFACE_POLICY_ALLOWLIST)) {
		return in_list;
	}

	/* CONFIG_MDNS_RESPONDER_IFACE_POLICY_DENYLIST */
	return !in_list;
}
#endif /* CONFIG_MDNS_RESPONDER_IFACE_POLICY_ALL */

#if defined(CONFIG_MDNS_RESPONDER_RUNTIME_IFACE_CONTROL)
/* Per-interface runtime override of the build-time policy, indexed by
 * (interface index - 1). Defaults to "follow policy".
 */
enum mdns_iface_ctrl {
	MDNS_IFACE_CTRL_DEFAULT = 0,
	MDNS_IFACE_CTRL_ENABLED,
	MDNS_IFACE_CTRL_DISABLED,
};

static enum mdns_iface_ctrl iface_ctrl[MDNS_MAX_IFACE_COUNT];
static bool listeners_running;

static void mdns_mark_running(bool running)
{
	listeners_running = running;
}

/* Decide whether the mDNS responder should operate on a given interface. A
 * runtime override set through mdns_responder_{enable,disable}_iface() takes
 * precedence over the build-time policy.
 */
static bool mdns_iface_is_enabled(struct net_if *iface)
{
	int idx;

	if (iface == NULL) {
		return false;
	}

	idx = net_if_get_by_iface(iface) - 1;
	if (idx >= 0 && idx < (int)ARRAY_SIZE(iface_ctrl)) {
		if (iface_ctrl[idx] == MDNS_IFACE_CTRL_ENABLED) {
			return true;
		}

		if (iface_ctrl[idx] == MDNS_IFACE_CTRL_DISABLED) {
			return false;
		}
	}

	return mdns_iface_policy_allows(iface);
}
#else
static inline void mdns_mark_running(bool running)
{
	ARG_UNUSED(running);
}

static inline bool mdns_iface_is_enabled(struct net_if *iface)
{
	return mdns_iface_policy_allows(iface);
}
#endif /* CONFIG_MDNS_RESPONDER_RUNTIME_IFACE_CONTROL */

/* v4_svc/v6_svc are shared between the per-interface listener dispatch below (needs
 * MDNS_MAX_IPV4/6_IFACE_COUNT fds, one per interface) and, when probing is enabled,
 * send_probe()'s temporary DNS resolve context (needs DNS_RESOLVER_MAX_POLL fds for its
 * own server list). net_socket_service_register() fully replaces the previously
 * registered set on every call rather than accumulating (see cleanup_svc_events() in
 * sockets_service.c), so sizing only needs to cover whichever of the two is larger, not
 * their sum -- but it does need to cover both, since the same static object is reused for
 * both purposes at different times. Without this, dns_resolve_init_with_svc() silently
 * fails with -ENOMEM ("Too many file descriptors") whenever DNS_RESOLVER_MAX_POLL exceeds
 * the interface count, which is the common case (DNS_RESOLVER_MAX_POLL is at least 2 with
 * IPv4+IPv6 mDNS both enabled, vs. the interface-count Kconfigs' default of 1) -- every
 * probe then times out and the responder never starts.
 */
#if defined(CONFIG_MDNS_RESPONDER_PROBE)
#define MDNS_V4_SVC_POLL_COUNT MAX(MDNS_MAX_IPV4_IFACE_COUNT, DNS_RESOLVER_MAX_POLL)
#define MDNS_V6_SVC_POLL_COUNT MAX(MDNS_MAX_IPV6_IFACE_COUNT, DNS_RESOLVER_MAX_POLL)
#else
#define MDNS_V4_SVC_POLL_COUNT MDNS_MAX_IPV4_IFACE_COUNT
#define MDNS_V6_SVC_POLL_COUNT MDNS_MAX_IPV6_IFACE_COUNT
#endif

#if defined(CONFIG_NET_IPV4)
static struct mdns_responder_context v4_ctx[MAX_IPV4_IFACE_COUNT];

/* The socket service dispatcher keeps a pointer to the poll fd array passed at
 * registration (and reuses it when a peer dispatcher is unregistered), so it
 * must outlive init_listener(). Keep it at file scope for that reason.
 */
static struct zsock_pollfd ipv4_fds[MAX_IPV4_IFACE_COUNT];

NET_SOCKET_SERVICE_SYNC_DEFINE_STATIC(v4_svc, dns_dispatcher_svc_handler,
				      MDNS_V4_SVC_POLL_COUNT);
#endif

#if defined(CONFIG_NET_IPV6)
static struct mdns_responder_context v6_ctx[MAX_IPV6_IFACE_COUNT];

/* See the ipv4_fds comment above: the dispatcher retains this pointer. */
static struct zsock_pollfd ipv6_fds[MAX_IPV6_IFACE_COUNT];

NET_SOCKET_SERVICE_SYNC_DEFINE_STATIC(v6_svc, dns_dispatcher_svc_handler,
				      MDNS_V6_SVC_POLL_COUNT);
#endif

#if defined(CONFIG_MDNS_RESPONDER_PROBE)
static void cancel_probes(struct mdns_responder_context *ctx);
#if defined(CONFIG_NET_DHCPV4)
static void announce_start(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(announce_timer, announce_start);
#endif
static struct k_work_q mdns_work_q;
static K_KERNEL_STACK_DEFINE(mdns_work_q_stack, CONFIG_MDNS_WORKQ_STACK_SIZE);
static void do_init_listener(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(init_listener_timer, do_init_listener);
static int failed_probes;
static atomic_t probe_count;
static int announce_count;
static bool do_announce;
static bool init_listener_done;

/* Collect added/deleted IP addresses to announce them */
struct mdns_monitor_iface_addr {
	struct net_if *iface;
	struct net_addr addr;
	bool in_use : 1;
	bool needs_announce : 1;
};

static struct mdns_monitor_iface_addr mon_if[
	MDNS_MAX_IFACE_COUNT *
	(NET_IF_MAX_IPV4_ADDR + NET_IF_MAX_IPV6_ADDR)];
#endif

/* Serializes the external record table with the readers walking it */
static K_MUTEX_DEFINE(external_records_lock);
static const struct dns_sd_rec *external_records;
static size_t external_records_count;

#define BUF_ALLOC_TIMEOUT K_MSEC(100)

#ifndef CONFIG_NET_TEST
static int setup_dst_addr(int sock, net_sa_family_t family,
			  struct net_sockaddr *src, net_socklen_t src_len,
			  struct net_sockaddr *dst, net_socklen_t *dst_len);
#endif /* CONFIG_NET_TEST */

#define DNS_RESOLVER_MIN_BUF		2
#define DNS_RESOLVER_BUF_CTR	(DNS_RESOLVER_MIN_BUF + \
				 CONFIG_MDNS_RESOLVER_ADDITIONAL_BUF_CTR)

#define MDNS_RESOLVER_BUF_SIZE CONFIG_MDNS_RESOLVER_BUF_SIZE
NET_BUF_POOL_DEFINE(mdns_msg_pool, DNS_RESOLVER_BUF_CTR,
		    MDNS_RESOLVER_BUF_SIZE, 0, NULL);

static void create_ipv6_addr(struct net_sockaddr_in6 *addr)
{
	addr->sin6_family = NET_AF_INET6;
	addr->sin6_port = net_htons(MDNS_LISTEN_PORT);

	/* Well known IPv6 ff02::fb address */
	net_ipv6_addr_create(&addr->sin6_addr,
			     0xff02, 0, 0, 0, 0, 0, 0, 0x00fb);

	/* Not scoped to any interface. */
	addr->sin6_scope_id = 0;
}

static void create_ipv4_addr(struct net_sockaddr_in *addr)
{
	addr->sin_family = NET_AF_INET;
	addr->sin_port = net_htons(MDNS_LISTEN_PORT);

	/* Well known IPv4 224.0.0.251 address */
	addr->sin_addr.s_addr = net_htonl(0xE00000FB);
}

#if defined(CONFIG_MDNS_RESPONDER_PROBE)
static void mark_needs_announce(struct net_if *iface, bool needs_announce)
{
	ARRAY_FOR_EACH(mon_if, i) {
		if (!mon_if[i].in_use) {
			continue;
		}

		if (iface != NULL) {
			if (mon_if[i].iface != iface) {
				continue;
			}
		}

		mon_if[i].needs_announce = needs_announce;
	}
}

static void mdns_iface_event_handler(uint64_t mgmt_event, struct net_if *iface, void *info __unused,
				     size_t info_length __unused, void *user_data __unused)

{
	if (!mdns_iface_is_enabled(iface)) {
		return;
	}

	if (mgmt_event == NET_EVENT_IF_UP && init_listener_done) {
		do_announce = true;
		announce_count = 0;

		mark_needs_announce(iface, true);
	}
}

NET_MGMT_REGISTER_EVENT_HANDLER(mdns_iface_events, NET_EVENT_IF_UP, mdns_iface_event_handler, NULL);
#endif /* CONFIG_MDNS_RESPONDER_PROBE */

static int set_ttl_hop_limit(int sock, int level, int option, int new_limit)
{
	return zsock_setsockopt(sock, level, option, &new_limit, sizeof(new_limit));
}

/* A querier that did not ask from port 5353 is not another multicast DNS
 * responder but something making a one-off lookup, a resolver library or a
 * command line tool. RFC 6762 6.7 calls that a legacy unicast query and asks
 * for an answer such a querier can understand: sent back to it alone, with the
 * question repeated and the identifier it used, without the cache flush bit,
 * and with a short time to live so that whatever caches it does not hold the
 * answer long.
 */
static bool is_legacy_query(const struct net_sockaddr *src)
{
	if (src == NULL) {
		return false;
	}

	if (IS_ENABLED(CONFIG_NET_IPV4) && src->sa_family == NET_AF_INET) {
		return net_sin(src)->sin_port != net_htons(MDNS_LISTEN_PORT);
	}

	if (IS_ENABLED(CONFIG_NET_IPV6) && src->sa_family == NET_AF_INET6) {
		return net_sin6(src)->sin6_port != net_htons(MDNS_LISTEN_PORT);
	}

	return false;
}

int setup_dst_addr(int sock, net_sa_family_t family,
		   struct net_sockaddr *src, net_socklen_t src_len,
		   struct net_sockaddr *dst, net_socklen_t *dst_len)
{
	int ret;

	if (IS_ENABLED(CONFIG_NET_IPV4) && family == NET_AF_INET) {
		if (is_legacy_query(src)) {
			memcpy(dst, src, src_len);
			*dst_len = src_len;
		} else {
			create_ipv4_addr(net_sin(dst));
			*dst_len = sizeof(struct net_sockaddr_in);

			ret = set_ttl_hop_limit(sock, NET_IPPROTO_IP, ZSOCK_IP_MULTICAST_TTL, 255);
			if (ret < 0) {
				NET_DBG("Cannot set %s multicast %s (%d)", "IPv4", "TTL", ret);
			}
		}
	} else if (IS_ENABLED(CONFIG_NET_IPV6) && family == NET_AF_INET6) {
		if (is_legacy_query(src)) {
			memcpy(dst, src, src_len);
			*dst_len = src_len;
		} else {
			create_ipv6_addr(net_sin6(dst));
			*dst_len = sizeof(struct net_sockaddr_in6);

			ret = set_ttl_hop_limit(sock, NET_IPPROTO_IPV6,
						ZSOCK_IPV6_MULTICAST_HOPS, 255);
			if (ret < 0) {
				NET_DBG("Cannot set %s multicast %s (%d)", "IPv6", "hoplimit", ret);
			}
		}
	} else {
		return -EPFNOSUPPORT;
	}

	return 0;
}

static int get_socket(net_sa_family_t family)
{
	int ret;
	int on = 1;

	ret = zsock_socket(family, NET_SOCK_DGRAM, NET_IPPROTO_UDP);
	if (ret < 0) {
		return -errno;
	}

	/* mDNS is a shared-port protocol: the well-known port 5353 is meant to be
	 * co-bound by multiple listeners on the same host (RFC 6762), including the
	 * host stack behind offloaded sockets, so allow address reuse on any stack.
	 */
	(void)zsock_setsockopt(ret, ZSOCK_SOL_SOCKET, ZSOCK_SO_REUSEADDR, &on, sizeof(on));

	return ret;
}

/* dns_id and questions are zero for a multicast answer, which carries neither
 * an identifier nor the question, RFC 6762 18.1. An answer to a legacy unicast
 * query carries both, RFC 6762 6.7.
 */
static void setup_dns_hdr(uint8_t *buf, uint16_t answers, uint16_t dns_id,
			  uint16_t questions)
{
	struct dns_header *hdr = (struct dns_header *)buf;
	uint16_t flags;

	/* See RFC 1035, ch 4.1.1 for header details */

	flags = BIT(15);  /* This is response */
	flags |= BIT(10); /* Authoritative Answer */

	UNALIGNED_PUT(net_htons(dns_id), UNALIGNED_MEMBER_ADDR(hdr, id));
	UNALIGNED_PUT(net_htons(flags), UNALIGNED_MEMBER_ADDR(hdr, flags));
	UNALIGNED_PUT(net_htons(questions), UNALIGNED_MEMBER_ADDR(hdr, qdcount));
	UNALIGNED_PUT(net_htons(answers), UNALIGNED_MEMBER_ADDR(hdr, ancount));
	UNALIGNED_PUT(0, UNALIGNED_MEMBER_ADDR(hdr, nscount));
	UNALIGNED_PUT(0, UNALIGNED_MEMBER_ADDR(hdr, arcount));
}

static int init_name_labels(struct net_buf *query)
{
	char *dot = query->data + DNS_MSG_HEADER_SIZE + 1;
	char *prev = query->data + DNS_MSG_HEADER_SIZE;

	/* Verify the buffer has enough space to store header and query name
	 * + 2 for the length of the first label and the terminator byte,
	 * + the type and class of an echoed question, which an answer to a
	 * legacy unicast query appends straight after the name.
	 */
	if (net_buf_tailroom(query) <
	    (DNS_MSG_HEADER_SIZE + 2 + DNS_QTYPE_LEN + DNS_QCLASS_LEN)) {
		return -ENOBUFS;
	}

	/* Move the name, making space for the header. +1 for the initial label length */
	memmove(query->data + DNS_MSG_HEADER_SIZE + 1, query->data, query->len);

	/* Loop over labels, inserting the label length */
	while ((dot = strchr(dot, '.')) != NULL) {
		*prev = dot - prev - 1;
		prev = dot++;
	}

	*prev = strlen(prev + 1);

	/* Query length increased by the header size and the length field of the
	 * first label
	 */
	query->len += DNS_MSG_HEADER_SIZE + 1;

	/* Append the terminator byte (0x00) */
	net_buf_add_u8(query, 0x00);

	return 0;
}

struct answer_ctx {
	struct net_buf *query;
	enum dns_rr_type qtype;
	int answer_count;
	uint16_t name_offset;
	bool legacy;
};

static bool add_answer_common(struct answer_ctx *ctx, uint32_t ttl, size_t addr_len,
			      bool include_name_ptr)
{
	uint16_t name_len = 0;

	if (include_name_ptr) {
		name_len = DNS_POINTER_SIZE;
	}

	if (net_buf_tailroom(ctx->query) < (DNS_QTYPE_LEN + DNS_QCLASS_LEN +
					    DNS_TTL_LEN + DNS_RDLENGTH_LEN +
					    addr_len + name_len)) {
		return false;
	}

	if (include_name_ptr) {
		net_buf_add_u8(ctx->query, NS_CMPRSFLGS | ((ctx->name_offset >> 8) & 0x3f));
		net_buf_add_u8(ctx->query, ctx->name_offset & 0xff);
	}

	net_buf_add_be16(ctx->query, ctx->qtype);

	/* The cache flush bit tells a multicast DNS cache to drop what it
	 * held for this name. It must not be set in an answer to a legacy
	 * unicast query, RFC 6762 10.2, because whatever cached that answer
	 * is not a multicast DNS cache and would read bit 15 as part of the
	 * class.
	 */
	net_buf_add_be16(ctx->query, ctx->legacy ? DNS_CLASS_IN : (DNS_CLASS_IN | DNS_CLASS_FLUSH));
	net_buf_add_be32(ctx->query, ttl);
	net_buf_add_be16(ctx->query, addr_len);

	ctx->answer_count++;
	return true;
}

#define HOSTNAME_SUFFIX "local"

static void add_hostname_answer(struct answer_ctx *ctx, uint32_t ttl,
			      bool include_name_ptr)
{
	const char *hostname = net_hostname_get();
	uint8_t hostname_len = strlen(hostname);
	/* hostname + suffix + one prefix byte each + null terminator (sizeof) */
	int record_len = hostname_len + sizeof(HOSTNAME_SUFFIX) + 2;

	if (!add_answer_common(ctx, ttl, record_len, include_name_ptr)) {
		return;
	}

	net_buf_add_u8(ctx->query, hostname_len);
	net_buf_add_mem(ctx->query, hostname, hostname_len);
	net_buf_add_u8(ctx->query, sizeof(HOSTNAME_SUFFIX) - 1);
	/* The null byte terminates the entire string */
	net_buf_add_mem(ctx->query, HOSTNAME_SUFFIX, sizeof(HOSTNAME_SUFFIX));
}

static void add_a_aaaa_answer(struct answer_ctx *ctx, uint32_t ttl,
			      uint16_t addr_len, const uint8_t *addr,
			      bool include_name_ptr)
{
	if (!add_answer_common(ctx, ttl, addr_len, include_name_ptr)) {
		return;
	}

	net_buf_add_mem(ctx->query, addr, addr_len);
}

static void answer_addr_cb(struct net_if *iface, struct net_if_addr *ifaddr,
			   void *user_data)
{
	struct answer_ctx *ctx = (struct answer_ctx *)user_data;
	bool include_name_ptr = true;
	const uint8_t *addr;
	uint16_t addr_len;

	if (ifaddr->addr_state != NET_ADDR_PREFERRED &&
	    ifaddr->addr_state != NET_ADDR_DEPRECATED) {
		return;
	}

	if (ifaddr->address.family == NET_AF_INET6) {
		addr_len = sizeof(struct net_in6_addr);
		addr = ifaddr->address.in6_addr.s6_addr;
	} else {
		addr_len = sizeof(struct net_in_addr);
		addr = ifaddr->address.in_addr.s4_addr;
	}

	/* First answer contains full DNS name (already encoded). Consecutive
	 * answers use label compression and encode label pointers.
	 *
	 * When the question is echoed, the name at that offset belongs to the
	 * question rather than to the first answer, so every answer points at
	 * it, the first one included.
	 */
	if (ctx->answer_count == 0 && !ctx->legacy) {
		include_name_ptr = false;
	}

	add_a_aaaa_answer(ctx, ctx->legacy ? MDNS_LEGACY_TTL : MDNS_TTL,
			  addr_len, addr, include_name_ptr);
}

static int create_answer(struct net_buf *query, enum dns_rr_type qtype,
			 struct net_if *iface, bool legacy, uint16_t dns_id)
{
	struct answer_ctx ctx = {
		.query = query,
		.qtype = qtype,
		.name_offset = DNS_MSG_HEADER_SIZE,
		.legacy = legacy,
	};
	int ret;

	ret = init_name_labels(query);
	if (ret < 0) {
		return ret;
	}

	if (legacy) {
		/* Repeat the question, RFC 6762 6.7. The name is already
		 * there, written by init_name_labels() at the offset the
		 * answers point back to, so only its type and class are
		 * missing. The class is written plain: the unicast response
		 * bit a querier may have set in it has no meaning coming back.
		 */
		net_buf_add_be16(query, qtype);
		net_buf_add_be16(query, DNS_CLASS_IN);
	}

	if ((qtype == DNS_RR_TYPE_A) && IS_ENABLED(CONFIG_NET_IPV4)) {
		net_if_ipv4_addr_foreach(iface, answer_addr_cb, &ctx);
	} else if ((qtype == DNS_RR_TYPE_AAAA) && IS_ENABLED(CONFIG_NET_IPV6)) {
		net_if_ipv6_addr_foreach(iface, answer_addr_cb, &ctx);
	} else if (qtype == DNS_RR_TYPE_PTR) {
		add_hostname_answer(&ctx, legacy ? MDNS_LEGACY_TTL : MDNS_TTL, legacy);
	} else {
		return -EINVAL;
	}

	if (ctx.answer_count == 0) {
		/* No addresses added */
		return -ENOMEM;
	}

	/* A multicast answer carries neither an identifier nor the question:
	 * RFC 6762 18.1 has the identifier zero on transmission and ignored on
	 * reception, because there is no one querier it belongs to.
	 */
	setup_dns_hdr(query->data, ctx.answer_count, legacy ? dns_id : 0U,
		      legacy ? 1U : 0U);

	return 0;
}

#if defined(CONFIG_NET_TEST)
static atomic_t fail_next_send;

/* Test-only helper: the next answer fails to go out, as if zsock_sendto() had
 * failed, so that a test can see what a failed send leaves behind.
 */
void mdns_test_fail_next_send(void)
{
	atomic_set(&fail_next_send, 1);
}

static void mdns_test_clear_fail_next_send(void)
{
	atomic_set(&fail_next_send, 0);
}
#endif /* CONFIG_NET_TEST */

static ssize_t answer_sendto(int sock, const uint8_t *msg, size_t len,
			     const struct net_sockaddr *dst, net_socklen_t dst_len)
{
#if defined(CONFIG_NET_TEST)
	if (atomic_cas(&fail_next_send, 1, 0)) {
		errno = EIO;
		return -1;
	}
#endif /* CONFIG_NET_TEST */

	return zsock_sendto(sock, msg, len, 0, dst, dst_len);
}

/* RFC 6762 section 6: a record is multicast on an interface at most once a
 * second, or, to answer a probe, once every 250 ms.
 */
#define MULTICAST_INTERVAL_MS 1000
#define PROBE_ANSWER_INTERVAL_MS 250

/* An answer is remembered by a hash of its message after the identifier, which
 * holds its records, with its interface and address family: the same question
 * on the same link gets the same message.
 */
struct sent_answer {
	int64_t sent_at;
	uint32_t hash;
	int ifindex;
	net_sa_family_t family;
	bool used;
};

/* One multicast answer's key, and what may_multicast() did to the table for
 * it, for forget_multicast() to undo
 */
struct multicast_mark {
	struct sent_answer prev; /* what the slot it wrote held before */
	int64_t sent_at;         /* the time may_multicast() recorded */
	uint32_t hash;
	int ifindex;
	net_sa_family_t family;
};

#if CONFIG_MDNS_RESPONDER_RATE_LIMIT_SIZE > 0
static struct sent_answer sent_answers[CONFIG_MDNS_RESPONDER_RATE_LIMIT_SIZE];
static struct k_spinlock sent_answers_lock;

/* Skips the 16-bit identifier, which is the querier's in a unicast answer and
 * 0 in a multicast one. Every caller passes a whole message, at least a DNS
 * header long, so len can't wrap.
 */
static uint32_t answer_hash(const uint8_t *msg, size_t len)
{
	return crc32_ieee(msg + sizeof(uint16_t), len - sizeof(uint16_t));
}

static bool matches(const struct sent_answer *entry, const struct multicast_mark *mark)
{
	return entry->used && entry->hash == mark->hash && entry->ifindex == mark->ifindex &&
	       entry->family == mark->family;
}

/* Whether the answer with mark's key may be multicast now, min_interval_ms
 * after it last was. If so, it is remembered as sent: in its own entry, else an
 * unused one, else the one sent longest ago. The mark keeps what that entry held
 * before and the time written, for forget_multicast().
 */
static bool may_multicast(struct multicast_mark *mark, int min_interval_ms)
{
	const int64_t now = k_uptime_get();
	struct sent_answer *slot = NULL;
	bool allowed = true;

	K_SPINLOCK(&sent_answers_lock) {
		ARRAY_FOR_EACH_PTR(sent_answers, entry) {
			if (matches(entry, mark)) {
				allowed = now - entry->sent_at >= min_interval_ms;
				slot = entry;
				break; /* the loop over the entries, not the lock's block */
			}

			if (slot == NULL ||
			    (slot->used && (!entry->used || entry->sent_at < slot->sent_at))) {
				slot = entry;
			}
		}

		if (allowed) {
			mark->prev = *slot;
			mark->sent_at = now;
			*slot = (struct sent_answer){
				.sent_at = now,
				.hash = mark->hash,
				.ifindex = mark->ifindex,
				.family = mark->family,
				.used = true,
			};
		}
	}

	return allowed;
}

/* Undoes what may_multicast() did for an answer that wasn't sent: its entry
 * gets back what it held before, so the next copy of the query is answered as
 * if this one had never been, and an answer it evicted is remembered again. An
 * entry rewritten since, by a later send of the same answer, is left alone:
 * that one went out. Only may_multicast() writes the same answer with the same
 * time, as it refuses the answer again within 250 ms.
 */
static void forget_multicast(const struct multicast_mark *mark)
{
	K_SPINLOCK(&sent_answers_lock) {
		ARRAY_FOR_EACH_PTR(sent_answers, entry) {
			if (matches(entry, mark) && entry->sent_at == mark->sent_at) {
				*entry = mark->prev;
				break; /* the loop over the entries, not the lock's block */
			}
		}
	}
}

#if defined(CONFIG_NET_TEST)
/* Test-only helper: forget every answer sent, so that a test may send the
 * query an earlier test sent and get its answer.
 */
void mdns_test_reset_rate_limit(void)
{
	K_SPINLOCK(&sent_answers_lock) {
		memset(sent_answers, 0, sizeof(sent_answers));
	}

	mdns_test_clear_fail_next_send();
}
#endif /* CONFIG_NET_TEST */
#else
static inline uint32_t answer_hash(const uint8_t *msg, size_t len)
{
	ARG_UNUSED(msg);
	ARG_UNUSED(len);

	return 0;
}

static inline bool may_multicast(struct multicast_mark *mark, int min_interval_ms)
{
	ARG_UNUSED(mark);
	ARG_UNUSED(min_interval_ms);

	return true;
}

static inline void forget_multicast(const struct multicast_mark *mark)
{
	ARG_UNUSED(mark);
}

#if defined(CONFIG_NET_TEST)
void mdns_test_reset_rate_limit(void)
{
	mdns_test_clear_fail_next_send();
}
#endif /* CONFIG_NET_TEST */
#endif /* CONFIG_MDNS_RESPONDER_RATE_LIMIT_SIZE > 0 */

/* Sends the answer in msg, unless the same answer was multicast on iface less
 * than min_interval_ms ago; 0 sends it in any case, and doesn't count it as
 * multicast. An answer that fails to go out is undone in the table, so it
 * neither holds back the next copy of the query nor erases an earlier multicast.
 * Returns 0 when it was sent or left out, or a negative errno.
 */
static int send_answer(int sock, struct net_if *iface, net_sa_family_t family,
		       int min_interval_ms, const uint8_t *msg, size_t len,
		       const struct net_sockaddr *dst, net_socklen_t dst_len)
{
	struct multicast_mark mark = {0};
	int ret;

	if (min_interval_ms > 0) {
		mark.hash = answer_hash(msg, len);
		mark.ifindex = net_if_get_by_iface(iface);
		mark.family = family;

		if (!may_multicast(&mark, min_interval_ms)) {
			NET_DBG("Answer multicast on iface %d within %d ms, not sent again",
				mark.ifindex, min_interval_ms);
			return 0;
		}
	}

	ret = answer_sendto(sock, msg, len, dst, dst_len);
	if (ret < 0) {
		ret = -errno;
		NET_DBG("Cannot send %s reply (%d)", "mDNS", ret);

		if (min_interval_ms > 0) {
			forget_multicast(&mark);
		}

		return ret;
	}

	net_stats_update_dns_sent(iface);

	return 0;
}

static int send_response(int sock,
			 net_sa_family_t family,
			 struct net_sockaddr *src_addr,
			 size_t addrlen,
			 struct net_buf *query,
			 enum dns_rr_type qtype,
			 struct net_if *recv_if,
			 uint16_t dns_id,
			 int min_interval_ms)
{
	struct net_if *iface;
	net_socklen_t dst_len;
	int ret;
	COND_CODE_1(IS_ENABLED(CONFIG_NET_IPV6),
		    (struct net_sockaddr_in6), (struct net_sockaddr_in)) dst;

	ret = setup_dst_addr(sock, family, src_addr, addrlen,
			     (struct net_sockaddr *)&dst, &dst_len);
	if (ret < 0) {
		NET_DBG("unable to set up the response address");
		return ret;
	}

	/* Use the interface the query arrived on (per-socket BINDTODEVICE) so
	 * A/AAAA records advertise addresses on that link.
	 */
	if (recv_if != NULL) {
		iface = recv_if;
	} else if (family == NET_AF_INET6) {
		iface = net_if_ipv6_select_src_iface(&net_sin6(src_addr)->sin6_addr);
	} else {
		iface = net_if_ipv4_select_src_iface(&net_sin(src_addr)->sin_addr);
	}

	if ((qtype == DNS_RR_TYPE_A && !IS_ENABLED(CONFIG_NET_IPV4)) ||
	    (qtype == DNS_RR_TYPE_AAAA && !IS_ENABLED(CONFIG_NET_IPV6))) {
		return -EINVAL;
	}

	ret = create_answer(query, qtype, iface, is_legacy_query(src_addr), dns_id);
	if (ret != 0) {
		return -ENOMEM;
	}

	return send_answer(sock, iface, family, min_interval_ms, query->data, query->len,
			   (struct net_sockaddr *)&dst, dst_len);
}

static __noinline int send_sd_legacy_batch(struct net_if *iface,
					   const struct dns_sd_rec *filter,
					   bool service_type_enum,
					   enum dns_rr_type qtype,
					   const struct net_in_addr *addr4,
					   const struct net_in6_addr *addr6,
					   struct net_buf *result,
					   size_t result_size,
					   const struct dns_sd_legacy_query *legacy)
{
	const struct dns_sd_rec *matches[DNS_SD_LEGACY_MAX_RECORDS];
	const struct dns_sd_rec *record;
	size_t match_count = 0U;
	size_t rec_num;
	size_t ext_rec_num;
	bool truncated = false;
	int ret;

	DNS_SD_COUNT(&rec_num);

	k_mutex_lock(&external_records_lock, K_FOREVER);

	ext_rec_num = external_records_count;

	while (rec_num > 0 || ext_rec_num > 0) {
		bool duplicate = false;

		if (rec_num > 0) {
			DNS_SD_GET(rec_num - 1, &record);
			rec_num--;
		} else {
			record = &external_records[ext_rec_num - 1];
			ext_rec_num--;
		}

		if (!dns_sd_rec_match(record, filter)) {
			continue;
		}

		if (dns_sd_service_is_available(record, addr4, addr6) < 0) {
			continue;
		}

		for (size_t i = 0U; i < match_count; i++) {
			if (service_type_enum ?
			    dns_sd_same_service_type(matches[i], record) :
			    dns_sd_same_four_tuple(matches[i], record)) {
				duplicate = true;
				break;
			}
		}

		if (duplicate) {
			continue;
		}

		NET_DBG("matched query: %s.%s.%s.%s port: %u",
			record->instance, record->service,
			record->proto, record->domain,
			net_ntohs(*(record->port)));

		if (match_count < ARRAY_SIZE(matches)) {
			matches[match_count++] = record;
		} else {
			truncated = true;
		}
	}

	if (match_count == 0U) {
		k_mutex_unlock(&external_records_lock);
		return 0;
	}

	if (service_type_enum) {
		ret = dns_sd_handle_service_type_enum_batch(matches, match_count,
							    addr4, addr6,
							    result->data, result_size,
							    legacy, truncated);
	} else {
		ret = dns_sd_handle_ptr_query_batch(iface, matches, match_count,
						    addr4, addr6,
						    result->data, result_size, false,
						    legacy, truncated);
	}

	k_mutex_unlock(&external_records_lock);

	if (ret < 0) {
		NET_DBG("Failed to create DNS-SD %s response (%d)",
			dns_qtype_to_str(qtype), ret);
	}

	return ret;
}

static void send_sd_response(int sock,
			     net_sa_family_t family,
			     struct net_sockaddr *src_addr,
			     size_t addrlen,
			     struct net_buf *result,
			     struct net_if *recv_if,
			     enum dns_rr_type qtype,
			     uint16_t dns_id,
			     int min_interval_ms)
{
	struct net_if *iface;
	net_socklen_t dst_len;
	size_t result_size;
	int ret;
	const struct dns_sd_rec *record;
	/* filter must be zero-initialized for "wildcard" port */
	struct dns_sd_rec filter = {0};
	bool service_type_enum = false;
	const struct net_in6_addr *addr6 = NULL;
	const struct net_in_addr *addr4 = NULL;
	char instance_buf[DNS_SD_INSTANCE_MAX_SIZE + 1];
	char service_buf[DNS_SD_SERVICE_MAX_SIZE + 1];
	/* Depending on segment count in the query, third buffer could hold
	 * either protocol or domain, use larger size.
	 */
	char proto_buf[DNS_SD_DOMAIN_MAX_SIZE + 1];
	char domain_buf[DNS_SD_DOMAIN_MAX_SIZE + 1];
	char *label[4];
	size_t size[] = {
		ARRAY_SIZE(instance_buf),
		ARRAY_SIZE(service_buf),
		ARRAY_SIZE(proto_buf),
		ARRAY_SIZE(domain_buf),
	};
	size_t n = ARRAY_SIZE(label);
	size_t rec_num;
	size_t ext_rec_num;
	struct dns_sd_legacy_query legacy_query;
	const struct dns_sd_legacy_query *legacy = NULL;
	COND_CODE_1(IS_ENABLED(CONFIG_NET_IPV6),
		    (struct net_sockaddr_in6), (struct net_sockaddr_in)) dst;

	BUILD_ASSERT(ARRAY_SIZE(label) == ARRAY_SIZE(size), "");

	/*
	 * work around for bug in compliance scripts which say that the array
	 * should be static const (incorrect)
	 */
	label[0] = instance_buf;
	label[1] = service_buf;
	label[2] = proto_buf;
	label[3] = domain_buf;

	ret = setup_dst_addr(sock, family, src_addr, addrlen,
			     (struct net_sockaddr *)&dst, &dst_len);
	if (ret < 0) {
		NET_DBG("unable to set up the response address");
		return;
	}

	/* Use the interface the query arrived on (per-socket BINDTODEVICE) so
	 * DNS-SD records advertise addresses on that link.
	 */
	if (recv_if != NULL) {
		iface = recv_if;
	} else if (family == NET_AF_INET6) {
		iface = net_if_ipv6_select_src_iface(&net_sin6(src_addr)->sin6_addr);
	} else {
		iface = net_if_ipv4_select_src_iface(&net_sin(src_addr)->sin_addr);
	}

	if (IS_ENABLED(CONFIG_NET_IPV4)) {
		/* Look up the local IPv4 address */
		if (family == NET_AF_INET) {
			addr4 = net_if_ipv4_select_src_addr(iface,
							    &net_sin(src_addr)->sin_addr);
		} else {
			struct net_sockaddr_in tmp_addr;

			create_ipv4_addr(&tmp_addr);
			addr4 = net_if_ipv4_select_src_addr(iface, &tmp_addr.sin_addr);
		}
	}

	if (IS_ENABLED(CONFIG_NET_IPV6)) {
		/* Look up the local IPv6 address */
		if (family == NET_AF_INET6) {
			addr6 = net_if_ipv6_select_src_addr(iface,
							    &net_sin6(src_addr)->sin6_addr);
		} else {
			struct net_sockaddr_in6 tmp_addr;

			create_ipv6_addr(&tmp_addr);
			addr6 = net_if_ipv6_select_src_addr(iface, &tmp_addr.sin6_addr);
		}
	}

	/* result->data is already the decompressed name for this question, following
	 * any compression pointer (RFC 1035 4.1.4) avahi uses on questions after the
	 * first in a batched query.
	 */
	ret = dns_sd_query_extract(result->data, result->len, &filter, label, size, &n);
	if (ret < 0) {
		NET_DBG("unable to extract query (%d)", ret);
		return;
	}

	/* SRV and TXT records exist only on service instance names. */
	if ((qtype == DNS_RR_TYPE_SRV || qtype == DNS_RR_TYPE_TXT) &&
	    filter.instance == NULL) {
		return;
	}

	if (qtype == DNS_RR_TYPE_PTR &&
	    IS_ENABLED(CONFIG_MDNS_RESPONDER_DNS_SD_SERVICE_TYPE_ENUMERATION) &&
	    dns_sd_is_service_type_enumeration(&filter)) {

		/*
		 * RFC 6763, Section 9
		 *
		 * A DNS query for PTR records with the name
		 * "_services._dns-sd._udp.<Domain>" yields a set of PTR records,
		 * where the rdata of each PTR record is the two-label <Service> name,
		 * plus the same domain, e.g., "_http._tcp.<Domain>".
		 */
		dns_sd_create_wildcard_filter(&filter);
		service_type_enum = true;
	}

	/* An answer to a legacy unicast query repeats the question, RFC 6762
	 * 6.7. Its name, now extracted, is encoded right after the header, where
	 * every answer below keeps it and puts its records after it.
	 */
	if (is_legacy_query(src_addr)) {
		ret = init_name_labels(result);
		if (ret < 0) {
			NET_DBG("unable to repeat the question (%d)", ret);
			return;
		}

		net_buf_add_be16(result, qtype);
		net_buf_add_be16(result, DNS_CLASS_IN);

		legacy_query.id = dns_id;
		legacy_query.question_len = result->len - DNS_MSG_HEADER_SIZE;
		legacy = &legacy_query;
	}

	/* Each response is encoded from result->data over the extracted query,
	 * so the whole area behind the data pointer is available to it.
	 */
	result_size = result->len + net_buf_tailroom(result);

	if (legacy != NULL && (service_type_enum || qtype == DNS_RR_TYPE_PTR)) {
		ret = send_sd_legacy_batch(iface, &filter, service_type_enum, qtype,
					   addr4, addr6, result, result_size, legacy);
		if (ret > 0) {
			result->len = ret;
			(void)send_answer(sock, iface, family, min_interval_ms, result->data,
					  result->len, (struct net_sockaddr *)&dst, dst_len);
		}
		return;
	}

	DNS_SD_COUNT(&rec_num);

	/* Held for the whole walk so an unregister returns only once the
	 * table is no longer referenced.
	 */
	k_mutex_lock(&external_records_lock, K_FOREVER);

	ext_rec_num = external_records_count;

	while (rec_num > 0 || ext_rec_num > 0) {
		/*
		 * The loop will always iterate over all entries, it can be done
		 * backwards for simplicity
		 */
		if (rec_num > 0) {
			DNS_SD_GET(rec_num - 1, &record);
			rec_num--;
		} else {
			record = &external_records[ext_rec_num - 1];
			ext_rec_num--;
		}

		/* Checks validity and then compare */
		if (dns_sd_rec_match(record, &filter)) {
			NET_DBG("matched query: %s.%s.%s.%s port: %u",
				record->instance, record->service,
				record->proto, record->domain,
				net_ntohs(*(record->port)));

			/* Construct the response */
			if (service_type_enum) {
				ret = dns_sd_handle_service_type_enum(record, addr4, addr6,
								      result->data, result_size,
								      legacy);
			} else if (qtype == DNS_RR_TYPE_PTR) {
				ret = dns_sd_handle_ptr_query(iface, record, addr4, addr6,
							      result->data, result_size, false,
							      legacy);
			} else if (qtype == DNS_RR_TYPE_SRV) {
				ret = dns_sd_handle_srv_query(iface, record, addr4, addr6,
							      result->data, result_size, legacy);
			} else if (qtype == DNS_RR_TYPE_TXT) {
				ret = dns_sd_handle_txt_query(record, addr4, addr6,
							      result->data, result_size, legacy);
			} else {
				continue;
			}

			if (ret < 0) {
				NET_DBG("Failed to create DNS-SD %s response (%d)",
					dns_qtype_to_str(qtype), ret);
				continue;
			}

			result->len = ret;

			/* Send the response */
			(void)send_answer(sock, iface, family, min_interval_ms, result->data,
					  result->len, (struct net_sockaddr *)&dst, dst_len);
		}
	}

	k_mutex_unlock(&external_records_lock);
}

ZTESTABLE_STATIC bool mdns_responder_parse_ptrv4(const char *ptrv4, struct net_in_addr *out)
{
	for (int group = 3; group >= 0; group--) {
		uint16_t number = 0;
		int digits = 0;

		while (*ptrv4 >= '0' && *ptrv4 <= '9' && digits < 3) {
			number = number * 10 + (*ptrv4++-'0');
			digits++;
		}

		if (digits == 0 || number > UINT8_MAX || *ptrv4++ != '.') {
			return false;
		}

		out->s4_addr[group] = number;
	}

	return strcasecmp(ptrv4, IPV4_PTR_SUFFIX) == 0;
}

ZTESTABLE_STATIC bool mdns_responder_parse_ptrv6(const char *ptrv6, struct net_in6_addr *out)
{
	uint32_t digit_char;
	uint8_t digit_byte;

	memset(out->s6_addr16, 0, sizeof(out->s6_addr16));

	for (int i = 31; i >= 0; i--) {
		digit_char = *ptrv6++;

		if (digit_char >= '0' && digit_char <= '9') {
			digit_byte = digit_char - '0';
		} else if (digit_char >= 'a' && digit_char <= 'f') {
			digit_byte = digit_char - 'a' + 10;
		} else if (digit_char >= 'A' && digit_char <= 'F') {
			digit_byte = digit_char - 'A' + 10;
		} else {
			return false;
		}

		if (*ptrv6++ != '.') {
			return false;
		}

		if (i % 2 == 1) {
			out->s6_addr[i / 2] |= digit_byte;
		} else {
			out->s6_addr[i / 2] |= digit_byte << 4;
		}
	}

	return strcasecmp(ptrv6, IPV6_PTR_SUFFIX) == 0;
}

static bool is_own_reverse_name(const char *name, struct net_if *iface)
{
	struct net_in6_addr addr6;
	struct net_in_addr addr4;
	struct net_if_addr *ifaddr = NULL;

	if (IS_ENABLED(CONFIG_NET_IPV4) && mdns_responder_parse_ptrv4(name, &addr4)) {
		ifaddr = net_if_ipv4_addr_lookup_by_iface(iface, &addr4);
	} else if (IS_ENABLED(CONFIG_NET_IPV6) &&
		mdns_responder_parse_ptrv6(name, &addr6)) {
		ifaddr = net_if_ipv6_addr_lookup_by_iface(iface, &addr6);
	}

	return ifaddr != NULL && (ifaddr->addr_state == NET_ADDR_PREFERRED ||
		ifaddr->addr_state == NET_ADDR_DEPRECATED);
}

static int dns_read(int sock,
		    struct net_buf *dns_data,
		    size_t len,
		    struct net_sockaddr *src_addr,
		    size_t addrlen,
		    struct net_if *recv_if)
{
	/* Helper struct to track the dns msg received from the server */
	const char *hostname = net_hostname_get();
	int hostname_len = strlen(hostname);
	int family = src_addr->sa_family;
	struct net_buf *result;
	struct dns_msg_t dns_msg;
	uint16_t dns_id = 0U;
	int min_interval_ms;
	int data_len;
	int queries;
	int ret;

	data_len = MIN(len, MDNS_RESOLVER_BUF_SIZE);

	/* Store the DNS query name into a temporary net_buf, which will be
	 * eventually used to send a response
	 */
	result = net_buf_alloc(&mdns_msg_pool, BUF_ALLOC_TIMEOUT);
	if (!result) {
		ret = -ENOMEM;
		goto quit;
	}

	dns_msg.msg = dns_data->data;
	dns_msg.msg_size = data_len;

	ret = mdns_unpack_query_header(&dns_msg, &dns_id);
	if (ret < 0) {
		goto quit;
	}

	queries = ret;

	/* RFC 6762 section 6 limits multicast answers, not the unicast answer to a
	 * legacy query. An answer to a probe, a query with records in its
	 * authority section, defends a name and may be multicast sooner.
	 */
	if (is_legacy_query(src_addr)) {
		min_interval_ms = 0;
	} else if (dns_header_nscount(dns_msg.msg) != 0) {
		min_interval_ms = PROBE_ANSWER_INTERVAL_MS;
	} else {
		min_interval_ms = MULTICAST_INTERVAL_MS;
	}

	NET_DBG("Received %d %s from %s:%u", queries,
		queries > 1 ? "queries" : "query",
		net_sprint_addr(family,
				family == NET_AF_INET ?
				(const void *)&net_sin(src_addr)->sin_addr :
				(const void *)&net_sin6(src_addr)->sin6_addr),
				net_ntohs(family == NET_AF_INET ?
				net_sin(src_addr)->sin_port :
				net_sin6(src_addr)->sin6_port));

	do {
		enum dns_rr_type qtype;
		enum dns_class qclass;
		uint8_t *lquery;

		(void)memset(result->data, 0, net_buf_tailroom(result));
		result->len = 0U;

		ret = dns_unpack_query(&dns_msg, result, &qtype, &qclass);
		if (ret < 0) {
			goto quit;
		}

		NET_DBG("[%d] query %s/%s label %s (%d bytes)", queries,
			dns_qtype_to_str(qtype), "IN",
			result->data, ret);

		/* Handle only .local queries */
		lquery = strrchr(result->data, '.');
		if (lquery != NULL && memcmp(lquery, (const void *){".local"}, 7) == 0) {
			/* If the query matches to our hostname, then send reply.
			 * We skip the first dot, and make sure there is dot after
			 * matching hostname.
			 */
			if (strncasecmp(hostname, result->data, hostname_len) == 0 &&
			    (result->len) >= hostname_len &&
			    &result->data[hostname_len] == lquery &&
				qtype != DNS_RR_TYPE_PTR) {

				NET_DBG("%s %s %s to our hostname %s%s", "mDNS",
					family == NET_AF_INET ? "IPv4" : "IPv6", "query", hostname,
					".local");
				send_response(sock, family, src_addr, addrlen, result, qtype,
					      recv_if, dns_id, min_interval_ms);
			} else if (IS_ENABLED(CONFIG_MDNS_RESPONDER_DNS_SD) &&
				   (qtype == DNS_RR_TYPE_PTR || qtype == DNS_RR_TYPE_SRV ||
				    qtype == DNS_RR_TYPE_TXT)) {
				send_sd_response(sock, family, src_addr, addrlen, result, recv_if,
						 qtype, dns_id, min_interval_ms);
			}
		} else if (qtype == DNS_RR_TYPE_PTR && is_own_reverse_name(result->data, recv_if)) {
			send_response(sock, family, src_addr, addrlen, result, qtype, recv_if,
				      dns_id, min_interval_ms);
		}

	} while (--queries);

	ret = 0;

quit:
	if (result) {
		net_buf_unref(result);
	}

	return ret;
}

/* The probing sends mDNS query so in order that to work the mDNS resolver
 * needs to be enabled.
 */
#if defined(CONFIG_MDNS_RESPONDER_PROBE)

static int add_address(struct net_if *iface, net_sa_family_t family,
		       const void *address, size_t addrlen)
{
	size_t expected_len;
	int first_free;

	if (family != NET_AF_INET && family != NET_AF_INET6) {
		return -EINVAL;
	}

	if (family == NET_AF_INET) {
		expected_len = sizeof(struct net_in_addr);
	} else {
		expected_len = sizeof(struct net_in6_addr);
	}

	if (addrlen != expected_len) {
		return -EINVAL;
	}

	first_free = -1;

	ARRAY_FOR_EACH(mon_if, j) {
		if (!mon_if[j].in_use) {
			if (first_free < 0) {
				first_free = j;
			}
		}

		if (mon_if[j].iface != iface) {
			continue;
		}

		if (mon_if[j].addr.family != family) {
			continue;
		}

		if (memcmp(&mon_if[j].addr.in_addr, address, expected_len) == 0) {
			mon_if[j].in_use = true;
			return -EALREADY;
		}
	}

	if (first_free >= 0) {
		mon_if[first_free].in_use = true;
		mon_if[first_free].iface = iface;
		mon_if[first_free].addr.family = family;

		memcpy(&mon_if[first_free].addr.in_addr, address, expected_len);

		NET_DBG("%s added %s address %s to iface %d in slot %d",
			"mDNS", family == NET_AF_INET ? "IPv4" : "IPv6",
			family == NET_AF_INET ? net_sprint_ipv4_addr(address) :
					    net_sprint_ipv6_addr(address),
			net_if_get_by_iface(iface), first_free);
		return 0;
	}

	return -ENOENT;
}

static int del_address(struct net_if *iface, net_sa_family_t family,
		       const void *address, size_t addrlen)
{
	size_t expected_len;

	if (family != NET_AF_INET && family != NET_AF_INET6) {
		return -EINVAL;
	}

	if (family == NET_AF_INET) {
		expected_len = sizeof(struct net_in_addr);
	} else {
		expected_len = sizeof(struct net_in6_addr);
	}

	ARRAY_FOR_EACH(mon_if, j) {
		if (!mon_if[j].in_use) {
			continue;
		}

		if (mon_if[j].iface != iface) {
			continue;
		}

		if (mon_if[j].addr.family != family) {
			continue;
		}

		if (memcmp(&mon_if[j].addr.in_addr, address, expected_len) == 0) {
			mon_if[j].in_use = false;
			return 0;
		}
	}

	return -ENOENT;
}

static void probe_cb(enum dns_resolve_status status,
		     struct dns_addrinfo *info,
		     void *user_data)
{
	struct mdns_probe_user_data *ud = user_data;

	NET_DBG("status %d", status);

	/* The query is still active while its last callback runs, so closing the
	 * context below cancels it and gets us here once more.
	 */
	if (ud->ctx->probe_ctx.state == DNS_RESOLVE_CONTEXT_DEACTIVATING) {
		return;
	}

	if (status != DNS_EAI_ALLDONE && status != DNS_EAI_CANCELED &&
	    status != DNS_EAI_SYSTEM) {
		return;
	}

	if (status == DNS_EAI_ALLDONE) {
		/* We got a reply, so we can stop probing as there was reply
		 * to our query.
		 */
		cancel_probes(ud->ctx);
		failed_probes++;

		NET_WARN("mDNS probe received data, will not use \"%s\" name.",
			 ud->query);
	}

	dns_resolve_close(&ud->ctx->probe_ctx);

	/* The last probe to end starts the responder, unless it found a conflict.
	 * A conflict found by another probe is checked by the handler.
	 */
	if (atomic_dec(&probe_count) <= 1 && status == DNS_EAI_CANCELED) {
		int ret;

		/* Schedule a handler that will initialize the listener
		 * and start announcing the services.
		 */
		ret = k_work_reschedule_for_queue(&mdns_work_q,
						  &init_listener_timer,
						  K_NO_WAIT);
		if (ret < 0) {
			NET_DBG("Cannot schedule %s init work (%d)", "mDNS", ret);
		}
	}
}

#define PROBE_TIMEOUT 1750 /* in ms, see RFC 6762 ch 8.1 */
#define PORT_COUNT 5

/* Sending unsolicited mDNS query when interface is up. RFC 6762 ch 8.1 */
static int send_probe(struct mdns_responder_context *ctx)
{
	const char *hostname = net_hostname_get();
	struct net_sockaddr *servers[2] = { 0 };
	struct net_sockaddr_in6 server = { 0 };
	int interfaces[ARRAY_SIZE(servers)] = { 0 };
	uint16_t local_port;
	int ret;

	NET_DBG("%s %s %s to our hostname %s%s iface %d", "mDNS",
		ctx->dispatcher.local_addr_storage.ss_family == NET_AF_INET ? "IPv4" : "IPv6",
		"probe", hostname, ".local", net_if_get_by_iface(ctx->iface));

	ret = 0;
	do {
		local_port = sys_rand16_get() | 0x8000;
		ret++;
	} while (net_socket_port_in_use(NET_IPPROTO_UDP, local_port,
					net_sad(&ctx->dispatcher.local_addr_storage)) &&
		 ret < PORT_COUNT);
	if (ret >= PORT_COUNT) {
		NET_ERR("No available port, %s probe fails!", "mDNS");
		ret = -EIO;
		goto out;
	}

	if (ctx->dispatcher.local_addr_storage.ss_family == NET_AF_INET) {
		create_ipv4_addr((struct net_sockaddr_in *)&server);
	} else {
		create_ipv6_addr(&server);
	}

	servers[0] = (struct net_sockaddr *)&server;
	interfaces[0] = net_if_get_by_iface(ctx->iface);

	ret = dns_resolve_init_with_svc(&ctx->probe_ctx, NULL,
					(const struct net_sockaddr **)servers,
					ctx->dispatcher.svc, local_port,
					interfaces);
	if (ret < 0) {
		NET_DBG("Cannot initialize DNS resolver (%d)", ret);
		goto out;
	}

	snprintk(ctx->probe_data.query, sizeof(ctx->probe_data.query),
		 "%s%s", hostname, ".local");

	ctx->probe_data.dns_id = 0U;
	ctx->probe_data.ctx = ctx;

	NET_DBG("Sending mDNS probe for %s to iface %d",
		ctx->probe_data.query, interfaces[0]);

	/* Then the actual probe sending. RFC 6762 ch 8.1 says to use
	 * the ANY resource type. Use the internal resolve function that does
	 * not use cache.
	 */
	ret = dns_resolve_name_internal(&ctx->probe_ctx, ctx->probe_data.query,
					DNS_QUERY_TYPE_ANY,
					&ctx->probe_data.dns_id, probe_cb,
					&ctx->probe_data, PROBE_TIMEOUT,
					false);
	if (ret < 0) {
		NET_DBG("Cannot send mDNS probe (%d)", ret);
		goto fail;
	}

	atomic_inc(&probe_count);

	return 0;

fail:
	dns_resolve_close(&ctx->probe_ctx);
out:
	return ret;
}

static void cancel_probes(struct mdns_responder_context *ctx)
{
#if defined(CONFIG_NET_IPV4)
	ARRAY_FOR_EACH(v4_ctx, i) {
		if (&v4_ctx[i] == ctx) {
			continue;
		}

		NET_DBG("Cancel probe for %s mDNS ctx %p", "IPv4", ctx);

		(void)k_work_cancel_delayable(&v4_ctx[i].probe_timer);
	}
#endif /* defined(CONFIG_NET_IPV4) */

#if defined(CONFIG_NET_IPV6)
	ARRAY_FOR_EACH(v6_ctx, i) {
		if (&v6_ctx[i] == ctx) {
			continue;
		}

		NET_DBG("Cancel probe for %s mDNS ctx %p", "IPv6", ctx);

		(void)k_work_cancel_delayable(&v6_ctx[i].probe_timer);
	}
#endif /* defined(CONFIG_NET_IPV6) */
}

static void probing(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct mdns_responder_context *ctx =
		CONTAINER_OF(dwork, struct mdns_responder_context, probe_timer);
	int ret;

	if (failed_probes > 0) {
		/* No point doing any new probe because one already failed */
		NET_DBG("Probe already failed, not sending any more probes.");

		(void)k_work_cancel_delayable(&init_listener_timer);
		return;
	}

	ret = send_probe(ctx);
	if (ret < 0) {
		if (errno == EEXIST) {
			/* Cancel the other possible probes */
			cancel_probes(ctx);
		}

		NET_DBG("Cannot send %s mDNS probe (%d, errno %d)",
			ctx->dispatcher.local_addr_storage.ss_family == NET_AF_INET ? "IPv4" :
			(ctx->dispatcher.local_addr_storage.ss_family == NET_AF_INET6 ? "IPv6" :
			 ""),
			ret, errno);
	}
}

#if defined(CONFIG_NET_DHCPV4)
/* This is arbitrary delay to let things cool down a bit before announcing
 * the address.
 */
#define ANNOUNCE_DELAY 100 /* ms */

static void start_announce(struct net_if *iface)
{
	int ret;

	/* Don't preempt the probe -> init_listener sequence on the very first
	 * address (e.g. DHCP binding races the RFC 6762 probe timer). Once
	 * init_listener() succeeds it already announces via its own call to
	 * announce_start() below, so this is only needed for re-announces
	 * after the listener is already up (lease renewal, etc).
	 */
	if (!init_listener_done) {
		return;
	}

	do_announce = true;
	announce_count = 0;
	mark_needs_announce(iface, true);

	ret = k_work_reschedule_for_queue(&mdns_work_q,
					  &announce_timer,
					  K_MSEC(ANNOUNCE_DELAY));
	if (ret < 0) {
		NET_DBG("Cannot schedule %s announce work (%d)", "mDNS", ret);
	}
}
#endif /* CONFIG_NET_DHCPV4 */

#if defined(CONFIG_NET_IPV4)
static void mdns_addr_ipv4_event_handler(uint64_t mgmt_event, struct net_if *iface, void *info,
					 size_t info_length, void *user_data __unused)
{
	uint32_t probe_delay = sys_rand32_get() % 250;
	int ret;

	if ((mgmt_event != NET_EVENT_IPV4_ADDR_ADD) && (mgmt_event != NET_EVENT_IPV4_ADDR_DEL)) {
		return;
	}

	if (!mdns_iface_is_enabled(iface)) {
		return;
	}

	ARRAY_FOR_EACH(v4_ctx, i) {
		if (v4_ctx[i].iface != iface) {
			continue;
		}

		if (mgmt_event == NET_EVENT_IPV4_ADDR_ADD) {
			ret = add_address(iface, NET_AF_INET, info, info_length);
			if (ret < 0 && ret != -EALREADY) {
				NET_DBG("Cannot %s %s address (%d)", "add", "IPv4", ret);
				return;
			}

			ret = k_work_reschedule_for_queue(&mdns_work_q,
							  &v4_ctx[i].probe_timer,
							  K_MSEC(probe_delay));
			if (ret < 0) {
				NET_DBG("Cannot schedule %s probe work (%d)", "IPv4", ret);
			} else {
				NET_DBG("%s %s probing scheduled for iface %d ctx %p",
					"IPv4", "add", net_if_get_by_iface(iface),
					&v4_ctx[i]);
			}
		} else {
			ret = del_address(iface, NET_AF_INET, info, info_length);
			if (ret < 0) {
				if (ret == -ENOENT) {
					continue;
				}

				NET_DBG("Cannot %s %s address (%d)", "del", "IPv4", ret);
				return;
			}

			if (!net_if_is_up(iface)) {
				continue;
			}

			ret = k_work_reschedule_for_queue(&mdns_work_q,
							  &v4_ctx[i].probe_timer,
							  K_MSEC(probe_delay));
			if (ret < 0) {
				NET_DBG("Cannot schedule %s probe work (%d)", "IPv4", ret);
			} else {
				NET_DBG("%s %s probing scheduled for iface %d ctx %p",
					"IPv4", "del", net_if_get_by_iface(iface),
					&v4_ctx[i]);
			}
		}

		return;
	}
}

NET_MGMT_REGISTER_EVENT_HANDLER(mdns_addr_ipv4_events,
				NET_EVENT_IPV4_ADDR_ADD | NET_EVENT_IPV4_ADDR_DEL,
				mdns_addr_ipv4_event_handler, NULL);
#endif /* defined(CONFIG_NET_IPV4) */

#if defined(CONFIG_NET_IPV6)
static void mdns_addr_ipv6_event_handler(uint64_t mgmt_event, struct net_if *iface, void *info,
					 size_t info_length, void *user_data __unused)
{
	uint32_t probe_delay = sys_rand32_get() % 250;
	int ret;

	if ((mgmt_event != NET_EVENT_IPV6_ADDR_ADD) && (mgmt_event != NET_EVENT_IPV6_ADDR_DEL)) {
		return;
	}

	if (!mdns_iface_is_enabled(iface)) {
		return;
	}

	ARRAY_FOR_EACH(v6_ctx, i) {
		if (v6_ctx[i].iface != iface) {
			continue;
		}

		if (mgmt_event == NET_EVENT_IPV6_ADDR_ADD) {
			ret = add_address(iface, NET_AF_INET6, info, info_length);
			if (ret < 0 && ret != -EALREADY) {
				NET_DBG("Cannot %s %s address (%d)", "add", "IPv6", ret);
				return;
			}

			ret = k_work_reschedule_for_queue(&mdns_work_q,
							  &v6_ctx[i].probe_timer,
							  K_MSEC(probe_delay));
			if (ret < 0) {
				NET_DBG("Cannot schedule %s probe work (%d)", "IPv6", ret);
			} else {
				NET_DBG("%s %s probing scheduled for iface %d ctx %p",
					"IPv6", "add", net_if_get_by_iface(iface),
					&v6_ctx[i]);
			}
		} else {
			ret = del_address(iface, NET_AF_INET6, info, info_length);
			if (ret < 0) {
				if (ret == -ENOENT) {
					continue;
				}

				NET_DBG("Cannot %s %s address (%d)", "del", "IPv6", ret);
				return;
			}

			if (!net_if_is_up(iface)) {
				continue;
			}

			ret = k_work_reschedule_for_queue(&mdns_work_q,
							  &v6_ctx[i].probe_timer,
							  K_MSEC(probe_delay));
			if (ret < 0) {
				NET_DBG("Cannot schedule %s probe work (%d)", "IPv6", ret);
			} else {
				NET_DBG("%s %s probing scheduled for iface %d ctx %p",
					"IPv6", "del", net_if_get_by_iface(iface),
					&v6_ctx[i]);
			}
		}

		return;
	}
}

NET_MGMT_REGISTER_EVENT_HANDLER(mdns_addr_ipv6_events,
				NET_EVENT_IPV6_ADDR_ADD | NET_EVENT_IPV6_ADDR_DEL,
				mdns_addr_ipv6_event_handler, NULL);
#endif /* defined(CONFIG_NET_IPV6) */

#if defined(CONFIG_NET_DHCPV4)
static void mdns_addr_dhcpv4_event_handler(uint64_t mgmt_event, struct net_if *iface,
					   void *info __unused, size_t info_length __unused,
					   void *user_data __unused)
{
	if (!mdns_iface_is_enabled(iface)) {
		return;
	}

	if (mgmt_event == NET_EVENT_IPV4_DHCP_BOUND) {
		start_announce(iface);
	}
}

NET_MGMT_REGISTER_EVENT_HANDLER(mdns_addr_dhcpv4_events, NET_EVENT_IPV4_DHCP_BOUND,
				mdns_addr_dhcpv4_event_handler, NULL);
#endif /* CONFIG_NET_DHCPV4 */

static void mdns_conn_event_handler(uint64_t mgmt_event, struct net_if *iface __unused,
				    void *info __unused, size_t info_length __unused,
				    void *user_data __unused)
{
	if (mgmt_event == NET_EVENT_L4_DISCONNECTED) {
		/* Clear the failed probes counter so that we can start
		 * probing again.
		 */
		failed_probes = 0;
	}
}

NET_MGMT_REGISTER_EVENT_HANDLER(mdns_conn_events, NET_EVENT_L4_DISCONNECTED,
				mdns_conn_event_handler, NULL);
#endif /* CONFIG_MDNS_RESPONDER_PROBE */

static int mdns_join_mcast_group(int sock, net_sa_family_t family, int ifindex)
{
	int ret;

	if (IS_ENABLED(CONFIG_NET_IPV4) && family == NET_AF_INET) {
		struct net_sockaddr_in maddr;
		struct net_ip_mreqn mreqn = {0};

		create_ipv4_addr(&maddr);
		mreqn.imr_multiaddr = maddr.sin_addr;
		mreqn.imr_ifindex = ifindex;

		/* Pin multicast egress to this interface. */
		(void)zsock_setsockopt(sock, NET_IPPROTO_IP, ZSOCK_IP_MULTICAST_IF, &mreqn,
				       sizeof(mreqn));

		ret = zsock_setsockopt(sock, NET_IPPROTO_IP, ZSOCK_IP_ADD_MEMBERSHIP, &mreqn,
				       sizeof(mreqn));
	} else if (IS_ENABLED(CONFIG_NET_IPV6) && family == NET_AF_INET6) {
		struct net_sockaddr_in6 maddr;
		struct net_ipv6_mreq mreq = {0};

		create_ipv6_addr(&maddr);
		mreq.ipv6mr_multiaddr = maddr.sin6_addr;
		mreq.ipv6mr_ifindex = ifindex;

		/* Pin multicast egress to this interface. */
		(void)zsock_setsockopt(sock, NET_IPPROTO_IPV6, ZSOCK_IPV6_MULTICAST_IF, &ifindex,
				       sizeof(ifindex));

		ret = zsock_setsockopt(sock, NET_IPPROTO_IPV6, ZSOCK_IPV6_ADD_MEMBERSHIP, &mreq,
				       sizeof(mreq));
	} else {
		return -EPFNOSUPPORT;
	}

	if (ret < 0) {
		return -errno;
	}

	return 0;
}

static int dispatcher_cb(struct dns_socket_dispatcher *ctx, int sock,
			 struct net_sockaddr *addr, size_t addrlen,
			 struct net_buf *dns_data, size_t len)
{
	struct net_if *recv_if = NULL;
	int ret;

	/* Use the bound iface so replies match the link the query arrived on. */
	if (ctx->ifindex > 0) {
		recv_if = net_if_get_by_index(ctx->ifindex);
	}

	ret = dns_read(sock, dns_data, len, addr, addrlen, recv_if);
	if (ret < 0 && ret != -EINVAL && ret != -ENOENT) {
		NET_DBG("%s read failed (%d)", "mDNS", ret);
	}

	return ret;
}

static int register_dispatcher(struct mdns_responder_context *ctx,
			       const struct net_socket_service_desc *svc,
			       struct net_sockaddr *local,
			       size_t local_len,
			       int ifindex,
			       struct zsock_pollfd *fds,
			       size_t fds_len)
{
	ctx->dispatcher.type = DNS_SOCKET_RESPONDER;
	ctx->dispatcher.cb = dispatcher_cb;
	ctx->dispatcher.fds = fds;
	ctx->dispatcher.fds_len = fds_len;
	ctx->dispatcher.sock = ctx->sock;
	ctx->dispatcher.svc = svc;
	ctx->dispatcher.mdns_ctx = ctx;
	ctx->dispatcher.pair = NULL;
	ctx->dispatcher.ifindex = ifindex;

	/* Mark the fd so that "net sockets" can show it. This is needed if there
	 * is already a socket bound to same port and the dispatcher will mux
	 * the connections. Without this, the FD in "net sockets" services list will
	 * show the socket descriptor value as -1.
	 */
	svc->pev[0].event.fd = ctx->sock;

	if (IS_ENABLED(CONFIG_NET_IPV6) && local->sa_family == NET_AF_INET6) {
		if (local_len < sizeof(struct net_sockaddr_in6)) {
			return -EINVAL;
		}

		memcpy(&ctx->dispatcher.local_addr_storage, local,
		       sizeof(struct net_sockaddr_in6));
	} else if (IS_ENABLED(CONFIG_NET_IPV4) && local->sa_family == NET_AF_INET) {
		if (local_len < sizeof(struct net_sockaddr_in)) {
			return -EINVAL;
		}

		memcpy(&ctx->dispatcher.local_addr_storage, local,
		       sizeof(struct net_sockaddr_in));
	} else {
		return -ENOTSUP;
	}

	return dns_dispatcher_register(&ctx->dispatcher);
}

#if defined(CONFIG_MDNS_RESPONDER_PROBE)
/* Initialize things so that we can do probing before staring the listener */
static int pre_init_listener(void)
{
	int ok = 0;
	struct net_if *iface;
	int iface_count;

	NET_IFACE_COUNT(&iface_count);
	NET_DBG("Pre-init %s for %d interface%s", "mDNS", iface_count,
		iface_count > 1 ? "s" : "");

#if defined(CONFIG_NET_IPV6)
	if ((iface_count > MAX_IPV6_IFACE_COUNT && MAX_IPV6_IFACE_COUNT > 0)) {
		NET_WARN("You have %d %s interfaces configured but there "
			 "are %d network interfaces in the system.",
			 MAX_IPV6_IFACE_COUNT, "IPv6", iface_count);
	}

	ARRAY_FOR_EACH(v6_ctx, i) {
		iface = net_if_get_by_index(i + 1);
		if (iface == NULL || !net_if_flag_is_set(iface, NET_IF_IPV6)) {
			continue;
		}

		if (!mdns_iface_is_enabled(iface)) {
			continue;
		}

		v6_ctx[i].iface = iface;
		/* Mark the socket as not yet created so that an announce that
		 * is triggered (e.g. by a DHCP bound event) before the listener
		 * is initialized does not try to send on it.
		 */
		v6_ctx[i].sock = -1;
		v6_ctx[i].dispatcher.local_addr_storage.ss_family = NET_AF_INET6;
		v6_ctx[i].dispatcher.svc = &v6_svc;

		k_work_init_delayable(&v6_ctx[i].probe_timer, probing);

		ok++;
	}
#endif /* CONFIG_NET_IPV6 */

#if defined(CONFIG_NET_IPV4)
	if ((iface_count > MAX_IPV4_IFACE_COUNT && MAX_IPV4_IFACE_COUNT > 0)) {
		NET_WARN("You have %d %s interfaces configured but there "
			 "are %d network interfaces in the system.",
			 MAX_IPV4_IFACE_COUNT, "IPv4", iface_count);
	}

	ARRAY_FOR_EACH(v4_ctx, i) {
		iface = net_if_get_by_index(i + 1);
		if (iface == NULL || !net_if_flag_is_set(iface, NET_IF_IPV4)) {
			continue;
		}

		if (!mdns_iface_is_enabled(iface)) {
			continue;
		}

		v4_ctx[i].iface = iface;
		/* Mark the socket as not yet created so that an announce that
		 * is triggered (e.g. by a DHCP bound event) before the listener
		 * is initialized does not try to send on it.
		 */
		v4_ctx[i].sock = -1;
		v4_ctx[i].dispatcher.local_addr_storage.ss_family = NET_AF_INET;
		v4_ctx[i].dispatcher.svc = &v4_svc;

		k_work_init_delayable(&v4_ctx[i].probe_timer, probing);

		ok++;
	}
#endif /* CONFIG_NET_IPV4 */

	if (ok == 0) {
		NET_WARN("Cannot pre-init %s responder", "mDNS");
		return -ENOENT;
	}

	return 0;
}
#endif /* CONFIG_MDNS_RESPONDER_PROBE */

static int init_listener(void)
{
	int ret, ok = 0, ifindex;
	char name[INTERFACE_NAME_LEN + 1];
	struct net_ifreq if_req;
	struct net_if *iface;
	int iface_count, fds_pos;

	NET_IFACE_COUNT(&iface_count);
	NET_DBG("Setting %s listener to %d interface%s", "mDNS", iface_count,
		iface_count > 1 ? "s" : "");

#if defined(CONFIG_NET_IPV6)
	/* Because there is only one IPv6 socket service context for all
	 * IPv6 sockets, we must collect the sockets in one place (ipv6_fds,
	 * defined at file scope).
	 */
	struct net_sockaddr_in6 local_addr6;
	int v6;

	if ((iface_count > MAX_IPV6_IFACE_COUNT && MAX_IPV6_IFACE_COUNT > 0)) {
		NET_WARN("You have %d %s interfaces configured but there "
			 "are %d network interfaces in the system.",
			 MAX_IPV6_IFACE_COUNT, "IPv6", iface_count);
	}

	create_ipv6_addr(&local_addr6);

	ARRAY_FOR_EACH(ipv6_fds, i) {
		ipv6_fds[i].fd = -1;
	}

	fds_pos = 0;

	ARRAY_FOR_EACH(v6_ctx, i) {
		ARRAY_FOR_EACH(v6_ctx[i].fds, j) {
			v6_ctx[i].fds[j].fd = -1;
		}

		/* Mark the slot closed up front. Skipped slots (no socket,
		 * disabled or missing interface) must not look "open" to the
		 * teardown path, otherwise mdns_close_listeners() would act on
		 * a zero-initialized slot and close(0) an unrelated fd. The
		 * success path below overwrites this with the real socket.
		 */
		v6_ctx[i].sock = -1;

		v6 = get_socket(NET_AF_INET6);
		if (v6 < 0) {
			NET_ERR("Cannot get %s socket (%d %s interfaces). Max sockets is %d (%d)",
				"IPv6", MAX_IPV6_IFACE_COUNT,
				"IPv6", CONFIG_NET_MAX_CONTEXTS, v6);
			continue;
		}

		iface = net_if_get_by_index(i + 1);
		if (iface == NULL || !net_if_flag_is_set(iface, NET_IF_IPV6)) {
			zsock_close(v6);
			continue;
		}

		if (!mdns_iface_is_enabled(iface)) {
			zsock_close(v6);
			continue;
		}

		ifindex = net_if_get_by_iface(iface);

		ret = net_if_get_name(iface, name, sizeof(name));
		if (ret < 0) {
			NET_DBG("Cannot get interface name for %d (%d)",
				ifindex, ret);
		} else {
			memset(&if_req, 0, sizeof(if_req));
			memcpy(if_req.ifr_name, name,
			       MIN(sizeof(name) - 1, sizeof(if_req.ifr_name) - 1));

			ret = zsock_setsockopt(v6, ZSOCK_SOL_SOCKET, ZSOCK_SO_BINDTODEVICE,
					       &if_req, sizeof(if_req));
			if (ret < 0) {
				NET_DBG("Cannot bind sock %d to interface %d (%d)",
					v6, ifindex, ret);
			} else {
				NET_DBG("Bound %s sock %d to interface %d",
					"IPv6", v6, ifindex);
			}
		}

		ret = mdns_join_mcast_group(v6, NET_AF_INET6, ifindex);
		/* -ENETDOWN is expected on a down interface: igmp/mld keeps the group
		 * registered and rejoins it at IF_UP, so no manual fallback is needed.
		 */
		if (ret < 0 && ret != -ENETDOWN) {
			NET_DBG("Cannot join %s multicast group on iface %d (%d)", "IPv6", ifindex,
				ret);
		}

		v6_ctx[i].sock = v6;
		ret = -1;

		ARRAY_FOR_EACH(v6_ctx[i].fds, j) {
			if (v6_ctx[i].fds[j].fd == v6) {
				ret = 0;
				break;
			}

			if (v6_ctx[i].fds[j].fd < 0) {
				v6_ctx[i].fds[j].fd = v6;
				v6_ctx[i].fds[j].events = ZSOCK_POLLIN;
				ipv6_fds[fds_pos].fd = v6;
				ipv6_fds[fds_pos++].events = ZSOCK_POLLIN;
				ret = 0;
				break;
			}
		}

		if (ret < 0) {
			NET_DBG("Cannot set %s to socket (%d)", "polling", ret);
			zsock_close(v6);
			continue;
		}

		ret = register_dispatcher(&v6_ctx[i], &v6_svc, (struct net_sockaddr *)&local_addr6,
					  sizeof(local_addr6), ifindex, ipv6_fds,
					  ARRAY_SIZE(ipv6_fds));
		if (ret < 0 && ret != -EALREADY) {
			NET_DBG("Cannot register %s %s socket service (%d)",
				"IPv6", "mDNS", ret);
			zsock_close(v6);
		} else {
			ok++;
		}
	}
#endif /* CONFIG_NET_IPV6 */

#if defined(CONFIG_NET_IPV4)
	struct net_sockaddr_in local_addr4;
	int v4;

	if ((iface_count > MAX_IPV4_IFACE_COUNT && MAX_IPV4_IFACE_COUNT > 0)) {
		NET_WARN("You have %d %s interfaces configured but there "
			 "are %d network interfaces in the system.",
			 MAX_IPV4_IFACE_COUNT, "IPv4", iface_count);
	}

	create_ipv4_addr(&local_addr4);

	ARRAY_FOR_EACH(ipv4_fds, i) {
		ipv4_fds[i].fd = -1;
	}

	fds_pos = 0;

	ARRAY_FOR_EACH(v4_ctx, i) {
		ARRAY_FOR_EACH(v4_ctx[i].fds, j) {
			v4_ctx[i].fds[j].fd = -1;
		}

		/* Mark the slot closed up front. Skipped slots (no socket,
		 * disabled or missing interface) must not look "open" to the
		 * teardown path, otherwise mdns_close_listeners() would act on
		 * a zero-initialized slot and close(0) an unrelated fd. The
		 * success path below overwrites this with the real socket.
		 */
		v4_ctx[i].sock = -1;

		v4 = get_socket(NET_AF_INET);
		if (v4 < 0) {
			NET_ERR("Cannot get %s socket (%d %s interfaces). Max sockets is %d (%d)",
				"IPv4", MAX_IPV4_IFACE_COUNT,
				"IPv4", CONFIG_NET_MAX_CONTEXTS, v4);
			continue;
		}

		iface = net_if_get_by_index(i + 1);
		if (iface == NULL || !net_if_flag_is_set(iface, NET_IF_IPV4)) {
			zsock_close(v4);
			continue;
		}

		if (!mdns_iface_is_enabled(iface)) {
			zsock_close(v4);
			continue;
		}

		ifindex = net_if_get_by_iface(iface);

		ret = net_if_get_name(iface, name, sizeof(name));
		if (ret < 0) {
			NET_DBG("Cannot get interface name for %d (%d)",
				ifindex, ret);
		} else {
			memset(&if_req, 0, sizeof(if_req));
			memcpy(if_req.ifr_name, name,
			       MIN(sizeof(name) - 1, sizeof(if_req.ifr_name) - 1));

			ret = zsock_setsockopt(v4, ZSOCK_SOL_SOCKET, ZSOCK_SO_BINDTODEVICE,
					       &if_req, sizeof(if_req));
			if (ret < 0) {
				NET_DBG("Cannot bind sock %d to interface %d (%d)",
					v4, ifindex, ret);
			} else {
				NET_DBG("Bound %s sock %d to interface %d",
					"IPv4", v4, ifindex);
			}
		}

		ret = mdns_join_mcast_group(v4, NET_AF_INET, ifindex);
		if (ret < 0 && ret != -ENETDOWN) {
			NET_DBG("Cannot join %s multicast group on iface %d (%d)", "IPv4", ifindex,
				ret);
		}

		v4_ctx[i].sock = v4;
		ret = -1;

		ARRAY_FOR_EACH(v4_ctx[i].fds, j) {
			if (v4_ctx[i].fds[j].fd == v4) {
				ret = 0;
				break;
			}

			if (v4_ctx[i].fds[j].fd < 0) {
				v4_ctx[i].fds[j].fd = v4;
				v4_ctx[i].fds[j].events = ZSOCK_POLLIN;
				ipv4_fds[fds_pos].fd = v4;
				ipv4_fds[fds_pos++].events = ZSOCK_POLLIN;
				ret = 0;
				break;
			}
		}

		if (ret < 0) {
			NET_DBG("Cannot set %s to socket (%d)", "polling", ret);
			zsock_close(v4);
			continue;
		}

		ret = register_dispatcher(&v4_ctx[i], &v4_svc, (struct net_sockaddr *)&local_addr4,
					  sizeof(local_addr4), ifindex, ipv4_fds,
					  ARRAY_SIZE(ipv4_fds));
		if (ret < 0 && ret != -EALREADY) {
			NET_DBG("Cannot register %s %s socket service (%d)",
				"IPv4", "mDNS", ret);
			zsock_close(v4);
		} else {
			ok++;
		}
	}
#endif /* CONFIG_NET_IPV4 */

	if (ok == 0) {
		NET_WARN("Cannot start %s responder", "mDNS");
		return -ENOENT;
	}

	return 0;
}

#if defined(CONFIG_MDNS_RESPONDER_RUNTIME_IFACE_CONTROL)
static K_MUTEX_DEFINE(reconfigure_lock);
static void mdns_leave_groups_cb(struct net_if *iface, void *user_data);

/* Tear down every listener socket and its dispatcher registration. The sockets
 * are recreated for the interfaces that remain enabled by init_listener().
 */
static void mdns_close_listeners(void)
{
#if defined(CONFIG_NET_IPV6)
	ARRAY_FOR_EACH(v6_ctx, i) {
		int sock = v6_ctx[i].sock;

		if (sock < 0) {
			continue;
		}

		(void)dns_dispatcher_unregister(&v6_ctx[i].dispatcher);
		(void)zsock_close(sock);
		v6_ctx[i].sock = -1;

		ARRAY_FOR_EACH(v6_ctx[i].fds, j) {
			v6_ctx[i].fds[j].fd = -1;
		}
	}
#endif /* CONFIG_NET_IPV6 */

#if defined(CONFIG_NET_IPV4)
	ARRAY_FOR_EACH(v4_ctx, i) {
		int sock = v4_ctx[i].sock;

		if (sock < 0) {
			continue;
		}

		(void)dns_dispatcher_unregister(&v4_ctx[i].dispatcher);
		(void)zsock_close(sock);
		v4_ctx[i].sock = -1;

		ARRAY_FOR_EACH(v4_ctx[i].fds, j) {
			v4_ctx[i].fds[j].fd = -1;
		}
	}
#endif /* CONFIG_NET_IPV4 */
}

#if defined(CONFIG_NET_TEST)
/* Test-only helper. Return the raw socket stored in the given listener slot,
 * or INT_MIN when the family/slot is out of range. The tests use this to
 * verify that skipped listener slots are marked closed (-1) rather than left
 * at a zero-initialized fd, which would make mdns_close_listeners() close an
 * unrelated descriptor.
 */
int mdns_test_get_listener_sock(net_sa_family_t family, unsigned int slot)
{
#if defined(CONFIG_NET_IPV6)
	if (family == NET_AF_INET6) {
		if (slot >= ARRAY_SIZE(v6_ctx)) {
			return INT_MIN;
		}

		return v6_ctx[slot].sock;
	}
#endif /* CONFIG_NET_IPV6 */

#if defined(CONFIG_NET_IPV4)
	if (family == NET_AF_INET) {
		if (slot >= ARRAY_SIZE(v4_ctx)) {
			return INT_MIN;
		}

		return v4_ctx[slot].sock;
	}
#endif /* CONFIG_NET_IPV4 */

	return INT_MIN;
}

/* Test-only helper. Reproduce the boot-time condition where a listener slot
 * was never opened by injecting a zero-initialized fd into the given slot and
 * re-running the listener setup. init_listener() must mark a skipped slot
 * closed (-1); the pre-fix code left it at the injected fd, which later made
 * mdns_close_listeners() unregister a zeroed dispatcher and close(0) an
 * unrelated descriptor. Returns 0 on success.
 */
int mdns_test_reinit_with_stale_slot(unsigned int slot)
{
	/* Start from a clean state (every slot marked closed). */
	mdns_close_listeners();
	net_if_foreach(mdns_leave_groups_cb, NULL);

#if defined(CONFIG_NET_IPV6)
	if (slot < ARRAY_SIZE(v6_ctx)) {
		v6_ctx[slot].sock = 0;
	}
#endif /* CONFIG_NET_IPV6 */

#if defined(CONFIG_NET_IPV4)
	if (slot < ARRAY_SIZE(v4_ctx)) {
		v4_ctx[slot].sock = 0;
	}
#endif /* CONFIG_NET_IPV4 */

	return init_listener();
}
#endif /* CONFIG_NET_TEST */

/* Leave the mDNS multicast groups on the given interface. init_listener()
 * rejoins them on the interfaces that remain enabled.
 *
 * The join goes through the socket API, but the leave stays on igmp/mld because
 * a Zephyr socket close does not drop the membership: on native the group is
 * registered on the net_if (net_ipv4_igmp_join/net_ipv6_mld_join), not on the
 * socket, so this explicit leave is what actually drops it. On an offloaded
 * interface the host socket close already dropped the host membership, so the
 * same igmp/mld leave is a no-op against the Zephyr net_if.
 */
static void mdns_leave_groups_cb(struct net_if *iface, void *user_data)
{
	ARG_UNUSED(user_data);

#if defined(CONFIG_NET_IPV4)
	if (net_if_flag_is_set(iface, NET_IF_IPV4)) {
		struct net_sockaddr_in addr4;

		create_ipv4_addr(&addr4);
		(void)net_ipv4_igmp_leave(iface, &addr4.sin_addr);
	}
#endif /* CONFIG_NET_IPV4 */

#if defined(CONFIG_NET_IPV6)
	if (net_if_flag_is_set(iface, NET_IF_IPV6)) {
		struct net_sockaddr_in6 addr6;

		create_ipv6_addr(&addr6);
		(void)net_ipv6_mld_leave(iface, &addr6.sin6_addr);
	}
#endif /* CONFIG_NET_IPV6 */
}

/* Rebuild the responder listeners to match the current per-interface state.
 * Everything is torn down and set up again so that both newly enabled and
 * newly disabled interfaces are handled by the existing setup path.
 */
static void mdns_reconfigure_listeners(void)
{
	k_mutex_lock(&reconfigure_lock, K_FOREVER);

	if (!listeners_running) {
		/* The initial listener setup has not run yet; it will honor the
		 * current runtime state, so there is nothing to rebuild.
		 */
		goto out;
	}

#if defined(CONFIG_MDNS_RESPONDER_PROBE)
	/* Stop any in-flight probing before tearing the sockets down. Only the
	 * contexts that were configured have an initialized probe timer.
	 */
#if defined(CONFIG_NET_IPV6)
	ARRAY_FOR_EACH(v6_ctx, i) {
		if (v6_ctx[i].iface != NULL) {
			(void)k_work_cancel_delayable(&v6_ctx[i].probe_timer);
		}
	}
#endif
#if defined(CONFIG_NET_IPV4)
	ARRAY_FOR_EACH(v4_ctx, i) {
		if (v4_ctx[i].iface != NULL) {
			(void)k_work_cancel_delayable(&v4_ctx[i].probe_timer);
		}
	}
#endif
#endif /* CONFIG_MDNS_RESPONDER_PROBE */

	mdns_close_listeners();

	net_if_foreach(mdns_leave_groups_cb, NULL);

#if defined(CONFIG_MDNS_RESPONDER_PROBE)
	(void)pre_init_listener();
#endif
	(void)init_listener();

out:
	k_mutex_unlock(&reconfigure_lock);
}

static int mdns_set_iface_ctrl(struct net_if *iface, enum mdns_iface_ctrl ctrl)
{
	int idx;

	if (iface == NULL) {
		return -EINVAL;
	}

	idx = net_if_get_by_iface(iface) - 1;
	if (idx < 0 || idx >= (int)ARRAY_SIZE(iface_ctrl)) {
		return -ERANGE;
	}

	if (iface_ctrl[idx] == ctrl) {
		return 0;
	}

	iface_ctrl[idx] = ctrl;

	mdns_reconfigure_listeners();

	return 0;
}

int mdns_responder_enable_iface(struct net_if *iface)
{
	return mdns_set_iface_ctrl(iface, MDNS_IFACE_CTRL_ENABLED);
}

int mdns_responder_disable_iface(struct net_if *iface)
{
	return mdns_set_iface_ctrl(iface, MDNS_IFACE_CTRL_DISABLED);
}
#endif /* CONFIG_MDNS_RESPONDER_RUNTIME_IFACE_CONTROL */

#if defined(CONFIG_MDNS_RESPONDER_PROBE)

#define ANNOUNCE_TIMEOUT 1 /* in seconds, RFC 6762 ch 8.3 */

/* ATM we do only .local announcing, SD announcing is TODO */

static int send_unsolicited_response(struct net_if *iface,
				     int sock,
				     net_sa_family_t family,
				     struct net_sockaddr *src_addr,
				     size_t addrlen,
				     struct net_buf *answer)
{
	net_socklen_t dst_len;
	int ret;

	COND_CODE_1(IS_ENABLED(CONFIG_NET_IPV6),
		    (struct net_sockaddr_in6), (struct net_sockaddr_in)) dst;

	ret = setup_dst_addr(sock, family, NULL, 0, (struct net_sockaddr *)&dst, &dst_len);
	if (ret < 0) {
		NET_DBG("unable to set up the response address");
		return ret;
	}

	ret = zsock_sendto(sock, answer->data, answer->len, 0,
			   (struct net_sockaddr *)&dst, dst_len);
	if (ret < 0) {
		ret = -errno;
	} else {
		net_stats_update_dns_sent(iface);
	}

	return ret;
}

static struct net_buf *create_unsolicited_mdns_answer(struct net_if *iface,
						      const char *name,
						      uint32_t ttl,
						      struct mdns_monitor_iface_addr *addr_list,
						      size_t addr_list_len)
{
	struct net_buf *answer;
	uint16_t answer_count;
	int len;

	answer = net_buf_alloc(&mdns_msg_pool, BUF_ALLOC_TIMEOUT);
	if (answer == NULL) {
		return NULL;
	}

	setup_dns_hdr(answer->data, 1, 0, 0);
	net_buf_add(answer, DNS_MSG_HEADER_SIZE);

	answer_count = 0U;

	for (size_t i = 0; i < addr_list_len; i++) {
		uint16_t type;
		size_t left;

		if (!addr_list[i].in_use) {
			continue;
		}

		if (iface != addr_list[i].iface) {
			continue;
		}

		if (addr_list[i].addr.family == NET_AF_INET) {
			type = DNS_RR_TYPE_A;
		} else if (addr_list[i].addr.family == NET_AF_INET6) {
			type = DNS_RR_TYPE_AAAA;
		} else {
			NET_DBG("Unknown family %d", addr_list[i].addr.family);

			net_buf_unref(answer);
			return NULL;
		}

		if (answer_count == 0) {
			len = strlen(name);
		}

		left = net_buf_tailroom(answer);
		if ((answer_count == 0 &&
		     left < (1 + len + 1 + 5 + 1 + 2 + 2 + 4 + 4 +
			     (type == DNS_RR_TYPE_A ? sizeof(struct net_in_addr) :
			      sizeof(struct net_in6_addr)))) ||
		    (answer_count > 0 &&
		     left < (1 + 1 + 2 + 2 + 4 + 4 +
			     (type == DNS_RR_TYPE_A ? sizeof(struct net_in_addr) :
			      sizeof(struct net_in6_addr))))) {
			NET_DBG("No more space (%zu left)", left);
			net_buf_unref(answer);
			return NULL;
		}

		if (answer_count == 0) {
			net_buf_add_u8(answer, len);
			net_buf_add_mem(answer, name, len);
			net_buf_add_u8(answer, sizeof(".local") - 2);
			net_buf_add_mem(answer, &".local"[1], sizeof(".local") - 2);
			net_buf_add_u8(answer, 0U);
		} else {
			/* Add pointer to the name (compression) */
			net_buf_add_u8(answer, 0xc0);
			net_buf_add_u8(answer, 0x0c);
		}

		net_buf_add_be16(answer, type);
		net_buf_add_be16(answer, DNS_CLASS_IN | DNS_CLASS_FLUSH);
		net_buf_add_be32(answer, ttl);

		if (type == DNS_RR_TYPE_A) {
			net_buf_add_be16(answer, sizeof(struct net_in_addr));
			net_buf_add_mem(answer, &addr_list[i].addr.in_addr,
					sizeof(struct net_in_addr));
		} else if (type == DNS_RR_TYPE_AAAA) {
			net_buf_add_be16(answer, sizeof(struct net_in6_addr));
			net_buf_add_mem(answer, &addr_list[i].addr.in6_addr,
				sizeof(struct net_in6_addr));
		}

		answer_count++;
	}

	/* Adjust the answer count in the header */
	if (answer_count > 1) {
		UNALIGNED_PUT(net_htons(answer_count), (uint16_t *)&answer->data[6]);
	}

	return answer;
}

static bool check_if_needs_announce(struct net_if *iface)
{
	ARRAY_FOR_EACH(mon_if, i) {
		if (!mon_if[i].in_use) {
			continue;
		}

		if (mon_if[i].iface != iface) {
			continue;
		}

		if (mon_if[i].needs_announce) {
			return true;
		}
	}

	return false;
}

#if defined(CONFIG_MDNS_RESPONDER_ANNOUNCE_DNS_SD)
/* RFC 6762 8.3 requires announcing all newly registered records, not just addresses. Sends
 * one extra packet per service via dns_sd_handle_ptr_query() (already used for direct
 * queries), since that encoder resets its own header and can't compose into the address
 * announce's buffer without a rewrite.
 */
static void send_dns_sd_announce(struct net_if *iface, int sock, net_sa_family_t family,
				 struct net_sockaddr *dst_addr, net_socklen_t dst_len)
{
	const struct net_in_addr *addr4 = NULL;
	const struct net_in6_addr *addr6 = NULL;
	const struct dns_sd_rec *record;
	struct net_buf *answer;
	size_t answer_size;
	size_t rec_num;
	size_t ext_rec_num;
	int ret;

	if (IS_ENABLED(CONFIG_NET_IPV4) && family == NET_AF_INET) {
		addr4 = net_if_ipv4_select_src_addr(iface, &net_sin(dst_addr)->sin_addr);
	} else if (IS_ENABLED(CONFIG_NET_IPV6) && family == NET_AF_INET6) {
		addr6 = net_if_ipv6_select_src_addr(iface, &net_sin6(dst_addr)->sin6_addr);
	} else {
		return;
	}

	answer = net_buf_alloc(&mdns_msg_pool, BUF_ALLOC_TIMEOUT);
	if (answer == NULL) {
		return;
	}

	/* The buffer is reused for every announcement, each encoded from
	 * answer->data, so the usable size is the capacity of the empty buffer.
	 */
	answer_size = net_buf_tailroom(answer);

	DNS_SD_COUNT(&rec_num);

	k_mutex_lock(&external_records_lock, K_FOREVER);

	ext_rec_num = external_records_count;

	while (rec_num > 0 || ext_rec_num > 0) {
		if (rec_num > 0) {
			DNS_SD_GET(rec_num - 1, &record);
			rec_num--;
		} else {
			record = &external_records[ext_rec_num - 1];
			ext_rec_num--;
		}

		ret = dns_sd_handle_ptr_query(iface, record, addr4, addr6, answer->data,
					      answer_size, true, NULL);
		if (ret < 0) {
			continue;
		}

		answer->len = ret;

		ret = zsock_sendto(sock, answer->data, answer->len, 0, dst_addr, dst_len);
		if (ret < 0) {
			NET_DBG("Cannot send %s DNS-SD announce for %s.%s.%s.%s (%d)", "mDNS",
				record->instance, record->service, record->proto, record->domain,
				-errno);
		} else {
			net_stats_update_dns_sent(iface);
		}
	}

	k_mutex_unlock(&external_records_lock);

	net_buf_unref(answer);
}
#endif /* CONFIG_MDNS_RESPONDER_ANNOUNCE_DNS_SD */

static int send_announce(const char *name)
{
	struct net_buf *answer;
	int ret;

#if defined(CONFIG_NET_IPV4)
	struct net_sockaddr_in dst_addr4;

	create_ipv4_addr(&dst_addr4);

	ARRAY_FOR_EACH(v4_ctx, i) {
		if (v4_ctx[i].sock < 0 || v4_ctx[i].iface == NULL ||
		    !net_if_is_up(v4_ctx[i].iface)) {
			continue;
		}

		if (!check_if_needs_announce(v4_ctx[i].iface)) {
			continue;
		}

		answer = create_unsolicited_mdns_answer(v4_ctx[i].iface,
							name,
							MDNS_TTL,
							mon_if,
							ARRAY_SIZE(mon_if));
		if (answer == NULL) {
			continue;
		}

		ret = send_unsolicited_response(v4_ctx[i].iface,
						v4_ctx[i].sock,
						NET_AF_INET,
						(struct net_sockaddr *)&dst_addr4,
						sizeof(dst_addr4),
						answer);

		net_buf_unref(answer);

		if (ret < 0) {
			NET_DBG("Cannot send %s announce (%d)", "mDNS", ret);
			continue;
		}

		NET_DBG("Announcing %s responder for %s%s (iface %d)",
			"mDNS", name, ".local", net_if_get_by_iface(v4_ctx[i].iface));

#if defined(CONFIG_MDNS_RESPONDER_ANNOUNCE_DNS_SD)
		send_dns_sd_announce(v4_ctx[i].iface, v4_ctx[i].sock, NET_AF_INET,
				     (struct net_sockaddr *)&dst_addr4, sizeof(dst_addr4));
#endif
	}
#endif /* defined(CONFIG_NET_IPV4) */

#if defined(CONFIG_NET_IPV6)
	struct net_sockaddr_in6 dst_addr6;

	create_ipv6_addr(&dst_addr6);

	ARRAY_FOR_EACH(v6_ctx, i) {
		if (v6_ctx[i].sock < 0 || v6_ctx[i].iface == NULL ||
		    !net_if_is_up(v6_ctx[i].iface)) {
			continue;
		}

		if (!check_if_needs_announce(v6_ctx[i].iface)) {
			continue;
		}

		answer = create_unsolicited_mdns_answer(v6_ctx[i].iface,
							name,
							MDNS_TTL,
							mon_if,
							ARRAY_SIZE(mon_if));
		if (answer == NULL) {
			continue;
		}

		ret = send_unsolicited_response(v6_ctx[i].iface,
						v6_ctx[i].sock,
						NET_AF_INET6,
						(struct net_sockaddr *)&dst_addr6,
						sizeof(dst_addr6),
						answer);

		net_buf_unref(answer);

		if (ret < 0) {
			NET_DBG("Cannot send %s announce (%d)", "mDNS", ret);
			continue;
		}

		NET_DBG("Announcing %s responder for %s%s (iface %d)",
			"mDNS", name, ".local", net_if_get_by_iface(v6_ctx[i].iface));

#if defined(CONFIG_MDNS_RESPONDER_ANNOUNCE_DNS_SD)
		send_dns_sd_announce(v6_ctx[i].iface, v6_ctx[i].sock, NET_AF_INET6,
				     (struct net_sockaddr *)&dst_addr6, sizeof(dst_addr6));
#endif
	}
#endif /* defined(CONFIG_NET_IPV6) */

	return 0;
}

static void announce_start(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	char name[DNS_MAX_NAME_SIZE + 1];
	int ret;

	snprintk(name, sizeof(name), "%s", net_hostname_get());

	ret = send_announce(name);
	if (ret < 0) {
		NET_DBG("Cannot send %s announce (%d)", "mDNS", ret);
		return;
	}

	do_announce = true;
	announce_count++;

	/* Do not re-schedule if we were triggered by the DHCP BOUND event */
	if (COND_CODE_1(CONFIG_NET_DHCPV4, (&announce_timer != dwork), (true))) {
		ret = k_work_reschedule_for_queue(&mdns_work_q, dwork, K_SECONDS(ANNOUNCE_TIMEOUT));
		if (ret < 0) {
			NET_DBG("Cannot schedule %s work (%d)", "announce", ret);
		}
	}
}

static void do_init_listener(struct k_work *work)
{
	int ret;

	if (failed_probes) {
		NET_DBG("Probing failed, will not init responder.");
		return;
	}

	if (do_announce) {
		if (announce_count < 1) {
			announce_start(work);
		} else {
			mark_needs_announce(NULL, false);
		}
	} else {
		NET_DBG("Probing done, starting %s responder", "mDNS");

		ret = init_listener();
		if (ret < 0) {
			NET_ERR("Cannot start %s responder", "mDNS");
		} else {
			init_listener_done = true;
		};

		/* Allow runtime enable/disable to rebuild the listeners now
		 * that the initial setup has run.
		 */
		mdns_mark_running(true);

		mark_needs_announce(NULL, true);
		announce_count = 0;
		announce_start(work);
	}
}
#endif /* CONFIG_MDNS_RESPONDER_PROBE */

static int mdns_responder_init(void)
{
#if defined(CONFIG_MDNS_RESPONDER_PROBE)
	int ret;

#if defined(CONFIG_NET_TC_THREAD_COOPERATIVE)
#define THREAD_PRIORITY K_PRIO_COOP(CONFIG_MDNS_WORKER_PRIO)
#else
#define THREAD_PRIORITY K_PRIO_PREEMPT(CONFIG_MDNS_WORKER_PRIO)
#endif

	ret = pre_init_listener();
	if (ret < 0) {
		NET_ERR("Cannot start %s workq", "mDNS");
	} else {
		k_work_queue_start(&mdns_work_q, mdns_work_q_stack,
				   K_KERNEL_STACK_SIZEOF(mdns_work_q_stack),
				   THREAD_PRIORITY, NULL);

		k_thread_name_set(mdns_work_q.thread_id, "mdns_work");
	}

	return ret;
#else
	int ret = init_listener();

	/* Allow runtime enable/disable to rebuild the listeners now that the
	 * initial setup has run.
	 */
	mdns_mark_running(true);

	return ret;
#endif
}

int mdns_responder_set_ext_records(const struct dns_sd_rec *records, size_t count)
{
	/* NULL with a zero count unregisters the records */
	if ((records == NULL && count > 0) || (records != NULL && count == 0)) {
		return -EINVAL;
	}

	k_mutex_lock(&external_records_lock, K_FOREVER);

	external_records = records;
	external_records_count = count;

	k_mutex_unlock(&external_records_lock);

	return 0;
}

int mdns_responder_foreach_ext_record(mdns_responder_ext_record_cb_t cb, void *user_data)
{
	const struct dns_sd_rec *records;
	size_t count;

	if (cb == NULL) {
		return -EINVAL;
	}

	k_mutex_lock(&external_records_lock, K_FOREVER);

	/* The lock is recursive, so a callback could still replace the records:
	 * stay on the array the walk started with.
	 */
	records = external_records;
	count = external_records_count;

	for (size_t i = 0; i < count; i++) {
		cb(&records[i], user_data);
	}

	k_mutex_unlock(&external_records_lock);

	return count;
}

void mdns_init_responder(void)
{
	(void)mdns_responder_init();
}
