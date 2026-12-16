/** @file
 @brief Network packet buffers for IP stack

 Network data is passed between components using net_pkt.
 */

/*
 * Copyright (c) 2016 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(net_pkt, CONFIG_NET_PKT_LOG_LEVEL);

/* This enables allocation debugging but does not print so much output
 * as that can slow things down a lot.
 */
#undef NET_LOG_LEVEL
#if defined(CONFIG_NET_DEBUG_NET_PKT_ALLOC)
#define NET_LOG_LEVEL 5
#else
#define NET_LOG_LEVEL CONFIG_NET_PKT_LOG_LEVEL
#endif

#include <zephyr/kernel.h>
#include <zephyr/toolchain.h>
#include <string.h>
#include <zephyr/types.h>
#include <sys/types.h>

#include <zephyr/sys/util.h>

#include <zephyr/net/net_core.h>
#include <zephyr/net/net_ip.h>
#include <zephyr/net/net_log.h>
#include <zephyr/net_buf.h>
#include <zephyr/net/net_pkt.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/net/udp.h>

#include "net_private.h"
#include "tcp_internal.h"

/* Make sure net_buf data size is large enough that IPv6
 * and possible extensions fit to the network buffer.
 * The check is done using an arbitrarily chosen value 96 by monitoring
 * wireshark traffic to see what the typical header lengths are.
 * It is still recommended to use the default value 128 but allow smaller
 * value if really needed.
 */
#if defined(CONFIG_NET_BUF_FIXED_DATA_SIZE) && defined(CONFIG_NET_NATIVE_IPV6)
BUILD_ASSERT(CONFIG_NET_BUF_DATA_SIZE >= 96);
#endif /* CONFIG_NET_BUF_FIXED_DATA_SIZE */

/* Find max header size of IP protocol (IPv4 or IPv6) */
#if defined(CONFIG_NET_IPV6) || defined(CONFIG_NET_RAW_MODE) || \
    defined(CONFIG_NET_SOCKETS_PACKET) || defined(CONFIG_NET_SOCKETS_OFFLOAD)
#define MAX_IP_PROTO_LEN NET_IPV6H_LEN
#else
#if defined(CONFIG_NET_IPV4)
#define MAX_IP_PROTO_LEN NET_IPV4H_LEN
#else
#if defined(CONFIG_NET_SOCKETS_CAN)
/* TODO: Use CAN MTU here instead of hard coded value. There was
 * weird circular dependency issue so this needs more TLC.
 */
#define MAX_IP_PROTO_LEN 8
#else
#if defined(CONFIG_NET_ETHERNET_BRIDGE) || \
	defined(CONFIG_NET_L2_ETHERNET) || \
	defined(CONFIG_NET_L2_IEEE802154) || \
	defined(CONFIG_NET_L2_CUSTOM_IEEE802154)
#define MAX_IP_PROTO_LEN 0
#else
#error "Some packet protocol (e.g. IPv6, IPv4, ETH, IEEE 802.15.4) needs to be selected."
#endif /* ETHERNET_BRIDGE / L2_ETHERNET / L2_IEEE802154 */
#endif /* SOCKETS_CAN */
#endif /* IPv4 */
#endif /* IPv6 */

/* Find max header size of "next" protocol (TCP, UDP or ICMP) */
#if defined(CONFIG_NET_TCP)
#define MAX_NEXT_PROTO_LEN NET_TCPH_LEN
#else
#if defined(CONFIG_NET_UDP)
#define MAX_NEXT_PROTO_LEN NET_UDPH_LEN
#else
#if defined(CONFIG_NET_SOCKETS_CAN) || !defined(CONFIG_NET_IP)
#define MAX_NEXT_PROTO_LEN 0
#else
/* If no TCP and no UDP, apparently we still want pings to work. */
#define MAX_NEXT_PROTO_LEN NET_ICMPH_LEN
#endif /* SOCKETS_CAN || !NET_IP */
#endif /* UDP */
#endif /* TCP */

/* Make sure that IP + TCP/UDP/ICMP headers fit into one fragment. This
 * makes possible to cast a fragment pointer to protocol header struct.
 */
#if defined(CONFIG_NET_BUF_FIXED_DATA_SIZE)
#if CONFIG_NET_BUF_DATA_SIZE < (MAX_IP_PROTO_LEN + MAX_NEXT_PROTO_LEN)
#if defined(STRING2)
#undef STRING2
#endif
#if defined(STRING)
#undef STRING
#endif
#define STRING2(x) #x
#define STRING(x) STRING2(x)
#pragma message "Data len " STRING(CONFIG_NET_BUF_DATA_SIZE)
#pragma message "Minimum len " STRING(MAX_IP_PROTO_LEN + MAX_NEXT_PROTO_LEN)
#error "Too small net_buf fragment size"
#endif
#endif /* CONFIG_NET_BUF_FIXED_DATA_SIZE */

#if CONFIG_NET_PKT_RX_COUNT <= 0
#error "Minimum value for CONFIG_NET_PKT_RX_COUNT is 1"
#endif

#if CONFIG_NET_PKT_TX_COUNT <= 0
#error "Minimum value for CONFIG_NET_PKT_TX_COUNT is 1"
#endif

#if CONFIG_NET_BUF_RX_COUNT <= 0
#error "Minimum value for CONFIG_NET_BUF_RX_COUNT is 1"
#endif

#if CONFIG_NET_BUF_TX_COUNT <= 0
#error "Minimum value for CONFIG_NET_BUF_TX_COUNT is 1"
#endif

NET_PKT_SLAB_DEFINE(rx_pkts, CONFIG_NET_PKT_RX_COUNT);
NET_PKT_SLAB_DEFINE(tx_pkts, CONFIG_NET_PKT_TX_COUNT);

#if defined(CONFIG_NET_BUF_FIXED_DATA_SIZE)

NET_BUF_POOL_FIXED_DEFINE(rx_bufs, CONFIG_NET_BUF_RX_COUNT, CONFIG_NET_BUF_DATA_SIZE,
			  CONFIG_NET_PKT_BUF_USER_DATA_SIZE, NULL);
NET_BUF_POOL_FIXED_DEFINE(tx_bufs, CONFIG_NET_BUF_TX_COUNT, CONFIG_NET_BUF_DATA_SIZE,
			  CONFIG_NET_PKT_BUF_USER_DATA_SIZE, NULL);

#else /* !CONFIG_NET_BUF_FIXED_DATA_SIZE */

NET_BUF_POOL_VAR_DEFINE(rx_bufs, CONFIG_NET_BUF_RX_COUNT, CONFIG_NET_PKT_BUF_RX_DATA_POOL_SIZE,
			CONFIG_NET_PKT_BUF_USER_DATA_SIZE, NULL);

NET_BUF_POOL_VAR_ALIGN_DEFINE(tx_bufs, CONFIG_NET_BUF_TX_COUNT,
			      CONFIG_NET_PKT_BUF_TX_DATA_POOL_SIZE,
			      CONFIG_NET_PKT_BUF_USER_DATA_SIZE, NULL,
			      CONFIG_NET_PKT_BUF_TX_DATA_ALLOC_ALIGN_LEN);

#endif /* CONFIG_NET_BUF_FIXED_DATA_SIZE */

#if defined(CONFIG_NET_PKT_VIEWS)
static void view_destroy(struct net_buf *view);

/* A view keeps the buffer it points into in its user data, after the part
 * that other users of the user data of packet buffers may use.
 */
#define VIEW_PARENT_OFFSET ROUND_UP(CONFIG_NET_PKT_BUF_USER_DATA_SIZE, sizeof(void *))

NET_BUF_POOL_FIXED_DEFINE(view_bufs, CONFIG_NET_BUF_VIEW_COUNT, 0,
			  VIEW_PARENT_OFFSET + sizeof(struct net_buf *), view_destroy);

static inline struct net_buf **view_parent(struct net_buf *view)
{
	return (struct net_buf **)((uint8_t *)net_buf_user_data(view) + VIEW_PARENT_OFFSET);
}
#endif /* CONFIG_NET_PKT_VIEWS */

#if defined(CONFIG_NET_SOCKETS_ZEROCOPY)
static void zc_destroy(struct net_buf *buf);

/* A zero-copy buffer points into the data of the application and keeps the
 * send it belongs to after the user data of packet buffers, as a view does.
 */
#define ZC_OWNER_OFFSET ROUND_UP(CONFIG_NET_PKT_BUF_USER_DATA_SIZE, sizeof(void *))

NET_BUF_POOL_FIXED_DEFINE(zc_bufs, CONFIG_NET_SOCKETS_ZEROCOPY_BUF_COUNT, 0,
			  ZC_OWNER_OFFSET + sizeof(struct net_zc_send *), zc_destroy);

static inline struct net_zc_send **zc_owner(struct net_buf *buf)
{
	return (struct net_zc_send **)((uint8_t *)net_buf_user_data(buf) + ZC_OWNER_OFFSET);
}
#endif /* CONFIG_NET_SOCKETS_ZEROCOPY */

/* Allocation tracking is only available if separately enabled */
#if defined(CONFIG_NET_DEBUG_NET_PKT_ALLOC)
struct net_pkt_alloc {
	union {
		struct net_pkt *pkt;
		struct net_buf *buf;
		void *alloc_data;
	};
	const char *func_alloc;
	const char *func_free;
	uint16_t line_alloc;
	uint16_t line_free;
	uint8_t in_use;
	bool is_pkt;
};

#if defined(CONFIG_NET_PKT_VIEWS)
#define NET_PKT_VIEW_ALLOCS CONFIG_NET_BUF_VIEW_COUNT
#else
#define NET_PKT_VIEW_ALLOCS 0
#endif

#define MAX_NET_PKT_ALLOCS (CONFIG_NET_PKT_RX_COUNT + \
			    CONFIG_NET_PKT_TX_COUNT + \
			    CONFIG_NET_BUF_RX_COUNT + \
			    CONFIG_NET_BUF_TX_COUNT + \
			    NET_PKT_VIEW_ALLOCS + \
			    CONFIG_NET_DEBUG_NET_PKT_EXTERNALS)

static struct net_pkt_alloc net_pkt_allocs[MAX_NET_PKT_ALLOCS];

static void net_pkt_alloc_add(void *alloc_data, bool is_pkt,
			      const char *func, int line)
{
	int slot = -1;
	int i;

	/* Reuse the free record of this address if there is one, so that
	 * net_pkt_alloc_find() never sees a stale free of it.
	 */
	for (i = 0; i < MAX_NET_PKT_ALLOCS; i++) {
		if (net_pkt_allocs[i].in_use) {
			continue;
		}

		if (net_pkt_allocs[i].alloc_data == alloc_data) {
			slot = i;
			break;
		}

		if (slot < 0) {
			slot = i;
		}
	}

	if (slot < 0) {
		return;
	}

	net_pkt_allocs[slot].in_use = true;
	net_pkt_allocs[slot].is_pkt = is_pkt;
	net_pkt_allocs[slot].alloc_data = alloc_data;
	net_pkt_allocs[slot].func_alloc = func;
	net_pkt_allocs[slot].line_alloc = line;
	net_pkt_allocs[slot].func_free = NULL;
	net_pkt_allocs[slot].line_free = 0;
}

static void net_pkt_alloc_del(void *alloc_data, const char *func, int line)
{
	int i;

	for (i = 0; i < MAX_NET_PKT_ALLOCS; i++) {
		if (net_pkt_allocs[i].in_use &&
		    net_pkt_allocs[i].alloc_data == alloc_data) {
			net_pkt_allocs[i].func_free = func;
			net_pkt_allocs[i].line_free = line;
			net_pkt_allocs[i].in_use = false;

			return;
		}
	}
}

static bool net_pkt_alloc_find(void *alloc_data,
			       const char **func_free,
			       int *line_free)
{
	int i;

	for (i = 0; i < MAX_NET_PKT_ALLOCS; i++) {
		if (!net_pkt_allocs[i].in_use &&
		    net_pkt_allocs[i].alloc_data == alloc_data) {
			*func_free = net_pkt_allocs[i].func_free;
			*line_free = net_pkt_allocs[i].line_free;

			return true;
		}
	}

	return false;
}

void net_pkt_allocs_foreach(net_pkt_allocs_cb_t cb, void *user_data)
{
	int i;

	for (i = 0; i < MAX_NET_PKT_ALLOCS; i++) {
		if (net_pkt_allocs[i].in_use) {
			cb(net_pkt_allocs[i].is_pkt ?
			   net_pkt_allocs[i].pkt : NULL,
			   net_pkt_allocs[i].is_pkt ?
			   NULL : net_pkt_allocs[i].buf,
			   net_pkt_allocs[i].func_alloc,
			   net_pkt_allocs[i].line_alloc,
			   net_pkt_allocs[i].func_free,
			   net_pkt_allocs[i].line_free,
			   net_pkt_allocs[i].in_use,
			   user_data);
		}
	}

	for (i = 0; i < MAX_NET_PKT_ALLOCS; i++) {
		if (!net_pkt_allocs[i].in_use) {
			cb(net_pkt_allocs[i].is_pkt ?
			   net_pkt_allocs[i].pkt : NULL,
			   net_pkt_allocs[i].is_pkt ?
			   NULL : net_pkt_allocs[i].buf,
			   net_pkt_allocs[i].func_alloc,
			   net_pkt_allocs[i].line_alloc,
			   net_pkt_allocs[i].func_free,
			   net_pkt_allocs[i].line_free,
			   net_pkt_allocs[i].in_use,
			   user_data);
		}
	}
}
#else
#define net_pkt_alloc_add(alloc_data, is_pkt, func, line)
#define net_pkt_alloc_del(alloc_data, func, line)
#define net_pkt_alloc_find(alloc_data, func_free, line_free) false
#endif /* CONFIG_NET_DEBUG_NET_PKT_ALLOC */

#if defined(NET_PKT_DEBUG_ENABLED)

#define NET_FRAG_CHECK_IF_NOT_IN_USE(frag, ref)				\
	do {								\
		if (!(ref)) {                                           \
			NET_ERR("**ERROR** frag %p not in use (%s:%s():%d)", \
				frag, __FILE__, __func__, __LINE__);     \
		}                                                       \
	} while (false)

const char *net_pkt_slab2str(struct k_mem_slab *slab)
{
	if (slab == &rx_pkts) {
		return "RX";
	} else if (slab == &tx_pkts) {
		return "TX";
	}

	return "EXT";
}

const char *net_pkt_pool2str(struct net_buf_pool *pool)
{
	if (pool == &rx_bufs) {
		return "RDATA";
	} else if (pool == &tx_bufs) {
		return "TDATA";
	}

#if defined(CONFIG_NET_PKT_VIEWS)
	if (pool == &view_bufs) {
		return "VIEW";
	}
#endif

#if defined(CONFIG_NET_SOCKETS_ZEROCOPY)
	if (pool == &zc_bufs) {
		return "ZCOPY";
	}
#endif

	return "EDATA";
}

static inline int16_t get_frees(struct net_buf_pool *pool)
{
#if defined(CONFIG_NET_BUF_POOL_USAGE)
	return atomic_get(&pool->avail_count);
#else
	return 0;
#endif
}

void net_pkt_print_frags(struct net_pkt *pkt)
{
	struct net_buf *frag;
	size_t total = 0;
	size_t occupied = 0;
	int count = 0;

	if (!pkt) {
		NET_INFO("pkt %p", pkt);
		return;
	}

	NET_INFO("pkt %p frags %p", pkt, pkt->frags);

	NET_ASSERT(pkt->frags);

	frag = pkt->frags;
	while (frag) {
		total += frag->len;
		occupied += frag->size;

		NET_INFO("[%d] frag %p len %d tailroom %zu size %d pool %p",
			 count, frag, frag->len, net_buf_tailroom(frag),
			 frag->size, net_buf_pool_get(frag->pool_id));

		count++;

		frag = frag->frags;
	}

	NET_INFO("Total data size %zu, occupied %zu bytes, utilization %zu%%",
		 total, occupied, occupied ? (total * 100) / occupied : 0);
}
#endif

#if CONFIG_NET_PKT_LOG_LEVEL >= LOG_LEVEL_DBG
static inline const char *get_name(struct net_buf_pool *pool)
{
#if defined(CONFIG_NET_BUF_POOL_USAGE)
	return pool->name;
#else
	return "?";
#endif
}

static inline int16_t get_size(struct net_buf_pool *pool)
{
#if defined(CONFIG_NET_BUF_POOL_USAGE)
	return pool->pool_size;
#else
	return 0;
#endif
}

static inline const char *slab2str(struct k_mem_slab *slab)
{
	return net_pkt_slab2str(slab);
}

static inline const char *pool2str(struct net_buf_pool *pool)
{
	return net_pkt_pool2str(pool);
}
#endif /* CONFIG_NET_PKT_LOG_LEVEL >= LOG_LEVEL_DBG */

#if NET_LOG_LEVEL >= LOG_LEVEL_DBG
struct net_buf *net_pkt_get_reserve_data_debug(struct net_buf_pool *pool,
					       size_t min_len,
					       k_timeout_t timeout,
					       const char *caller,
					       int line)
#else /* NET_LOG_LEVEL >= LOG_LEVEL_DBG */
struct net_buf *net_pkt_get_reserve_data(struct net_buf_pool *pool,
					 size_t min_len, k_timeout_t timeout)
#endif /* NET_LOG_LEVEL >= LOG_LEVEL_DBG */
{
	struct net_buf *frag;

	if (k_is_in_isr()) {
		timeout = K_NO_WAIT;
	}

#if defined(CONFIG_NET_BUF_FIXED_DATA_SIZE)
	if (min_len > CONFIG_NET_BUF_DATA_SIZE) {
		NET_ERR("Requested too large fragment. Increase CONFIG_NET_BUF_DATA_SIZE.");
		return NULL;
	}

	frag = net_buf_alloc(pool, timeout);
#else
	frag = net_buf_alloc_len(pool, min_len, timeout);
#endif /* CONFIG_NET_BUF_FIXED_DATA_SIZE */

	if (!frag) {
		return NULL;
	}

#if NET_LOG_LEVEL >= LOG_LEVEL_DBG
	NET_FRAG_CHECK_IF_NOT_IN_USE(frag, frag->ref + 1U);
#endif

	net_pkt_alloc_add(frag, false, caller, line);

#if CONFIG_NET_PKT_LOG_LEVEL >= LOG_LEVEL_DBG
	NET_DBG("%s (%s) [%d] frag %p ref %u (%s():%d)",
		pool2str(pool), get_name(pool), get_frees(pool),
		frag, frag->ref, caller, line);
#endif

	return frag;
}

/* Get a fragment, try to figure out the pool from where to get
 * the data.
 */
#if NET_LOG_LEVEL >= LOG_LEVEL_DBG
struct net_buf *net_pkt_get_frag_debug(struct net_pkt *pkt, size_t min_len,
				       k_timeout_t timeout,
				       const char *caller, int line)
#else
struct net_buf *net_pkt_get_frag(struct net_pkt *pkt, size_t min_len,
				 k_timeout_t timeout)
#endif
{
#if defined(CONFIG_NET_CONTEXT_NET_PKT_POOL)
	struct net_context *context;

	context = net_pkt_context(pkt);
	if (context && context->data_pool) {
#if NET_LOG_LEVEL >= LOG_LEVEL_DBG
		return net_pkt_get_reserve_data_debug(context->data_pool(),
						      min_len, timeout,
						      caller, line);
#else
		return net_pkt_get_reserve_data(context->data_pool(), min_len,
						timeout);
#endif /* NET_LOG_LEVEL >= LOG_LEVEL_DBG */
	}
#endif /* CONFIG_NET_CONTEXT_NET_PKT_POOL */

	if (pkt->slab == &rx_pkts) {
#if NET_LOG_LEVEL >= LOG_LEVEL_DBG
		return net_pkt_get_reserve_rx_data_debug(min_len, timeout,
							 caller, line);
#else
		return net_pkt_get_reserve_rx_data(min_len, timeout);
#endif
	}

#if NET_LOG_LEVEL >= LOG_LEVEL_DBG
	return net_pkt_get_reserve_tx_data_debug(min_len, timeout, caller, line);
#else
	return net_pkt_get_reserve_tx_data(min_len, timeout);
#endif
}

#if NET_LOG_LEVEL >= LOG_LEVEL_DBG
struct net_buf *net_pkt_get_reserve_rx_data_debug(size_t min_len, k_timeout_t timeout,
						  const char *caller, int line)
{
	return net_pkt_get_reserve_data_debug(&rx_bufs, min_len, timeout, caller, line);
}

struct net_buf *net_pkt_get_reserve_tx_data_debug(size_t min_len, k_timeout_t timeout,
						  const char *caller, int line)
{
	return net_pkt_get_reserve_data_debug(&tx_bufs, min_len, timeout, caller, line);
}

#else /* NET_LOG_LEVEL >= LOG_LEVEL_DBG */

struct net_buf *net_pkt_get_reserve_rx_data(size_t min_len, k_timeout_t timeout)
{
	return net_pkt_get_reserve_data(&rx_bufs, min_len, timeout);
}

struct net_buf *net_pkt_get_reserve_tx_data(size_t min_len, k_timeout_t timeout)
{
	return net_pkt_get_reserve_data(&tx_bufs, min_len, timeout);
}

#endif /* NET_LOG_LEVEL >= LOG_LEVEL_DBG */


#if defined(CONFIG_NET_CONTEXT_NET_PKT_POOL)
static inline struct k_mem_slab *get_tx_slab(struct net_context *context)
{
	if (context->tx_slab) {
		return context->tx_slab();
	}

	return NULL;
}

static inline struct net_buf_pool *get_data_pool(struct net_context *context)
{
	if (context->data_pool) {
		return context->data_pool();
	}

	return NULL;
}
#else
#define get_tx_slab(...) NULL
#define get_data_pool(...) NULL
#endif /* CONFIG_NET_CONTEXT_NET_PKT_POOL */

#if NET_LOG_LEVEL >= LOG_LEVEL_DBG
void net_pkt_unref_debug(struct net_pkt *pkt, const char *caller, int line)
{
	struct net_buf *frag;

#else
void net_pkt_unref(struct net_pkt *pkt)
{
#endif /* NET_LOG_LEVEL >= LOG_LEVEL_DBG */
	atomic_val_t ref;

	if (!pkt) {
		return;
	}

	do {
		ref = atomic_get(&pkt->atomic_ref);
		if (!ref) {
#if NET_LOG_LEVEL >= LOG_LEVEL_DBG
			const char *func_freed;
			int line_freed;

			if (net_pkt_alloc_find(pkt, &func_freed, &line_freed)) {
				NET_ERR("*** ERROR *** pkt %p is freed already "
					"by %s():%d (%s():%d)",
					pkt, func_freed, line_freed, caller,
					line);
			} else {
				NET_ERR("*** ERROR *** pkt %p is freed already "
					"(%s():%d)", pkt, caller, line);
			}
#endif
			return;
		}
	} while (!atomic_cas(&pkt->atomic_ref, ref, ref - 1));

#if NET_LOG_LEVEL >= LOG_LEVEL_DBG
#if CONFIG_NET_PKT_LOG_LEVEL >= LOG_LEVEL_DBG
	NET_DBG("%s [%d] pkt %p ref %ld frags %p (%s():%d)",
		slab2str(pkt->slab), k_mem_slab_num_free_get(pkt->slab),
		pkt, ref - 1, pkt->frags, caller, line);
#endif
	if (ref > 1) {
		goto done;
	}

	frag = pkt->frags;
	while (frag) {
#if CONFIG_NET_PKT_LOG_LEVEL >= LOG_LEVEL_DBG
		NET_DBG("%s (%s) [%d] frag %p ref %u frags %p (%s():%d)",
			pool2str(net_buf_pool_get(frag->pool_id)),
			get_name(net_buf_pool_get(frag->pool_id)),
			get_frees(net_buf_pool_get(frag->pool_id)), frag,
			frag->ref - 1U, frag->frags, caller, line);
#endif

		if (!frag->ref) {
			const char *func_freed;
			int line_freed;

			if (net_pkt_alloc_find(frag,
					       &func_freed, &line_freed)) {
				NET_ERR("*** ERROR *** frag %p is freed "
					"already by %s():%d (%s():%d)",
					frag, func_freed, line_freed,
					caller, line);
			} else {
				NET_ERR("*** ERROR *** frag %p is freed "
					"already (%s():%d)",
					frag, caller, line);
			}
		}

		net_pkt_alloc_del(frag, caller, line);

		frag = frag->frags;
	}

	net_pkt_alloc_del(pkt, caller, line);
done:
#endif /* NET_LOG_LEVEL >= LOG_LEVEL_DBG */

	if (ref > 1) {
		return;
	}

	if (pkt->frags) {
		net_pkt_frag_unref(pkt->frags);
	}

	if (IS_ENABLED(CONFIG_NET_DEBUG_NET_PKT_NON_FRAGILE_ACCESS)) {
		pkt->buffer = NULL;
		net_pkt_cursor_init(pkt);
	}

	k_mem_slab_free(pkt->slab, (void *)pkt);
}

#if NET_LOG_LEVEL >= LOG_LEVEL_DBG
struct net_pkt *net_pkt_ref_debug(struct net_pkt *pkt, const char *caller,
				  int line)
#else
struct net_pkt *net_pkt_ref(struct net_pkt *pkt)
#endif /* NET_LOG_LEVEL >= LOG_LEVEL_DBG */
{
	atomic_val_t ref;

	do {
		ref = pkt ? atomic_get(&pkt->atomic_ref) : 0;
		if (!ref) {
#if NET_LOG_LEVEL >= LOG_LEVEL_DBG
			NET_ERR("*** ERROR *** pkt %p (%s():%d)",
				pkt, caller, line);
#endif
			return NULL;
		}
	} while (!atomic_cas(&pkt->atomic_ref, ref, ref + 1));

#if CONFIG_NET_PKT_LOG_LEVEL >= LOG_LEVEL_DBG
	NET_DBG("%s [%d] pkt %p ref %ld (%s():%d)",
		slab2str(pkt->slab), k_mem_slab_num_free_get(pkt->slab),
		pkt, ref + 1, caller, line);
#endif


	return pkt;
}

#if NET_LOG_LEVEL >= LOG_LEVEL_DBG
struct net_buf *net_pkt_frag_ref_debug(struct net_buf *frag,
				       const char *caller, int line)
#else
struct net_buf *net_pkt_frag_ref(struct net_buf *frag)
#endif /* NET_LOG_LEVEL >= LOG_LEVEL_DBG */
{
	if (!frag) {
#if NET_LOG_LEVEL >= LOG_LEVEL_DBG
		NET_ERR("*** ERROR *** frag %p (%s():%d)", frag, caller, line);
#endif
		return NULL;
	}

#if CONFIG_NET_PKT_LOG_LEVEL >= LOG_LEVEL_DBG
	NET_DBG("%s (%s) [%d] frag %p ref %u (%s():%d)",
		pool2str(net_buf_pool_get(frag->pool_id)),
		get_name(net_buf_pool_get(frag->pool_id)),
		get_frees(net_buf_pool_get(frag->pool_id)),
		frag, frag->ref + 1U, caller, line);
#endif

	return net_buf_ref(frag);
}


#if NET_LOG_LEVEL >= LOG_LEVEL_DBG
void net_pkt_frag_unref_debug(struct net_buf *frag,
			      const char *caller, int line)
#else
void net_pkt_frag_unref(struct net_buf *frag)
#endif /* NET_LOG_LEVEL >= LOG_LEVEL_DBG */
{
	if (!frag) {
#if NET_LOG_LEVEL >= LOG_LEVEL_DBG
		NET_ERR("*** ERROR *** frag %p (%s():%d)", frag, caller, line);
#endif
		return;
	}

	/*
	 * Walk the frag chain like net_buf_unref() does, but slot the
	 * net_pkt_alloc_del() tracker call in atomically with the
	 * "I'm the last reference" decision.
	 *
	 * The previous pattern --
	 *
	 *	if (frag->ref == 1U) net_pkt_alloc_del(...);
	 *	net_buf_unref(frag);
	 *
	 * -- was racy under SMP: two threads could both observe ref==1
	 * (and both call alloc_del) or neither does (alloc_del skipped
	 * even though one of them is going to free the buf). Doing the
	 * atomic dec here makes "am I the last reference?" authoritative,
	 * and the count before the decrement is what the log reports.
	 *
	 * Snapshot the chain link and the pool *before* the atomic dec:
	 * once our reference is dropped, another holder may free the
	 * frag at any moment, so frag->frags and frag->pool_id can no
	 * longer be safely read. The pool itself is a static struct
	 * that remains valid in either case.
	 */
	while (frag) {
		struct net_buf *next = frag->frags;
		struct net_buf_pool *pool = net_buf_pool_get(frag->pool_id);
		atomic_val_t old_word;
		uint8_t old_ref;

		/* A zero count must not be decremented, not even by an unref
		 * racing with the last one: the borrow would go into the other
		 * bytes of ref_word of a buffer that has already been freed.
		 * A saturated count stays as it is, see net_buf_ref().
		 */
		do {
			old_word = atomic_get(&frag->ref_word);
			old_ref = (uint8_t)old_word;
			if ((old_ref == 0U) || (old_ref == UINT8_MAX)) {
				break;
			}
		} while (!atomic_cas(&frag->ref_word, old_word, old_word - 1));

#if CONFIG_NET_PKT_LOG_LEVEL >= LOG_LEVEL_DBG
		NET_DBG("%s (%s) [%d] frag %p ref %u (%s():%d)",
			pool2str(pool), get_name(pool), get_frees(pool),
			frag, old_ref - 1U, caller, line);
#endif

		__ASSERT(old_ref != 0, "frag %p double free", frag);
		if (old_ref != 1) {
			/*
			 * Not the last reference (or a double free). Some
			 * other holder still owns the rest of the frag
			 * chain; we must not touch the buffer further.
			 */
			return;
		}

		/*
		 * Last reference: record the unref site, then finalize
		 * destruction (mirrors net_buf_unref()'s last-ref block).
		 */
		net_pkt_alloc_del(frag, caller, line);

		frag->data = NULL;
		frag->frags = NULL;

#if defined(CONFIG_NET_BUF_POOL_USAGE)
		__maybe_unused atomic_val_t old_avail =
			atomic_inc(&pool->avail_count);

		__ASSERT_NO_MSG(old_avail + 1 <= pool->buf_count);
#endif
		if (pool->destroy) {
			pool->destroy(frag);
		} else {
			net_buf_destroy(frag);
		}

		frag = next;
	}
}

#if NET_LOG_LEVEL >= LOG_LEVEL_DBG
struct net_buf *net_pkt_frag_del_debug(struct net_pkt *pkt,
				       struct net_buf *parent,
				       struct net_buf *frag,
				       const char *caller, int line)
#else
struct net_buf *net_pkt_frag_del(struct net_pkt *pkt,
				 struct net_buf *parent,
				 struct net_buf *frag)
#endif
{
	struct net_buf *next;

#if CONFIG_NET_PKT_LOG_LEVEL >= LOG_LEVEL_DBG
	NET_DBG("pkt %p parent %p frag %p ref %u (%s:%d)",
		pkt, parent, frag, frag->ref, caller, line);
#endif

	/*
	 * Unlink frag from its chain ourselves, then route the unref
	 * through net_pkt_frag_unref() so the alloc_del tracker call
	 * is performed atomically with the "I'm the last reference"
	 * decision (see the comment in net_pkt_frag_unref()).
	 */
	if (parent) {
		__ASSERT_NO_MSG(parent->frags == frag);
		parent->frags = frag->frags;
	} else if (pkt->frags == frag) {
		pkt->frags = frag->frags;
	}

	next = frag->frags;
	frag->frags = NULL;

#if NET_LOG_LEVEL >= LOG_LEVEL_DBG
	net_pkt_frag_unref_debug(frag, caller, line);
#else
	net_pkt_frag_unref(frag);
#endif

	return next;
}

#if NET_LOG_LEVEL >= LOG_LEVEL_DBG
void net_pkt_frag_add_debug(struct net_pkt *pkt, struct net_buf *frag,
			    const char *caller, int line)
#else
void net_pkt_frag_add(struct net_pkt *pkt, struct net_buf *frag)
#endif
{
#if CONFIG_NET_PKT_LOG_LEVEL >= LOG_LEVEL_DBG
	NET_DBG("pkt %p frag %p (%s:%d)", pkt, frag, caller, line);
#endif

	/* We do not use net_buf_frag_add() as this one will refcount
	 * the frag once more if !pkt->frags
	 */
	if (!pkt->frags) {
		pkt->frags = frag;
		return;
	}

	net_buf_frag_insert(net_buf_frag_last(pkt->frags), frag);
}

#if NET_LOG_LEVEL >= LOG_LEVEL_DBG
void net_pkt_frag_insert_debug(struct net_pkt *pkt, struct net_buf *frag,
			       const char *caller, int line)
#else
void net_pkt_frag_insert(struct net_pkt *pkt, struct net_buf *frag)
#endif
{
#if CONFIG_NET_PKT_LOG_LEVEL >= LOG_LEVEL_DBG
	NET_DBG("pkt %p frag %p (%s:%d)", pkt, frag, caller, line);
#endif

	net_buf_frag_last(frag)->frags = pkt->frags;
	pkt->frags = frag;
}

void net_pkt_compact(struct net_pkt *pkt)
{
	struct net_buf *frag, *prev;

	NET_DBG("Compacting data in pkt %p", pkt);

	frag = pkt->frags;
	prev = NULL;

	while (frag) {
		if (frag->frags) {
			/* Copy amount of data from next fragment to this
			 * fragment.
			 */
			size_t copy_len;

			copy_len = frag->frags->len;
			if (copy_len > net_buf_tailroom(frag)) {
				copy_len = net_buf_tailroom(frag);
			}

			memcpy(net_buf_tail(frag), frag->frags->data, copy_len);
			net_buf_add(frag, copy_len);

			memmove(frag->frags->data,
				frag->frags->data + copy_len,
				frag->frags->len - copy_len);

			frag->frags->len -= copy_len;

			/* Is there any more space in this fragment */
			if (net_buf_tailroom(frag)) {
				/* There is. This also means that the next
				 * fragment is empty as otherwise we could
				 * not have copied all data. Remove next
				 * fragment as there is no data in it any more.
				 */
				net_pkt_frag_del(pkt, frag, frag->frags);

				/* Then check next fragment */
				continue;
			}
		} else {
			if (!frag->len) {
				/* Remove the last fragment because there is no
				 * data in it.
				 */
				net_pkt_frag_del(pkt, prev, frag);

				break;
			}
		}

		prev = frag;
		frag = frag->frags;
	}
}

void net_pkt_get_info(struct k_mem_slab **rx,
		      struct k_mem_slab **tx,
		      struct net_buf_pool **rx_data,
		      struct net_buf_pool **tx_data)
{
	if (rx) {
		*rx = &rx_pkts;
	}

	if (tx) {
		*tx = &tx_pkts;
	}

	if (rx_data) {
		*rx_data = &rx_bufs;
	}

	if (tx_data) {
		*tx_data = &tx_bufs;
	}
}

#if defined(CONFIG_NET_DEBUG_NET_PKT_ALLOC)
void net_pkt_print(void)
{
	NET_DBG("TX %u RX %u RDATA %d TDATA %d",
		k_mem_slab_num_free_get(&tx_pkts),
		k_mem_slab_num_free_get(&rx_pkts),
		get_frees(&rx_bufs), get_frees(&tx_bufs));
}
#endif /* CONFIG_NET_DEBUG_NET_PKT_ALLOC */

/* New allocator and API starts here */

#if defined(CONFIG_NET_PKT_ALLOC_STATS)
static struct net_pkt_alloc_stats_slab *find_alloc_stats(struct k_mem_slab *slab)
{
	STRUCT_SECTION_FOREACH(net_pkt_alloc_stats_slab, tmp) {
		if (tmp->slab == slab) {
			return tmp;
		}
	}

	NET_ASSERT("slab not found");

	/* This will force a crash which is intended in this case as the
	 * slab should always have a valid value.
	 */
	return NULL;
}

#define NET_PKT_ALLOC_STATS_UPDATE(pkt, alloc_size, start) ({		\
	if (pkt->alloc_stats == NULL) {					\
		pkt->alloc_stats = find_alloc_stats(pkt->slab);		\
	}								\
	pkt->alloc_stats->ok.count++;					\
	if (pkt->alloc_stats->ok.count == 0) {				\
		pkt->alloc_stats->ok.alloc_sum = 0ULL;			\
		pkt->alloc_stats->ok.time_sum = 0ULL;			\
	} else {							\
		pkt->alloc_stats->ok.alloc_sum += (uint64_t)alloc_size;	\
		pkt->alloc_stats->ok.time_sum += (uint64_t)(k_cycle_get_32() - start); \
	}								\
									\
	pkt->alloc_stats->ok.count;					\
})

#define NET_PKT_ALLOC_STATS_FAIL(pkt, alloc_size, start) ({		\
	if (pkt->alloc_stats == NULL) {					\
		pkt->alloc_stats = find_alloc_stats(pkt->slab);		\
	}								\
	pkt->alloc_stats->fail.count++;					\
	if (pkt->alloc_stats->fail.count == 0) {			\
		pkt->alloc_stats->fail.alloc_sum = 0ULL;		\
		pkt->alloc_stats->fail.time_sum = 0ULL;			\
	} else {							\
		pkt->alloc_stats->fail.alloc_sum += (uint64_t)alloc_size;\
		pkt->alloc_stats->fail.time_sum += (uint64_t)(k_cycle_get_32() - start); \
	}								\
									\
	pkt->alloc_stats->fail.count;					\
})
#else
#define NET_PKT_ALLOC_STATS_UPDATE(pkt, alloc_size, start) ({ 0; })
#define NET_PKT_ALLOC_STATS_FAIL(pkt, alloc_size, start) ({ 0; })
#endif /* CONFIG_NET_PKT_ALLOC_STATS */

#if defined(CONFIG_NET_BUF_FIXED_DATA_SIZE)

#if NET_LOG_LEVEL >= LOG_LEVEL_DBG
static struct net_buf *pkt_alloc_buffer(struct net_pkt *pkt,
					struct net_buf_pool *pool,
					size_t size, size_t headroom,
					k_timeout_t timeout,
					const char *caller, int line)
#else
static struct net_buf *pkt_alloc_buffer(struct net_pkt *pkt,
					struct net_buf_pool *pool,
					size_t size, size_t headroom,
					k_timeout_t timeout)
#endif
{
#if defined(CONFIG_NET_PKT_ALLOC_STATS)
	uint32_t start_time = k_cycle_get_32();
	size_t total_size = size;
#else
	ARG_UNUSED(pkt);
#endif

	k_timepoint_t end;
	bool end_set = false;
	struct net_buf *first = NULL;
	struct net_buf *current = NULL;

	do {
		struct net_buf *new;

		/* An allocation that does not block cannot have consumed any
		 * of the caller's timeout, so the deadline is only taken the
		 * first time the pool is empty and we actually have to wait.
		 * That keeps the clock out of the common path: with K_NO_WAIT
		 * the deadline handling in net_buf_alloc_len() short circuits
		 * too, so nothing below here reads it either.
		 */
		new = net_buf_alloc_fixed(pool, K_NO_WAIT);
		if (new == NULL) {
			if (K_TIMEOUT_EQ(timeout, K_NO_WAIT)) {
				goto error;
			}

			if (!end_set) {
				end = sys_timepoint_calc(timeout);
				end_set = true;
			}

			new = net_buf_alloc_fixed(pool,
						  sys_timepoint_timeout(end));
			if (new == NULL) {
				goto error;
			}
		}

		if (!first && !current) {
			first = new;
		} else {
			current->frags = new;
		}

		current = new;

		/* If there is headroom reserved, then allocate that to the
		 * first buf.
		 */
		if (current == first && headroom > 0) {
			if (current->size > (headroom + size)) {
				current->size = size + headroom;

				size = 0U;
			} else {
				size -= current->size - headroom;
			}
		} else {
			if (current->size > size) {
				current->size = size;
			}

			size -= current->size;
		}

#if NET_LOG_LEVEL >= LOG_LEVEL_DBG
		NET_FRAG_CHECK_IF_NOT_IN_USE(new, new->ref + 1);
#endif

		net_pkt_alloc_add(new, false, caller, line);

#if CONFIG_NET_PKT_LOG_LEVEL >= LOG_LEVEL_DBG
		NET_DBG("%s (%s) [%d] frag %p ref %u (%s():%d)",
			pool2str(pool), get_name(pool), get_frees(pool),
			new, new->ref, caller, line);
#endif
	} while (size);

#if defined(CONFIG_NET_PKT_ALLOC_STATS)
	if (NET_PKT_ALLOC_STATS_UPDATE(pkt, total_size, start_time) == 0) {
		NET_DBG("pkt %p %s stats rollover", pkt, "ok");
	}
#endif

	return first;
error:
	if (first) {
		net_pkt_frag_unref(first);
	}

#if defined(CONFIG_NET_PKT_ALLOC_STATS)
	if (NET_PKT_ALLOC_STATS_FAIL(pkt, total_size, start_time) == 0) {
		NET_DBG("pkt %p %s stats rollover", pkt, "fail");
	}
#endif

	return NULL;
}

#else /* !CONFIG_NET_BUF_FIXED_DATA_SIZE */

#if NET_LOG_LEVEL >= LOG_LEVEL_DBG
static struct net_buf *pkt_alloc_buffer(struct net_pkt *pkt,
					struct net_buf_pool *pool,
					size_t size, size_t headroom,
					k_timeout_t timeout,
					const char *caller, int line)
#else
static struct net_buf *pkt_alloc_buffer(struct net_pkt *pkt,
					struct net_buf_pool *pool,
					size_t size, size_t headroom,
					k_timeout_t timeout)
#endif
{
	struct net_buf *buf;

#if defined(CONFIG_NET_PKT_ALLOC_STATS)
	uint32_t start_time = k_cycle_get_32();
	size_t total_size = size + headroom;
#else
	ARG_UNUSED(pkt);
#endif

	buf = net_buf_alloc_len(pool, size + headroom, timeout);

	if (buf) {
#if NET_LOG_LEVEL >= LOG_LEVEL_DBG
		NET_FRAG_CHECK_IF_NOT_IN_USE(buf, buf->ref + 1);
#endif

		net_pkt_alloc_add(buf, false, caller, line);

#if CONFIG_NET_PKT_LOG_LEVEL >= LOG_LEVEL_DBG
		NET_DBG("%s (%s) [%d] frag %p ref %u (%s():%d)",
			pool2str(pool), get_name(pool), get_frees(pool),
			buf, buf->ref, caller, line);
#endif
	}

#if defined(CONFIG_NET_PKT_ALLOC_STATS)
	if (buf) {
		if (NET_PKT_ALLOC_STATS_UPDATE(pkt, total_size, start_time) == 0) {
			NET_DBG("pkt %p %s stats rollover", pkt, "ok");
		}
	} else {
		if (NET_PKT_ALLOC_STATS_FAIL(pkt, total_size, start_time) == 0) {
			NET_DBG("pkt %p %s stats rollover", pkt, "fail");
		}
	}
#endif /* CONFIG_NET_PKT_ALLOC_STATS */

	return buf;
}

#endif /* CONFIG_NET_BUF_FIXED_DATA_SIZE */

static size_t pkt_buffer_length(struct net_pkt *pkt,
				size_t size,
				enum net_ip_protocol proto,
				size_t existing)
{
	net_sa_family_t family = net_pkt_family(pkt);
	size_t max_len;

	if (net_pkt_iface(pkt)) {
		max_len = net_if_get_mtu(net_pkt_iface(pkt));
	} else {
		max_len = 0;
	}

	/* Family vs iface MTU */
	if (IS_ENABLED(CONFIG_NET_IPV6) && family == NET_AF_INET6) {
		if (IS_ENABLED(CONFIG_NET_IPV6_FRAGMENT) && (size > max_len)) {
			/* We support larger packets if IPv6 fragmentation is
			 * enabled.
			 */
			max_len = size;
		}

		max_len = MAX(max_len, NET_IPV6_MTU);
	} else if (IS_ENABLED(CONFIG_NET_IPV4) && family == NET_AF_INET) {
		if (IS_ENABLED(CONFIG_NET_IPV4_FRAGMENT) && (size > max_len)) {
			/* We support larger packets if IPv4 fragmentation is enabled */
			max_len = size;
		}

		max_len = MAX(max_len, NET_IPV4_MTU);
	} else { /* family == NET_AF_UNSPEC */
#if defined (CONFIG_NET_L2_ETHERNET)
		if (net_if_l2(net_pkt_iface(pkt)) ==
		    &NET_L2_GET_NAME(ETHERNET)) {
			max_len += NET_ETH_MAX_HDR_SIZE;
		} else
#endif /* CONFIG_NET_L2_ETHERNET */
		{
			/* Other L2 are not checked as the pkt MTU in this case
			 * is based on the IP layer (IPv6 most of the time).
			 */
			max_len = size;
		}
	}

	max_len -= existing;

	return MIN(size, max_len);
}

static size_t pkt_estimate_headers_length(struct net_pkt *pkt,
					  net_sa_family_t family,
					  enum net_ip_protocol proto)
{
	size_t hdr_len = 0;

	if (family == NET_AF_UNSPEC) {
		return  0;
	}

	/* Family header */
	if (IS_ENABLED(CONFIG_NET_IPV6) && family == NET_AF_INET6) {
		hdr_len += NET_IPV6H_LEN;
	} else if (IS_ENABLED(CONFIG_NET_IPV4) && family == NET_AF_INET) {
		hdr_len += NET_IPV4H_LEN;
	}

	/* + protocol header */
	if (IS_ENABLED(CONFIG_NET_TCP) && proto == NET_IPPROTO_TCP) {
		hdr_len += NET_TCPH_LEN + NET_TCP_MAX_OPT_SIZE;
	} else if (IS_ENABLED(CONFIG_NET_UDP) && proto == NET_IPPROTO_UDP) {
		hdr_len += NET_UDPH_LEN;
	} else if (proto == NET_IPPROTO_ICMP || proto == NET_IPPROTO_ICMPV6) {
		hdr_len += NET_ICMPH_LEN;
	}

	NET_DBG("HDRs length estimation %zu", hdr_len);

	return hdr_len;
}

static size_t pkt_get_tailroom(struct net_pkt *pkt)
{
	struct net_buf *buf = pkt->buffer;
	size_t tailroom = 0;

	while (buf) {
		tailroom += net_buf_tailroom(buf);
		buf = buf->frags;
	}

	return tailroom;
}

size_t net_pkt_available_buffer(struct net_pkt *pkt)
{
	if (!pkt) {
		return 0;
	}

	return pkt_get_tailroom(pkt);
}

size_t net_pkt_available_payload_buffer(struct net_pkt *pkt,
					enum net_ip_protocol proto)
{
	size_t hdr_len = 0;
	size_t len;

	if (!pkt) {
		return 0;
	}

	hdr_len = pkt_estimate_headers_length(pkt, net_pkt_family(pkt), proto);
	len = net_pkt_get_len(pkt);

	hdr_len = hdr_len <= len ? 0 : hdr_len - len;

	len = net_pkt_available_buffer(pkt) - hdr_len;

	return len;
}

void net_pkt_trim_buffer(struct net_pkt *pkt)
{
	struct net_buf *buf, *prev;

	buf = pkt->buffer;
	prev = buf;

	while (buf) {
		struct net_buf *next = buf->frags;

		if (!buf->len) {
			if (buf == pkt->buffer) {
				pkt->buffer = next;
			} else if (buf == prev->frags) {
				prev->frags = next;
			}

			buf->frags = NULL;
			net_pkt_frag_unref(buf);
		} else {
			prev = buf;
		}

		buf = next;
	}
}

int net_pkt_remove_tail(struct net_pkt *pkt, size_t length)
{
	struct net_buf *buf = pkt->buffer;
	size_t remaining_len = net_pkt_get_len(pkt);

	if (remaining_len < length) {
		return -EINVAL;
	}

	remaining_len -= length;

	while (buf) {
		if (buf->len >= remaining_len) {
			buf->len = remaining_len;

			if (buf->frags) {
				net_pkt_frag_unref(buf->frags);
				buf->frags = NULL;
			}

			break;
		}

		remaining_len -= buf->len;
		buf = buf->frags;
	}

	return 0;
}

#if NET_LOG_LEVEL >= LOG_LEVEL_DBG
int net_pkt_alloc_buffer_with_reserve_debug(struct net_pkt *pkt,
					    size_t size,
					    size_t reserve,
					    enum net_ip_protocol proto,
					    k_timeout_t timeout,
					    const char *caller,
					    int line)
#else
int net_pkt_alloc_buffer_with_reserve(struct net_pkt *pkt,
				      size_t size,
				      size_t reserve,
				      enum net_ip_protocol proto,
				      k_timeout_t timeout)
#endif
{
	struct net_buf_pool *pool = NULL;
	size_t alloc_len = 0;
	size_t hdr_len = 0;
	struct net_buf *buf;

	if (!size && proto == 0 && net_pkt_family(pkt) == NET_AF_UNSPEC) {
		return 0;
	}

	if (k_is_in_isr()) {
		timeout = K_NO_WAIT;
	}

	/* Verifying existing buffer and take into account free space there */
	alloc_len = net_pkt_available_buffer(pkt);
	if (!alloc_len) {
		/* In case of no free space, it will account for header
		 * space estimation
		 */
		hdr_len = pkt_estimate_headers_length(pkt,
						      net_pkt_family(pkt),
						      proto);
	}

	/* Calculate the maximum that can be allocated depending on size */
	alloc_len = pkt_buffer_length(pkt, size + hdr_len, proto, alloc_len);

	NET_DBG("Data allocation maximum size %zu (requested %zu, reserve %zu)",
		alloc_len, size, reserve);

	if (pkt->context) {
		pool = get_data_pool(pkt->context);
	}

	if (!pool) {
		pool = pkt->slab == &tx_pkts ? &tx_bufs : &rx_bufs;
	}

#if NET_LOG_LEVEL >= LOG_LEVEL_DBG
	buf = pkt_alloc_buffer(pkt, pool, alloc_len, reserve,
			       timeout, caller, line);
#else
	buf = pkt_alloc_buffer(pkt, pool, alloc_len, reserve, timeout);
#endif

	if (!buf) {
#if NET_LOG_LEVEL >= LOG_LEVEL_DBG
		NET_ERR_RATELIMIT("Data buffer (%zu) allocation failed (%s:%d)",
			alloc_len + reserve, caller, line);
#else
		NET_ERR_RATELIMIT("Data buffer (%zu) allocation failed.",
			alloc_len + reserve);
#endif
		return -ENOMEM;
	}

	net_pkt_append_buffer(pkt, buf);

	/* Hide the link layer header for now. The space is used when
	 * link layer header needs to be written to the packet by L2 send.
	 */
	if (reserve > 0U) {
		NET_DBG("Reserving %zu bytes for L2 header", reserve);

		net_buf_reserve(pkt->buffer, reserve);

		net_pkt_cursor_init(pkt);
	}

	return 0;
}

static bool is_pkt_tx(struct net_pkt *pkt)
{
#if defined(CONFIG_NET_CONTEXT_NET_PKT_POOL)
	if ((pkt->context != NULL) && (get_tx_slab(pkt->context) != NULL)) {
		return pkt->slab == get_tx_slab(pkt->context);
	}
#endif
	return pkt->slab == &tx_pkts;
}

#if NET_LOG_LEVEL >= LOG_LEVEL_DBG
int net_pkt_alloc_buffer_debug(struct net_pkt *pkt,
			       size_t size,
			       enum net_ip_protocol proto,
			       k_timeout_t timeout,
			       const char *caller,
			       int line)
#else
int net_pkt_alloc_buffer(struct net_pkt *pkt,
			 size_t size,
			 enum net_ip_protocol proto,
			 k_timeout_t timeout)
#endif
{
	struct net_if *iface;
	int ret;

	if (!size && proto == 0 && net_pkt_family(pkt) == NET_AF_UNSPEC) {
		return 0;
	}

	if (k_is_in_isr()) {
		timeout = K_NO_WAIT;
	}

	iface = net_pkt_iface(pkt);

	if (iface != NULL && is_pkt_tx(pkt) && net_if_l2(iface)->alloc != NULL) {
		ret = net_if_l2(iface)->alloc(iface, pkt, size, proto, timeout);
		if (ret != -ENOTSUP) {
			return ret;
		}
	}

#if NET_LOG_LEVEL >= LOG_LEVEL_DBG
	ret = net_pkt_alloc_buffer_with_reserve_debug(pkt,
						      size,
						      0U,
						      proto,
						      timeout,
						      caller,
						      line);
#else
	ret = net_pkt_alloc_buffer_with_reserve(pkt,
						size,
						0U,
						proto,
						timeout);
#endif

	return ret;
}


#if NET_LOG_LEVEL >= LOG_LEVEL_DBG
int net_pkt_alloc_buffer_raw_debug(struct net_pkt *pkt, size_t size,
				   k_timeout_t timeout, const char *caller,
				   int line)
#else
int net_pkt_alloc_buffer_raw(struct net_pkt *pkt, size_t size,
			     k_timeout_t timeout)
#endif
{
	struct net_buf_pool *pool = NULL;
	struct net_buf *buf;

	if (size == 0) {
		return 0;
	}

	if (k_is_in_isr()) {
		timeout = K_NO_WAIT;
	}

	NET_DBG("Data allocation size %zu", size);

	if (pkt->context) {
		pool = get_data_pool(pkt->context);
	}

	if (!pool) {
		pool = pkt->slab == &tx_pkts ? &tx_bufs : &rx_bufs;
	}

#if NET_LOG_LEVEL >= LOG_LEVEL_DBG
	buf = pkt_alloc_buffer(pkt, pool, size, 0U, timeout, caller, line);
#else
	buf = pkt_alloc_buffer(pkt, pool, size, 0U, timeout);
#endif

	if (!buf) {
#if NET_LOG_LEVEL >= LOG_LEVEL_DBG
		NET_ERR_RATELIMIT("Data buffer (%zd) allocation failed (%s:%d)",
			size, caller, line);
#else
		NET_ERR_RATELIMIT("Data buffer (%zd) allocation failed.", size);
#endif
		return -ENOMEM;
	}

	net_pkt_append_buffer(pkt, buf);

#if defined(CONFIG_NET_BUF_FIXED_DATA_SIZE)
	/* net_buf allocators shrink the buffer size to the requested size.
	 * We don't want this behavior here, so restore the real size of the
	 * last fragment.
	 */
	buf = net_buf_frag_last(buf);
	buf->size = CONFIG_NET_BUF_DATA_SIZE;
#endif

	return 0;
}

#if NET_LOG_LEVEL >= LOG_LEVEL_DBG
static struct net_pkt *pkt_alloc(struct k_mem_slab *slab, k_timeout_t timeout,
				 const char *caller, int line)
#else
static struct net_pkt *pkt_alloc(struct k_mem_slab *slab, k_timeout_t timeout)
#endif
{
	struct net_pkt *pkt;
	uint32_t create_time;
	int ret;

	if (k_is_in_isr()) {
		timeout = K_NO_WAIT;
	}

	if (IS_ENABLED(CONFIG_NET_PKT_RXTIME_STATS) ||
	    IS_ENABLED(CONFIG_NET_PKT_TXTIME_STATS) ||
	    IS_ENABLED(CONFIG_TRACING_NET_CORE)) {
		create_time = k_cycle_get_32();
	} else {
		ARG_UNUSED(create_time);
	}

	ret = k_mem_slab_alloc(slab, (void **)&pkt, timeout);
	if (ret) {
		return NULL;
	}

	memset(pkt, 0, sizeof(struct net_pkt));

	pkt->atomic_ref = ATOMIC_INIT(1);
	pkt->slab = slab;

	if (IS_ENABLED(CONFIG_NET_IPV6)) {
		net_pkt_set_ipv6_next_hdr(pkt, 255);
	}

#if defined(CONFIG_NET_TX_DEFAULT_PRIORITY)
#define TX_DEFAULT_PRIORITY CONFIG_NET_TX_DEFAULT_PRIORITY
#else
#define TX_DEFAULT_PRIORITY 0
#endif

#if defined(CONFIG_NET_RX_DEFAULT_PRIORITY)
#define RX_DEFAULT_PRIORITY CONFIG_NET_RX_DEFAULT_PRIORITY
#else
#define RX_DEFAULT_PRIORITY 0
#endif

	if (&tx_pkts == slab) {
		net_pkt_set_priority(pkt, TX_DEFAULT_PRIORITY);
	} else if (&rx_pkts == slab) {
		net_pkt_set_priority(pkt, RX_DEFAULT_PRIORITY);
	}

	if (IS_ENABLED(CONFIG_NET_PKT_RXTIME_STATS) ||
	    IS_ENABLED(CONFIG_NET_PKT_TXTIME_STATS) ||
	    IS_ENABLED(CONFIG_TRACING_NET_CORE)) {
		net_pkt_set_create_time(pkt, create_time);
	}

	net_pkt_set_vlan_tag(pkt, NET_VLAN_TAG_UNSPEC);

	net_pkt_alloc_add(pkt, true, caller, line);

	net_pkt_cursor_init(pkt);

	return pkt;
}

#if NET_LOG_LEVEL >= LOG_LEVEL_DBG
struct net_pkt *net_pkt_alloc_debug(k_timeout_t timeout,
				    const char *caller, int line)
#else
struct net_pkt *net_pkt_alloc(k_timeout_t timeout)
#endif
{
#if NET_LOG_LEVEL >= LOG_LEVEL_DBG
	return pkt_alloc(&tx_pkts, timeout, caller, line);
#else
	return pkt_alloc(&tx_pkts, timeout);
#endif
}

#if NET_LOG_LEVEL >= LOG_LEVEL_DBG
struct net_pkt *net_pkt_alloc_from_slab_debug(struct k_mem_slab *slab,
					      k_timeout_t timeout,
					      const char *caller, int line)
#else
struct net_pkt *net_pkt_alloc_from_slab(struct k_mem_slab *slab,
					k_timeout_t timeout)
#endif
{
	if (!slab) {
		return NULL;
	}

#if NET_LOG_LEVEL >= LOG_LEVEL_DBG
	return pkt_alloc(slab, timeout, caller, line);
#else
	return pkt_alloc(slab, timeout);
#endif
}

#if NET_LOG_LEVEL >= LOG_LEVEL_DBG
struct net_pkt *net_pkt_rx_alloc_debug(k_timeout_t timeout,
				       const char *caller, int line)
#else
struct net_pkt *net_pkt_rx_alloc(k_timeout_t timeout)
#endif
{
#if NET_LOG_LEVEL >= LOG_LEVEL_DBG
	return pkt_alloc(&rx_pkts, timeout, caller, line);
#else
	return pkt_alloc(&rx_pkts, timeout);
#endif
}

#if NET_LOG_LEVEL >= LOG_LEVEL_DBG
static struct net_pkt *pkt_alloc_on_iface(struct k_mem_slab *slab,
					  struct net_if *iface,
					  k_timeout_t timeout,
					  const char *caller, int line)
#else
static struct net_pkt *pkt_alloc_on_iface(struct k_mem_slab *slab,
					  struct net_if *iface,
					  k_timeout_t timeout)

#endif
{
	struct net_pkt *pkt;

#if NET_LOG_LEVEL >= LOG_LEVEL_DBG
	pkt = pkt_alloc(slab, timeout, caller, line);
#else
	pkt = pkt_alloc(slab, timeout);
#endif

	if (pkt) {
		net_pkt_set_iface(pkt, iface);
	}

	return pkt;
}

#if NET_LOG_LEVEL >= LOG_LEVEL_DBG
struct net_pkt *net_pkt_alloc_on_iface_debug(struct net_if *iface,
					     k_timeout_t timeout,
					     const char *caller,
					     int line)
#else
struct net_pkt *net_pkt_alloc_on_iface(struct net_if *iface,
				       k_timeout_t timeout)
#endif
{
#if NET_LOG_LEVEL >= LOG_LEVEL_DBG
	return pkt_alloc_on_iface(&tx_pkts, iface, timeout, caller, line);
#else
	return pkt_alloc_on_iface(&tx_pkts, iface, timeout);
#endif
}

#if NET_LOG_LEVEL >= LOG_LEVEL_DBG
struct net_pkt *net_pkt_rx_alloc_on_iface_debug(struct net_if *iface,
						k_timeout_t timeout,
						const char *caller,
						int line)
#else
struct net_pkt *net_pkt_rx_alloc_on_iface(struct net_if *iface,
					  k_timeout_t timeout)
#endif
{
#if NET_LOG_LEVEL >= LOG_LEVEL_DBG
	return pkt_alloc_on_iface(&rx_pkts, iface, timeout, caller, line);
#else
	return pkt_alloc_on_iface(&rx_pkts, iface, timeout);
#endif
}

/* Allocate a packet and leave the part of the timeout that was not spent
 * waiting for the slab in *timeout for the buffer allocation.
 */
#if NET_LOG_LEVEL >= LOG_LEVEL_DBG
static struct net_pkt *pkt_alloc_on_iface_wait(struct k_mem_slab *slab, struct net_if *iface,
					       k_timeout_t *timeout, const char *caller, int line)
#else
static struct net_pkt *pkt_alloc_on_iface_wait(struct k_mem_slab *slab, struct net_if *iface,
					       k_timeout_t *timeout)
#endif
{
	struct net_pkt *pkt;
	k_timepoint_t end;

	/* As in pkt_alloc_buffer(), take the slab without waiting first. When
	 * that works none of the caller's timeout has gone, so it can be
	 * handed to the buffer allocation untouched and the clock stays out
	 * of the common path entirely.
	 */
#if NET_LOG_LEVEL >= LOG_LEVEL_DBG
	pkt = pkt_alloc_on_iface(slab, iface, K_NO_WAIT, caller, line);
#else
	pkt = pkt_alloc_on_iface(slab, iface, K_NO_WAIT);
#endif
	if (pkt != NULL) {
		return pkt;
	}

	if (K_TIMEOUT_EQ(*timeout, K_NO_WAIT)) {
		return NULL;
	}

	end = sys_timepoint_calc(*timeout);

#if NET_LOG_LEVEL >= LOG_LEVEL_DBG
	pkt = pkt_alloc_on_iface(slab, iface, *timeout, caller, line);
#else
	pkt = pkt_alloc_on_iface(slab, iface, *timeout);
#endif
	if (pkt == NULL) {
		return NULL;
	}

	/* Waiting for the slab used up part of the caller's budget. */
	*timeout = sys_timepoint_timeout(end);

	return pkt;
}

#if NET_LOG_LEVEL >= LOG_LEVEL_DBG
static struct net_pkt *
pkt_alloc_with_buffer(struct k_mem_slab *slab,
		      struct net_if *iface,
		      size_t size,
		      net_sa_family_t family,
		      enum net_ip_protocol proto,
		      k_timeout_t timeout,
		      const char *caller,
		      int line)
#else
static struct net_pkt *
pkt_alloc_with_buffer(struct k_mem_slab *slab,
		      struct net_if *iface,
		      size_t size,
		      net_sa_family_t family,
		      enum net_ip_protocol proto,
		      k_timeout_t timeout)
#endif
{
	struct net_pkt *pkt;
	int ret;

#ifdef CONFIG_NET_RAW_MODE
	/* net_if_get_by_iface is not available in raw mode */
	NET_DBG("On iface N/A (%p) size %zu", iface, size);
#else
	NET_DBG("On iface %d (%p) size %zu", net_if_get_by_iface(iface), iface, size);
#endif /* CONFIG_NET_RAW_MODE */

#if NET_LOG_LEVEL >= LOG_LEVEL_DBG
	pkt = pkt_alloc_on_iface_wait(slab, iface, &timeout, caller, line);
#else
	pkt = pkt_alloc_on_iface_wait(slab, iface, &timeout);
#endif
	if (pkt == NULL) {
		return NULL;
	}

	net_pkt_set_family(pkt, family);
#if NET_LOG_LEVEL >= LOG_LEVEL_DBG
	ret = net_pkt_alloc_buffer_debug(pkt, size, proto, timeout,
					 caller, line);
#else
	ret = net_pkt_alloc_buffer(pkt, size, proto, timeout);
#endif

	if (ret) {
		net_pkt_unref(pkt);
		return NULL;
	}

	return pkt;
}

#if NET_LOG_LEVEL >= LOG_LEVEL_DBG
struct net_pkt *net_pkt_alloc_with_buffer_debug(struct net_if *iface,
						size_t size,
						net_sa_family_t family,
						enum net_ip_protocol proto,
						k_timeout_t timeout,
						const char *caller,
						int line)
#else
struct net_pkt *net_pkt_alloc_with_buffer(struct net_if *iface,
					  size_t size,
					  net_sa_family_t family,
					  enum net_ip_protocol proto,
					  k_timeout_t timeout)
#endif
{
#if NET_LOG_LEVEL >= LOG_LEVEL_DBG
	return pkt_alloc_with_buffer(&tx_pkts, iface, size, family,
				     proto, timeout, caller, line);
#else
	return pkt_alloc_with_buffer(&tx_pkts, iface, size, family,
				     proto, timeout);
#endif
}

#if NET_LOG_LEVEL >= LOG_LEVEL_DBG
struct net_pkt *net_pkt_rx_alloc_with_buffer_debug(struct net_if *iface,
						   size_t size,
						   net_sa_family_t family,
						   enum net_ip_protocol proto,
						   k_timeout_t timeout,
						   const char *caller,
						   int line)
#else
struct net_pkt *net_pkt_rx_alloc_with_buffer(struct net_if *iface,
					     size_t size,
					     net_sa_family_t family,
					     enum net_ip_protocol proto,
					     k_timeout_t timeout)
#endif
{
#if NET_LOG_LEVEL >= LOG_LEVEL_DBG
	return pkt_alloc_with_buffer(&rx_pkts, iface, size, family,
					proto, timeout, caller, line);
#else
	return pkt_alloc_with_buffer(&rx_pkts, iface, size, family,
					proto, timeout);
#endif
}

void net_pkt_append_buffer(struct net_pkt *pkt, struct net_buf *buffer)
{
	if (!pkt->buffer) {
		pkt->buffer = buffer;
		net_pkt_cursor_init(pkt);
	} else {
		net_buf_frag_insert(net_buf_frag_last(pkt->buffer), buffer);
	}
}

void net_pkt_cursor_init(struct net_pkt *pkt)
{
	pkt->cursor.buf = pkt->buffer;
	if (pkt->cursor.buf) {
		pkt->cursor.pos = pkt->cursor.buf->data;
	} else {
		pkt->cursor.pos = NULL;
	}
}

/* Offset from buf->data past which nothing can be appended: the current
 * payload plus the tailroom behind it.
 */
static size_t pkt_buf_write_limit(struct net_buf *buf)
{
	return buf->len + net_buf_tailroom(buf);
}

static void pkt_cursor_jump(struct net_pkt *pkt, bool write)
{
	struct net_pkt_cursor *cursor = &pkt->cursor;

	cursor->buf = cursor->buf->frags;
	while (cursor->buf) {
		const size_t len =
			write ? pkt_buf_write_limit(cursor->buf) : cursor->buf->len;

		if (!len) {
			cursor->buf = cursor->buf->frags;
		} else {
			break;
		}
	}

	if (cursor->buf) {
		cursor->pos = cursor->buf->data;
	} else {
		cursor->pos = NULL;
	}
}

static void pkt_cursor_advance(struct net_pkt *pkt, bool write)
{
	struct net_pkt_cursor *cursor = &pkt->cursor;
	size_t len;

	if (!cursor->buf) {
		return;
	}

	len = write ? pkt_buf_write_limit(cursor->buf) : cursor->buf->len;
	if ((cursor->pos - cursor->buf->data) == len) {
		pkt_cursor_jump(pkt, write);
	}
}

static void pkt_cursor_update(struct net_pkt *pkt,
			      size_t length, bool write)
{
	struct net_pkt_cursor *cursor = &pkt->cursor;
	size_t len;

	if (net_pkt_is_being_overwritten(pkt)) {
		write = false;
	}

	len = write ? pkt_buf_write_limit(cursor->buf) : cursor->buf->len;
	if (length + (cursor->pos - cursor->buf->data) == len &&
	    !(net_pkt_is_being_overwritten(pkt) &&
	      net_buf_tailroom(cursor->buf) > 0U)) {
		pkt_cursor_jump(pkt, write);
	} else {
		cursor->pos += length;
	}
}

/* Internal function that does all operation (skip/read/write/memset) */
static int net_pkt_cursor_operate(struct net_pkt *pkt,
				  void *data, size_t length,
				  bool copy, bool write)
{
	/* We use such variable to avoid lengthy lines */
	struct net_pkt_cursor *c_op = &pkt->cursor;
	const bool ow = net_pkt_is_being_overwritten(pkt);
	const bool append = write && !ow;

	while ((c_op->buf != NULL) && (length > 0U)) {
		size_t limit, d_len, len;

		/* Compute the fragment limit only once per fragment */
		limit = append ? pkt_buf_write_limit(c_op->buf) : c_op->buf->len;
		d_len = limit - (c_op->pos - c_op->buf->data);

		if (d_len == 0U) {
			/* End of this fragment reached, move to the next
			 * non-empty one.
			 */
			pkt_cursor_jump(pkt, append);
			continue;
		}

		len = MIN(length, d_len);

		if (data != NULL) {
			if (copy) {
				memcpy(write ? c_op->pos : data,
				       write ? data : c_op->pos,
				       len);
			} else {
				memset(c_op->pos, *(int *)data, len);
			}
		}

		if (append) {
			net_buf_add(c_op->buf, len);
		}

		/* Update the cursor: when the end of the fragment has been
		 * reached, jump to the next non-empty one, except in
		 * overwrite mode when the fragment still has room for
		 * subsequent appends.
		 */
		if (len == d_len &&
		    !(ow && net_buf_tailroom(c_op->buf) > 0U)) {
			pkt_cursor_jump(pkt, append);
		} else {
			c_op->pos += len;
		}

		if (copy && (data != NULL)) {
			data = (uint8_t *) data + len;
		}

		length -= len;
	}

	if (length > 0U) {
		NET_DBG("Still some length to go %zu", length);
		return -ENOBUFS;
	}

	return 0;
}

int net_pkt_skip(struct net_pkt *pkt, size_t skip)
{
	NET_DBG("pkt %p skip %zu", pkt, skip);

	return net_pkt_cursor_operate(pkt, NULL, skip, false, true);
}

int net_pkt_memset(struct net_pkt *pkt, int byte, size_t amount)
{
	NET_DBG("pkt %p byte %d amount %zu", pkt, byte, amount);

	return net_pkt_cursor_operate(pkt, &byte, amount, false, true);
}

int net_pkt_read(struct net_pkt *pkt, void *data, size_t length)
{
	NET_DBG("pkt %p data %p length %zu", pkt, data, length);

	return net_pkt_cursor_operate(pkt, data, length, true, false);
}

int net_pkt_read_be16(struct net_pkt *pkt, uint16_t *data)
{
	uint8_t d16[sizeof(uint16_t)];
	int ret;

	ret = net_pkt_read(pkt, d16, sizeof(uint16_t));

	*data = sys_get_be16(d16);

	return ret;
}

int net_pkt_read_le16(struct net_pkt *pkt, uint16_t *data)
{
	uint8_t d16[sizeof(uint16_t)];
	int ret;

	ret = net_pkt_read(pkt, d16, sizeof(uint16_t));

	*data = sys_get_le16(d16);

	return ret;
}

int net_pkt_read_be32(struct net_pkt *pkt, uint32_t *data)
{
	uint8_t d32[sizeof(uint32_t)];
	int ret;

	ret = net_pkt_read(pkt, d32, sizeof(uint32_t));

	*data = sys_get_be32(d32);

	return ret;
}

int net_pkt_read_le32(struct net_pkt *pkt, uint32_t *data)
{
	uint8_t d32[sizeof(uint32_t)];
	int ret;

	ret = net_pkt_read(pkt, d32, sizeof(uint32_t));

	*data = sys_get_le32(d32);

	return ret;
}

int net_pkt_read_be64(struct net_pkt *pkt, uint64_t *data)
{
	uint8_t d64[sizeof(uint64_t)];
	int ret;

	ret = net_pkt_read(pkt, d64, sizeof(uint64_t));

	*data = sys_get_be64(d64);

	return ret;
}

int net_pkt_read_le64(struct net_pkt *pkt, uint64_t *data)
{
	uint8_t d64[sizeof(uint64_t)];
	int ret;

	ret = net_pkt_read(pkt, d64, sizeof(uint64_t));

	*data = sys_get_le64(d64);

	return ret;
}

int net_pkt_write(struct net_pkt *pkt, const void *data, size_t length)
{
	NET_DBG("pkt %p data %p length %zu", pkt, data, length);

	if (data == pkt->cursor.pos && net_pkt_is_contiguous(pkt, length)) {
		return net_pkt_skip(pkt, length);
	}

	return net_pkt_cursor_operate(pkt, (void *)data, length, true, true);
}

int net_pkt_copy(struct net_pkt *pkt_dst,
		 struct net_pkt *pkt_src,
		 size_t length)
{
	struct net_pkt_cursor *c_dst = &pkt_dst->cursor;
	struct net_pkt_cursor *c_src = &pkt_src->cursor;

	while (c_dst->buf && c_src->buf && length) {
		size_t s_len, d_len, len;

		pkt_cursor_advance(pkt_dst, true);
		pkt_cursor_advance(pkt_src, false);

		if (!c_dst->buf || !c_src->buf) {
			break;
		}

		s_len = c_src->buf->len - (c_src->pos - c_src->buf->data);
		d_len = pkt_buf_write_limit(c_dst->buf) - (c_dst->pos - c_dst->buf->data);
		if (length < s_len && length < d_len) {
			len = length;
		} else {
			if (d_len < s_len) {
				len = d_len;
			} else {
				len = s_len;
			}
		}

		if (!len) {
			break;
		}

		memcpy(c_dst->pos, c_src->pos, len);

		if (!net_pkt_is_being_overwritten(pkt_dst)) {
			net_buf_add(c_dst->buf, len);
		}

		pkt_cursor_update(pkt_dst, len, true);
		pkt_cursor_update(pkt_src, len, false);

		length -= len;
	}

	if (length) {
		NET_DBG("Still some length to go %zu", length);
		return -ENOBUFS;
	}

	return 0;
}

#if defined(CONFIG_NET_PKT_CONTROL_BLOCK)
static inline void clone_pkt_cb(const struct net_pkt *pkt, struct net_pkt *clone_pkt)
{
	memcpy(net_pkt_cb(clone_pkt), &pkt->cb, sizeof(clone_pkt->cb));
}
#else
static inline void clone_pkt_cb(const struct net_pkt *pkt, struct net_pkt *clone_pkt)
{
	ARG_UNUSED(pkt);
	ARG_UNUSED(clone_pkt);
}
#endif

static void clone_pkt_attributes(const struct net_pkt *pkt, struct net_pkt *clone_pkt)
{
	net_pkt_set_family(clone_pkt, net_pkt_family(pkt));
	net_pkt_set_context(clone_pkt, net_pkt_context(pkt));
	net_pkt_set_ip_hdr_len(clone_pkt, net_pkt_ip_hdr_len(pkt));
	net_pkt_set_ip_dscp(clone_pkt, net_pkt_ip_dscp(pkt));
	net_pkt_set_ip_ecn(clone_pkt, net_pkt_ip_ecn(pkt));
	net_pkt_set_vlan_tag(clone_pkt, net_pkt_vlan_tag(pkt));
	net_pkt_set_priority(clone_pkt, net_pkt_priority(pkt));
	net_pkt_set_orig_iface(clone_pkt, net_pkt_orig_iface(pkt));
	net_pkt_set_captured(clone_pkt, net_pkt_is_captured(pkt));
	net_pkt_set_eof(clone_pkt, net_pkt_eof(pkt));
	net_pkt_set_ppp(clone_pkt, net_pkt_is_ppp(pkt));
	net_pkt_set_ipv4_acd(clone_pkt, net_pkt_ipv4_acd(pkt));
	net_pkt_set_tx_timestamping(clone_pkt, net_pkt_is_tx_timestamping(pkt));
	net_pkt_set_rx_timestamping(clone_pkt, net_pkt_is_rx_timestamping(pkt));
	net_pkt_set_forwarding(clone_pkt, net_pkt_forwarding(pkt));
	net_pkt_set_chksum_done(clone_pkt, net_pkt_is_chksum_done(pkt));
	net_pkt_set_rx_chksum_ok(clone_pkt, net_pkt_is_rx_chksum_ok(pkt));
	net_pkt_set_loopback(clone_pkt, net_pkt_is_loopback(pkt));
	net_pkt_set_ip_reassembled(clone_pkt, net_pkt_is_ip_reassembled(pkt));
	net_pkt_set_cooked_mode(clone_pkt, net_pkt_is_cooked_mode(pkt));
	net_pkt_set_ipv4_pmtu(clone_pkt, net_pkt_ipv4_pmtu(pkt));
	net_pkt_set_ipv4_ll_resolve_addr(clone_pkt,
					 net_pkt_ipv4_ll_resolve_addr(pkt));
	net_pkt_set_l2_bridged(clone_pkt, net_pkt_is_l2_bridged(pkt));
	net_pkt_set_l2_processed(clone_pkt, net_pkt_is_l2_processed(pkt));
	net_pkt_set_ll_proto_type(clone_pkt, net_pkt_ll_proto_type(pkt));

#if defined(CONFIG_NET_PKT_TIMESTAMP) || defined(CONFIG_NET_PKT_TXTIME)
	clone_pkt->timestamp = pkt->timestamp;
#endif

#if defined(CONFIG_NET_PKT_RX_PAYLOAD_SUM)
	clone_pkt->rx_payload_sum = pkt->rx_payload_sum;
	clone_pkt->rx_payload_sum_valid = pkt->rx_payload_sum_valid;
#endif

#if defined(CONFIG_NET_OFFLOAD) || defined(CONFIG_NET_L2_IPIP)
	net_pkt_set_remote_address(clone_pkt, &pkt->remote,
				   sizeof(struct net_sockaddr_storage));
#endif

	if (pkt->buffer && clone_pkt->buffer) {
		memcpy(net_pkt_lladdr_src(clone_pkt), &pkt->lladdr_src,
		       sizeof(struct net_linkaddr));
		memcpy(net_pkt_lladdr_dst(clone_pkt), &pkt->lladdr_dst,
		       sizeof(struct net_linkaddr));
	}

	if (IS_ENABLED(CONFIG_NET_IPV4) && net_pkt_family(pkt) == NET_AF_INET) {
		net_pkt_set_ipv4_ttl(clone_pkt, net_pkt_ipv4_ttl(pkt));
		net_pkt_set_ipv4_opts_len(clone_pkt,
					  net_pkt_ipv4_opts_len(pkt));
	} else if (IS_ENABLED(CONFIG_NET_IPV6) &&
		   net_pkt_family(pkt) == NET_AF_INET6) {
		/* IPv6 TCP segments cloned for 6Lo carry the binding without a context. */
		net_pkt_set_ipv6_iface_bound(clone_pkt, net_pkt_ipv6_iface_bound(pkt));
		net_pkt_set_ipv6_hop_limit(clone_pkt,
					   net_pkt_ipv6_hop_limit(pkt));
		net_pkt_set_ipv6_ext_len(clone_pkt, net_pkt_ipv6_ext_len(pkt));
		net_pkt_set_ipv6_ext_opt_len(clone_pkt,
					     net_pkt_ipv6_ext_opt_len(pkt));
		net_pkt_set_ipv6_hdr_prev(clone_pkt,
					  net_pkt_ipv6_hdr_prev(pkt));
		net_pkt_set_ipv6_next_hdr(clone_pkt,
					  net_pkt_ipv6_next_hdr(pkt));
	}

	clone_pkt_cb(pkt, clone_pkt);
}

#if defined(CONFIG_NET_GSO)
void net_pkt_copy_attributes(struct net_pkt *pkt, struct net_pkt *dst)
{
	clone_pkt_attributes(pkt, dst);
}

int net_pkt_alloc_buffer_exact(struct net_pkt *pkt, size_t size, k_timeout_t timeout)
{
	struct net_buf *prev = pkt->buffer != NULL ? net_buf_frag_last(pkt->buffer) : NULL;
	struct net_buf *buf;
	int ret;

	ret = net_pkt_alloc_buffer_raw(pkt, size, timeout);
	if (ret < 0) {
		return ret;
	}

	/* The raw allocation leaves the last buffer at its full size, so
	 * that more can be written to it. Shrink it back to what was asked.
	 */
	for (buf = prev != NULL ? prev->frags : pkt->buffer; buf != NULL; buf = buf->frags) {
		if (buf->frags == NULL) {
			buf->size = MIN(buf->size, size);
		} else {
			size -= MIN(buf->size, size);
		}
	}

	return 0;
}
#endif /* CONFIG_NET_GSO */

/* Clone pkt on slab for iface. With l2_reserve the buffer is allocated as
 * for a new packet on iface, so the L2 of a TX packet can reserve its header
 * space. Without it the buffer is a plain copy.
 */
#if NET_LOG_LEVEL >= LOG_LEVEL_DBG
static struct net_pkt *net_pkt_clone_internal(struct net_pkt *pkt, struct k_mem_slab *slab,
					      struct net_if *iface, bool l2_reserve,
					      k_timeout_t timeout, const char *caller, int line)
#else
static struct net_pkt *net_pkt_clone_internal(struct net_pkt *pkt, struct k_mem_slab *slab,
					      struct net_if *iface, bool l2_reserve,
					      k_timeout_t timeout)
#endif
{
	size_t cursor_offset = net_pkt_get_current_offset(pkt);
	bool overwrite = net_pkt_is_being_overwritten(pkt);
	struct net_pkt_cursor backup;
	struct net_pkt *clone_pkt;
	int ret;

#if NET_LOG_LEVEL >= LOG_LEVEL_DBG
	clone_pkt = pkt_alloc_on_iface_wait(slab, iface, &timeout, caller, line);
#else
	clone_pkt = pkt_alloc_on_iface_wait(slab, iface, &timeout);
#endif
	if (clone_pkt == NULL) {
		return NULL;
	}

	net_pkt_set_family(clone_pkt, NET_AF_UNSPEC);

#if NET_LOG_LEVEL >= LOG_LEVEL_DBG
	if (l2_reserve) {
		ret = net_pkt_alloc_buffer_debug(clone_pkt, net_pkt_get_len(pkt), 0, timeout,
						 caller, line);
	} else {
		ret = net_pkt_alloc_buffer_raw_debug(clone_pkt, net_pkt_get_len(pkt), timeout,
						     caller, line);
	}
#else
	if (l2_reserve) {
		ret = net_pkt_alloc_buffer(clone_pkt, net_pkt_get_len(pkt), 0, timeout);
	} else {
		ret = net_pkt_alloc_buffer_raw(clone_pkt, net_pkt_get_len(pkt), timeout);
	}
#endif
	if (ret != 0) {
		net_pkt_unref(clone_pkt);
		return NULL;
	}

	net_pkt_set_overwrite(pkt, true);
	net_pkt_cursor_backup(pkt, &backup);
	net_pkt_cursor_init(pkt);

	if (net_pkt_copy(clone_pkt, pkt, net_pkt_get_len(pkt))) {
		net_pkt_unref(clone_pkt);
		net_pkt_cursor_restore(pkt, &backup);
		net_pkt_set_overwrite(pkt, overwrite);
		return NULL;
	}
	net_pkt_set_overwrite(clone_pkt, true);

	clone_pkt_attributes(pkt, clone_pkt);

	net_pkt_cursor_init(clone_pkt);

	if (net_pkt_skip(clone_pkt, cursor_offset) < 0) {
		net_pkt_unref(clone_pkt);
		net_pkt_cursor_restore(pkt, &backup);
		net_pkt_set_overwrite(pkt, overwrite);
		return NULL;
	}
	net_pkt_set_overwrite(clone_pkt, overwrite);

	net_pkt_cursor_restore(pkt, &backup);
	net_pkt_set_overwrite(pkt, overwrite);

	NET_DBG("Cloned %p to %p", pkt, clone_pkt);

	return clone_pkt;
}

#if NET_LOG_LEVEL >= LOG_LEVEL_DBG
struct net_pkt *net_pkt_clone_debug(struct net_pkt *pkt, k_timeout_t timeout,
				    const char *caller, int line)
{
	return net_pkt_clone_internal(pkt, pkt->slab, net_pkt_iface(pkt), true, timeout,
				      caller, line);
}

struct net_pkt *net_pkt_rx_clone_debug(struct net_pkt *pkt, k_timeout_t timeout,
				       const char *caller, int line)
{
	return net_pkt_clone_internal(pkt, &rx_pkts, net_pkt_iface(pkt), true, timeout,
				      caller, line);
}

struct net_pkt *net_pkt_tx_clone_debug(struct net_pkt *pkt, struct net_if *iface,
				       k_timeout_t timeout, const char *caller, int line)
{
	return net_pkt_clone_internal(pkt, &tx_pkts, iface, true, timeout, caller, line);
}

struct net_pkt *net_pkt_tx_clone_raw_debug(struct net_pkt *pkt, struct net_if *iface,
					   k_timeout_t timeout, const char *caller,
					   int line)
{
	return net_pkt_clone_internal(pkt, &tx_pkts, iface, false, timeout, caller, line);
}
#else
struct net_pkt *net_pkt_clone(struct net_pkt *pkt, k_timeout_t timeout)
{
	return net_pkt_clone_internal(pkt, pkt->slab, net_pkt_iface(pkt), true, timeout);
}

struct net_pkt *net_pkt_rx_clone(struct net_pkt *pkt, k_timeout_t timeout)
{
	return net_pkt_clone_internal(pkt, &rx_pkts, net_pkt_iface(pkt), true, timeout);
}

struct net_pkt *net_pkt_tx_clone(struct net_pkt *pkt, struct net_if *iface, k_timeout_t timeout)
{
	return net_pkt_clone_internal(pkt, &tx_pkts, iface, true, timeout);
}

struct net_pkt *net_pkt_tx_clone_raw(struct net_pkt *pkt, struct net_if *iface, k_timeout_t timeout)
{
	return net_pkt_clone_internal(pkt, &tx_pkts, iface, false, timeout);
}
#endif

struct net_pkt *net_pkt_shallow_clone(struct net_pkt *pkt, k_timeout_t timeout)
{
	struct net_pkt *clone_pkt;
	struct net_buf *buf;

	clone_pkt = net_pkt_alloc(timeout);
	if (!clone_pkt) {
		return NULL;
	}

	net_pkt_set_iface(clone_pkt, net_pkt_iface(pkt));
	clone_pkt->buffer = pkt->buffer;
	buf = pkt->buffer;

	net_pkt_frag_ref(buf);

	clone_pkt_attributes(pkt, clone_pkt);

	net_pkt_cursor_restore(clone_pkt, &pkt->cursor);

	NET_DBG("Shallow cloned %p to %p", pkt, clone_pkt);

	return clone_pkt;
}

#if defined(CONFIG_NET_PKT_VIEWS)
/* Drop the reference a view holds on its parent.
 *
 * The parent stays linked in the frag chain of its owner for as long as the
 * owner holds its own reference, and the owner unlinks it before dropping that
 * reference. net_buf_unref() reads ->frags before its decrement, so a view
 * dropping the last reference at the same moment could follow a link the
 * owner is just clearing, and free the rest of the owner's chain. Only a
 * reference that is not the last one is dropped here directly. The last one
 * goes through net_pkt_frag_unref(), and by then no one else can reach the
 * parent and its ->frags is final.
 */
static void view_parent_unref(struct net_buf *parent)
{
	atomic_val_t old_word;
	uint8_t old_ref;

	do {
		old_word = atomic_get(&parent->ref_word);
		old_ref = (uint8_t)old_word;

		if (old_ref == UINT8_MAX) {
			/* Saturated, never freed, see net_buf_ref() */
			return;
		}

		if (old_ref <= 1U) {
			net_pkt_frag_unref(parent);
			return;
		}
	} while (!atomic_cas(&parent->ref_word, old_word, old_word - 1));
}

static void view_destroy(struct net_buf *view)
{
	struct net_buf *parent = *view_parent(view);

	net_buf_destroy(view);
	view_parent_unref(parent);
}

/* Whether len bytes from pos in buf and the buffers after it are there and
 * fit in max_frags views
 */
static bool view_fits(struct net_buf *buf, size_t pos, size_t len, size_t max_frags)
{
	size_t count = 0U;

	for (; buf != NULL && len > 0U; buf = buf->frags) {
		size_t chunk = MIN((size_t)buf->len - pos, len);

		if (chunk == 0U) {
			continue;
		}

		if (count == max_frags) {
			return false;
		}

		count++;
		len -= chunk;
		pos = 0U;
	}

	return len == 0U;
}

struct net_buf *net_pkt_get_view(struct net_pkt *src, size_t pos, size_t len, size_t max_frags)
{
	struct net_buf *head = NULL;
	struct net_buf *tail = NULL;
	struct net_buf *buf;
	size_t left = len;
	size_t count = 0U;

	if (len == 0U) {
		return NULL;
	}

	for (buf = src->buffer; buf != NULL && pos >= buf->len; buf = buf->frags) {
		pos -= buf->len;
	}

	/* Allocate nothing for a range that cannot be covered */
	if (!view_fits(buf, pos, len, max_frags)) {
		return NULL;
	}

	for (; buf != NULL && left > 0U; buf = buf->frags) {
		size_t chunk = MIN((size_t)buf->len - pos, left);
		struct net_buf *view;

		if (chunk == 0U) {
			continue;
		}

		/* Another reference must not saturate the count of the parent */
		if ((count == max_frags) || (buf->ref >= (UINT8_MAX - 1U))) {
			goto fail;
		}

		view = net_buf_alloc_with_data(&view_bufs, buf->data + pos, chunk, K_NO_WAIT);
		if (view == NULL) {
			goto fail;
		}

		net_pkt_alloc_add(view, false, __func__, __LINE__);
		*view_parent(view) = net_buf_ref(buf);

		if (tail == NULL) {
			head = view;
		} else {
			tail->frags = view;
		}

		tail = view;
		count++;
		left -= chunk;
		pos = 0U;
	}

	if (left == 0U) {
		return head;
	}

fail:
	if (head != NULL) {
		net_pkt_frag_unref(head);
	}

	return NULL;
}
#endif /* CONFIG_NET_PKT_VIEWS */

#if defined(CONFIG_NET_SOCKETS_ZEROCOPY)
/* Sends whose last reference is gone, completed in the networking work queue,
 * since the last buffer can be freed in a driver interrupt.
 */
static sys_slist_t zc_done_list = SYS_SLIST_STATIC_INIT(&zc_done_list);
static struct k_spinlock zc_done_lock;

static void zc_done_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	while (true) {
		k_spinlock_key_t key = k_spin_lock(&zc_done_lock);
		sys_snode_t *node = sys_slist_get(&zc_done_list);

		k_spin_unlock(&zc_done_lock, key);

		if (node == NULL) {
			break;
		}

		struct net_zc_send *zc = CONTAINER_OF(node, struct net_zc_send, node);

		zc->done(zc);
	}
}

static K_WORK_DEFINE(zc_done_work, zc_done_handler);

void net_zc_send_init(struct net_zc_send *zc, void (*done)(struct net_zc_send *zc))
{
	zc->done = done;
	(void)atomic_set(&zc->refs, 1);
	(void)atomic_set(&zc->copied, 0);
}

void net_zc_send_unref(struct net_zc_send *zc)
{
	k_spinlock_key_t key;

	if (atomic_dec(&zc->refs) != 1) {
		return;
	}

	key = k_spin_lock(&zc_done_lock);
	sys_slist_append(&zc_done_list, &zc->node);
	k_spin_unlock(&zc_done_lock, key);

	(void)net_work_submit(&zc_done_work);
}

static void zc_destroy(struct net_buf *buf)
{
	struct net_zc_send *zc = *zc_owner(buf);

	net_buf_destroy(buf);
	net_zc_send_unref(zc);
}

struct net_buf *net_pkt_zc_buf_alloc(struct net_zc_send *zc, const void *data, size_t len)
{
	struct net_buf *buf;

	/* The stack never writes into the data */
	buf = net_buf_alloc_with_data(&zc_bufs, (void *)data, len, K_NO_WAIT);
	if (buf == NULL) {
		return NULL;
	}

	net_pkt_alloc_add(buf, false, __func__, __LINE__);
	(void)atomic_inc(&zc->refs);
	*zc_owner(buf) = zc;

	return buf;
}

/* A copy of the data of buf in buffers for pkt, or NULL */
static struct net_buf *zc_buf_copy(struct net_pkt *pkt, struct net_buf *buf)
{
	struct net_buf *head = NULL;
	struct net_buf *tail = NULL;
	size_t pos = 0U;

	while (pos < buf->len) {
		struct net_buf *copy = net_pkt_get_frag(pkt, buf->len - pos, K_NO_WAIT);
		size_t chunk;

		if (copy == NULL) {
			if (head != NULL) {
				net_pkt_frag_unref(head);
			}

			return NULL;
		}

		chunk = MIN(net_buf_tailroom(copy), buf->len - pos);
		net_buf_add_mem(copy, buf->data + pos, chunk);
		pos += chunk;

		if (tail == NULL) {
			head = copy;
		} else {
			tail->frags = copy;
		}

		tail = copy;
	}

	return head;
}

int net_pkt_zc_copy(struct net_pkt *pkt)
{
	struct net_buf *prev = NULL;
	struct net_buf *buf = pkt->buffer;
	bool copied = false;

	while (buf != NULL) {
		struct net_buf *next = buf->frags;
		struct net_buf *copy;

		if (net_buf_pool_get(buf->pool_id) != &zc_bufs || buf->len == 0U) {
			prev = buf;
			buf = next;
			continue;
		}

		copy = zc_buf_copy(pkt, buf);
		if (copy == NULL) {
			return -ENOBUFS;
		}

		if (prev == NULL) {
			pkt->buffer = copy;
		} else {
			prev->frags = copy;
		}

		prev = net_buf_frag_last(copy);
		prev->frags = next;

		/* Before the reference is dropped, which may complete the send */
		net_zc_send_set_copied(*zc_owner(buf));
		buf->frags = NULL;
		net_pkt_frag_unref(buf);

		copied = true;
		buf = next;
	}

	if (copied) {
		net_pkt_cursor_init(pkt);
	}

	return 0;
}
#endif /* CONFIG_NET_SOCKETS_ZEROCOPY */

size_t net_pkt_remaining_data(struct net_pkt *pkt)
{
	struct net_buf *buf;
	size_t data_length;

	if (!pkt || !pkt->cursor.buf || !pkt->cursor.pos) {
		return 0;
	}

	buf = pkt->cursor.buf;
	data_length = buf->len - (pkt->cursor.pos - buf->data);

	buf = buf->frags;
	while (buf) {
		data_length += buf->len;
		buf = buf->frags;
	}

	return data_length;
}

int net_pkt_update_length(struct net_pkt *pkt, size_t length)
{
	struct net_buf *buf;

	for (buf = pkt->buffer; buf; buf = buf->frags) {
		if (buf->len < length) {
			length -= buf->len;
		} else {
			buf->len = length;
			length = 0;
		}
	}

	return !length ? 0 : -EINVAL;
}

int net_pkt_pull(struct net_pkt *pkt, size_t length)
{
	struct net_pkt_cursor *c_op = &pkt->cursor;

	while (length) {
		size_t left, rem;

		pkt_cursor_advance(pkt, false);

		if (!c_op->buf) {
			break;
		}

		left = c_op->buf->len - (c_op->pos - c_op->buf->data);
		if (!left) {
			break;
		}

		rem = left;
		if (rem > length) {
			rem = length;
		}

		if (rem < left && c_op->pos == c_op->buf->data) {
			/* Pulling from the front of the fragment: advance
			 * the data pointer instead of moving the remaining
			 * payload down.
			 */
			(void)net_buf_pull(c_op->buf, rem);
			c_op->pos = c_op->buf->data;
			length -= rem;
			continue;
		}

		c_op->buf->len -= rem;
		left -= rem;
		if (left) {
			memmove(c_op->pos, c_op->pos+rem, left);
		} else if (c_op->pos == c_op->buf->data) {
			/* The whole fragment was pulled: remove it from the
			 * chain and continue in the next one.
			 */
			struct net_buf *parent = NULL;
			struct net_buf *next;

			if (c_op->buf != pkt->buffer) {
				parent = pkt->buffer;
				while (parent->frags != c_op->buf) {
					parent = parent->frags;
				}
			}

			next = net_pkt_frag_del(pkt, parent, c_op->buf);
			c_op->buf = next;
			c_op->pos = (next != NULL) ? next->data : NULL;
		} else {
			/* The tail of the fragment was pulled. The cursor is
			 * now at its end and moves on to the next fragment.
			 */
		}

		length -= rem;
	}

	net_pkt_cursor_init(pkt);

	if (length) {
		NET_DBG("Still some length to go %zu", length);
		return -ENOBUFS;
	}

	return 0;
}

uint16_t net_pkt_get_current_offset(struct net_pkt *pkt)
{
	struct net_buf *buf = pkt->buffer;
	uint16_t offset;

	if (!pkt->cursor.buf || !pkt->cursor.pos) {
		return 0;
	}

	offset = 0U;

	while (buf != pkt->cursor.buf) {
		offset += buf->len;
		buf = buf->frags;
	}

	offset += pkt->cursor.pos - buf->data;

	return offset;
}

bool net_pkt_is_contiguous(struct net_pkt *pkt, size_t size)
{
	size_t len = net_pkt_get_contiguous_len(pkt);

	return len >= size;
}

size_t net_pkt_get_contiguous_len(struct net_pkt *pkt)
{
	pkt_cursor_advance(pkt, !net_pkt_is_being_overwritten(pkt));

	if (pkt->cursor.buf && pkt->cursor.pos) {
		size_t len;

		len = net_pkt_is_being_overwritten(pkt) ?
			pkt->cursor.buf->len : pkt_buf_write_limit(pkt->cursor.buf);
		len -= pkt->cursor.pos - pkt->cursor.buf->data;

		return len;
	}

	return 0;
}

void *net_pkt_get_data(struct net_pkt *pkt,
		       struct net_pkt_data_access *access)
{
	if (IS_ENABLED(CONFIG_NET_HEADERS_ALWAYS_CONTIGUOUS)) {
		if (!net_pkt_is_contiguous(pkt, access->size)) {
			return NULL;
		}

		return pkt->cursor.pos;
	} else {
		if (net_pkt_is_contiguous(pkt, access->size)) {
			access->data = pkt->cursor.pos;
		} else if (net_pkt_is_being_overwritten(pkt)) {
			struct net_pkt_cursor backup;

			if (!access->data) {
				NET_ERR("Uncontiguous data"
					" cannot be linearized");
				return NULL;
			}

			net_pkt_cursor_backup(pkt, &backup);

			if (net_pkt_read(pkt, access->data, access->size)) {
				net_pkt_cursor_restore(pkt, &backup);
				return NULL;
			}

			net_pkt_cursor_restore(pkt, &backup);
		}

		return access->data;
	}

	return NULL;
}

int net_pkt_set_data(struct net_pkt *pkt,
		     struct net_pkt_data_access *access)
{
	if (IS_ENABLED(CONFIG_NET_HEADERS_ALWAYS_CONTIGUOUS)) {
		return net_pkt_skip(pkt, access->size);
	}

	return net_pkt_write(pkt, access->data, access->size);
}

void net_pkt_tx_init(struct net_pkt *pkt)
{
	memset(pkt, 0, sizeof(struct net_pkt));

	pkt->atomic_ref = ATOMIC_INIT(1);
	pkt->slab = &tx_pkts;

	net_pkt_set_ipv6_next_hdr(pkt, 255);
	net_pkt_set_priority(pkt, TX_DEFAULT_PRIORITY);
	net_pkt_set_vlan_tag(pkt, NET_VLAN_TAG_UNSPEC);
	net_pkt_cursor_init(pkt);
}

void net_pkt_init(void)
{
#if CONFIG_NET_PKT_LOG_LEVEL >= LOG_LEVEL_DBG
	NET_DBG("Allocating %u RX (%zu bytes), %u TX (%zu bytes), "
		"%d RX data (%u bytes) and %d TX data (%u bytes) buffers",
		k_mem_slab_num_free_get(&rx_pkts),
		(size_t)(k_mem_slab_num_free_get(&rx_pkts) *
			 sizeof(struct net_pkt)),
		k_mem_slab_num_free_get(&tx_pkts),
		(size_t)(k_mem_slab_num_free_get(&tx_pkts) *
			 sizeof(struct net_pkt)),
		get_frees(&rx_bufs), get_size(&rx_bufs),
		get_frees(&tx_bufs), get_size(&tx_bufs));
#endif
}
