/** @file
 * @brief DNS resolve API
 *
 * An API for applications to do DNS query.
 */

/*
 * Copyright (c) 2017 Intel Corporation
 * Copyright (c) 2024 Nordic Semiconductor
 * Copyright 2025 NXP
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(net_dns_resolve, CONFIG_DNS_RESOLVER_LOG_LEVEL);

#include <zephyr/types.h>
#include <zephyr/random/random.h>
#include <string.h>
#include <errno.h>
#include <stdlib.h>
#include <ctype.h>

#include <zephyr/sys/crc.h>
#include <zephyr/net/net_ip.h>
#include <zephyr/net/net_log.h>
#include <zephyr/net/net_pkt.h>
#include <zephyr/net/net_mgmt.h>
#include <zephyr/net/igmp.h>
#include <zephyr/net/mld.h>
#include <zephyr/net/dns_resolve.h>
#include <zephyr/net/socket_service.h>
#include "../../ip/net_private.h"
#include "dns_pack.h"
#include "dns_internal.h"
#include "dns_cache.h"
#include "../../ip/net_stats.h"

#define DNS_SERVER_COUNT CONFIG_DNS_RESOLVER_MAX_SERVERS
#define SERVER_COUNT     (DNS_SERVER_COUNT + DNS_MAX_MCAST_SERVERS)

/* Internal dns_read()/dispatcher_cb() marker. Returned when a reply matched a
 * pending query slot but arrived on the socket of a DNS server that was not
 * used for that query. Such a reply is dropped without notifying the caller
 * and without counting as a server failure. Value is a positive number so it
 * cannot collide with the (zero or negative) DNS_EAI_* status codes.
 */
#define DNS_REPLY_WRONG_SERVER 1

extern void dns_dispatcher_svc_handler(struct net_socket_service_event *pev);

NET_SOCKET_SERVICE_SYNC_DEFINE_STATIC(resolve_svc, dns_dispatcher_svc_handler,
				      DNS_RESOLVER_MAX_POLL);

#define MDNS_IPV4_ADDR "224.0.0.251:5353"
#define MDNS_IPV6_ADDR "[ff02::fb]:5353"

#define LLMNR_IPV4_ADDR "224.0.0.252:5355"
#define LLMNR_IPV6_ADDR "[ff02::1:3]:5355"

#define DNS_QUERY_MAX_SIZE	(DNS_MSG_HEADER_SIZE + CONFIG_DNS_RESOLVER_MAX_QUERY_LEN + \
				 DNS_QTYPE_LEN + DNS_QCLASS_LEN)

/* Compressed RR uses a pointer to another RR. So, min size is 12 bytes without
 * considering RR payload.
 * See https://tools.ietf.org/html/rfc1035#section-4.1.4
 */
#define DNS_ANSWER_PTR_LEN	12

/* See dns_unpack_answer, and also see:
 * https://tools.ietf.org/html/rfc1035#section-4.1.2
 */
#define DNS_QUERY_POS		0x0c

#define DNS_IPV4_LEN		sizeof(struct net_in_addr)
#define DNS_IPV6_LEN		sizeof(struct net_in6_addr)

#define DNS_RESOLVER_MIN_BUF	1
#define DNS_RESOLVER_BUF_CTR	(DNS_RESOLVER_MIN_BUF + \
				 CONFIG_DNS_RESOLVER_ADDITIONAL_BUF_CTR)

NET_BUF_POOL_DEFINE(dns_msg_pool, DNS_RESOLVER_BUF_CTR,
		    DNS_RESOLVER_MAX_BUF_SIZE, 0, NULL);

NET_BUF_POOL_DEFINE(dns_qname_pool, DNS_RESOLVER_BUF_CTR,
		    CONFIG_DNS_RESOLVER_MAX_QUERY_LEN,
		    0, NULL);

#ifdef CONFIG_DNS_RESOLVER_CACHE
DNS_CACHE_DEFINE(dns_cache, CONFIG_DNS_RESOLVER_CACHE_MAX_ENTRIES);
#endif /* CONFIG_DNS_RESOLVER_CACHE */

/**
 * Get raw integer value from query type
 *
 * Useful for private RR types.
 *
 * @param type Query type
 * @return Raw integer value
 */
static inline unsigned int dns_query_type_raw(enum dns_query_type type)
{
	return (unsigned int)type;
}

static K_MUTEX_DEFINE(lock);
/* The lock is valid from boot, the context can be used before it is set up */
static struct dns_resolve_context dns_default_ctx = {
	.lock = Z_MUTEX_INITIALIZER(dns_default_ctx.lock),
};

/* Must be invoked with context lock held */
static int dns_write(struct dns_resolve_context *ctx,
		     int server_idx,
		     int query_idx,
		     uint8_t *buf, size_t buf_len, size_t max_len,
		     struct net_buf *dns_qname, k_timeout_t timeout,
		     int hop_limit);
static int dns_read(struct dns_resolve_context *ctx,
		    struct net_buf *dns_data, size_t buf_len,
		    uint16_t *dns_id,
		    struct net_buf *dns_cname,
		    uint16_t *query_hash,
		    int recv_server_idx);
static inline int get_slot_by_id(struct dns_resolve_context *ctx,
				 uint16_t dns_id,
				 uint16_t query_hash);
static inline void invoke_query_callback(int status,
					 struct dns_addrinfo *info,
					 struct dns_pending_query *pending_query);
static inline bool query_type_is_valid(enum dns_query_type type);
static void release_query(struct dns_pending_query *pending_query);
static void query_timeout(struct k_work *work);
static void dns_finalize_query(struct dns_resolve_context *ctx, int query_idx,
			       int status);
static int dns_query_servers(struct dns_resolve_context *ctx, int query_idx,
			     uint8_t *buf, size_t buf_len, size_t max_len,
			     struct net_buf *dns_qname, bool reset_server_state);
static int dns_query_next_server(struct dns_resolve_context *ctx, int query_idx);
static void dns_handle_server_failure(struct dns_resolve_context *ctx,
				      int query_idx, int server_idx, int status);

static void dns_query_reset_server_state(struct dns_pending_query *pending_query)
{
	pending_query->servers.sent = ATOMIC_INIT(0);
	pending_query->servers.pending = ATOMIC_INIT(0);
	pending_query->servers.failed = ATOMIC_INIT(0);
}

static bool dns_server_was_sent(const struct dns_pending_query *pending_query,
				int server_idx)
{
	return atomic_test_bit(&pending_query->servers.sent, server_idx);
}

static bool dns_server_has_failed(const struct dns_pending_query *pending_query,
				  int server_idx)
{
	return atomic_test_bit(&pending_query->servers.failed, server_idx);
}

static bool dns_server_awaiting_reply(const struct dns_pending_query *pending_query,
				       int server_idx)
{
	return atomic_test_bit(&pending_query->servers.pending, server_idx);
}

static bool dns_server_counts_toward_remaining(
	const struct dns_pending_query *pending_query, int server_idx)
{
	if (dns_server_has_failed(pending_query, server_idx)) {
		return false;
	}

	return dns_server_awaiting_reply(pending_query, server_idx) ||
	       !dns_server_was_sent(pending_query, server_idx);
}

static void dns_server_begin_query(struct dns_pending_query *pending_query,
				   int server_idx)
{
	atomic_set_bit(&pending_query->servers.sent, server_idx);
	atomic_set_bit(&pending_query->servers.pending, server_idx);
}

static void dns_server_mark_failed(struct dns_pending_query *pending_query,
				   int server_idx)
{
	atomic_clear_bit(&pending_query->servers.pending, server_idx);
	atomic_set_bit(&pending_query->servers.failed, server_idx);
}

static bool dns_query_has_pending_servers(const struct dns_pending_query *pending_query)
{
	return atomic_get(&pending_query->servers.pending) != 0U;
}

static void dns_query_fail_pending_servers(struct dns_pending_query *pending_query)
{
	for (size_t i = 0U; i < DNS_RESOLVER_MAX_POLL; i++) {
		if (dns_server_awaiting_reply(pending_query, i)) {
			dns_server_mark_failed(pending_query, i);
		}
	}
}

static uint16_t dns_question_hash(uint8_t *query_name, uint16_t name_len)
{
	for (int i = 0; i < name_len; i++) {
		query_name[i] = tolower(query_name[i]);
	}

	/* The \0 counted in name_len, then the query type */
	return crc16_ansi(query_name, name_len + 2);
}

/* Length of the query name without the trailing dot of an absolute name */
static size_t dns_query_name_len(const char *query)
{
	size_t len = strlen(query);

	if (len > 1U && query[len - 1U] == '.') {
		len--;
	}

	return len;
}

static bool dns_query_is_mdns(const char *query)
{
	if (query == NULL) {
		return false;
	}

	if (IS_ENABLED(CONFIG_MDNS_RESOLVER)) {
		static const char suffix[] = ".local";
		const size_t suffix_len = sizeof(suffix) - 1U;
		size_t len = dns_query_name_len(query);

		return len >= suffix_len &&
		       strncmp(&query[len - suffix_len], suffix, suffix_len) == 0;
	}

	return false;
}

static bool dns_query_is_llmnr(const char *query)
{
	if (query == NULL) {
		return false;
	}

	if (IS_ENABLED(CONFIG_LLMNR_RESOLVER)) {
		size_t len = dns_query_name_len(query);

		/* A single label, relative ("host") or absolute ("host.") */
		return len > 0U && memchr(query, '.', len) == NULL;
	}

	return false;
}

static bool dns_server_is_eligible(struct dns_resolve_context *ctx,
				      int server_idx,
				      bool mdns_query,
				      bool llmnr_query,
				      uint8_t *hop_limit)
{
	*hop_limit = 0U;

	if (ctx->servers[server_idx].sock < 0) {
		return false;
	}

	/* Send .local queries only to a well known multicast mDNS server and
	 * non .local queries only to unicast servers.
	 */
	if (IS_ENABLED(CONFIG_MDNS_RESOLVER) &&
	    mdns_query != !!ctx->servers[server_idx].is_mdns) {
		return false;
	}

	if (mdns_query) {
		return true;
	}

	if (IS_ENABLED(CONFIG_LLMNR_RESOLVER) && llmnr_query) {
		if (!ctx->servers[server_idx].is_llmnr) {
			return false;
		}

		*hop_limit = 1U;
	} else if (ctx->servers[server_idx].is_mdns ||
		   ctx->servers[server_idx].is_llmnr) {
		return false;
	}

	return true;
}

static bool dns_query_uses_parallel_servers(bool mdns_query, bool llmnr_query)
{
	if (!IS_ENABLED(CONFIG_DNS_RESOLVER_QUERY_ALL_AVAILABLE_SERVERS)) {
		return false;
	}

	if (mdns_query || llmnr_query) {
		return false;
	}

	return true;
}

static int dns_remaining_server_count(struct dns_resolve_context *ctx,
				      int query_idx)
{
	struct dns_pending_query *pending_query = &ctx->queries[query_idx];
	bool mdns_query = dns_query_is_mdns(pending_query->query);
	bool llmnr_query = dns_query_is_llmnr(pending_query->query);
	int count = 0;

	ARRAY_FOR_EACH(ctx->servers, i) {
		uint8_t hop_limit;

		if (!dns_server_is_eligible(ctx, i, mdns_query, llmnr_query,
					    &hop_limit)) {
			continue;
		}

		if (!dns_server_counts_toward_remaining(pending_query, i)) {
			continue;
		}

		count++;
	}

	return count;
}

static k_timeout_t dns_query_next_timeout(struct dns_resolve_context *ctx,
					  int query_idx)
{
	struct dns_pending_query *pending_query = &ctx->queries[query_idx];
	bool mdns_query = dns_query_is_mdns(pending_query->query);
	bool llmnr_query = dns_query_is_llmnr(pending_query->query);
	k_timeout_t timeout;
	int remaining_servers;

	if (sys_timepoint_expired(pending_query->deadline)) {
		return K_NO_WAIT;
	}

	timeout = sys_timepoint_timeout(pending_query->deadline);
	if (K_TIMEOUT_EQ(timeout, K_FOREVER)) {
		return timeout;
	}

	if (dns_query_uses_parallel_servers(mdns_query, llmnr_query)) {
		return timeout;
	}

	remaining_servers = dns_remaining_server_count(ctx, query_idx);
	if (remaining_servers > 1) {
		int remaining_ms;

		remaining_ms = k_ticks_to_ms_ceil32(timeout.ticks);
		remaining_ms = MAX(1, remaining_ms / remaining_servers);

		return K_MSEC(remaining_ms);
	}

	return timeout;
}

static bool server_is_mdns(net_sa_family_t family, struct net_sockaddr *addr)
{
	if (family == NET_AF_INET) {
		if (net_ipv4_is_addr_mcast(&net_sin(addr)->sin_addr) &&
		    net_sin(addr)->sin_addr.s4_addr[3] == 251U) {
			return true;
		}

		return false;
	}

	if (family == NET_AF_INET6) {
		if (net_ipv6_is_addr_mcast(&net_sin6(addr)->sin6_addr) &&
		    net_sin6(addr)->sin6_addr.s6_addr[15] == 0xfb) {
			return true;
		}

		return false;
	}

	return false;
}

static bool server_is_llmnr(net_sa_family_t family, struct net_sockaddr *addr)
{
	if (family == NET_AF_INET) {
		if (net_ipv4_is_addr_mcast(&net_sin(addr)->sin_addr) &&
		    net_sin(addr)->sin_addr.s4_addr[3] == 252U) {
			return true;
		}

		return false;
	}

	if (family == NET_AF_INET6) {
		if (net_ipv6_is_addr_mcast(&net_sin6(addr)->sin6_addr) &&
		    net_sin6(addr)->sin6_addr.s6_addr[15] == 0x03) {
			return true;
		}

		return false;
	}

	return false;
}

static void join_ipv4_mcast_group(struct net_if *iface, void *user_data)
{
	struct net_sockaddr *addr = user_data;
	int ret;

	ret = net_ipv4_igmp_join(iface, &net_sin(addr)->sin_addr, NULL);
	if (ret < 0) {
		NET_DBG("Cannot join %s mDNS group (%d)", "IPv4", ret);
	} else {
		NET_DBG("Joined %s mDNS group %s", "IPv4",
			net_sprint_ipv4_addr(&net_sin(addr)->sin_addr));
	}
}

static void join_ipv6_mcast_group(struct net_if *iface, void *user_data)
{
	struct net_sockaddr *addr = user_data;
	int ret;

	ret = net_ipv6_mld_join(iface, &net_sin6(addr)->sin6_addr);
	if (ret < 0) {
		NET_DBG("Cannot join %s mDNS group (%d)", "IPv6", ret);
	} else {
		NET_DBG("Joined %s mDNS group %s", "IPv6",
			net_sprint_ipv6_addr(&net_sin6(addr)->sin6_addr));
	}
}

static void dns_postprocess_server(struct dns_resolve_context *ctx, int idx)
{
	struct net_sockaddr *addr = net_sad(&ctx->servers[idx].dns_server_addr);

	if (addr->sa_family == NET_AF_INET) {
		ctx->servers[idx].is_mdns = server_is_mdns(NET_AF_INET, addr);
		if (!ctx->servers[idx].is_mdns) {
			ctx->servers[idx].is_llmnr =
				server_is_llmnr(NET_AF_INET, addr);
		}

		if (net_sin(addr)->sin_port == 0U) {
			if (IS_ENABLED(CONFIG_MDNS_RESOLVER) &&
			    ctx->servers[idx].is_mdns) {
				/* We only use 5353 as a default port
				 * if mDNS support is enabled. User can
				 * override this by defining the port
				 * in config file.
				 */
				net_sin(addr)->sin_port = net_htons(5353);
			} else if (IS_ENABLED(CONFIG_LLMNR_RESOLVER) &&
				   ctx->servers[idx].is_llmnr) {
				/* We only use 5355 as a default port
				 * if LLMNR support is enabled. User can
				 * override this by defining the port
				 * in config file.
				 */
				net_sin(addr)->sin_port = net_htons(5355);
			} else {
				net_sin(addr)->sin_port = net_htons(53);
			}
		}

		/* Join the mDNS multicast group if responder is not enabled,
		 * because it will join the group itself.
		 */
		if (!IS_ENABLED(CONFIG_MDNS_RESPONDER) && ctx->servers[idx].is_mdns) {
			struct net_in_addr mcast_addr = { { { 224, 0, 0, 251 } } };

			if (net_sin(addr)->sin_addr.s_addr == mcast_addr.s_addr) {
				struct net_if *iface;

				iface = net_if_get_by_index(ctx->servers[idx].if_index);
				if (iface == NULL) {
					/* Join all interfaces */
					net_if_foreach(join_ipv4_mcast_group, addr);
				} else {
					/* Join specific interface */
					join_ipv4_mcast_group(iface, addr);
				}
			}
		}
	} else {
		ctx->servers[idx].is_mdns = server_is_mdns(NET_AF_INET6, addr);
		if (!ctx->servers[idx].is_mdns) {
			ctx->servers[idx].is_llmnr =
				server_is_llmnr(NET_AF_INET6, addr);
		}

		if (net_sin6(addr)->sin6_port == 0U) {
			if (IS_ENABLED(CONFIG_MDNS_RESOLVER) &&
			    ctx->servers[idx].is_mdns) {
				net_sin6(addr)->sin6_port = net_htons(5353);
			} else if (IS_ENABLED(CONFIG_LLMNR_RESOLVER) &&
				   ctx->servers[idx].is_llmnr) {
				net_sin6(addr)->sin6_port = net_htons(5355);
			} else {
				net_sin6(addr)->sin6_port = net_htons(53);
			}
		}

		if (!IS_ENABLED(CONFIG_MDNS_RESPONDER) && ctx->servers[idx].is_mdns) {
			struct net_in6_addr mcast_addr = { { { 0xff, 0x02, 0, 0, 0, 0, 0, 0,
						0, 0, 0, 0, 0, 0, 0, 0xfb } } };

			if (memcmp(&net_sin6(addr)->sin6_addr, &mcast_addr,
				   sizeof(struct net_in6_addr)) == 0) {
				struct net_if *iface;

				iface = net_if_get_by_index(ctx->servers[idx].if_index);
				if (iface == NULL) {
					/* Join all interfaces */
					net_if_foreach(join_ipv6_mcast_group, addr);
				} else {
					/* Join specific interface */
					join_ipv6_mcast_group(iface, addr);
				}
			}
		}
	}
}

static int dispatcher_cb(struct dns_socket_dispatcher *my_ctx, int sock,
			 struct net_sockaddr *addr, size_t addrlen,
			 struct net_buf *dns_data, size_t len)
{
	struct dns_resolve_context *ctx = my_ctx->resolve_ctx;
	struct dns_server_info *server;
	struct net_buf *dns_cname = NULL;
	uint16_t query_hash = 0U;
	uint16_t dns_id = 0U;
	int ret = 0, i;
	int server_idx = -1;

	ARG_UNUSED(sock);
	ARG_UNUSED(addr);
	ARG_UNUSED(addrlen);

	k_mutex_lock(&ctx->lock, K_FOREVER);

	if (ctx->state != DNS_RESOLVE_CONTEXT_ACTIVE) {
		goto unlock;
	}

	dns_cname = net_buf_alloc(&dns_qname_pool, ctx->buf_timeout);
	if (!dns_cname) {
		ret = DNS_EAI_MEMORY;
		goto free_buf;
	}

	/* Figure out which configured server delivered this reply so that we
	 * can both bind the reply to a server we actually queried and handle
	 * a per-server failure below.
	 */
	server = CONTAINER_OF(my_ctx, struct dns_server_info, dispatcher);
	server_idx = (int)(server - ctx->servers);
	if (server_idx < 0 || server_idx >= SERVER_COUNT) {
		server_idx = -1;
	} else {
		/* See dns_randomize_source_port() */
		ctx->servers[server_idx].in_dispatch = true;
	}

	ret = dns_read(ctx, dns_data, len, &dns_id, dns_cname, &query_hash,
		       server_idx);
	if (ret == 0) {
		/* The callback is already called in dns_read() if there
		 * were no errors indicated by a return of zero
		 */
		goto free_buf;
	}

	if (ret == DNS_REPLY_WRONG_SERVER) {
		/* The reply matched a pending query but arrived from a server
		 * we did not query for it. Silently ignore it and keep waiting
		 * for a reply from a queried server (or for the timeout).
		 */
		ret = 0;
		goto free_buf;
	}

	if (ret == DNS_EAI_NODATA && server_idx >= 0 &&
	    (ctx->servers[server_idx].is_mdns ||
	     ctx->servers[server_idx].is_llmnr)) {
		/* Another multicast responder might still reply with data. */
		goto free_buf;
	}

	/* Query again if we got CNAME */
	if (ret == DNS_EAI_AGAIN) {
		i = get_slot_by_id(ctx, dns_id, query_hash);
		if (i < 0) {
			goto free_buf;
		}

		if (ctx->queries[i].additional_queries >= CONFIG_DNS_RESOLVER_ADDITIONAL_QUERIES) {
			ret = DNS_EAI_FAIL;
			goto quit;
		}

		ctx->queries[i].additional_queries++;

		ret = dns_query_servers(ctx, i, dns_data->data, len,
					net_buf_tailroom(dns_data),
					dns_cname, true);
		if (ret < 0) {
			ret = DNS_EAI_SYSTEM;
			goto quit;
		}

		goto free_buf;
	}

quit:
	i = get_slot_by_id(ctx, dns_id, query_hash);
	if (i < 0) {
		goto free_buf;
	}

	if (server_idx >= 0 &&
	    (ret == DNS_EAI_FAIL || ret == DNS_EAI_NODATA ||
	     ret == DNS_EAI_ADDRFAMILY || ret == DNS_EAI_SYSTEM)) {
		/* Failure fallback can need a qname pool buffer of its own. */
		net_buf_unref(dns_cname);
		dns_cname = NULL;
		dns_handle_server_failure(ctx, i, server_idx, ret);
		ret = 0;
		goto free_buf;
	}

	dns_finalize_query(ctx, i, ret);

free_buf:
	if (dns_cname) {
		net_buf_unref(dns_cname);
	}

	if (server_idx >= 0) {
		ctx->servers[server_idx].in_dispatch = false;
	}

unlock:
	k_mutex_unlock(&ctx->lock);

	return ret;
}

static int register_dispatcher(struct dns_resolve_context *ctx,
			       const struct net_socket_service_desc *svc,
			       struct dns_server_info *server,
			       struct net_sockaddr *local,
			       size_t local_len,
			       const struct net_in6_addr *addr6,
			       const struct net_in_addr *addr4)
{
	server->dispatcher.type = DNS_SOCKET_RESOLVER;
	server->dispatcher.cb = dispatcher_cb;
	server->dispatcher.fds = ctx->fds;
	server->dispatcher.fds_len = ARRAY_SIZE(ctx->fds);
	server->dispatcher.sock = server->sock;
	server->dispatcher.svc = svc;
	server->dispatcher.resolve_ctx = ctx;
	server->dispatcher.ifindex = server->if_index;

	if (IS_ENABLED(CONFIG_NET_IPV6) &&
	    server->dns_server_addr.ss_family == NET_AF_INET6) {
		if (local_len < sizeof(struct net_sockaddr_in6)) {
			return -EINVAL;
		}

		memcpy(&server->dispatcher.local_addr_storage,
		       local,
		       sizeof(struct net_sockaddr_in6));
	} else if (IS_ENABLED(CONFIG_NET_IPV4) &&
		   server->dns_server_addr.ss_family == NET_AF_INET) {
		if (local_len < sizeof(struct net_sockaddr_in)) {
			return -EINVAL;
		}

		memcpy(&server->dispatcher.local_addr_storage,
		       local,
		       sizeof(struct net_sockaddr_in));
	} else {
		return -ENOTSUP;
	}

	return dns_dispatcher_register(&server->dispatcher);
}

static int bind_to_iface(int sock, const struct net_sockaddr *addr, int if_index)
{
	struct net_ifreq ifreq = { 0 };
	int ret;

	ret = net_if_get_name(net_if_get_by_index(if_index), ifreq.ifr_name,
			      sizeof(ifreq.ifr_name));
	if (ret < 0) {
		LOG_DBG("Cannot get interface name for %d (%d)", if_index, ret);
		return ret;
	}

	ret = zsock_setsockopt(sock, ZSOCK_SOL_SOCKET, ZSOCK_SO_BINDTODEVICE,
			       &ifreq, sizeof(ifreq));
	if (ret < 0) {
		ret = -errno;

		NET_DBG("Cannot bind %s to %d (%d)",
			net_sprint_addr(addr->sa_family, &net_sin(addr)->sin_addr),
			if_index, ret);
	}

	return ret;
}

static bool is_server_name_found(struct dns_resolve_context *ctx,
				 const char *server, size_t server_len,
				 const char *iface_str)
{
	ARRAY_FOR_EACH(ctx->servers, i) {
		if (ctx->servers[i].dns_server_addr.ss_family == NET_AF_INET ||
		    ctx->servers[i].dns_server_addr.ss_family == NET_AF_INET6) {
			char addr_str[NET_INET6_ADDRSTRLEN];
			size_t addr_len;

			if (net_addr_ntop(ctx->servers[i].dns_server_addr.ss_family,
					  &net_sin(net_sad(&ctx->servers[i].dns_server_addr))
											->sin_addr,
					  addr_str, sizeof(addr_str)) == NULL) {
				continue;
			}

			addr_len = strlen(addr_str);
			if (addr_len != server_len ||
			    strncmp(addr_str, server, server_len) != 0) {
				continue;
			}

			if (iface_str != NULL && ctx->servers[i].if_index > 0) {
				char iface_name[NET_IFNAMSIZ];

				net_if_get_name(net_if_get_by_index(
						ctx->servers[i].if_index),
						iface_name, sizeof(iface_name));

				if (strcmp(iface_name, iface_str) != 0) {
					continue;
				}
			}

			return true;
		}
	}

	return false;
}

static int idx_of_server_addr(struct dns_resolve_context *ctx,
			      const struct net_sockaddr *addr,
			      int if_index)
{
	ARRAY_FOR_EACH(ctx->servers, i) {
		if (ctx->servers[i].dns_server_addr.ss_family == addr->sa_family &&
		    memcmp(&ctx->servers[i].dns_server_addr, addr,
			   ctx->servers[i].dns_server_addr.ss_family == NET_AF_INET6 ?
			   sizeof(struct net_sockaddr_in6) :
			   sizeof(struct net_sockaddr_in)) == 0) {
			if (if_index == 0 ||
			    (if_index > 0 &&
			     ctx->servers[i].if_index != if_index)) {
				continue;
			}

			return i;
		}
	}

	return -1;
}

static int get_free_slot(struct dns_resolve_context *ctx)
{
	ARRAY_FOR_EACH(ctx->servers, i) {
		if (ctx->servers[i].dns_server_addr.ss_family == 0) {
			return i;
		}
	}

	return -ENOENT;
}

const char *dns_get_source_str(enum dns_server_source source)
{
	switch (source) {
	case DNS_SOURCE_UNKNOWN:
		return "unknown";
	case DNS_SOURCE_MANUAL:
		return "manual";
	case DNS_SOURCE_DHCPV4:
		__fallthrough;
	case DNS_SOURCE_DHCPV6:
		return "DHCP";
	case DNS_SOURCE_IPV6_RA:
		return "IPv6 RA";
	case DNS_SOURCE_PPP:
		return "PPP";
	}

	return "";
}

static bool dns_family_is_enabled(net_sa_family_t family)
{
	return (IS_ENABLED(CONFIG_NET_IPV4) && family == NET_AF_INET) ||
	       (IS_ENABLED(CONFIG_NET_IPV6) && family == NET_AF_INET6);
}

/* Must be invoked with context lock held */
static int dns_resolve_init_locked(struct dns_resolve_context *ctx,
				   const char *servers[],
				   const struct net_sockaddr *servers_sa[],
				   const struct net_socket_service_desc *svc,
				   uint16_t port, int interfaces[],
				   bool do_cleanup,
				   enum dns_server_source source)
{
#if defined(CONFIG_NET_IPV6)
	struct net_sockaddr_in6 local_addr6 = {
		.sin6_family = NET_AF_INET6,
		.sin6_port = net_htons(port),
	};
#endif
#if defined(CONFIG_NET_IPV4)
	struct net_sockaddr_in local_addr4 = {
		.sin_family = NET_AF_INET,
		.sin_port = net_htons(port),
	};
#endif
	struct net_sockaddr *local_addr = NULL;
	__maybe_unused net_socklen_t addr_len = 0;
	int i = 0, idx = 0;
	const struct net_in6_addr *addr6 = NULL;
	const struct net_in_addr *addr4 = NULL;
	struct net_if *iface;
	int ret, count;
	int free_slot;

	if (!ctx) {
		return -ENOENT;
	}

	if (do_cleanup) {
		if (ctx->state != DNS_RESOLVE_CONTEXT_INACTIVE) {
			ret = -ENOTEMPTY;
			NET_DBG("DNS resolver context is not inactive (%d)", ctx->state);
			goto fail;
		}

		ARRAY_FOR_EACH(ctx->servers, j) {
			ctx->servers[j].sock = -1;
		}

		ARRAY_FOR_EACH(ctx->fds, j) {
			ctx->fds[j].fd = -1;
		}
	}

	/* If user has provided a list of servers in string format, then
	 * figure out the network interface from that list. If user used
	 * list of net_sockaddr servers, then use the interfaces parameter.
	 * The interfaces parameter should point to an array that is the
	 * the same length as the servers_sa parameter array.
	 */
	for (i = 0; servers != NULL && idx < SERVER_COUNT && servers[i] != NULL; i++) {
		const char *iface_str;
		size_t server_len;
		struct net_sockaddr *addr;
		bool found;

		iface_str = strstr(servers[i], "%");
		if (iface_str != NULL) {
			server_len = iface_str - servers[i];
			iface_str++;

			if (server_len == 0) {
				NET_DBG("Empty server name");
				continue;
			}

			found = is_server_name_found(ctx, servers[i],
						     server_len, iface_str);
			if (found) {
				NET_DBG("Server %.*s already exists",
					(int)server_len, servers[i]);
				continue;
			}

			/* Figure out if there are free slots where to add
			 * the server.
			 */
			idx = get_free_slot(ctx);
			if (idx < 0) {
				NET_DBG("No free slots for server %.*s",
					(int)server_len, servers[i]);
				break;
			}

			/* Skip empty interface name */
			if (iface_str[0] == '\0') {
				ctx->servers[idx].if_index = 0;
				iface_str = NULL;
			} else {
				ctx->servers[idx].if_index =
					net_if_get_by_name(iface_str);
			}

		} else {
			server_len = strlen(servers[i]);
			if (server_len == 0) {
				NET_DBG("Empty server name");
				continue;
			}

			found = is_server_name_found(ctx, servers[i],
						     server_len, NULL);
			if (found) {
				NET_DBG("Server %.*s already exists",
					(int)server_len, servers[i]);
				continue;
			}

			idx = get_free_slot(ctx);
			if (idx < 0) {
				NET_DBG("No free slots for server %.*s",
					(int)server_len, servers[i]);
				break;
			}

			ctx->servers[idx].if_index = 0;
		}

		ctx->servers[idx].source = source;

		addr = net_sad(&ctx->servers[idx].dns_server_addr);

		(void)memset(&ctx->servers[idx].dns_server_addr, 0,
			     sizeof(ctx->servers[idx].dns_server_addr));

		ret = net_ipaddr_parse(servers[i], server_len, addr);
		if (!ret) {
			if (servers[i][0] != '\0') {
				NET_DBG("Invalid server address %.*s",
					(int)server_len, servers[i]);
			}

			continue;
		}

		dns_postprocess_server(ctx, idx);

		NET_DBG("[%d] %.*s%s%s%s%s%s%s%s", idx, (int)server_len, servers[i],
			IS_ENABLED(CONFIG_MDNS_RESOLVER) ?
			(ctx->servers[idx].is_mdns ? " mDNS" : "") : "",
			IS_ENABLED(CONFIG_LLMNR_RESOLVER) ?
			(ctx->servers[idx].is_llmnr ? " LLMNR" : "") : "",
			iface_str != NULL ? " via " : "",
			iface_str != NULL ? iface_str : "",
			source != DNS_SOURCE_UNKNOWN ? " (" : "",
			source != DNS_SOURCE_UNKNOWN ? dns_get_source_str(source) : "",
			source != DNS_SOURCE_UNKNOWN ? ")" : "");
		idx++;
	}

	for (i = 0; servers_sa != NULL && idx < SERVER_COUNT && servers_sa[i] != NULL; i++) {
		char iface_str[NET_IFNAMSIZ] = { 0 };
		int found_idx;

		if (!dns_family_is_enabled(servers_sa[i]->sa_family)) {
			NET_DBG("Address family %d not supported", servers_sa[i]->sa_family);
			continue;
		}

		found_idx = idx_of_server_addr(ctx, servers_sa[i],
					       interfaces == NULL ? 0 : interfaces[i]);
		if (found_idx != -1) {
			NET_DBG("Server %s already exists",
				net_sprint_addr(ctx->servers[i].dns_server_addr.ss_family,
						&net_sin(net_sad(&ctx->servers[i].dns_server_addr))
										      ->sin_addr));
			continue;
		}

		/* Figure out if there are free slots where to add the server.
		 */
		idx = get_free_slot(ctx);
		if (idx < 0) {
			NET_DBG("No free slots for server %s",
				net_sprint_addr(ctx->servers[i].dns_server_addr.ss_family,
						&net_sin(net_sad(&ctx->servers[i].dns_server_addr))
										      ->sin_addr));
			break;
		}

		ctx->servers[idx].source = source;

		memcpy(&ctx->servers[idx].dns_server_addr, servers_sa[i],
		       servers_sa[i]->sa_family == NET_AF_INET6 ?
		       sizeof(struct net_sockaddr_in6) :
		       sizeof(struct net_sockaddr_in));

		if (interfaces != NULL) {
			ctx->servers[idx].if_index = interfaces[i];

			net_if_get_name(net_if_get_by_index(ctx->servers[idx].if_index),
					iface_str, sizeof(iface_str));
		} else {
			ctx->servers[idx].if_index = 0;
		}

		dns_postprocess_server(ctx, idx);

		NET_DBG("[%d] %s%s%s%s%s%s%s%s", idx,
			net_sprint_addr(servers_sa[i]->sa_family,
					&net_sin(servers_sa[i])->sin_addr),
			IS_ENABLED(CONFIG_MDNS_RESOLVER) ?
			(ctx->servers[idx].is_mdns ? " mDNS" : "") : "",
			IS_ENABLED(CONFIG_LLMNR_RESOLVER) ?
			(ctx->servers[idx].is_llmnr ? " LLMNR" : "") : "",
			interfaces != NULL ? " via " : "",
			interfaces != NULL ? iface_str : "",
			source != DNS_SOURCE_UNKNOWN ? " (" : "",
			source != DNS_SOURCE_UNKNOWN ? dns_get_source_str(source) : "",
			source != DNS_SOURCE_UNKNOWN ? ")" : "");
		idx++;
	}

	for (i = 0, count = 0;
	     i < SERVER_COUNT && ctx->servers[i].dns_server_addr.ss_family != 0; i++) {

		if (ctx->servers[i].dns_server_addr.ss_family == NET_AF_INET6) {
#if defined(CONFIG_NET_IPV6)
			local_addr = (struct net_sockaddr *)&local_addr6;
			addr_len = sizeof(struct net_sockaddr_in6);

			if (IS_ENABLED(CONFIG_MDNS_RESOLVER) && port == 0) {
				local_addr6.sin6_port =
					net_htons(ctx->servers[i].is_mdns ? 5353 : 0);
			}
#else
			continue;
#endif
		}

		if (ctx->servers[i].dns_server_addr.ss_family == NET_AF_INET) {
#if defined(CONFIG_NET_IPV4)
			local_addr = (struct net_sockaddr *)&local_addr4;
			addr_len = sizeof(struct net_sockaddr_in);

			if (IS_ENABLED(CONFIG_MDNS_RESOLVER) && port == 0) {
				local_addr4.sin_port =
					net_htons(ctx->servers[i].is_mdns ? 5353 : 0);
			}
#else
			continue;
#endif
		}

		if (!local_addr) {
			NET_DBG("Local address not set");
			ret = -EAFNOSUPPORT;
			goto fail;
		}

		if (ctx->servers[i].sock >= 0) {
			/* Socket already exists, so skip it */
			NET_DBG("Socket %d already exists for %s",
				ctx->servers[i].sock,
				net_sprint_addr(ctx->servers[i].dns_server_addr.ss_family,
						&net_sin(net_sad(&ctx->servers[i].dns_server_addr))
										      ->sin_addr));
			count++;
			continue;
		}

		ret = zsock_socket(ctx->servers[i].dns_server_addr.ss_family,
				   NET_SOCK_DGRAM, NET_IPPROTO_UDP);
		if (ret < 0) {
			ret = -errno;
			NET_ERR("Cannot get socket (%d)", ret);
			goto fail;
		}

		ctx->servers[i].sock = ret;

		/* Try to bind to the interface if it is set */
		if (ctx->servers[i].if_index > 0) {
			ret = bind_to_iface(ctx->servers[i].sock,
					    net_sad(&ctx->servers[i].dns_server_addr),
					    ctx->servers[i].if_index);
			if (ret < 0) {
				zsock_close(ctx->servers[i].sock);
				ctx->servers[i].sock = -1;
				ctx->servers[i].dns_server_addr.ss_family = 0;
				continue;
			}

			iface = net_if_get_by_index(ctx->servers[i].if_index);
			NET_DBG("Binding %s to %d",
				net_sprint_addr(ctx->servers[i].dns_server_addr.ss_family,
						&net_sin(net_sad(&ctx->servers[i].dns_server_addr))
										       ->sin_addr),
				ctx->servers[i].if_index);
		} else {
			iface = NULL;
		}

		if (ctx->servers[i].dns_server_addr.ss_family == NET_AF_INET6) {
			if (iface == NULL) {
				iface = net_if_ipv6_select_src_iface(
					&net_sin6(net_sad(&ctx->servers[i].dns_server_addr))
										->sin6_addr);
			}

			addr6 = net_if_ipv6_select_src_addr(iface,
				&net_sin6(net_sad(&ctx->servers[i].dns_server_addr))->sin6_addr);
		} else {
			if (iface == NULL) {
				iface = net_if_ipv4_select_src_iface(
				    &net_sin(net_sad(&ctx->servers[i].dns_server_addr))->sin_addr);
			}

			addr4 = net_if_ipv4_select_src_addr(iface,
				&net_sin(net_sad(&ctx->servers[i].dns_server_addr))->sin_addr);
		}

		/* Same whole-array scan as dns_write(); see the comment there.
		 * ret still holds the result of bind_to_iface() (or the socket
		 * fd), so it has to be reset for a full poll array to be an error
		 * here.
		 */
		ret = -ENOENT;
		free_slot = -1;

		ARRAY_FOR_EACH(ctx->fds, j) {
			if (ctx->fds[j].fd == ctx->servers[i].sock) {
				/* There was query to this server already */
				ret = 0;
				break;
			}

			if (free_slot < 0 && ctx->fds[j].fd < 0) {
				free_slot = j;
			}
		}

		if (ret < 0 && free_slot >= 0) {
			ctx->fds[free_slot].fd = ctx->servers[i].sock;
			ctx->fds[free_slot].events = ZSOCK_POLLIN;
			ret = 0;
		}

		if (ret < 0) {
			NET_DBG("Cannot set %s to socket (%d)", "polling", ret);
			zsock_close(ctx->servers[i].sock);
			ctx->servers[i].sock = -1;
			ctx->servers[i].dns_server_addr.ss_family = 0;
			continue;
		}

		ret = register_dispatcher(ctx, svc, &ctx->servers[i], local_addr,
					  addr_len, addr6, addr4);
		if (ret < 0) {
			if (ret == -EALREADY) {
				/* The dispatcher deduplicates registrations by
				 * local port. If two resolver sockets end up
				 * sharing a port (e.g. the bound ephemeral port
				 * was not resolved and both are seen as port 0),
				 * the later socket is not dispatched and replies
				 * from that server are silently dropped. Log it
				 * so such a misconfiguration is diagnosable.
				 */
				NET_DBG("Dispatcher for %s server %d not "
					"registered, sharing local port",
					ctx->servers[i].is_mdns ? "mDNS" : "DNS",
					i);
				goto skip_event;
			}

			NET_DBG("Cannot register dispatcher for %s (%d)",
				ctx->servers[i].is_mdns ? "mDNS" : "DNS", ret);
			goto fail;
		}

		if (IS_ENABLED(CONFIG_NET_MGMT_EVENT_INFO)) {
			net_mgmt_event_notify_with_info(
				NET_EVENT_DNS_SERVER_ADD,
				iface, (void *)&ctx->servers[i].dns_server_addr,
				sizeof(ctx->servers[i].dns_server_addr));
		} else {
			net_mgmt_event_notify(NET_EVENT_DNS_SERVER_ADD, iface);
		}

skip_event:

#if defined(CONFIG_NET_IPV6)
		local_addr6.sin6_port = net_htons(port);
#endif

#if defined(CONFIG_NET_IPV4)
		local_addr4.sin_port = net_htons(port);
#endif

		count++;
	}

	if (count == 0) {
		/* No servers defined */
		NET_DBG("No DNS servers defined.");
		ret = -EINVAL;
		goto fail;
	}

	ctx->init_called++;
	ctx->state = DNS_RESOLVE_CONTEXT_ACTIVE;
	ctx->buf_timeout = DNS_BUF_TIMEOUT;
	ret = 0;

fail:
	return ret;
}

int dns_resolve_init_with_svc(struct dns_resolve_context *ctx, const char *servers[],
			      const struct net_sockaddr *servers_sa[],
			      const struct net_socket_service_desc *svc,
			      uint16_t port, int interfaces[])
{
	int ret;

	if (!ctx) {
		return -ENOENT;
	}

	k_mutex_lock(&lock, K_FOREVER);

	if (ctx->state == DNS_RESOLVE_CONTEXT_UNINITIALIZED) {
		(void)memset(ctx, 0, sizeof(*ctx));

		(void)k_mutex_init(&ctx->lock);
		ctx->state = DNS_RESOLVE_CONTEXT_INACTIVE;

		ARRAY_FOR_EACH(ctx->queries, i) {
			ctx->queries[i].ctx = ctx;
			k_work_init_delayable(&ctx->queries[i].timer, query_timeout);
		}
	} else if (ctx->init_called == 0) {
		/* Reopened after a close: the queries and the lock stay as they
		 * are, a query's work item may still be queued.
		 */
		(void)memset(ctx->servers, 0, sizeof(ctx->servers));
		(void)memset(ctx->fds, 0, sizeof(ctx->fds));
#if defined(CONFIG_DNS_RESOLVER_PACKET_FORWARDING)
		ctx->pkt_fw_cb = NULL;
#endif
	}

	k_mutex_lock(&ctx->lock, K_FOREVER);
	ret = dns_resolve_init_locked(ctx, servers, servers_sa, svc, port,
				      interfaces, true, DNS_SOURCE_UNKNOWN);

	k_mutex_unlock(&ctx->lock);
	k_mutex_unlock(&lock);

	return ret;
}

int dns_resolve_init(struct dns_resolve_context *ctx, const char *servers[],
		     const struct net_sockaddr *servers_sa[])
{
	return dns_resolve_init_with_svc(ctx, servers, servers_sa,
					 &resolve_svc, 0, NULL);
}

/* Check whether a slot is available for use, or optionally whether it can be
 * reclaimed.
 *
 * @param pending_query the query slot in question
 *
 * @param reclaim_if_available if the slot is marked in use, but the query has
 * been completed and the work item is no longer pending, complete the release
 * of the slot.
 *
 * @return true if and only if the slot can be used for a new query.
 */
static inline bool check_query_active(struct dns_pending_query *pending_query,
				      bool reclaim_if_available)
{
	int ret = false;

	if (pending_query->cb != NULL) {
		ret = true;
		if (reclaim_if_available
		    && pending_query->query == NULL
		    && k_work_delayable_busy_get(&pending_query->timer) == 0) {
			pending_query->cb = NULL;
			ret = false;
		}
	} else if (reclaim_if_available && k_work_delayable_busy_get(&pending_query->timer) != 0) {
		ret = true;
	}

	return ret;
}

/* Must be invoked with context lock held */
static inline int get_cb_slot(struct dns_resolve_context *ctx)
{
	int i;

	for (i = 0; i < CONFIG_DNS_NUM_CONCUR_QUERIES; i++) {
		if (!check_query_active(&ctx->queries[i], true)) {
			return i;
		}
	}

	return -ENOENT;
}

/* Invoke the callback associated with a query slot, if still relevant.
 *
 * Must be invoked with context lock held.
 *
 * @param status the query status value
 * @param info the query result structure
 * @param pending_query the query slot that will provide the callback
 */
static inline void invoke_query_callback(int status,
					 struct dns_addrinfo *info,
					 struct dns_pending_query *pending_query)
{
	/* Only notify if the slot is neither released nor in the process of
	 * being released.
	 */
	if (pending_query->query != NULL && pending_query->cb != NULL)  {
		pending_query->cb(status, info, pending_query->user_data);
	}
}

/* Release a query slot reserved by get_cb_slot().
 *
 * Must be invoked with context lock held.
 *
 * @param pending_query the query slot to be released
 */
static void release_query(struct dns_pending_query *pending_query)
{
	int busy = k_work_cancel_delayable(&pending_query->timer);

	/* If the work item is no longer pending we're done. */
	if (busy == 0) {
		/* All done. */
		pending_query->cb = NULL;
	} else {
		/* Work item is still pending.  Set a secondary condition that
		 * can be checked by get_cb_slot() to complete release of the
		 * slot once the work item has been confirmed to be completed.
		 */
		pending_query->query = NULL;
	}
}

static int dns_terminal_status(struct dns_pending_query *pending_query, int status)
{
	if (status == DNS_EAI_CANCELED && pending_query->cb_called) {
		return DNS_EAI_ALLDONE;
	}

	return status;
}

static void dns_finalize_query(struct dns_resolve_context *ctx, int query_idx,
			       int status)
{
	struct dns_pending_query *pending_query = &ctx->queries[query_idx];

	invoke_query_callback(dns_terminal_status(pending_query, status), NULL,
			      pending_query);
	release_query(pending_query);
}

static int dns_query_servers(struct dns_resolve_context *ctx, int query_idx,
			     uint8_t *buf, size_t buf_len, size_t max_len,
			     struct net_buf *dns_qname, bool reset_server_state)
{
	struct dns_pending_query *pending_query = &ctx->queries[query_idx];
	bool mdns_query = dns_query_is_mdns(pending_query->query);
	bool llmnr_query = dns_query_is_llmnr(pending_query->query);
	bool parallel_servers = dns_query_uses_parallel_servers(mdns_query,
								llmnr_query);
	int ntry = 0;
	int nfail = 0;

	if (reset_server_state) {
		dns_query_reset_server_state(pending_query);
		pending_query->last_status = DNS_EAI_CANCELED;
	}

	ARRAY_FOR_EACH(ctx->servers, i) {
		k_timeout_t timeout;
		uint8_t hop_limit;
		int ret;

		if (!dns_server_is_eligible(ctx, i, mdns_query, llmnr_query,
					    &hop_limit)) {
			continue;
		}

		if (dns_server_was_sent(pending_query, i)) {
			continue;
		}

		dns_server_begin_query(pending_query, i);

		timeout = dns_query_next_timeout(ctx, query_idx);
		if (K_TIMEOUT_EQ(timeout, K_NO_WAIT)) {
			dns_server_mark_failed(pending_query, i);
			pending_query->last_status = DNS_EAI_CANCELED;
			nfail++;
			continue;
		}

		ntry++;

		ret = dns_write(ctx, i, query_idx, buf, buf_len, max_len,
				dns_qname, timeout, hop_limit);
		if (ret < 0) {
			dns_server_mark_failed(pending_query, i);
			pending_query->last_status = DNS_EAI_SYSTEM;
			nfail++;
			continue;
		}

		if (!parallel_servers || ctx->servers[i].is_mdns ||
		    ctx->servers[i].is_llmnr) {
			break;
		}
	}

	if ((ntry == 0) || (ntry == nfail)) {
		return -ENOENT;
	}

	return 0;
}

static int dns_query_next_server(struct dns_resolve_context *ctx, int query_idx)
{
	struct dns_pending_query *pending_query = &ctx->queries[query_idx];
	struct net_buf *dns_data = NULL;
	struct net_buf *dns_qname = NULL;
	int ret;

	if (pending_query->query == NULL) {
		return -ENOENT;
	}

	dns_data = net_buf_alloc(&dns_msg_pool, ctx->buf_timeout);
	if (dns_data == NULL) {
		return -ENOMEM;
	}

	dns_qname = net_buf_alloc(&dns_qname_pool, ctx->buf_timeout);
	if (dns_qname == NULL) {
		net_buf_unref(dns_data);
		return -ENOMEM;
	}

	ret = dns_msg_pack_qname(&dns_qname->len, dns_qname->data,
				 CONFIG_DNS_RESOLVER_MAX_QUERY_LEN,
				 pending_query->query);
	if (!(ret < 0)) {
		ret = dns_query_servers(ctx, query_idx, dns_data->data,
					net_buf_tailroom(dns_data),
					net_buf_tailroom(dns_data),
					dns_qname, false);
	}

	net_buf_unref(dns_qname);
	net_buf_unref(dns_data);

	return ret;
}

static void dns_handle_server_failure(struct dns_resolve_context *ctx,
				      int query_idx, int server_idx, int status)
{
	struct dns_pending_query *pending_query = &ctx->queries[query_idx];
	int ret = -ENOENT;

	if (pending_query->query == NULL) {
		return;
	}

	if (server_idx >= 0) {
		dns_server_mark_failed(pending_query, server_idx);
	}

	pending_query->last_status = status;

	if (dns_query_has_pending_servers(pending_query)) {
		return;
	}

	if (!sys_timepoint_expired(pending_query->deadline)) {
		ret = dns_query_next_server(ctx, query_idx);
		if (ret == 0) {
			return;
		}
		if (ret != -ENOENT) {
			pending_query->last_status = DNS_EAI_SYSTEM;
		}
	}

	dns_finalize_query(ctx, query_idx, pending_query->last_status);
}

/* Must be invoked with context lock held */
static inline int get_slot_by_id(struct dns_resolve_context *ctx,
				 uint16_t dns_id,
				 uint16_t query_hash)
{
	int i;

	for (i = 0; i < CONFIG_DNS_NUM_CONCUR_QUERIES; i++) {
		if (check_query_active(&ctx->queries[i], false) &&
		    ctx->queries[i].id == dns_id &&
		    (query_hash == 0 ||
		     ctx->queries[i].query_hash == query_hash)) {
			return i;
		}
	}

	return -ENOENT;
}

/* Must be invoked with context lock held */
static inline int get_slot_by_id_and_orig_hash(struct dns_resolve_context *ctx,
					       uint16_t dns_id,
					       uint16_t orig_query_hash)
{
	int i;

	for (i = 0; i < CONFIG_DNS_NUM_CONCUR_QUERIES; i++) {
		if (check_query_active(&ctx->queries[i], false) &&
		    ctx->queries[i].id == dns_id &&
		    (orig_query_hash == 0 ||
		     ctx->queries[i].orig_query_hash == orig_query_hash)) {
			return i;
		}
	}

	return -ENOENT;
}

static int update_query_idx(struct dns_resolve_context *ctx,
			    struct dns_msg_t *dns_msg,
			    uint16_t *dns_id,
			    int *query_idx,
			    uint16_t *query_hash)
{
	int ret;
	char *query_name;
	int query_name_len;

	query_name = dns_msg->msg + dns_msg->query_offset;
	query_name_len = strlen(query_name);

	/* Convert the query name to small case so that our
	 * hash checker can find it.
	 */
	for (size_t i = 0, n = query_name_len; i < n; i++) {
		query_name[i] = tolower(query_name[i]);
	}

	/* Hash the name with \0 and query type */
	*query_hash = crc16_ansi(query_name,
				 query_name_len + 1 + 2);

	*query_idx = get_slot_by_id(ctx, *dns_id, *query_hash);
	if (*query_idx < 0) {
		/* Re-check if this was a mDNS probe query */
		if (IS_ENABLED(CONFIG_MDNS_RESPONDER_PROBE) && *dns_id == 0) {
			uint16_t orig_qtype;

			orig_qtype = sys_get_be16(&query_name[query_name_len + 1]);

			/* Replace the query type with ANY as that was used
			 * when creating the hash.
			 */
			sys_put_be16(DNS_RR_TYPE_ANY,
				     &query_name[query_name_len + 1]);

			*query_hash = crc16_ansi(query_name,
						 query_name_len + 1 + 2);

			sys_put_be16(orig_qtype, &query_name[query_name_len + 1]);

			*query_idx = get_slot_by_id(ctx, *dns_id, *query_hash);
			if (*query_idx < 0) {
				ret = -ENOENT;
				goto quit;
			}
		} else {
			ret = -ENOENT;
			goto quit;
		}
	}

	ret = 0;
quit:
	return ret;
}

static int dns_validate_record(struct dns_resolve_context *ctx, struct dns_msg_t *dns_msg,
			       struct dns_addrinfo *info, enum dns_rr_type *answer_type,
			       uint32_t *ttl)
{
	uint8_t *addr, *pos, *src;
	int ret, address_size;

	/* dname_ptr no longer seems to be used. So just passing 0. */
	ret = dns_unpack_answer(dns_msg, 0, ttl, answer_type);
	if (ret < 0) {
		errno = -ret;
		return DNS_EAI_SYSTEM;
	}

	switch (dns_msg->response_type) {
	case DNS_RESPONSE_DATA: {
		/* Synthesize a reply and place the returned info
		 * in to the ai_canonname field. Use AF_LOCAL address
		 * family as this is not a real address.
		 */
		struct net_buf *result;

		address_size = MIN(dns_msg->response_length, DNS_MAX_NAME_SIZE);

		/* Temporary buffer that is needed by dns_unpack_name()
		 * to unpack the resolved name.
		 */
		result = net_buf_alloc(&dns_qname_pool, ctx->buf_timeout);
		if (result == NULL) {
			NET_DBG("Cannot allocate buffer for DNS query result");
			return DNS_EAI_MEMORY;
		}

		pos = dns_msg->msg + dns_msg->response_position;
		ret = dns_unpack_name(dns_msg->msg, dns_msg->msg_size, pos, result, NULL);
		if (ret < 0) {
			errno = -ret;
			net_buf_unref(result);
			return DNS_EAI_SYSTEM;
		}

		info->ai_family = NET_AF_LOCAL;
		info->ai_addrlen = MIN(result->len, DNS_MAX_NAME_SIZE);
		memcpy(info->ai_canonname, result->data, info->ai_addrlen);
		info->ai_canonname[info->ai_addrlen] = '\0';

		net_buf_unref(result);
		break;
	}
	case DNS_RESPONSE_IP: {
		if (*answer_type == DNS_RR_TYPE_A) {
			address_size = DNS_IPV4_LEN;
			addr = (uint8_t *)&net_sin(net_sad(&info->ai_addr_storage))->sin_addr;
			info->ai_family = NET_AF_INET;
			info->ai_addr_storage.ss_family = NET_AF_INET;
			info->ai_addrlen = sizeof(struct net_sockaddr_in);
		} else if (*answer_type == DNS_RR_TYPE_AAAA) {
/* We cannot resolve IPv6 address if IPv6 is
 * disabled. The reason being that
 * "struct net_sockaddr" does not have enough space
 * for IPv6 address in that case.
 */
#if defined(CONFIG_NET_IPV6)
			address_size = DNS_IPV6_LEN;
			addr = (uint8_t *)&net_sin6(net_sad(&info->ai_addr_storage))->sin6_addr;
			info->ai_family = NET_AF_INET6;
			info->ai_addr_storage.ss_family = NET_AF_INET6;
			info->ai_addrlen = sizeof(struct net_sockaddr_in6);
#else
			return DNS_EAI_FAMILY;
#endif
		} else {
			return DNS_EAI_SYSTEM;
		}

		if (dns_msg->response_length < address_size) {
			/* it seems this is a malformed message */
			errno = EMSGSIZE;
			return DNS_EAI_SYSTEM;
		}

		if ((dns_msg->response_position + address_size) > dns_msg->msg_size) {
			/* Too short message */
			errno = EMSGSIZE;
			return DNS_EAI_SYSTEM;
		}

		src = dns_msg->msg + dns_msg->response_position;
		memcpy(addr, src, address_size);

		break;
	}
	case DNS_RESPONSE_TXT:
		pos = dns_msg->msg + dns_msg->response_position;

		info->ai_family = NET_AF_UNSPEC;
		info->ai_extension = DNS_RESOLVE_TXT;
		info->ai_txt.textlen = MIN(dns_msg->response_length, DNS_MAX_TEXT_SIZE);
		memcpy(info->ai_txt.text, pos, info->ai_txt.textlen);
		info->ai_txt.text[info->ai_txt.textlen] = '\0';
		break;

	case DNS_RESPONSE_SRV: {
		int priority;
		int weight;
		int port;
		struct net_buf *target;

		address_size = MIN(dns_msg->response_length, 6 + DNS_MAX_NAME_SIZE);
		if (address_size < 6) {
			/* 3 tuples of be16 - priority, weight, port */
			errno = EMSGSIZE;
			return DNS_EAI_SYSTEM;
		}

		/* Temporary buffer that is needed by dns_unpack_name()
		 * to unpack the target.
		 */
		target = net_buf_alloc(&dns_qname_pool, ctx->buf_timeout);
		if (target == NULL) {
			NET_DBG("Cannot allocate buffer for DNS query target");
			return DNS_EAI_MEMORY;
		}

		pos = dns_msg->msg + dns_msg->response_position;

		priority = dns_unpack_srv_priority(pos);
		weight = dns_unpack_srv_weight(pos);
		port = dns_unpack_srv_port(pos);

		ret = dns_unpack_name(dns_msg->msg, dns_msg->msg_size, pos + 6, target, NULL);
		if (ret < 0) {
			errno = -ret;
			net_buf_unref(target);
			return DNS_EAI_SYSTEM;
		}

		info->ai_family = NET_AF_UNSPEC;
		info->ai_extension = DNS_RESOLVE_SRV;
		info->ai_srv.priority = priority;
		info->ai_srv.weight = weight;
		info->ai_srv.port = port;
		info->ai_srv.targetlen = MIN(target->len, DNS_MAX_NAME_SIZE);
		memcpy(info->ai_srv.target, target->data, info->ai_srv.targetlen);
		info->ai_srv.target[info->ai_srv.targetlen] = '\0';

		net_buf_unref(target);

		break;
	}

#if defined(CONFIG_DNS_RESOLVER_PRIVATE_RR_SUPPORT)
	case DNS_RESPONSE_PRIVATE:
		pos = dns_msg->msg + dns_msg->response_position;

		info->ai_family = NET_AF_UNSPEC;
		info->ai_extension = DNS_RESOLVE_PRIVATE;
		info->ai_private.type = *answer_type;
		info->ai_private.datalen = MIN(dns_msg->response_length,
					       DNS_MAX_PRIVATE_DATA_SIZE);
		memcpy(info->ai_private.data, pos, info->ai_private.datalen);

		break;
#endif /* CONFIG_DNS_RESOLVER_PRIVATE_RR_SUPPORT */

	case DNS_RESPONSE_CNAME_NO_IP:
		/* Instead of using the QNAME at DNS_QUERY_POS,
		 * we will use this CNAME
		 */
		break;
	default:
		return DNS_EAI_FAIL;
	}

	/* Update the answer offset to point to the next RR (answer) */
	dns_msg->answer_offset += dns_msg->response_position - dns_msg->answer_offset;
	dns_msg->answer_offset += dns_msg->response_length;

	return 0;
}

/* Unit test needs to be able to call this function */
#if !defined(CONFIG_NET_TEST)
static
#endif
int dns_validate_msg(struct dns_resolve_context *ctx,
		     struct dns_msg_t *dns_msg,
		     uint16_t *dns_id,
		     int *query_idx,
		     struct net_buf *dns_cname,
		     uint16_t *query_hash,
		     int recv_server_idx)
{
	/* A reply given to several queries is cached once, for the first one */
	bool add_to_cache __maybe_unused = *query_idx < 0;
	uint32_t ttl; /* RR ttl, so far it is not passed to caller */
	struct dns_addrinfo info = {0};
	int items;
	int server_idx;
	int ret = 0;

	/* Make sure that we can read DNS id, flags and rcode */
	if (dns_msg->msg_size < (sizeof(*dns_id) + sizeof(uint16_t))) {
		ret = DNS_EAI_FAIL;
		goto quit;
	}

	/* The dns_unpack_response_header() has design flaw as it expects
	 * dns id to be given instead of returning the id to the caller.
	 * In our case we would like to get it returned instead so that we
	 * can match the DNS query that we sent. When dns_read() is called,
	 * we do not know what the DNS id is yet.
	 */
	*dns_id = dns_unpack_header_id(dns_msg->msg);

	if (dns_header_rcode(dns_msg->msg) == DNS_HEADER_REFUSED) {
		ret = DNS_EAI_FAIL;
		goto quit;
	}

	/* We might receive a query while we are waiting for a response, in that
	 * case we just ignore the query instead of making the resolving fail.
	 */
	if (dns_header_qr(dns_msg->msg) == DNS_QUERY) {
		ret = 0;
		goto quit;
	}

	ret = dns_unpack_response_header(dns_msg, *dns_id);
	if (ret < 0) {
		errno = -ret;
		ret = DNS_EAI_SYSTEM;
		goto quit;
	}

	if (dns_header_qdcount(dns_msg->msg) < 1) {
		/* For mDNS (when dns_id == 0) the query count is 0 */
		if (*dns_id > 0) {
			ret = DNS_EAI_FAIL;
			goto quit;
		}
	}

	if (dns_header_ancount(dns_msg->msg) < 1) {
		/* there are no useful records in this message */
		if (*dns_id > 0) {
			ret = DNS_EAI_FAIL;
			goto quit;
		}

		/*
		 * Assume another multicast responder might respond
		 * differently.
		 */
		ret = DNS_EAI_NODATA;
		goto quit;
	}

	ret = dns_unpack_response_query(dns_msg);
	if (ret < 0) {
		if (ret == -ENOMEM) {
			errno = -ret;
			ret = DNS_EAI_SYSTEM;
			goto quit;
		}

		/* Check mDNS like above */
		if (*dns_id > 0) {
			ret = DNS_EAI_FAIL;
			goto quit;
		}
	}

	if (dns_header_qdcount(dns_msg->msg) < 1 && *dns_id == 0) {
		/* mDNS responses to do not have the query part so the
		 * answer starts immediately after the header.
		 */
		dns_msg->answer_offset = dns_msg->query_offset;
	}

	/* Because in mDNS the DNS id is set to 0 and must be ignored
	 * on reply, we need to figure out the answer in order to find
	 * the proper query. To simplify things, the normal DNS responses
	 * are handled the same way.
	 */

	items = 0;
	enum dns_rr_type answer_type = DNS_RR_TYPE_INVALID;

	if (*query_idx < 0) {
		ret = update_query_idx(ctx, dns_msg, dns_id, query_idx, query_hash);
		if (ret < 0) {
			errno = -ret;
			ret = DNS_EAI_SYSTEM;
			goto quit;
		}
	}

	/* Only accept a reply that arrived on a DNS server socket that we
	 * actually used for this query. The resolver sockets are not
	 * connect()ed, so without this check any open server socket would
	 * accept a reply that merely matches the 16-bit DNS id and the query
	 * hash, widening the off-path spoofing window once server fallback
	 * keeps several sockets open. Skip the check for multicast (mDNS /
	 * LLMNR) responders, which legitimately receive replies from multiple
	 * hosts, and when the receiving server is unknown (recv_server_idx < 0,
	 * e.g. unit tests calling this function directly).
	 */
	if (recv_server_idx >= 0 &&
	    !ctx->servers[recv_server_idx].is_mdns &&
	    !ctx->servers[recv_server_idx].is_llmnr &&
	    !dns_server_was_sent(&ctx->queries[*query_idx], recv_server_idx)) {
		NET_DBG("Dropping DNS reply for query %d from unqueried server %d",
			*query_idx, recv_server_idx);
		ret = DNS_REPLY_WRONG_SERVER;
		goto quit;
	}

	for (server_idx = 0; server_idx < dns_header_ancount(dns_msg->msg); server_idx++) {
		ret = dns_validate_record(ctx, dns_msg, &info, &answer_type, &ttl);
		if (ret < 0) {
			goto quit;
		}

		/* Verify that the answer RR type matches the outstanding query
		 * type for every response classification, not only
		 * DNS_RESPONSE_IP. A response to an A/AAAA query must carry the
		 * matching address record; CNAME records are allowed here
		 * because they are used below for query redirection.
		 */
		if (((ctx->queries[*query_idx].query_type == DNS_QUERY_TYPE_A &&
		      answer_type != DNS_RR_TYPE_A) ||
		     (ctx->queries[*query_idx].query_type == DNS_QUERY_TYPE_AAAA &&
		      answer_type != DNS_RR_TYPE_AAAA)) &&
		    answer_type != DNS_RR_TYPE_CNAME) {
			ret = DNS_EAI_ADDRFAMILY;
			goto quit;
		}

		/* If we did ANY query, we need to check what
		 * type of answer we got. Currently only A or AAAA
		 * are supported.
		 */
		if (ctx->queries[*query_idx].query_type == DNS_QUERY_TYPE_ANY &&
		    answer_type != DNS_RR_TYPE_AAAA && answer_type != DNS_RR_TYPE_A) {
			ret = DNS_EAI_ADDRFAMILY;
			goto quit;
		}


		if (answer_type == DNS_RR_TYPE_CNAME) {
			/* Don't report CNAME records to the application, they're used internally
			 * for query redirection.
			 */
			continue;
		}

		if (IS_ENABLED(CONFIG_DNS_RESOLVER_PRIVATE_RR_SUPPORT) &&
		    dns_query_type_is_private(ctx->queries[*query_idx].query_type) &&
		    dns_msg->response_type == DNS_RESPONSE_PRIVATE &&
		    answer_type != dns_query_type_raw(ctx->queries[*query_idx].query_type)) {
			ret = DNS_EAI_ADDRFAMILY;
			goto quit;
		}

		invoke_query_callback(DNS_EAI_INPROGRESS, &info, &ctx->queries[*query_idx]);

		switch (dns_msg->response_type) {
		case DNS_RESPONSE_IP:
		case DNS_RESPONSE_SRV:
		case DNS_RESPONSE_DATA:
#ifdef CONFIG_DNS_RESOLVER_CACHE
			if (add_to_cache) {
				dns_cache_add(&dns_cache, ctx->queries[*query_idx].query, &info,
					      ttl);
			}
#endif /* CONFIG_DNS_RESOLVER_CACHE */
			items++;
			break;
		default:
			break;
		}
	}

	/* No IP addresses were found, so we take the last CNAME to generate
	 * another query. Number of additional queries is controlled via Kconfig
	 */
	if (items == 0) {
		if (dns_msg->response_type == DNS_RESPONSE_CNAME_NO_IP) {
			uint16_t pos = dns_msg->response_position;

			/* The dns_cname should always be set. As a special
			 * case, it might not be set for unit tests that call
			 * this function directly.
			 */
			if (dns_cname) {
				ret = dns_copy_qname(dns_cname->data,
						     &dns_cname->len,
						     net_buf_tailroom(dns_cname),
						     dns_msg, pos);
				if (ret < 0) {
					errno = -ret;
					ret = DNS_EAI_SYSTEM;
					goto quit;
				}
			}

			ret = DNS_EAI_AGAIN;
			goto quit;
		}
	}

	/* Deal with Additional records. Only for DNS-SD right now. */
	if (ctx->queries[*query_idx].query_type == DNS_QUERY_TYPE_PTR) {
		for (server_idx = 0; server_idx < dns_header_nscount(dns_msg->msg) +
							  dns_header_arcount(dns_msg->msg);
		     server_idx++) {
			/* A truncated response holds fewer records than claimed */
			if (dns_msg->answer_offset >= dns_msg->msg_size) {
				break;
			}

			ret = dns_validate_record(ctx, dns_msg, &info, &answer_type, &ttl);
			if (ret < 0) {
				/* Skip records we cannot use, stop at a malformed one */
				if (dns_skip_answer(dns_msg) < 0) {
					NET_WARN("Malformed additional record");
					break;
				}

				NET_DBG("Skipped additional record (%d)", ret);
				continue;
			}

			invoke_query_callback(DNS_EAI_INPROGRESS, &info, &ctx->queries[*query_idx]);
		}
	}

	if (items == 0) {
		ret = DNS_EAI_NODATA;
	} else {
		ret = DNS_EAI_ALLDONE;
	}

quit:
	return ret;
}

/* Handle a reply for one pending query. The slot is looked up from the reply
 * when query_idx is negative, else the reply is handled for that slot.
 * The slot the reply was handled for is returned in *slot_idx.
 *
 * Must be invoked with context lock held
 */
static int dns_read_slot(struct dns_resolve_context *ctx,
			 struct net_buf *dns_data, size_t buf_len,
			 uint16_t *dns_id,
			 struct net_buf *dns_cname,
			 uint16_t *query_hash,
			 int recv_server_idx,
			 int query_idx,
			 int *slot_idx)
{
	/* Helper struct to track the dns msg received from the server */
	struct dns_msg_t dns_msg;
	int data_len;
	int ret;

	data_len = MIN(buf_len, DNS_RESOLVER_MAX_BUF_SIZE);

	dns_msg.msg = dns_data->data;
	dns_msg.msg_size = data_len;

	ret = dns_validate_msg(ctx, &dns_msg, dns_id, &query_idx,
			       dns_cname, query_hash, recv_server_idx);
	*slot_idx = query_idx;

	if (ret == DNS_REPLY_WRONG_SERVER) {
		/* Reply arrived on a server socket we did not query for this
		 * slot. Drop it before forwarding or invoking the callback.
		 */
		return ret;
	}

#if defined(CONFIG_DNS_RESOLVER_PACKET_FORWARDING)
	if (ctx->pkt_fw_cb != NULL) {
		/* Some packets are discarded by dns_validate_msg function
		 *(DNS_HEADER_REFUSED, or ANCOUNT < 1). Applications that install this callback
		 * might require such packets, so try to update query_idx and forward them.
		 */
		if (query_idx < 0 && dns_msg.msg_size > DNS_MSG_HEADER_SIZE &&
		    dns_header_qdcount(dns_msg.msg) > 0 && *dns_id > 0 &&
		    dns_unpack_response_query(&dns_msg) == 0) {
			update_query_idx(ctx, &dns_msg, dns_id, &query_idx, query_hash);
		}
		/* Make sure that query index is in a valid range */
		if (query_idx >= 0 && query_idx < CONFIG_DNS_NUM_CONCUR_QUERIES) {
			ctx->pkt_fw_cb(dns_data, data_len, ctx->queries[query_idx].user_data);

			/* The resolver cannot parse the answer to a type that is
			 * accepted only for forwarding: the forwarded reply is the
			 * result, do not ask the other servers.
			 */
			if (!query_type_is_valid(ctx->queries[query_idx].query_type)) {
				ctx->queries[query_idx].cb_called = true;
				invoke_query_callback(DNS_EAI_ALLDONE, NULL,
						      &ctx->queries[query_idx]);
				release_query(&ctx->queries[query_idx]);
				return 0;
			}
		}
	}
#endif /* CONFIG_DNS_RESOLVER_PACKET_FORWARDING */

	if (ret == DNS_EAI_AGAIN) {
		return ret;
	}

	if ((ret < 0 && ret != DNS_EAI_ALLDONE) || query_idx < 0 ||
	    query_idx > CONFIG_DNS_NUM_CONCUR_QUERIES) {
		return ret;
	}

	/* Mark the query as success. Only used in case of DNS-SD query which need to wait for
	 * multiple responses.
	 */
	ctx->queries[query_idx].cb_called = true;

	/* DNS service discovery can have multiple responses. */
	if (ctx->queries[query_idx].query_type != DNS_QUERY_TYPE_PTR) {
		invoke_query_callback(ret, NULL, &ctx->queries[query_idx]);

		/* Marks the end of the results */
		release_query(&ctx->queries[query_idx]);
	}

	return 0;
}

/* Must be invoked with context lock held */
static int dns_read(struct dns_resolve_context *ctx,
		    struct net_buf *dns_data, size_t buf_len,
		    uint16_t *dns_id,
		    struct net_buf *dns_cname,
		    uint16_t *query_hash,
		    int recv_server_idx)
{
	int first_idx = -1;
	int idx;
	int ret;

	ret = dns_read_slot(ctx, dns_data, buf_len, dns_id, dns_cname, query_hash,
			    recv_server_idx, -1, &first_idx);

	/* The id of an mDNS query and of its reply is 0, so the reply is
	 * matched by the name only. Several pending queries of one name all
	 * asked for this answer: give it to each of them, not only to the
	 * first one found.
	 *
	 * Do not wait for a second reply for the second query. The replies are
	 * multicast and a responder must not multicast a record again within a
	 * second (RFC 6762 ch. 6), so two queries sent shortly after each other
	 * normally get one reply. Without this the second query would run into
	 * its timeout.
	 */
	if (ret == 0 && *dns_id == 0 && first_idx >= 0) {
		for (int i = 0; i < CONFIG_DNS_NUM_CONCUR_QUERIES; i++) {
			if (i == first_idx ||
			    ctx->queries[i].cb == NULL || ctx->queries[i].query == NULL ||
			    ctx->queries[i].id != 0 ||
			    ctx->queries[i].query_hash != *query_hash) {
				continue;
			}

			(void)dns_read_slot(ctx, dns_data, buf_len, dns_id, dns_cname,
					    query_hash, recv_server_idx, i, &idx);
		}
	}

	return ret;
}

static int set_ttl_hop_limit(int sock, int level, int option, int new_limit)
{
	return zsock_setsockopt(sock, level, option, &new_limit, sizeof(new_limit));
}

/* True when no query is still waiting to hear from this server, so its socket
 * can be replaced without losing an answer that is on its way.
 */
static bool dns_server_is_idle(struct dns_resolve_context *ctx, int server_idx,
			       int except_query_idx)
{
	for (int i = 0; i < CONFIG_DNS_NUM_CONCUR_QUERIES; i++) {
		/* The query about to be sent is already marked as awaiting a
		 * reply by the time it gets here, so it does not count.
		 */
		if (i == except_query_idx) {
			continue;
		}

		if (dns_server_awaiting_reply(&ctx->queries[i], server_idx)) {
			return false;
		}
	}

	return true;
}

/* Give the server's socket a new local port.
 *
 * RFC 5452 9.2: an attacker who cannot see a query has to guess the identifier
 * and the source port together to forge an answer to it. The identifier is
 * already drawn afresh for every query; the port was chosen once, when the
 * socket was opened, and then reused for the life of the resolver, so a single
 * observed query gave it away for good.
 *
 * The socket is closed and opened again rather than rebound, because a bound
 * UDP socket cannot be rebound. The port itself is left to the system: binding
 * to zero is what the resolver already does at startup, and the dispatcher
 * reads back the port that was chosen.
 *
 * A server whose socket cannot be replaced is left without one, which the
 * resolver already treats as unavailable: the query goes to the next server
 * instead. Getting here means the system is out of sockets, in which case the
 * old one could not have been kept either.
 */
static void dns_randomize_source_port(struct dns_resolve_context *ctx,
				      int server_idx, int query_idx)
{
	struct dns_server_info *server = &ctx->servers[server_idx];
	struct net_sockaddr_storage local;
	net_socklen_t local_len;
	int old_sock = server->sock;
	int old_idx = -1;
	int sock;
	int ret;

	/* Multicast DNS and LLMNR are spoken on a fixed port, and the
	 * dispatcher pairs a resolver with a responder by that port.
	 */
	if (server->is_mdns || server->is_llmnr) {
		return;
	}

	/* A query sent while this server's own reply is being dispatched (a
	 * CNAME re-query, or a lookup started from the result callback) runs
	 * inside that dispatch, which holds the dispatcher's lock. Renewing
	 * the socket there would unregister and register that dispatcher and
	 * re-initialize the lock under the dispatch, so keep the port.
	 */
	if (server->in_dispatch) {
		return;
	}

	if (old_sock < 0 || !dns_server_is_idle(ctx, server_idx, query_idx)) {
		return;
	}

	/* Keep the address the dispatcher was bound to, drop the port. */
	memcpy(&local, &server->dispatcher.local_addr_storage, sizeof(local));

	if (IS_ENABLED(CONFIG_NET_IPV6) && local.ss_family == NET_AF_INET6) {
		net_sin6(net_sad(&local))->sin6_port = 0;
		local_len = sizeof(struct net_sockaddr_in6);
	} else if (IS_ENABLED(CONFIG_NET_IPV4) && local.ss_family == NET_AF_INET) {
		net_sin(net_sad(&local))->sin_port = 0;
		local_len = sizeof(struct net_sockaddr_in);
	} else {
		return;
	}

	/* Give the old socket up first. Its descriptor is then free for the
	 * replacement, which matters where the descriptor budget is sized for
	 * exactly the sockets the resolver holds. Drop the descriptor from the
	 * shared array before that: unregistering re-registers the socket
	 * service with this array for the other servers, and a closed
	 * descriptor must not stay polled, since its number can be reused by
	 * an unrelated socket.
	 *
	 * This runs with the resolver lock held. A reply being dispatched on
	 * the old socket holds the dispatcher's lock and waits for the
	 * resolver lock, so waiting for that dispatch here would deadlock;
	 * keep the port for this query instead.
	 */
	ARRAY_FOR_EACH(ctx->fds, j) {
		if (ctx->fds[j].fd == old_sock) {
			ctx->fds[j].fd = -1;
			old_idx = j;
			break;
		}
	}

	if (dns_dispatcher_try_unregister(&server->dispatcher) == -EBUSY) {
		/* Still registered and polled, so the descriptor stays listed */
		if (old_idx >= 0) {
			ctx->fds[old_idx].fd = old_sock;
		}

		return;
	}

	zsock_close(old_sock);
	server->sock = -1;

	sock = zsock_socket(server->dns_server_addr.ss_family, NET_SOCK_DGRAM,
			    NET_IPPROTO_UDP);
	if (sock < 0) {
		NET_ERR("Cannot get a socket to renew the source port (%d)", -errno);
		return;
	}

	if (server->if_index > 0) {
		ret = bind_to_iface(sock, net_sad(&server->dns_server_addr),
				    server->if_index);
		if (ret < 0) {
			zsock_close(sock);
			return;
		}
	}

	ARRAY_FOR_EACH(ctx->fds, j) {
		if (ctx->fds[j].fd < 0) {
			ctx->fds[j].fd = sock;
			ctx->fds[j].events = ZSOCK_POLLIN;
			break;
		}
	}

	server->sock = sock;

	ret = register_dispatcher(ctx, server->dispatcher.svc, server,
				  net_sad(&local), local_len, NULL, NULL);
	if (ret < 0) {
		/* The old socket is gone and the new one is not dispatched, so
		 * an answer arriving on it would not be seen. Give the socket
		 * up: the resolver treats a server without one as unavailable
		 * and moves on to the next.
		 */
		NET_ERR("Cannot dispatch the renewed socket for server %d (%d)",
			server_idx, ret);

		ARRAY_FOR_EACH(ctx->fds, j) {
			if (ctx->fds[j].fd == sock) {
				ctx->fds[j].fd = -1;
				break;
			}
		}

		zsock_close(sock);
		server->sock = -1;
	}
}

/* Must be invoked with context lock held */
static int dns_write(struct dns_resolve_context *ctx,
		     int server_idx,
		     int query_idx,
		     uint8_t *buf, size_t buf_len, size_t max_len,
		     struct net_buf *dns_qname, k_timeout_t timeout,
		     int hop_limit)
{
	enum dns_query_type query_type;
	struct net_sockaddr *server;
	int server_addr_len;
	uint16_t dns_id, len;
	int ret, sock, family;
	int free_slot;
	char *query_name;

	if (IS_ENABLED(CONFIG_DNS_RESOLVER_RANDOMIZE_SOURCE_PORT)) {
		dns_randomize_source_port(ctx, server_idx, query_idx);
	}

	sock = ctx->servers[server_idx].sock;
	if (sock < 0) {
		return -ENOTCONN;
	}

	family = ctx->servers[server_idx].dns_server_addr.ss_family;
	server = net_sad(&ctx->servers[server_idx].dns_server_addr);
	dns_id = ctx->queries[query_idx].id;
	query_type = ctx->queries[query_idx].query_type;

	len = buf_len;

	ret = dns_msg_pack_query(buf, &len, (uint16_t)max_len,
				 dns_qname->data, dns_qname->len, dns_id,
				 (enum dns_rr_type)query_type);
	if (ret < 0) {
		return -EINVAL;
	}

	query_name = buf + DNS_MSG_HEADER_SIZE;

	ctx->queries[query_idx].query_hash = dns_question_hash(query_name, dns_qname->len);

	if (hop_limit > 0) {
		if (IS_ENABLED(CONFIG_NET_IPV6) && family == NET_AF_INET6) {
			ret = set_ttl_hop_limit(sock, NET_IPPROTO_IPV6,
						ZSOCK_IPV6_UNICAST_HOPS,
						hop_limit);
		} else if (IS_ENABLED(CONFIG_NET_IPV4) && family == NET_AF_INET) {
			ret = set_ttl_hop_limit(sock, NET_IPPROTO_IP, ZSOCK_IP_TTL,
						hop_limit);
		} else {
			ret = -ENOTSUP;
		}

		if (ret < 0) {
			NET_DBG("Cannot set %s to socket (%d)",
				family == NET_AF_INET6 ? "hop limit" :
				(family == NET_AF_INET ? "TTL" : "<unknown>"),
				ret);
			return ret;
		}
	}

	ret = -ENOENT;
	free_slot = -1;

	/* A socket may already be polled in a slot behind a hole left by a
	 * closed server, so scan the whole array for it before claiming the
	 * first free slot: claiming the hole first would poll one socket twice
	 * and leave no slot for the next server that comes up.
	 */
	ARRAY_FOR_EACH(ctx->fds, i) {
		if (ctx->fds[i].fd == sock) {
			/* There was query to this server already */
			ret = 0;
			break;
		}

		if (free_slot < 0 && ctx->fds[i].fd < 0) {
			free_slot = i;
		}
	}

	if (ret < 0 && free_slot >= 0) {
		ctx->fds[free_slot].fd = sock;
		ctx->fds[free_slot].events = ZSOCK_POLLIN;
		ret = 0;
	}

	if (ret < 0) {
		NET_DBG("Cannot set %s to socket (%d)", "polling", ret);
		return ret;
	}

	if (family == NET_AF_INET) {
		server_addr_len = sizeof(struct net_sockaddr_in);
	} else {
		server_addr_len = sizeof(struct net_sockaddr_in6);
	}

	ret = net_work_reschedule(&ctx->queries[query_idx].timer,
				  timeout);
	if (ret < 0) {
		NET_DBG("[%u] cannot submit work to server idx %d for id %u "
			"ret %d", query_idx, server_idx, dns_id, ret);
		return ret;
	}

	NET_DBG("[%u] submitting work to server idx %d for id %u "
		"hash %u", query_idx, server_idx, dns_id,
		ctx->queries[query_idx].query_hash);

	ret = zsock_sendto(sock, buf, len, 0, server, server_addr_len);
	if (ret < 0) {
		NET_DBG("Cannot send query (%d)", -errno);
		return ret;
	} else {
		if (IS_ENABLED(CONFIG_NET_STATISTICS_DNS)) {
			struct net_if *iface = NULL;

			if (IS_ENABLED(CONFIG_NET_IPV6) &&
			    server->sa_family == NET_AF_INET6) {
				iface = net_if_ipv6_select_src_iface(&net_sin6(server)->sin6_addr);
			} else if (IS_ENABLED(CONFIG_NET_IPV4) &&
				   server->sa_family == NET_AF_INET) {
				iface = net_if_ipv4_select_src_iface(&net_sin(server)->sin_addr);
			}

			if (iface != NULL) {
				net_stats_update_dns_sent(iface);
			}
		}
	}

	return 0;
}

/* Must be invoked with context lock held */
static void dns_resolve_cancel_slot(struct dns_resolve_context *ctx, int slot)
{
	invoke_query_callback(dns_terminal_status(&ctx->queries[slot], DNS_EAI_CANCELED),
			      NULL, &ctx->queries[slot]);

	release_query(&ctx->queries[slot]);
}

/* Must be invoked with context lock held */
static void dns_resolve_cancel_all(struct dns_resolve_context *ctx)
{
	int i;

	for (i = 0; i < CONFIG_DNS_NUM_CONCUR_QUERIES; i++) {
		if (ctx->queries[i].cb && ctx->queries[i].query) {
			dns_resolve_cancel_slot(ctx, i);
		}
	}
}

static int dns_resolve_cancel_with_orig_hash(struct dns_resolve_context *ctx,
					     uint16_t dns_id,
					     uint16_t orig_query_hash,
					     const char *query_name)
{
	int ret = 0;
	int i;

	k_mutex_lock(&ctx->lock, K_FOREVER);

	if (ctx->state == DNS_RESOLVE_CONTEXT_DEACTIVATING) {
		/*
		 * Cancel is part of context "deactivating" process, so no need
		 * to do anything more.
		 */
		goto unlock;
	}

	i = get_slot_by_id_and_orig_hash(ctx, dns_id, orig_query_hash);
	if (i < 0) {
		ret = -ENOENT;
		goto unlock;
	}

	NET_DBG("Cancelling DNS req %u (name %s type %d hash %u)", dns_id,
		query_name == NULL ? "<unknown>" : query_name,
		ctx->queries[i].query_type, orig_query_hash);

	dns_resolve_cancel_slot(ctx, i);

unlock:
	k_mutex_unlock(&ctx->lock);

	return ret;
}

int dns_resolve_cancel_with_name(struct dns_resolve_context *ctx,
				 uint16_t dns_id,
				 const char *query_name,
				 enum dns_query_type query_type)
{
	uint16_t query_hash = 0;

	if (query_name) {
		struct net_buf *buf;
		uint16_t len;
		int ret;

		/* Use net_buf as a temporary buffer to store the packed
		 * DNS name.
		 */
		buf = net_buf_alloc(&dns_msg_pool, K_FOREVER);
		if (!buf) {
			return -ENOMEM;
		}

		ret = dns_msg_pack_qname(&len, buf->data,
					 net_buf_tailroom(buf),
					 query_name);
		if (ret >= 0) {
			/* If the query string + \0 + query type (A or AAAA)
			 * does not fit the tmp buf, then bail out
			 */
			if ((len + 2) > net_buf_tailroom(buf)) {
				net_buf_unref(buf);
				return -ENOMEM;
			}

			net_buf_add(buf, len);
			net_buf_add_be16(buf, query_type);

			query_hash = crc16_ansi(buf->data, len + 2);
		}

		net_buf_unref(buf);

		if (ret < 0) {
			return ret;
		}
	}

	/* The caller only knows the name it originally asked for, so we
	 * delete by orig_query_hash instead of the current query_hash which
	 * changes as CNAME aliases are followed.
	 */
	return dns_resolve_cancel_with_orig_hash(ctx, dns_id, query_hash,
						 query_name);
}

int dns_resolve_cancel(struct dns_resolve_context *ctx, uint16_t dns_id)
{
	return dns_resolve_cancel_with_name(ctx, dns_id, NULL, 0);
}

static void query_timeout(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct dns_pending_query *pending_query =
		CONTAINER_OF(dwork, struct dns_pending_query, timer);
	struct dns_resolve_context *ctx = pending_query->ctx;
	int slot;
	int ret;

	/* We have to take the lock as we're inspecting protected content
	 * associated with the query.  But don't block the work queue:
	 * if the lock can't be taken immediately, reschedule the work item to
	 * be run again after everything else has had a chance.
	 *
	 * Note that it's OK to use the k_work API on the delayable work
	 * without holding the lock: it's only the associated state in the
	 * containing structure that must be protected.
	 */
	ret = k_mutex_lock(&pending_query->ctx->lock, K_NO_WAIT);
	if (ret != 0) {
		struct k_work_delayable *dwork2 = k_work_delayable_from_work(work);

		/*
		 * Reschedule query timeout handler with some delay, so that all
		 * threads (including those with lower priorities) have a chance
		 * to move forward and release DNS context lock.
		 *
		 * Timeout value was arbitrarily chosen and can be updated in
		 * future if needed.
		 */
		net_work_reschedule(dwork2, K_MSEC(10));
		return;
	}

	if (pending_query->cb == NULL || pending_query->query == NULL) {
		k_mutex_unlock(&ctx->lock);
		return;
	}

	NET_DBG("Query timeout DNS req %u type %d hash %u", pending_query->id,
		pending_query->query_type, pending_query->query_hash);

	slot = pending_query - ctx->queries;

	dns_query_fail_pending_servers(pending_query);
	dns_handle_server_failure(ctx, slot, -1, DNS_EAI_CANCELED);

	k_mutex_unlock(&ctx->lock);
}

static inline bool query_type_is_valid(enum dns_query_type type)
{
	bool valid_query_type = false;

	switch (type) {
	case DNS_QUERY_TYPE_A:
	case DNS_QUERY_TYPE_CNAME:
	case DNS_QUERY_TYPE_PTR:
	case DNS_QUERY_TYPE_TXT:
	case DNS_QUERY_TYPE_AAAA:
	case DNS_QUERY_TYPE_SRV:
	case DNS_QUERY_TYPE_ANY:
		valid_query_type = true;
		break;
	default:
		/* Check if this is a private RR type */
		if (IS_ENABLED(CONFIG_DNS_RESOLVER_PRIVATE_RR_SUPPORT) &&
		    dns_query_type_is_private(type)) {
			valid_query_type = true;
		}
		break;
	}

	return valid_query_type;
}

/* With a packet forwarding callback, the application gets the raw answer and
 * does not need the resolver to parse it: any record type can be queried.
 */
static inline bool query_type_is_forwarded(struct dns_resolve_context *ctx,
					   enum dns_query_type type)
{
#if defined(CONFIG_DNS_RESOLVER_PACKET_FORWARDING)
	return ctx->pkt_fw_cb != NULL && type != 0 && type != DNS_QUERY_TYPE_RESERVED;
#else
	ARG_UNUSED(ctx);
	ARG_UNUSED(type);

	return false;
#endif
}

int dns_resolve_name_internal(struct dns_resolve_context *ctx,
			      const char *query,
			      enum dns_query_type type,
			      uint16_t *dns_id,
			      dns_resolve_cb_t cb,
			      void *user_data,
			      int32_t timeout,
			      bool use_cache)
{
	k_timeout_t tout;
	struct net_buf *dns_data = NULL;
	struct net_buf *dns_qname = NULL;
	struct net_sockaddr_storage addr = { 0 };
	struct net_sockaddr *sa = net_sad(&addr);
	int ret, i = -1;
	uint16_t len, id = 0U;
	size_t name_len;
	bool mdns_query = false;
#ifdef CONFIG_DNS_RESOLVER_CACHE
	struct dns_addrinfo cached_info[CONFIG_DNS_RESOLVER_AI_MAX_ENTRIES] = {0};
#endif /* CONFIG_DNS_RESOLVER_CACHE */

	if (!ctx || !query || !cb) {
		return -EINVAL;
	}

	if (!query_type_is_valid(type) && !query_type_is_forwarded(ctx, type)) {
		return -EINVAL;
	}

	tout = SYS_TIMEOUT_MS(timeout);

	/* Timeout cannot be 0 as we cannot resolve name that fast.
	 */
	if (K_TIMEOUT_EQ(tout, K_NO_WAIT)) {
		return -EINVAL;
	}

	ret = net_ipaddr_parse(query, strlen(query), sa);
	if (ret) {
		/* The query name was already in numeric form, no
		 * need to continue further.
		 */
		struct dns_addrinfo info = { 0 };

		if (type == DNS_QUERY_TYPE_A) {
			if (net_sin(sa)->sin_family == NET_AF_INET6) {
				return -EPFNOSUPPORT;
			}

			memcpy(net_sin(net_sad(&info.ai_addr_storage)), net_sin(sa),
			       sizeof(struct net_sockaddr_in));
			info.ai_family = NET_AF_INET;
			info.ai_addr_storage.ss_family = NET_AF_INET;
			info.ai_addrlen = sizeof(struct net_sockaddr_in);
		} else if (type == DNS_QUERY_TYPE_AAAA) {
			/* We do not support AI_V4MAPPED atm, so if the user
			 * asks an IPv6 address but it is an IPv4 one, then
			 * return an error. Note that getaddrinfo() will swap
			 * the error to EINVAL, the EPFNOSUPPORT is returned
			 * here so that we can find it easily.
			 */
			if (net_sin(sa)->sin_family == NET_AF_INET) {
				return -EPFNOSUPPORT;
			}

#if defined(CONFIG_NET_IPV6)
			memcpy(net_sin6(net_sad(&info.ai_addr_storage)), net_sin6(sa),
			       sizeof(struct net_sockaddr_in6));
			info.ai_family = NET_AF_INET6;
			info.ai_addr_storage.ss_family = NET_AF_INET6;
			info.ai_addrlen = sizeof(struct net_sockaddr_in6);
#else
			return -EAFNOSUPPORT;
#endif
		} else {
			goto try_resolve;
		}

		cb(DNS_EAI_INPROGRESS, &info, user_data);
		cb(DNS_EAI_ALLDONE, NULL, user_data);

		return 0;
	}

try_resolve:
#ifdef CONFIG_DNS_RESOLVER_CACHE
	if (use_cache) {
		ret = dns_cache_find(&dns_cache, query, type, cached_info,
				     ARRAY_SIZE(cached_info));
		if (ret > 0) {
			/* The query was cached, no
			 * need to continue further.
			 */
			for (size_t cache_index = 0; cache_index < ret; cache_index++) {
				cb(DNS_EAI_INPROGRESS, &cached_info[cache_index], user_data);
			}

			cb(DNS_EAI_ALLDONE, NULL, user_data);

			return 0;
		}
	}
#else
	ARG_UNUSED(use_cache);
#endif /* CONFIG_DNS_RESOLVER_CACHE */

	/* If we get a query to localhost, then short circuit early */
	if ((IS_ENABLED(CONFIG_NET_LOOPBACK) || IS_ENABLED(CONFIG_NET_TEST)) &&
	    strcmp(query, "localhost") == 0) {
		struct dns_addrinfo info = { 0 };

		if (type == DNS_QUERY_TYPE_A) {
			if (!IS_ENABLED(CONFIG_NET_IPV4)) {
				return -EAFNOSUPPORT;
			}

			struct net_in_addr addr4 = NET_INADDR_LOOPBACK_INIT;

			memcpy(&net_sin(net_sad(&info.ai_addr_storage))->sin_addr, &addr4,
			       sizeof(struct net_in_addr));

			info.ai_family = NET_AF_INET;
			info.ai_addr_storage.ss_family = NET_AF_INET;
			info.ai_addrlen = sizeof(struct net_sockaddr_in);

		} else if (type == DNS_QUERY_TYPE_AAAA) {
			if (!IS_ENABLED(CONFIG_NET_IPV6)) {
				return -EAFNOSUPPORT;
			}

			struct net_in6_addr addr6 = NET_IN6ADDR_LOOPBACK_INIT;

			memcpy(&net_sin6(net_sad(&info.ai_addr_storage))->sin6_addr, &addr6,
			       sizeof(struct net_in6_addr));

			info.ai_family = NET_AF_INET6;
			info.ai_addr_storage.ss_family = NET_AF_INET6;
			info.ai_addrlen = sizeof(struct net_sockaddr_in6);
		} else {
			return -EINVAL;
		}

		cb(DNS_EAI_INPROGRESS, &info, user_data);
		cb(DNS_EAI_ALLDONE, NULL, user_data);

		return 0;
	}

	if (IS_ENABLED(CONFIG_NET_HOSTNAME_ENABLE)) {
		const char *hostname = net_hostname_get();
		struct dns_addrinfo info = { 0 };

		/* If the hostname is the same as the query, then
		 * return a local address.
		 */
		if (strcmp(hostname, query) == 0) {

			if (type == DNS_QUERY_TYPE_A) {
				if (!IS_ENABLED(CONFIG_NET_IPV4)) {
					return -EAFNOSUPPORT;
				}

				struct net_in_addr addr4 = NET_INADDR_LOOPBACK_INIT;
				const struct net_in_addr *paddr;

				paddr = net_if_ipv4_select_src_addr(NULL, &addr4);
				if (paddr == NULL) {
					return -ENOENT;
				}

				memcpy(&net_sin(net_sad(&info.ai_addr_storage))->sin_addr,
				       paddr, sizeof(struct net_in_addr));

				info.ai_family = NET_AF_INET;
				info.ai_addr_storage.ss_family = NET_AF_INET;
				info.ai_addrlen = sizeof(struct net_sockaddr_in);

			} else if (type == DNS_QUERY_TYPE_AAAA) {
				if (!IS_ENABLED(CONFIG_NET_IPV6)) {
					return -EAFNOSUPPORT;
				}

				struct net_in6_addr addr6 = NET_IN6ADDR_LOOPBACK_INIT;
				const struct net_in6_addr *paddr;

				paddr = net_if_ipv6_select_src_addr(NULL, &addr6);
				if (paddr == NULL) {
					return -ENOENT;
				}

				memcpy(&net_sin6(net_sad(&info.ai_addr_storage))->sin6_addr,
				       paddr, sizeof(struct net_in6_addr));

				info.ai_family = NET_AF_INET6;
				info.ai_addr_storage.ss_family = NET_AF_INET6;
				info.ai_addrlen = sizeof(struct net_sockaddr_in6);
			} else {
				return -EINVAL;
			}

			cb(DNS_EAI_INPROGRESS, &info, user_data);
			cb(DNS_EAI_ALLDONE, NULL, user_data);

			return 0;
		}
	}

	k_mutex_lock(&ctx->lock, K_FOREVER);

	if (ctx->state != DNS_RESOLVE_CONTEXT_ACTIVE) {
		ret = -EINVAL;
		goto fail;
	}

	i = get_cb_slot(ctx);
	if (i < 0) {
		ret = -EAGAIN;
		goto fail;
	}

	ctx->queries[i].cb = cb;
	ctx->queries[i].query = query;
	ctx->queries[i].query_type = type;
	ctx->queries[i].user_data = user_data;
	ctx->queries[i].query_hash = 0;
	ctx->queries[i].orig_query_hash = 0;
	ctx->queries[i].additional_queries = 0;
	ctx->queries[i].cb_called = false;
	ctx->queries[i].deadline = sys_timepoint_calc(tout);

	dns_query_reset_server_state(&ctx->queries[i]);
	ctx->queries[i].last_status = DNS_EAI_CANCELED;

	if (dns_remaining_server_count(ctx, i) == 0) {
		ret = -ENOENT;
		goto quit;
	}

	dns_data = net_buf_alloc(&dns_msg_pool, ctx->buf_timeout);
	if (dns_data == NULL) {
		ret = -ENOMEM;
		goto quit;
	}

	dns_qname = net_buf_alloc(&dns_qname_pool, ctx->buf_timeout);
	if (dns_qname == NULL) {
		ret = -ENOMEM;
		goto quit;
	}

	ret = dns_msg_pack_qname(&dns_qname->len, dns_qname->data,
				CONFIG_DNS_RESOLVER_MAX_QUERY_LEN, ctx->queries[i].query);
	if (ret < 0) {
		goto quit;
	}

	/* A name the packer accepted fits: its packed form is at least as long
	 * and bounded by the same limit.
	 */
	name_len = strlen(query) + 1U;
	__ASSERT_NO_MSG(name_len <= sizeof(ctx->queries[i].name));
	memcpy(ctx->queries[i].name, query, name_len);
	ctx->queries[i].query = ctx->queries[i].name;

	ctx->queries[i].id = sys_rand16_get();

	/* Send multicast lookups only to their well-known multicast address.
	 * For mDNS the id should be set to 0, see RFC 6762 ch. 18.1 for
	 * details.
	 */
	if (dns_query_is_mdns(query)) {
		mdns_query = true;

		ctx->queries[i].id = 0;
	}

	/* Do this immediately after calculating the Id so that the unit
	 * test will work properly.
	 */
	if (dns_id != NULL) {
		*dns_id = ctx->queries[i].id;

		NET_DBG("DNS id will be %u", *dns_id);
	}

	len = net_buf_tailroom(dns_data);
	ret = dns_msg_pack_query(dns_data->data, &len, net_buf_tailroom(dns_data), dns_qname->data,
				 dns_qname->len, ctx->queries[i].id, (enum dns_rr_type)type);
	if (ret < 0) {
		goto quit;
	}

	ctx->queries[i].query_hash =
		dns_question_hash(dns_data->data + DNS_MSG_HEADER_SIZE, dns_qname->len);
	ctx->queries[i].orig_query_hash = ctx->queries[i].query_hash;
	id = ctx->queries[i].id;

	ret = 0;

quit:
	if (ret < 0) {
		if (i >= 0) {
			release_query(&ctx->queries[i]);
		}

		if (dns_id != NULL) {
			*dns_id = 0U;
		}
	}

	if (dns_data != NULL) {
		net_buf_unref(dns_data);
	}

	if (dns_qname != NULL) {
		net_buf_unref(dns_qname);
	}

fail:
	k_mutex_unlock(&ctx->lock);

	if (ret < 0) {
		return ret;
	}

	/* The first send, from the work queue like a retransmit. Queued with
	 * the lock released so that the work does not find it taken.
	 */
	ret = net_work_reschedule(&ctx->queries[i].timer, K_NO_WAIT);
	if (ret < 0) {
		k_mutex_lock(&ctx->lock, K_FOREVER);

		/* Still this query, unless cancelled and reused meanwhile */
		if (ctx->queries[i].cb == cb && ctx->queries[i].user_data == user_data &&
		    ctx->queries[i].id == id) {
			release_query(&ctx->queries[i]);
		}

		k_mutex_unlock(&ctx->lock);

		if (dns_id != NULL) {
			*dns_id = 0U;
		}

		return ret;
	}

	return 0;
}

int dns_resolve_name(struct dns_resolve_context *ctx,
		     const char *query,
		     enum dns_query_type type,
		     uint16_t *dns_id,
		     dns_resolve_cb_t cb,
		     void *user_data,
		     int32_t timeout)
{
	return dns_resolve_name_internal(ctx, query, type, dns_id, cb,
					 user_data, timeout, true);
}

static int dns_server_close(struct dns_resolve_context *ctx,
			    int server_idx)
{
	struct net_sockaddr_storage server_addr = { 0 };
	struct net_if *iface;
	int closed_sock;

	if (ctx->servers[server_idx].sock < 0) {
		return -ENOENT;
	}

	closed_sock = ctx->servers[server_idx].sock;

	ARRAY_FOR_EACH(ctx->fds, j) {
		if (ctx->fds[j].fd == closed_sock) {
			ctx->fds[j].fd = -1;
			break;
		}
	}

	(void)dns_dispatcher_unregister(&ctx->servers[server_idx].dispatcher);

	server_addr = ctx->servers[server_idx].dns_server_addr;

	zsock_close(closed_sock);

	ctx->servers[server_idx].sock = -1;
	ctx->servers[server_idx].dns_server_addr.ss_family = 0;

	if (server_addr.ss_family == NET_AF_INET6) {
		iface = net_if_ipv6_select_src_iface(&net_sin6(net_sad(&server_addr))->sin6_addr);
	} else {
		iface = net_if_ipv4_select_src_iface(&net_sin(net_sad(&server_addr))->sin_addr);
	}

	/* Emitted last so listeners only see the remaining servers */
	if (IS_ENABLED(CONFIG_NET_MGMT_EVENT_INFO)) {
		net_mgmt_event_notify_with_info(
			NET_EVENT_DNS_SERVER_DEL,
			iface,
			(void *)&server_addr,
			sizeof(server_addr));
	} else {
		net_mgmt_event_notify(NET_EVENT_DNS_SERVER_DEL, iface);
	}

	return 0;
}

/* Must be invoked with context lock held */
static int dns_resolve_close_locked(struct dns_resolve_context *ctx)
{
	int i, ret;

	if (ctx->state != DNS_RESOLVE_CONTEXT_ACTIVE) {
		return -ENOENT;
	}

	ctx->state = DNS_RESOLVE_CONTEXT_DEACTIVATING;

	/* Cancel any queries still in flight so their timers are unlinked
	 * from the kernel timeout list before this context is torn down
	 */
	dns_resolve_cancel_all(ctx);

	/* ctx->net_ctx is never used in "deactivating" state. Additionally
	 * following code is guaranteed to be executed only by one thread at a
	 * time, due to required "active" -> "deactivating" state change. This
	 * means that it is safe to put net_ctx with mutex released.
	 *
	 * Released mutex will prevent lower networking layers from deadlock
	 * when calling cb_recv() (which acquires ctx->lock) just before closing
	 * network context.
	 */
	k_mutex_unlock(&ctx->lock);

	for (i = 0; i < SERVER_COUNT; i++) {
		ret = dns_server_close(ctx, i);
		if (ret < 0) {
			NET_DBG("Cannot close DNS server %d (%d)", i, ret);
		}
	}

	if (--ctx->init_called <= 0) {
		ctx->init_called = 0;
	}

	k_mutex_lock(&ctx->lock, K_FOREVER);

	ctx->state = DNS_RESOLVE_CONTEXT_INACTIVE;

	return 0;
}

int dns_resolve_close(struct dns_resolve_context *ctx)
{
	int ret;

	k_mutex_lock(&ctx->lock, K_FOREVER);
	ret = dns_resolve_close_locked(ctx);
	k_mutex_unlock(&ctx->lock);

	return ret;
}

bool dns_resolve_is_active(struct dns_resolve_context *ctx)
{
	bool active;

	if (ctx == NULL) {
		return false;
	}

	k_mutex_lock(&ctx->lock, K_FOREVER);
	active = (ctx->state == DNS_RESOLVE_CONTEXT_ACTIVE);
	k_mutex_unlock(&ctx->lock);

	return active;
}

uint32_t dns_resolve_get_server_families(struct dns_resolve_context *ctx, int if_index)
{
	uint32_t families = 0U;

	if (ctx == NULL) {
		return 0U;
	}

	k_mutex_lock(&lock, K_FOREVER);

	if (ctx->state == DNS_RESOLVE_CONTEXT_UNINITIALIZED) {
		goto unlock;
	}

	k_mutex_lock(&ctx->lock, K_FOREVER);

	if (ctx->state != DNS_RESOLVE_CONTEXT_ACTIVE) {
		goto unlock_ctx;
	}

	for (int i = 0; i < SERVER_COUNT; i++) {
		const struct dns_server_info *server = &ctx->servers[i];
		net_sa_family_t family = server->dns_server_addr.ss_family;

		/* Ignore inactive and multicast */
		if (server->sock < 0 || server->is_mdns || server->is_llmnr) {
			continue;
		}

		/* Filter by interface */
		if (MAX(server->if_index, 0) != if_index) {
			continue;
		}

		if (family == NET_AF_INET || family == NET_AF_INET6) {
			families |= BIT(family);
		}
	}

unlock_ctx:
	k_mutex_unlock(&ctx->lock);
unlock:
	k_mutex_unlock(&lock);

	return families;
}

static bool dns_server_exists(struct dns_resolve_context *ctx,
			      const struct net_sockaddr *addr)
{
	for (int i = 0; i < SERVER_COUNT; i++) {
		if (IS_ENABLED(CONFIG_NET_IPV4) && (addr->sa_family == NET_AF_INET) &&
		    (ctx->servers[i].dns_server_addr.ss_family == NET_AF_INET)) {
			if (net_ipv4_addr_cmp(&net_sin(addr)->sin_addr,
					      &net_sin(net_sad(&ctx->servers[i].dns_server_addr))
										->sin_addr)) {
				return true;
			}
		}

		if (IS_ENABLED(CONFIG_NET_IPV6) && (addr->sa_family == NET_AF_INET6) &&
		    (ctx->servers[i].dns_server_addr.ss_family == NET_AF_INET6)) {
			if (net_ipv6_addr_cmp(&net_sin6(addr)->sin6_addr,
					      &net_sin6(net_sad(&ctx->servers[i].dns_server_addr))
										->sin6_addr)) {
				return true;
			}
		}
	}

	return false;
}

static bool dns_servers_exists(struct dns_resolve_context *ctx,
			       const char *servers[],
			       const struct net_sockaddr *servers_sa[])
{
	if (servers) {
		for (int i = 0; i < SERVER_COUNT && servers[i]; i++) {
			struct net_sockaddr_storage addr = { 0 };
			struct net_sockaddr *sa = net_sad(&addr);

			if (!net_ipaddr_parse(servers[i], strlen(servers[i]), sa)) {
				continue;
			}

			if (!dns_server_exists(ctx, sa)) {
				return false;
			}
		}
	}

	if (servers_sa) {
		for (int i = 0; i < SERVER_COUNT && servers_sa[i]; i++) {
			if (!dns_server_exists(ctx, servers_sa[i])) {
				return false;
			}
		}
	}

	return true;
}

static int do_dns_resolve_reconfigure(struct dns_resolve_context *ctx,
				      const char *servers[],
				      const struct net_sockaddr *servers_sa[],
				      int interfaces[],
				      bool do_close,
				      enum dns_server_source source)
{
	int err;

	if (!ctx) {
		return -ENOENT;
	}

	k_mutex_lock(&lock, K_FOREVER);
	k_mutex_lock(&ctx->lock, K_FOREVER);

	if (dns_servers_exists(ctx, servers, servers_sa)) {
		/* DNS servers did not change. */
		err = 0;
		goto unlock;
	}

	if (ctx->state == DNS_RESOLVE_CONTEXT_DEACTIVATING) {
		err = -EBUSY;
		goto unlock;
	}

	if (ctx->state == DNS_RESOLVE_CONTEXT_ACTIVE &&
	    (do_close || ctx->init_called == 0)) {
		err = dns_resolve_close_locked(ctx);
		if (err) {
			goto unlock;
		}

		/* Make sure we do fresh start once */
		do_close = true;
	}

	err = dns_resolve_init_locked(ctx, servers, servers_sa,
				      &resolve_svc, 0, interfaces,
				      do_close,
				      source);

unlock:
	k_mutex_unlock(&ctx->lock);
	k_mutex_unlock(&lock);

	if (err == 0) {
		net_mgmt_event_notify(NET_EVENT_DNS_SERVERS_RECONFIGURED, NULL);
	}

	return err;
}

int dns_resolve_reconfigure_with_interfaces(struct dns_resolve_context *ctx,
					    const char *servers[],
					    const struct net_sockaddr *servers_sa[],
					    int interfaces[],
					    enum dns_server_source source)
{
	return do_dns_resolve_reconfigure(ctx,
					  servers,
					  servers_sa,
					  interfaces,
					  IS_ENABLED(CONFIG_DNS_RECONFIGURE_CLEANUP) ?
					  true : false,
					  source);
}

int dns_resolve_reconfigure(struct dns_resolve_context *ctx,
			    const char *servers[],
			    const struct net_sockaddr *servers_sa[],
			    enum dns_server_source source)
{
	return do_dns_resolve_reconfigure(ctx,
					  servers,
					  servers_sa,
					  NULL,
					  IS_ENABLED(CONFIG_DNS_RECONFIGURE_CLEANUP) ?
					  true : false,
					  source);
}

static int dns_resolve_remove_and_check_source(struct dns_resolve_context *ctx, int if_index,
					       bool check_source,
					       enum dns_server_source source)
{
	int i;
	int ret = -ENOENT;
	int st = 0;

	if (!ctx) {
		return -ENOENT;
	}

	if (if_index <= 0) {
		/* If network interface index is 0, then do nothing.
		 * If your want to remove all the servers, then just call
		 * dns_resolve_close() directly.
		 */
		return -EINVAL;
	}

	k_mutex_lock(&ctx->lock, K_FOREVER);

	for (i = 0; i < SERVER_COUNT; i++) {
		if (ctx->servers[i].if_index != if_index) {
			continue;
		}

		if (check_source && ctx->servers[i].source != source) {
			continue;
		}

		ctx->servers[i].if_index = 0;

		/* See comment in dns_resolve_close_locked() about
		 * releasing the lock before closing the server socket.
		 */
		k_mutex_unlock(&ctx->lock);

		ret = dns_server_close(ctx, i);

		k_mutex_lock(&ctx->lock, K_FOREVER);

		if (ret < 0) {
			st = ret;
		}
	}

	k_mutex_unlock(&ctx->lock);

	return st;
}

int dns_resolve_remove(struct dns_resolve_context *ctx, int if_index)
{
	return dns_resolve_remove_and_check_source(ctx, if_index, false,
						   DNS_SOURCE_UNKNOWN);
}

int dns_resolve_remove_source(struct dns_resolve_context *ctx, int if_index,
			      enum dns_server_source source)
{
	return dns_resolve_remove_and_check_source(ctx, if_index, true, source);
}

int dns_resolve_remove_server_addresses(struct dns_resolve_context *ctx,
					const struct net_sockaddr *servers_sa[],
					int interfaces[])
{
	int ret = -ENOENT;
	int i = 0;
	int server_idx = -1;

	if (ctx == NULL || servers_sa == NULL) {
		return -ENOENT;
	}

	k_mutex_lock(&ctx->lock, K_FOREVER);

	do {
		server_idx = idx_of_server_addr(ctx, servers_sa[i],
						interfaces == NULL ? 0 : interfaces[i]);
		if (server_idx != -1) {
			ctx->servers[server_idx].if_index = 0;

			k_mutex_unlock(&ctx->lock);
			ret = dns_server_close(ctx, server_idx);
			k_mutex_lock(&ctx->lock, K_FOREVER);
		}
		i++;
	} while (servers_sa[i] != NULL);

	k_mutex_unlock(&ctx->lock);

	return ret;
}

struct dns_resolve_context *dns_resolve_get_default(void)
{
	return &dns_default_ctx;
}

int dns_resolve_init_default(struct dns_resolve_context *ctx)
{
	int ret = 0;

#if defined(CONFIG_DNS_SERVER_IP_ADDRESSES)
	static const char *dns_servers[SERVER_COUNT + 1];
	int count = DNS_SERVER_COUNT;

	if (count > 5) {
		count = 5;
	}

	switch (count) {
#if DNS_SERVER_COUNT > 4
	case 5:
		dns_servers[4] = CONFIG_DNS_SERVER5;
		__fallthrough;
#endif
#if DNS_SERVER_COUNT > 3
	case 4:
		dns_servers[3] = CONFIG_DNS_SERVER4;
		__fallthrough;
#endif
#if DNS_SERVER_COUNT > 2
	case 3:
		dns_servers[2] = CONFIG_DNS_SERVER3;
		__fallthrough;
#endif
#if DNS_SERVER_COUNT > 1
	case 2:
		dns_servers[1] = CONFIG_DNS_SERVER2;
		__fallthrough;
#endif
#if DNS_SERVER_COUNT > 0
	case 1:
		dns_servers[0] = CONFIG_DNS_SERVER1;
		__fallthrough;
#endif
	case 0:
		break;
	}

#if defined(CONFIG_MDNS_RESOLVER) && (MDNS_SERVER_COUNT > 0) && \
	defined(CONFIG_MDNS_RESOLVER_AUTO_ADD_UNSCOPED)
#if defined(CONFIG_NET_IPV6) && defined(CONFIG_NET_IPV4)
	dns_servers[DNS_SERVER_COUNT + 1] = MDNS_IPV6_ADDR;
	dns_servers[DNS_SERVER_COUNT] = MDNS_IPV4_ADDR;
#else /* CONFIG_NET_IPV6 && CONFIG_NET_IPV4 */
#if defined(CONFIG_NET_IPV6)
	dns_servers[DNS_SERVER_COUNT] = MDNS_IPV6_ADDR;
#endif
#if defined(CONFIG_NET_IPV4)
	dns_servers[DNS_SERVER_COUNT] = MDNS_IPV4_ADDR;
#endif
#endif /* CONFIG_NET_IPV6 && CONFIG_NET_IPV4 */
#endif /* MDNS_RESOLVER && MDNS_SERVER_COUNT > 0 && MDNS_RESOLVER_AUTO_ADD_UNSCOPED */

#if defined(CONFIG_LLMNR_RESOLVER) && (LLMNR_SERVER_COUNT > 0)
#if defined(CONFIG_NET_IPV6) && defined(CONFIG_NET_IPV4)
	dns_servers[DNS_SERVER_COUNT + MDNS_SERVER_COUNT + 1] =
							LLMNR_IPV6_ADDR;
	dns_servers[DNS_SERVER_COUNT + MDNS_SERVER_COUNT] = LLMNR_IPV4_ADDR;
#else /* CONFIG_NET_IPV6 && CONFIG_NET_IPV4 */
#if defined(CONFIG_NET_IPV6)
	dns_servers[DNS_SERVER_COUNT + MDNS_SERVER_COUNT] = LLMNR_IPV6_ADDR;
#endif
#if defined(CONFIG_NET_IPV4)
	dns_servers[DNS_SERVER_COUNT + MDNS_SERVER_COUNT] = LLMNR_IPV4_ADDR;
#endif
#endif /* CONFIG_NET_IPV6 && CONFIG_NET_IPV4 */
#endif /* LLMNR_RESOLVER && LLMNR_SERVER_COUNT > 0 */

	dns_servers[SERVER_COUNT] = NULL;

	ret = dns_resolve_init(ctx, dns_servers, NULL);
	if (ret < 0) {
		NET_WARN("Cannot initialize DNS resolver (%d)", ret);
	}
#else
	/* We must always call init even if there are no servers configured so
	 * that DNS mutex gets initialized properly.
	 */
	(void)dns_resolve_init(dns_resolve_get_default(), NULL, NULL);
#endif
	return ret;
}

#ifdef CONFIG_DNS_RESOLVER_AUTO_INIT
void dns_init_resolver(void)
{
	dns_resolve_init_default(dns_resolve_get_default());
}
#endif /* CONFIG_DNS_RESOLVER_AUTO_INIT */
