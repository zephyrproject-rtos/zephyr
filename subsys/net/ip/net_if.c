/*
 * Copyright (c) 2016 Intel Corporation.
 * Copyright (c) 2023 Nordic Semiconductor ASA
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(net_if, CONFIG_NET_IF_LOG_LEVEL);

#include <zephyr/init.h>
#include <zephyr/kernel.h>
#include <zephyr/linker/sections.h>
#include <zephyr/random/random.h>
#include <zephyr/internal/syscall_handler.h>
#include <stdlib.h>
#include <string.h>
#include <zephyr/net/conn_mgr_connectivity.h>
#include <zephyr/net/igmp.h>
#include <zephyr/net/ipv4_autoconf.h>
#include <zephyr/net/mld.h>
#include <zephyr/net/net_core.h>
#include <zephyr/net/net_log.h>
#include <zephyr/net/net_event.h>
#include <zephyr/net/net_pkt.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_mgmt.h>
#include <zephyr/net/ethernet.h>
#include <zephyr/net/ethernet_bridge.h>
#ifdef CONFIG_WIFI_NM
#include <zephyr/net/wifi_nm.h>
#endif
#include <zephyr/net/offloaded_netdev.h>
#include <zephyr/net/virtual.h>
#include <zephyr/net/socket.h>
#include <zephyr/sys/iterable_sections.h>

#include "net_private.h"
#include "../l2/ethernet/arp.h"
#include "ipv4.h"
#include "ipv6.h"
#include "6lo.h"
#include "route_ipv4.h"
#include "route_ipv6.h"
#include "tcp_internal.h"

#include "net_stats.h"

#define REACHABLE_TIME (MSEC_PER_SEC * 30) /* in ms */
/*
 * split the min/max random reachable factors into numerator/denominator
 * so that integer-based math works better
 */
#define MIN_RANDOM_NUMER (1)
#define MIN_RANDOM_DENOM (2)
#define MAX_RANDOM_NUMER (3)
#define MAX_RANDOM_DENOM (2)

static K_MUTEX_DEFINE(global_lock);

/* net_if dedicated section limiters */
extern struct net_if _net_if_list_start[];
extern struct net_if _net_if_list_end[];

static struct net_if *default_iface;

#if defined(CONFIG_NET_NATIVE_IPV4) || defined(CONFIG_NET_NATIVE_IPV6)
static struct net_if_router routers[CONFIG_NET_MAX_ROUTERS];
static struct k_work_delayable router_timer;
static sys_slist_t active_router_timers;
#endif

#if defined(CONFIG_NET_NATIVE_IPV6)
/* Timer that triggers network address renewal */
static struct k_work_delayable address_lifetime_timer;

/* Track currently active address lifetime timers */
static sys_slist_t active_address_lifetime_timers;

/* Timer that triggers IPv6 prefix lifetime */
static struct k_work_delayable prefix_lifetime_timer;

/* Track currently active IPv6 prefix lifetime timers */
static sys_slist_t active_prefix_lifetime_timers;

#if defined(CONFIG_NET_IPV6_DAD)
/** Duplicate address detection (DAD) timer */
static struct k_work_delayable dad_timer;
static sys_slist_t active_dad_timers;
#endif

#if defined(CONFIG_NET_IPV6_ND)
static struct k_work_delayable rs_timer;
static sys_slist_t active_rs_timers;
#endif
#endif /* CONFIG_NET_NATIVE_IPV6 */

#if defined(CONFIG_NET_IPV6)
static struct {
	struct net_if_ipv6 ipv6;
	struct net_if *iface;
} ipv6_addresses[CONFIG_NET_IF_MAX_IPV6_COUNT];
#endif /* CONFIG_NET_NATIVE_IPV6 */

#if defined(CONFIG_NET_IPV4)
static struct {
	struct net_if_ipv4 ipv4;
	struct net_if *iface;
} ipv4_addresses[CONFIG_NET_IF_MAX_IPV4_COUNT];
#endif /* CONFIG_NET_NATIVE_IPV4 */

/* We keep track of the link callbacks in this list.
 */
static sys_slist_t link_callbacks;

#if defined(CONFIG_NET_NATIVE_IPV4) || defined(CONFIG_NET_NATIVE_IPV6)
/* Multicast join/leave tracking.
 */
static sys_slist_t mcast_monitor_callbacks;
#endif

#if defined(CONFIG_NET_PKT_TIMESTAMP_THREAD)

K_KERNEL_STACK_DEFINE(tx_ts_stack, CONFIG_NET_PKT_TIMESTAMP_STACK_SIZE);

#if defined(CONFIG_NET_PKT_TIMESTAMP_THREAD_PRIO_CUSTOM)
#define TX_TS_THREAD_PRIO CONFIG_NET_PKT_TIMESTAMP_THREAD_PRIO
BUILD_ASSERT(TX_TS_THREAD_PRIO >= K_HIGHEST_THREAD_PRIO &&
	     TX_TS_THREAD_PRIO <= K_LOWEST_APPLICATION_THREAD_PRIO,
	     "CONFIG_NET_PKT_TIMESTAMP_THREAD_PRIO is not a valid thread priority");
#else
#define TX_TS_THREAD_PRIO K_PRIO_COOP(1)
#endif

K_FIFO_DEFINE(tx_ts_queue);

static struct k_thread tx_thread_ts;
static struct k_thread *timestamp_cb_dispatch_thread;
static int timestamp_cb_dispatch_depth;

/* We keep track of the timestamp callbacks in this list.
 */
static sys_slist_t timestamp_callbacks;

static void timestamp_cb_clear(struct net_if_timestamp_cb *handle)
{
	handle->pkt = NULL;
	handle->iface = NULL;
	handle->cb = NULL;
}

static bool timestamp_cb_dispatch_is_current(void)
{
	return timestamp_cb_dispatch_depth > 0 &&
	       timestamp_cb_dispatch_thread == k_current_get();
}

static void timestamp_cb_prune_locked(void)
{
	sys_snode_t *sn, *sns, *prev = NULL;

	SYS_SLIST_FOR_EACH_NODE_SAFE(&timestamp_callbacks, sn, sns) {
		struct net_if_timestamp_cb *handle =
			CONTAINER_OF(sn, struct net_if_timestamp_cb, node);

		if (handle->cb != NULL) {
			prev = sn;
			continue;
		}

		sys_slist_remove(&timestamp_callbacks, prev, sn);
	}
}
#endif /* CONFIG_NET_PKT_TIMESTAMP_THREAD */

#if CONFIG_NET_IF_LOG_LEVEL >= LOG_LEVEL_DBG
#define debug_check_packet(pkt)						\
	do {								\
		NET_DBG("Processing (pkt %p, prio %d) network packet "	\
			"iface %d (%p)",				\
			pkt, net_pkt_priority(pkt),			\
			net_if_get_by_iface(net_pkt_iface(pkt)),	\
			net_pkt_iface(pkt));				\
									\
		NET_ASSERT(pkt->frags);					\
	} while (false)
#else
#define debug_check_packet(...)
#endif /* CONFIG_NET_IF_LOG_LEVEL >= LOG_LEVEL_DBG */

struct net_if *z_impl_net_if_get_by_index(int index)
{
	if (index <= 0) {
		return NULL;
	}

	if (&_net_if_list_start[index - 1] >= _net_if_list_end) {
		NET_DBG("Index %d is too large", index);
		return NULL;
	}

	if (!net_if_is_registered(&_net_if_list_start[index - 1])) {
		return NULL;
	}

	return &_net_if_list_start[index - 1];
}

#ifdef CONFIG_USERSPACE
struct net_if *z_vrfy_net_if_get_by_index(int index)
{
	struct net_if *iface;

	iface = net_if_get_by_index(index);
	if (!iface) {
		return NULL;
	}

	if (!k_object_is_valid(iface, K_OBJ_NET_IF)) {
		return NULL;
	}

	return iface;
}

#include <zephyr/syscalls/net_if_get_by_index_mrsh.c>
#endif

#if defined(CONFIG_NET_NATIVE)
static inline void net_context_send_cb(struct net_context *context,
				       int status)
{
	if (!context) {
		return;
	}

	if (context->send_cb) {
		context->send_cb(context, status, context->user_data);
	}

	if (IS_ENABLED(CONFIG_NET_UDP) &&
	    net_context_get_proto(context) == NET_IPPROTO_UDP) {
		net_stats_update_udp_sent(net_context_get_iface(context));
	} else if (IS_ENABLED(CONFIG_NET_TCP) &&
		   net_context_get_proto(context) == NET_IPPROTO_TCP) {
		net_stats_update_tcp_seg_sent(net_context_get_iface(context));
	}
}

static void update_txtime_stats_detail(struct net_pkt *pkt,
				       uint32_t start_time, uint32_t stop_time)
{
	uint32_t val, prev = start_time;
	int i;

	for (i = 0; i < net_pkt_stats_tick_count(pkt); i++) {
		if (!net_pkt_stats_tick(pkt)[i]) {
			break;
		}

		val = net_pkt_stats_tick(pkt)[i] - prev;
		prev = net_pkt_stats_tick(pkt)[i];
		net_pkt_stats_tick(pkt)[i] = val;
	}
}

/* The context callback counts one UDP datagram, count the rest of a block
 * the interface takes as it is.
 */
static void gso_update_udp_sent(struct net_context *context, uint16_t segs)
{
	if (segs <= 1U || !IS_ENABLED(CONFIG_NET_STATISTICS_UDP) || context == NULL ||
	    net_context_get_proto(context) != NET_IPPROTO_UDP) {
		return;
	}

	while (segs-- > 1U) {
		net_stats_update_udp_sent(net_context_get_iface(context));
	}
}

static void net_if_tx(struct net_if *iface, struct net_pkt *pkt)
{
	struct net_linkaddr ll_dst = { 0 };
	struct net_context *context;
	uint16_t segs = 1U;
	uint32_t create_time;
	int status;

	/* We collect send statistics for each socket priority if enabled */
	uint8_t pkt_priority;

	create_time = net_pkt_create_time(pkt);

	debug_check_packet(pkt);

	/* If there're any link callbacks, with such a callback receiving
	 * a destination address, copy that address out of packet, just in
	 * case packet is freed before callback is called.
	 */
	if (!sys_slist_is_empty(&link_callbacks)) {
		if (net_linkaddr_set(&ll_dst,
				     net_pkt_lladdr_dst(pkt)->addr,
				     net_pkt_lladdr_dst(pkt)->len) < 0) {
			return;
		}
	}

	context = net_pkt_context(pkt);

	if (net_pkt_gso_type(pkt) != NET_GSO_NONE) {
		segs = net_gso_segment_count(pkt);
	}

	/* A packet can be queued before the interface is unregistered. */
	if (net_if_is_registered(iface) && net_if_flag_is_set(iface, NET_IF_LOWER_UP)) {
		if (IS_ENABLED(CONFIG_NET_PKT_TXTIME_STATS) ||
		    IS_ENABLED(CONFIG_TRACING_NET_CORE)) {
			pkt_priority = net_pkt_priority(pkt);

			if (IS_ENABLED(CONFIG_NET_PKT_TXTIME_STATS_DETAIL)) {
				/* Make sure the statistics information is not
				 * lost by keeping the net_pkt over L2 send.
				 */
				net_pkt_ref(pkt);
			}
		}

		net_if_tx_lock(iface);
		status = net_if_l2(iface)->send(iface, pkt);
		net_if_tx_unlock(iface);
		if (status < 0) {
			NET_WARN_RATELIMIT("iface %d pkt %p send failure status %d",
				     net_if_get_by_iface(iface), pkt, status);
		}

		if (IS_ENABLED(CONFIG_NET_PKT_TXTIME_STATS) ||
		    IS_ENABLED(CONFIG_TRACING_NET_CORE)) {
			uint32_t end_tick = k_cycle_get_32();

			net_pkt_set_tx_stats_tick(pkt, end_tick);

			net_stats_update_tc_tx_time(iface,
						    pkt_priority,
						    create_time,
						    end_tick);

			SYS_PORT_TRACING_FUNC(net, tx_time, pkt, end_tick);

			if (IS_ENABLED(CONFIG_NET_PKT_TXTIME_STATS_DETAIL)) {
				update_txtime_stats_detail(
					pkt,
					create_time,
					end_tick);

				net_stats_update_tc_tx_time_detail(
					iface, pkt_priority,
					net_pkt_stats_tick(pkt));

				/* For TCP connections, we might keep the pkt
				 * longer so that we can resend it if needed.
				 * Because of that we need to clear the
				 * statistics here.
				 */
				net_pkt_stats_tick_reset(pkt);

				net_pkt_unref(pkt);
			}
		}

	} else {
		/* Drop packet if interface is not up */
		NET_DBG("iface %d is down", net_if_get_by_iface(iface));
		status = -ENETDOWN;
	}

	if (status < 0) {
		net_pkt_unref(pkt);
	} else {
		net_stats_update_bytes_sent(iface, status);
		conn_mgr_if_used(iface);
	}

	if (context) {
		NET_DBG("Calling context send cb %p status %d",
			context, status);

		net_context_send_cb(context, status);
		gso_update_udp_sent(context, segs);
	}

	if (ll_dst.len > 0) {
		net_if_call_link_cb(iface, &ll_dst, status);
	}
}

/* The interface of the packet must not be unregistered while this runs. */
void net_process_tx_packet(struct net_pkt *pkt)
{
	struct net_if *iface;

	net_pkt_set_tx_stats_tick(pkt, k_cycle_get_32());

	iface = net_pkt_iface(pkt);

	net_if_tx(iface, pkt);

#if defined(CONFIG_NET_POWER_MANAGEMENT)
	iface->tx_pending--;
#endif
}

void net_if_try_queue_tx(struct net_if *iface, struct net_pkt *pkt, k_timeout_t timeout)
{
	if (!net_pkt_filter_send_ok(pkt)) {
		/* Silently drop the packet, but update the statistics in order
		 * to be able to monitor filter activity.
		 */
		net_stats_update_filter_tx_drop(net_pkt_iface(pkt));
		net_pkt_unref(pkt);
		return;
	}

	size_t len = net_pkt_get_len(pkt);
	uint8_t prio = net_pkt_priority(pkt);
	uint8_t tc = net_tx_priority2tc(prio);

#if NET_TC_TX_COUNT > 1
	NET_DBG("TC %d with prio %d pkt %p", tc, prio, pkt);
#endif

	if (!net_if_users_get(iface)) {
		goto drop;
	}

	/* For highest priority packet, skip the TX queue and push directly to
	 * the driver. Also if there are no TX queue/thread, push the packet
	 * directly to the driver.
	 */
	if (net_tc_tx_is_immediate(tc, prio)) {
		net_pkt_set_tx_stats_tick(pkt, k_cycle_get_32());
		net_if_tx(net_pkt_iface(pkt), pkt);
		net_if_users_put(iface);
	} else {
		if (net_tc_try_submit_to_tx_queue(tc, pkt, timeout) != NET_OK) {
			net_if_users_put(iface);
			goto drop;
		}
#if defined(CONFIG_NET_POWER_MANAGEMENT)
		iface->tx_pending++;
#endif
	}

	net_stats_update_tc_sent_pkt(iface, tc);
	net_stats_update_tc_sent_bytes(iface, tc, len);
	net_stats_update_tc_sent_priority(iface, tc, prio);
	return;

drop:
	net_pkt_unref(pkt);
	net_stats_update_tc_sent_dropped(iface, tc);
	return;
}
#endif /* CONFIG_NET_NATIVE */

void net_if_stats_reset(struct net_if *iface)
{
#if defined(CONFIG_NET_STATISTICS_PER_INTERFACE)
	STRUCT_SECTION_FOREACH(net_if, tmp) {
		if (iface == tmp) {
			net_if_lock(iface);
			memset(&iface->stats, 0, sizeof(iface->stats));
			net_if_unlock(iface);
			return;
		}
	}
#else
	ARG_UNUSED(iface);
#endif
}

void net_if_stats_reset_all(void)
{
#if defined(CONFIG_NET_STATISTICS_PER_INTERFACE)
	STRUCT_SECTION_FOREACH(net_if, iface) {
		net_if_lock(iface);
		memset(&iface->stats, 0, sizeof(iface->stats));
		net_if_unlock(iface);
	}
#endif
}

static inline void init_iface(struct net_if *iface)
{
	const struct device *dev = net_if_get_device(iface);
	const struct net_if_driver_api *api;

	NET_ASSERT(dev != NULL);

	if (!device_is_ready(dev)) {
		NET_ERR("Iface %p device not ready", iface);
		return;
	}

	api = DEVICE_API_GET(net_if, dev);

	NET_ASSERT(api->init != NULL, "Iface %p driver API init NULL", iface);

	/* By default IPv4 and IPv6 are enabled for a given network interface.
	 * These can be turned off later if needed.
	 */
#if defined(CONFIG_NET_NATIVE_IPV4)
	net_if_flag_set(iface, NET_IF_IPV4);
#endif
#if defined(CONFIG_NET_NATIVE_IPV6)
	net_if_flag_set(iface, NET_IF_IPV6);
#endif

	net_virtual_init(iface);

	NET_DBG("On iface %d", net_if_get_by_iface(iface));

#ifdef CONFIG_USERSPACE
	k_object_init(iface);
#endif

	api->init(iface);

	net_ipv6_pe_init(iface);
}

#if defined(CONFIG_NET_NATIVE)
#if defined(CONFIG_NET_LOOPBACK_FRAGMENT)
/* Run only the fragmentation step of the IP send checks, so that a packet
 * larger than the loopback MTU is fragmented and reassembled like on a real
 * link. Raw IP sockets bypass the checks as they do on other interfaces.
 */
static enum net_verdict loopback_prepare_for_send(struct net_pkt *pkt,
						  struct net_context *context)
{
	if (context != NULL && net_context_get_type(context) == NET_SOCK_RAW) {
		return NET_OK;
	}

#if defined(CONFIG_NET_IPV6_FRAGMENT)
	if (net_pkt_family(pkt) == NET_AF_INET6) {
		return net_ipv6_prepare_for_send_fragment(pkt);
	}
#endif

#if defined(CONFIG_NET_IPV4_FRAGMENT)
	if (net_pkt_family(pkt) == NET_AF_INET) {
		return net_ipv4_prepare_for_send_fragment(pkt);
	}
#endif

	return NET_OK;
}
#endif /* CONFIG_NET_LOOPBACK_FRAGMENT */

struct gso_queue {
	struct net_if *iface;
	k_timepoint_t end;
};

static void gso_queue_segment(struct net_pkt *seg, void *user_data)
{
	struct gso_queue *q = user_data;

	net_gso_update_sent_stats(seg, 1U);
	net_if_try_queue_tx(q->iface, seg, sys_timepoint_timeout(q->end));
}

/* Queue a block that passed the IP checks. A block the interface cannot take
 * is split here, before anything is queued, so that a sender waits for free
 * packets like a sender of separate datagrams does. The datagrams are counted
 * as IP sent as they are queued.
 *
 * Returns 0 when the block was consumed, or a negative errno if nothing of it
 * could be sent. The caller still owns the block then.
 */
static int net_if_queue_tx_gso(struct net_if *iface, struct net_pkt *pkt,
				k_timeout_t timeout)
{
	struct gso_queue q = {
		.iface = iface,
		.end = sys_timepoint_calc(timeout),
	};

	if (!net_gso_needs_split(iface, pkt)) {
		net_gso_update_sent_stats(pkt, net_gso_segment_count(pkt));
		net_if_try_queue_tx(iface, pkt, timeout);
		return 0;
	}

	return net_gso_segment(pkt, false, timeout, gso_queue_segment, &q);
}

enum net_verdict net_if_try_send_data_err(struct net_if *iface, struct net_pkt *pkt,
					  k_timeout_t timeout, int *err)
{
	const struct net_l2 *l2;
	struct net_context *context = net_pkt_context(pkt);
	struct net_linkaddr *dst = net_pkt_lladdr_dst(pkt);
	enum net_verdict verdict = NET_OK;
	net_sa_family_t family;
	int status = -EIO;
	bool in_use;

	in_use = net_if_users_get(iface);

	if (!in_use || !net_if_flag_is_set(iface, NET_IF_LOWER_UP) ||
	    net_if_flag_is_set(iface, NET_IF_SUSPENDED)) {
		/* Drop packet if interface is not up */
		NET_DBG("iface %d is down", net_if_get_by_iface(iface));
		verdict = NET_DROP;
		status = -ENETDOWN;
		goto done;
	}

	/* The check for CONFIG_NET_*_OFFLOAD here is an optimization;
	 * This is currently the only way for net_if_l2 to be NULL or missing send().
	 */
	if (IS_ENABLED(CONFIG_NET_OFFLOAD) || IS_ENABLED(CONFIG_NET_SOCKETS_OFFLOAD)) {
		l2 = net_if_l2(iface);
		if (l2 == NULL) {
			/* Offloaded ifaces may choose not to use an L2 at all. */
			NET_WARN("no l2 for iface %d, discard pkt", net_if_get_by_iface(iface));
			verdict = NET_DROP;
			goto done;
		} else if (l2->send == NULL) {
			/* Or, their chosen L2 (for example, OFFLOADED_NETDEV_L2)
			 * might simply not implement send.
			 */
			NET_WARN("l2 for iface %d cannot send, discard pkt",
				 net_if_get_by_iface(iface));
			verdict = NET_DROP;
			goto done;
		}
	}

	/* If the ll address is not set at all, then we must set
	 * it here.
	 * Workaround Linux bug, see:
	 * https://github.com/zephyrproject-rtos/zephyr/issues/3111
	 */
	if (!net_if_flag_is_set(iface, NET_IF_POINTOPOINT) &&
	    net_pkt_lladdr_src(pkt)->len == 0) {
		(void)net_linkaddr_set(net_pkt_lladdr_src(pkt),
				       net_pkt_lladdr_if(pkt)->addr,
				       net_pkt_lladdr_if(pkt)->len);
	}

#if defined(CONFIG_NET_LOOPBACK)
	/* If the packet is destined back to us, then there is no need to do
	 * additional checks, so let the packet through.
	 */
	if (net_if_l2(iface) == &NET_L2_GET_NAME(DUMMY)) {
#if defined(CONFIG_NET_LOOPBACK_FRAGMENT)
		verdict = loopback_prepare_for_send(pkt, context);
#endif
		goto done;
	}
#endif

	/* Bypass the IP stack with NET_AF_INET(6)/NET_SOCK_RAW */
	if (context && net_context_get_type(context) == NET_SOCK_RAW &&
	    (net_context_get_family(context) == NET_AF_INET ||
	     net_context_get_family(context) == NET_AF_INET6)) {
		goto done;
	}

	/* If the ll dst address is not set check if it is present in the nbr
	 * cache.
	 *
	 * The family is read once, before the call. A prepare function that
	 * returns NET_CONTINUE has handed the packet over (IPv6 neighbor
	 * discovery pending queue, fragmentation): it can be sent, freed and
	 * its memory reused by another packet before this thread runs again,
	 * so the packet must not be looked at after the call.
	 */
	family = net_pkt_family(pkt);

	if (IS_ENABLED(CONFIG_NET_IPV6) && family == NET_AF_INET6) {
		verdict = net_ipv6_prepare_for_send(pkt);
	} else if (IS_ENABLED(CONFIG_NET_IPV4) && family == NET_AF_INET) {
		verdict = net_ipv4_prepare_for_send(pkt);
	}

done:
	/*   NET_OK in which case packet has checked successfully. In this case
	 *   the net_context callback is called after successful delivery in
	 *   net_if_tx_thread().
	 *
	 *   NET_DROP in which case we call net_context callback that will
	 *   give the status to user application.
	 *
	 *   NET_CONTINUE in which case the sending of the packet is delayed.
	 *   This can happen for example if we need to do IPv6 ND to figure
	 *   out link layer address.
	 */
	if (verdict == NET_DROP) {
		if (context) {
			NET_DBG("Calling ctx send cb %p verdict %d",
				context, verdict);
			net_context_send_cb(context, status);
		}

		if (dst->len > 0) {
			net_if_call_link_cb(iface, dst, status);
		}
	} else if (verdict == NET_OK) {
		/* Packet is ready to be sent by L2, let's queue */
		if (net_pkt_gso_type(pkt) != NET_GSO_NONE) {
			int ret = net_if_queue_tx_gso(iface, pkt, timeout);

			/* The send call reports this error itself, as it does
			 * when a separate datagram cannot be allocated, so
			 * the callbacks are not called.
			 */
			if (ret < 0) {
				*err = ret;
				verdict = NET_DROP;
			}
		} else {
			net_if_try_queue_tx(iface, pkt, timeout);
		}
	}

	if (in_use) {
		net_if_users_put(iface);
	}

	return verdict;
}

enum net_verdict net_if_try_send_data(struct net_if *iface, struct net_pkt *pkt,
				      k_timeout_t timeout)
{
	int err;

	return net_if_try_send_data_err(iface, pkt, timeout, &err);
}
#endif /* CONFIG_NET_NATIVE */

int net_if_set_link_addr_locked(struct net_if *iface,
				const uint8_t *addr, uint8_t len,
				enum net_link_type type)
{
	int ret;

	net_if_lock(iface);

	ret = net_if_set_link_addr_unlocked(iface, addr, len, type);

	net_if_unlock(iface);

	return ret;
}

struct net_if *net_if_get_by_link_addr(struct net_linkaddr *ll_addr)
{
	STRUCT_SECTION_FOREACH(net_if, iface) {
		if (!net_if_is_registered(iface)) {
			continue;
		}

		net_if_lock(iface);
		if (!memcmp(net_if_get_link_addr(iface)->addr, ll_addr->addr,
			    ll_addr->len)) {
			net_if_unlock(iface);
			return iface;
		}
		net_if_unlock(iface);
	}

	return NULL;
}

struct net_if *net_if_lookup_by_dev(const struct device *dev)
{
	STRUCT_SECTION_FOREACH(net_if, iface) {
		if (!net_if_is_registered(iface)) {
			continue;
		}

		if (net_if_get_device(iface) == dev) {
			return iface;
		}
	}

	return NULL;
}

void net_if_set_default(struct net_if *iface)
{
	default_iface = iface;
}

struct net_if *net_if_get_default(void)
{
	struct net_if *iface = NULL;
	struct net_if *def;

	if (&_net_if_list_start[0] == &_net_if_list_end[0]) {
		NET_WARN("No default interface found!");
		return NULL;
	}

	def = default_iface;
	if (def != NULL && net_if_is_registered(def)) {
		return def;
	}

#if defined(CONFIG_NET_DEFAULT_IF_ETHERNET)
	iface = net_if_get_first_ethernet();
#endif
#if defined(CONFIG_NET_DEFAULT_IF_IEEE802154)
	iface = net_if_get_first_by_type(&NET_L2_GET_NAME(IEEE802154));
#endif
#if defined(CONFIG_NET_DEFAULT_IF_DUMMY)
	iface = net_if_get_first_by_type(&NET_L2_GET_NAME(DUMMY));
#endif
#if defined(CONFIG_NET_DEFAULT_IF_OFFLOAD)
	iface = net_if_get_first_by_type(NULL);
#endif
#if defined(CONFIG_NET_DEFAULT_IF_CANBUS_RAW)
	iface = net_if_get_first_by_type(&NET_L2_GET_NAME(CANBUS_RAW));
#endif
#if defined(CONFIG_NET_DEFAULT_IF_PPP)
	iface = net_if_get_first_by_type(&NET_L2_GET_NAME(PPP));
#endif
#if defined(CONFIG_NET_DEFAULT_IF_OFFLOADED_NETDEV)
	iface = net_if_get_first_by_type(&NET_L2_GET_NAME(OFFLOADED_NETDEV));
#endif
#if defined(CONFIG_NET_DEFAULT_IF_UP)
	iface = net_if_get_first_up();
#endif
#if defined(CONFIG_NET_DEFAULT_IF_WIFI)
	iface = net_if_get_first_wifi();
#endif
	if (iface != NULL) {
		return iface;
	}

	STRUCT_SECTION_FOREACH(net_if, tmp) {
		if (net_if_is_registered(tmp)) {
			return tmp;
		}
	}

	return NULL;
}

struct net_if *net_if_get_first_by_type(const struct net_l2 *l2)
{
	STRUCT_SECTION_FOREACH(net_if, iface) {
		if (!net_if_is_registered(iface)) {
			continue;
		}

		if (IS_ENABLED(CONFIG_NET_OFFLOAD) &&
		    !l2 && net_if_offload(iface)) {
			return iface;
		}

		if (net_if_l2(iface) == l2) {
			return iface;
		}
	}

	return NULL;
}

struct net_if *net_if_get_first_up(void)
{
	STRUCT_SECTION_FOREACH(net_if, iface) {
		if (!net_if_is_registered(iface)) {
			continue;
		}

		if (net_if_flag_is_set(iface, NET_IF_UP)) {
			return iface;
		}
	}

	return NULL;
}

static enum net_l2_flags l2_flags_get(struct net_if *iface)
{
	const struct net_l2 *l2 = net_if_l2(iface);
	enum net_l2_flags flags = 0;

	if (l2 != NULL && l2->get_flags != NULL) {
		flags = l2->get_flags(iface);
	}

	return flags;
}

#if defined(CONFIG_NET_IP)
/* Tell the L2 that the IP level has started or stopped using a multicast
 * address, so that the receive filter of the device can be updated.
 */
static int net_if_mcast_ip_addr_update(struct net_if *iface __maybe_unused,
				       const struct net_addr *addr __maybe_unused,
				       bool add __maybe_unused)
{
#if defined(CONFIG_NET_L2_ETHERNET)
	if (net_if_l2(iface) == &NET_L2_GET_NAME(ETHERNET) ||
	    net_eth_is_vlan_interface(iface)) {
		return net_eth_mcast_ip_addr_update(iface, addr, add);
	}
#endif
	return -ENOTSUP;
}

/* Return how many bits are shared between two IP addresses */
static uint8_t get_ipaddr_diff(const uint8_t *src, const uint8_t *dst, int addr_len)
{
	uint8_t j, k, xor;
	uint8_t len = 0U;

	for (j = 0U; j < addr_len; j++) {
		if (src[j] == dst[j]) {
			len += 8U;
		} else {
			xor = src[j] ^ dst[j];
			for (k = 0U; k < 8; k++) {
				if (!(xor & 0x80)) {
					len++;
					xor <<= 1;
				} else {
					break;
				}
			}
			break;
		}
	}

	return len;
}

static void net_if_maddr_ref_init(struct net_if_mcast_addr *maddr)
{
	maddr->atomic_ref = ATOMIC_INIT(1);
}

static void net_if_maddr_ref(struct net_if_mcast_addr *maddr)
{
	atomic_inc(&maddr->atomic_ref);
}

static int net_if_maddr_unref(struct net_if_mcast_addr *maddr)
{
	if (atomic_get(&maddr->atomic_ref) <= 0) {
		NET_ERR("Multicast address %p is freed already", maddr);
		return -EINVAL;
	}

	return atomic_dec(&maddr->atomic_ref) - 1;
}
#endif /* CONFIG_NET_IP */

#if defined(CONFIG_NET_NATIVE_IPV4) || defined(CONFIG_NET_NATIVE_IPV6)
static struct net_if_router *iface_router_lookup(struct net_if *iface,
						 uint8_t family,
						 const void *addr)
{
	struct net_if_router *router = NULL;
	int i;

	k_mutex_lock(&global_lock, K_FOREVER);

	for (i = 0; i < CONFIG_NET_MAX_ROUTERS; i++) {
		if (!routers[i].is_used ||
		    routers[i].address.family != family ||
		    routers[i].iface != iface) {
			continue;
		}

		if ((IS_ENABLED(CONFIG_NET_IPV6) && family == NET_AF_INET6 &&
		     net_ipv6_addr_cmp(net_if_router_ipv6(&routers[i]),
				       (const struct net_in6_addr *)addr)) ||
		    (IS_ENABLED(CONFIG_NET_IPV4) && family == NET_AF_INET &&
		     net_ipv4_addr_cmp(net_if_router_ipv4(&routers[i]),
				       (const struct net_in_addr *)addr))) {
			router = &routers[i];
			goto out;
		}
	}

out:
	k_mutex_unlock(&global_lock);

	return router;
}

static void iface_router_notify_deletion(struct net_if_router *router,
					 const char *delete_reason)
{
	if (IS_ENABLED(CONFIG_NET_IPV6) &&
	    router->address.family == NET_AF_INET6) {
		NET_DBG("IPv6 router %s %s",
			net_sprint_ipv6_addr(net_if_router_ipv6(router)),
			delete_reason);

		net_mgmt_event_notify_with_info(NET_EVENT_IPV6_ROUTER_DEL,
						router->iface,
						&router->address.in6_addr,
						sizeof(struct net_in6_addr));
	} else if (IS_ENABLED(CONFIG_NET_IPV4) &&
		   router->address.family == NET_AF_INET) {
		NET_DBG("IPv4 router %s %s",
			net_sprint_ipv4_addr(net_if_router_ipv4(router)),
			delete_reason);

		net_mgmt_event_notify_with_info(NET_EVENT_IPV4_ROUTER_DEL,
						router->iface,
						&router->address.in_addr,
						sizeof(struct net_in6_addr));
	}
}

static inline int32_t iface_router_ends(const struct net_if_router *router,
					uint32_t now)
{
	uint32_t ends = router->life_start;

	ends += MSEC_PER_SEC * router->lifetime;

	/* Signed number of ms until router lifetime ends */
	return (int32_t)(ends - now);
}

static void iface_router_update_timer(uint32_t now)
{
	struct net_if_router *router, *next;
	uint32_t new_delay = UINT32_MAX;

	k_mutex_lock(&global_lock, K_FOREVER);

	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&active_router_timers,
					 router, next, node) {
		int32_t ends = iface_router_ends(router, now);

		if (ends <= 0) {
			new_delay = 0;
			break;
		}

		new_delay = MIN((uint32_t)ends, new_delay);
	}

	if (new_delay == UINT32_MAX) {
		k_work_cancel_delayable(&router_timer);
	} else {
		net_work_reschedule(&router_timer, K_MSEC(new_delay));
	}

	k_mutex_unlock(&global_lock);
}

static void iface_router_expired(struct k_work *work)
{
	uint32_t current_time = k_uptime_get_32();
	struct net_if_router *router, *next;
	sys_snode_t *prev_node = NULL;

	ARG_UNUSED(work);

	k_mutex_lock(&global_lock, K_FOREVER);

	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&active_router_timers,
					  router, next, node) {
		int32_t ends = iface_router_ends(router, current_time);

		if (ends > 0) {
			/* We have to loop on all active routers as their
			 * lifetime differ from each other.
			 */
			prev_node = &router->node;
			continue;
		}

		iface_router_notify_deletion(router, "has expired");
		sys_slist_remove(&active_router_timers,
				 prev_node, &router->node);
		router->is_used = false;
	}

	iface_router_update_timer(current_time);

	k_mutex_unlock(&global_lock);
}

static struct net_if_router *iface_router_add(struct net_if *iface,
					      uint8_t family, const void *addr,
					      bool is_default,
					      uint16_t lifetime)
{
	struct net_if_router *router = NULL;
	int i;

	k_mutex_lock(&global_lock, K_FOREVER);

	for (i = 0; i < CONFIG_NET_MAX_ROUTERS; i++) {
		if (routers[i].is_used) {
			continue;
		}

		routers[i].is_used = true;
		routers[i].iface = iface;
		routers[i].address.family = family;
		routers[i].is_default = is_default;

		if (lifetime) {
			routers[i].is_infinite = false;
			routers[i].lifetime = lifetime;
			routers[i].life_start = k_uptime_get_32();

			sys_slist_append(&active_router_timers,
					 &routers[i].node);

			iface_router_update_timer(routers[i].life_start);
		} else {
			routers[i].is_infinite = true;
			routers[i].lifetime = 0;
		}

		if (IS_ENABLED(CONFIG_NET_IPV6) && family == NET_AF_INET6) {
			memcpy(net_if_router_ipv6(&routers[i]), addr,
			       sizeof(struct net_in6_addr));
			net_mgmt_event_notify_with_info(
					NET_EVENT_IPV6_ROUTER_ADD, iface,
					&routers[i].address.in6_addr,
					sizeof(struct net_in6_addr));

			NET_DBG("interface %p router %s lifetime %u default %d "
				"added", iface,
				net_sprint_ipv6_addr(addr),
				lifetime, routers[i].is_default);
		} else if (IS_ENABLED(CONFIG_NET_IPV4) && family == NET_AF_INET) {
			memcpy(net_if_router_ipv4(&routers[i]), addr,
			       sizeof(struct net_in_addr));
			net_mgmt_event_notify_with_info(
					NET_EVENT_IPV4_ROUTER_ADD, iface,
					&routers[i].address.in_addr,
					sizeof(struct net_in_addr));

			NET_DBG("interface %p router %s lifetime %u default %d "
				"added", iface,
				net_sprint_ipv4_addr((struct net_in_addr *)addr),
				lifetime, is_default);
		}

		router = &routers[i];
		goto out;
	}

out:
	k_mutex_unlock(&global_lock);

	return router;
}

static bool iface_router_rm(struct net_if_router *router)
{
	bool ret = false;

	k_mutex_lock(&global_lock, K_FOREVER);

	if (!router->is_used) {
		goto out;
	}

	iface_router_notify_deletion(router, "has been removed");

	/* We recompute the timer if only the router was time limited */
	if (sys_slist_find_and_remove(&active_router_timers, &router->node)) {
		iface_router_update_timer(k_uptime_get_32());
	}

	router->is_used = false;
	ret = true;

out:
	k_mutex_unlock(&global_lock);

	return ret;
}

static void iface_router_rm_all(struct net_if *iface, uint8_t family)
{
	k_mutex_lock(&global_lock, K_FOREVER);

	ARRAY_FOR_EACH(routers, i) {
		if (!routers[i].is_used || routers[i].iface != iface ||
		    routers[i].address.family != family) {
			continue;
		}

		(void)iface_router_rm(&routers[i]);
	}

	k_mutex_unlock(&global_lock);
}

void net_if_router_rm(struct net_if_router *router)
{
	k_mutex_lock(&global_lock, K_FOREVER);

	router->is_used = false;

	/* FIXME - remove timer */

	k_mutex_unlock(&global_lock);
}

static struct net_if_router *iface_router_find_default(struct net_if *iface,
						       uint8_t family,
						       const void *addr)
{
	struct net_if_router *router = NULL;
	int i;

	/* Todo: addr will need to be handled */
	ARG_UNUSED(addr);

	k_mutex_lock(&global_lock, K_FOREVER);

	for (i = 0; i < CONFIG_NET_MAX_ROUTERS; i++) {
		if (!routers[i].is_used ||
		    !routers[i].is_default ||
		    routers[i].address.family != family) {
			continue;
		}

		if (iface && iface != routers[i].iface) {
			continue;
		}

		router = &routers[i];
		goto out;
	}

out:
	k_mutex_unlock(&global_lock);

	return router;
}

static void iface_router_init(void)
{
	k_work_init_delayable(&router_timer, iface_router_expired);
	sys_slist_init(&active_router_timers);
}
#else
#define iface_router_init(...)
#define iface_router_rm_all(...)
#endif /* CONFIG_NET_NATIVE_IPV4 || CONFIG_NET_NATIVE_IPV6 */

#if defined(CONFIG_NET_NATIVE_IPV4) || defined(CONFIG_NET_NATIVE_IPV6)
void net_if_mcast_mon_register(struct net_if_mcast_monitor *mon,
			       struct net_if *iface,
			       net_if_mcast_callback_t cb)
{
	k_mutex_lock(&global_lock, K_FOREVER);

	sys_slist_find_and_remove(&mcast_monitor_callbacks, &mon->node);
	sys_slist_prepend(&mcast_monitor_callbacks, &mon->node);

	mon->iface = iface;
	mon->cb = cb;

	k_mutex_unlock(&global_lock);
}

void net_if_mcast_mon_unregister(struct net_if_mcast_monitor *mon)
{
	k_mutex_lock(&global_lock, K_FOREVER);

	sys_slist_find_and_remove(&mcast_monitor_callbacks, &mon->node);

	k_mutex_unlock(&global_lock);
}

void net_if_mcast_monitor(struct net_if *iface,
			  const struct net_addr *addr,
			  bool is_joined)
{
	struct net_if_mcast_monitor *mon, *tmp;

	k_mutex_lock(&global_lock, K_FOREVER);

	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&mcast_monitor_callbacks,
					  mon, tmp, node) {
		if (iface == mon->iface || mon->iface == NULL) {
			mon->cb(iface, addr, is_joined);
		}
	}

	k_mutex_unlock(&global_lock);
}
#else
#define net_if_mcast_mon_register(...)
#define net_if_mcast_mon_unregister(...)
#define net_if_mcast_monitor(...)
#endif /* CONFIG_NET_NATIVE_IPV4 || CONFIG_NET_NATIVE_IPV6 */

#if defined(CONFIG_NET_IPV6) || defined(CONFIG_NET_IPV4_ACD)
/* A valid address is preferred while added and its preferred lifetime has
 * not ended, deprecated otherwise.
 */
static inline void ifaddr_set_valid(struct net_if_addr *ifaddr)
{
	ifaddr->addr_state = (ifaddr->is_added && !ifaddr->is_deprecated) ?
				     NET_ADDR_PREFERRED : NET_ADDR_DEPRECATED;
}
#endif /* CONFIG_NET_IPV6 || CONFIG_NET_IPV4_ACD */

#if defined(CONFIG_NET_IPV6)
/* Returns the interface owning the address with its lock held, or NULL. */
static struct net_if *ipv6_ifaddr_iface_lock(struct net_if_addr *ifaddr)
{
	STRUCT_SECTION_FOREACH(net_if, iface) {
		struct net_if_ipv6 *ipv6;

		net_if_lock(iface);

		ipv6 = iface->config.ip.ipv6;
		if (ipv6 != NULL) {
			ARRAY_FOR_EACH(ipv6->unicast, i) {
				if (&ipv6->unicast[i] == ifaddr) {
					return iface;
				}
			}
		}

		net_if_unlock(iface);
	}

	return NULL;
}

int net_if_config_ipv6_get(struct net_if *iface, struct net_if_ipv6 **ipv6)
{
	int ret = 0;
	int i;

	net_if_lock(iface);

	if (!net_if_flag_is_set(iface, NET_IF_IPV6)) {
		ret = -ENOTSUP;
		goto out;
	}

	if (iface->config.ip.ipv6) {
		if (ipv6) {
			*ipv6 = iface->config.ip.ipv6;
		}

		goto out;
	}

	/* An interface that is not registered does not get a config */
	if (!net_if_is_registered(iface)) {
		ret = -ENODEV;
		goto out;
	}

	k_mutex_lock(&global_lock, K_FOREVER);

	for (i = 0; i < ARRAY_SIZE(ipv6_addresses); i++) {
		if (ipv6_addresses[i].iface) {
			continue;
		}

		iface->config.ip.ipv6 = &ipv6_addresses[i].ipv6;
		ipv6_addresses[i].iface = iface;

		if (ipv6) {
			*ipv6 = &ipv6_addresses[i].ipv6;
		}

		k_mutex_unlock(&global_lock);
		goto out;
	}

	k_mutex_unlock(&global_lock);

	ret = -ESRCH;
out:
	net_if_unlock(iface);

	return ret;
}

#if defined(CONFIG_NET_NATIVE_IPV6)
static void ipv6_config_defaults_set(struct net_if_ipv6 *ipv6)
{
	ipv6->hop_limit = CONFIG_NET_INITIAL_HOP_LIMIT;
	ipv6->mcast_hop_limit = CONFIG_NET_INITIAL_MCAST_HOP_LIMIT;
	ipv6->base_reachable_time = REACHABLE_TIME;
	ipv6->retrans_timer = 0;

	net_if_ipv6_set_reachable_time(ipv6);

	IF_ENABLED(CONFIG_NET_IPV6_ND, (ipv6->rs_start = 0));
	IF_ENABLED(CONFIG_NET_IPV6_ND, (ipv6->rs_count = 0));
	IF_ENABLED(CONFIG_NET_IPV6_ND, (ipv6->rs_active = false));
	IF_ENABLED(CONFIG_NET_IPV6_IID_STABLE, (ipv6->iid = NULL));
	IF_ENABLED(CONFIG_NET_IPV6_IID_STABLE, (ipv6->network_counter = 0));
	IF_ENABLED(CONFIG_NET_IPV6_PE, (ipv6->desync_factor = 0));
	IF_ENABLED(CONFIG_NET_IPV6_ND_RA_TX, (ipv6->is_router = false));
	IF_ENABLED(CONFIG_NET_IPV6_ND_RA_TX, (ipv6->ra_pending_at = 0));
	IF_ENABLED(CONFIG_NET_IPV6_ND_RA_TX, (ipv6->ra_last_sent = 0));

#if defined(CONFIG_NET_IPV6_MLD)
	ipv6->mld_general_timeout = sys_timepoint_calc(K_FOREVER);
	/* No MLDv1 querier heard: the timer has expired */
	ipv6->mld_v1_querier_timeout = sys_timepoint_calc(K_NO_WAIT);
	ipv6->mld_version = 0U;
#endif
}

static void ipv6_prefix_rm_all(struct net_if *iface, struct net_if_ipv6 *ipv6)
{
	ARRAY_FOR_EACH(ipv6->prefix, i) {
		if (!ipv6->prefix[i].is_used) {
			continue;
		}

		(void)net_if_ipv6_prefix_rm(iface, &ipv6->prefix[i].prefix,
					    ipv6->prefix[i].len);

		ipv6->prefix[i].iface = NULL;
	}
}
#else
#define ipv6_config_defaults_set(...)
#define ipv6_prefix_rm_all(...)
#endif /* CONFIG_NET_NATIVE_IPV6 */

static void ipv6_addr_rm_all(struct net_if *iface, struct net_if_ipv6 *ipv6)
{
	ARRAY_FOR_EACH(ipv6->unicast, i) {
		struct net_if_addr *ifaddr = &ipv6->unicast[i];
		struct net_in6_addr addr;
		int ret;

		if (!ifaddr->is_used) {
			continue;
		}

		net_ipaddr_copy(&addr, &ifaddr->address.in6_addr);

		/* Drop every reference so that the slot is released even if
		 * someone still holds one.
		 */
		do {
			ret = net_if_addr_unref(iface, NET_AF_INET6, &addr, NULL);
		} while (ret > 0);
	}
}

static void ipv6_maddr_rm_all(struct net_if *iface, struct net_if_ipv6 *ipv6)
{
	ARRAY_FOR_EACH(ipv6->mcast, i) {
		struct net_if_mcast_addr *maddr = &ipv6->mcast[i];
		struct net_in6_addr addr;

		if (maddr->is_used) {
			net_ipaddr_copy(&addr, &maddr->address.in6_addr);

			while (maddr->is_used) {
				(void)net_if_ipv6_maddr_rm(iface, &addr);
			}
		}

		maddr->is_joined = false;
	}
}

/* Release everything the interface has stored in its IPv6 config. The removal
 * is forced, any remaining references to the addresses are dropped, as the
 * config is about to be handed back to the pool. No MLD leave is sent, the
 * caller is expected to have taken the interface down already.
 */
static void ipv6_config_cleanup(struct net_if *iface, struct net_if_ipv6 *ipv6)
{
	net_if_stop_rs(iface);

	/* Prefixes first, as removing one also removes the autoconf addresses
	 * generated from it.
	 */
	ipv6_prefix_rm_all(iface, ipv6);
	ipv6_addr_rm_all(iface, ipv6);
	ipv6_maddr_rm_all(iface, ipv6);

	iface_router_rm_all(iface, NET_AF_INET6);

	if (IS_ENABLED(CONFIG_NET_6LO_CONTEXT)) {
		net_6lo_iface_removed(iface);
	}

	net_ipv6_nbr_clear_cache(iface);

	ipv6_config_defaults_set(ipv6);
}

int net_if_config_ipv6_put(struct net_if *iface)
{
	int ret = 0;
	int i;

	net_if_lock(iface);

	if (!net_if_flag_is_set(iface, NET_IF_IPV6)) {
		ret = -ENOTSUP;
		goto out;
	}

	if (net_if_is_admin_up(iface)) {
		ret = -EBUSY;
		goto out;
	}

	if (!iface->config.ip.ipv6) {
		ret = -EALREADY;
		goto out;
	}

	/* Return the config to the pool in a pristine state, the next
	 * interface allocating this slot must not inherit anything from us.
	 */
	ipv6_config_cleanup(iface, iface->config.ip.ipv6);

	k_mutex_lock(&global_lock, K_FOREVER);

	for (i = 0; i < ARRAY_SIZE(ipv6_addresses); i++) {
		if (ipv6_addresses[i].iface != iface) {
			continue;
		}

		iface->config.ip.ipv6 = NULL;
		ipv6_addresses[i].iface = NULL;

		k_mutex_unlock(&global_lock);
		goto out;
	}

	k_mutex_unlock(&global_lock);

	ret = -ESRCH;
out:
	net_if_unlock(iface);

	return ret;
}

#if defined(CONFIG_NET_NATIVE_IPV6)
#if defined(CONFIG_NET_IPV6_MLD)
static void join_mcast_allnodes(struct net_if *iface)
{
	struct net_if_mcast_addr *maddr;
	struct net_in6_addr addr;
	int ret;

	if (iface->config.ip.ipv6 == NULL) {
		return;
	}

	net_ipv6_addr_create_ll_allnodes_mcast(&addr);

	maddr = net_if_ipv6_maddr_lookup(&addr, &iface);
	if (maddr != NULL) {
		/* Address already present. */
		return;
	}

	ret = net_ipv6_mld_join(iface, &addr);
	if (ret < 0 && ret != -ENETDOWN) {
		NET_ERR("Cannot join all nodes address %s for %d (%d)",
			net_sprint_ipv6_addr(&addr),
			net_if_get_by_iface(iface), ret);
	}
}

static void join_mcast_solicit_node(struct net_if *iface,
				    struct net_in6_addr *my_addr)
{
	struct net_if_mcast_addr *maddr;
	struct net_in6_addr addr;
	int ret;

	if (iface->config.ip.ipv6 == NULL) {
		return;
	}

	/* Join to needed multicast groups, RFC 4291 ch 2.8 */
	net_ipv6_addr_create_solicited_node(my_addr, &addr);

	maddr = net_if_ipv6_maddr_lookup(&addr, &iface);
	if (maddr != NULL) {
		/* Address already present. */
		return;
	}

	ret = net_ipv6_mld_join(iface, &addr);
	if (ret < 0) {
		if (ret != -ENETDOWN) {
			NET_ERR("Cannot join solicit node address %s for %d (%d)",
				net_sprint_ipv6_addr(&addr),
				net_if_get_by_iface(iface), ret);
		}
	} else {
		NET_DBG("Join solicit node address %s (ifindex %d)",
			net_sprint_ipv6_addr(&addr),
			net_if_get_by_iface(iface));
	}
}

static void leave_mcast_all(struct net_if *iface)
{
	struct net_if_ipv6 *ipv6 = iface->config.ip.ipv6;
	int i;

	if (!ipv6) {
		return;
	}

	for (i = 0; i < NET_IF_MAX_IPV6_MADDR; i++) {
		if (!ipv6->mcast[i].is_used ||
		    !ipv6->mcast[i].is_joined) {
			continue;
		}

		net_ipv6_mld_send_leave(iface, &ipv6->mcast[i]);
	}
}

static void join_mcast_nodes(struct net_if *iface, struct net_in6_addr *addr)
{
	enum net_l2_flags flags = 0;

	if (iface->config.ip.ipv6 == NULL) {
		return;
	}

	flags = l2_flags_get(iface);
	if (flags & NET_L2_MULTICAST) {
		join_mcast_allnodes(iface);

		if (!(flags & NET_L2_MULTICAST_SKIP_JOIN_SOLICIT_NODE)) {
			join_mcast_solicit_node(iface, addr);
		}
	}
}
#else
#define join_mcast_allnodes(...)
#define join_mcast_solicit_node(...)
#define leave_mcast_all(...)
#define join_mcast_nodes(...)
#endif /* CONFIG_NET_IPV6_MLD */

static struct net_if_addr *ipv6_addr_find(struct net_if *iface, const struct net_in6_addr *addr);

/* Generate and add the interface's link-local address. This is run on interface
 * bring-up regardless of DAD: with DAD it is the address DAD is started for,
 * without DAD it is the only thing that adds the link-local address. Returns the
 * added address, or NULL on error. Must be called without the interface lock
 * held because adding the address may start DAD and transmit packets.
 */
static struct net_if_addr *iface_ipv6_lladdr_add(struct net_if *iface)
{
	struct net_if_ipv6 *ipv6;
	struct net_in6_addr addr = { };
	struct net_if_addr *ifaddr = NULL;
	int ret;

	net_if_lock(iface);

	ret = net_if_config_ipv6_get(iface, &ipv6);
	if (ret < 0) {
		if (ret != -ENOTSUP) {
			NET_WARN("Cannot autoconfigure IPv6, config is not valid.");
		}

		goto out;
	}

	if (ipv6 == NULL) {
		goto out;
	}

	ret = net_ipv6_addr_generate_iid(iface, NULL,
					 COND_CODE_1(CONFIG_NET_IPV6_IID_STABLE,
						     ((uint8_t *)&ipv6->network_counter),
						     (NULL)),
					 COND_CODE_1(CONFIG_NET_IPV6_IID_STABLE,
						     (sizeof(ipv6->network_counter)),
						     (0U)),
					 COND_CODE_1(CONFIG_NET_IPV6_IID_STABLE,
						     (COND_CODE_1(CONFIG_NET_IPV6_DAD,
								  (ipv6->iid ?
								   ipv6->iid->dad_count : 0U),
								  (0U))),
						     (0U)),
					 &addr,
					 net_if_get_link_addr(iface));
	if (ret < 0) {
		NET_WARN("IPv6 IID generation issue (%d)", ret);
		goto out;
	}

	/* Address addition starts DAD and transmits after dropping its own lock. */
	net_if_unlock(iface);

	ifaddr = net_if_ipv6_addr_add(iface, &addr, NET_ADDR_AUTOCONF, 0);
	if (ifaddr == NULL) {
		NET_ERR("Cannot add %s address to interface %p",
			net_sprint_ipv6_addr(&addr), iface);
		return NULL;
	}

#if defined(CONFIG_NET_IPV6_IID_STABLE)
	net_if_lock(iface);

	ipv6 = iface->config.ip.ipv6;
	if (ipv6 != NULL && ipv6_addr_find(iface, &addr) == ifaddr) {
		ipv6->iid = ifaddr;
	}

	net_if_unlock(iface);
#endif /* CONFIG_NET_IPV6_IID_STABLE */

	return ifaddr;

out:
	net_if_unlock(iface);

	return ifaddr;
}

#if defined(CONFIG_NET_IPV6_DAD)
#define DAD_TIMEOUT 100U /* ms */

/* How many times sending the solicitation may fail before the address is given
 * up on. The failure is a local one, a buffer or a neighbour cache entry that
 * could not be had, so it is worth waiting out; but not forever, and never by
 * using an address whose uniqueness was never asked about.
 */
#define DAD_MAX_TX_FAILURES 3U

static void dad_queue(struct net_if_addr *ifaddr)
{
	ifaddr->dad_start = k_uptime_get_32();

	k_mutex_lock(&global_lock, K_FOREVER);

	/* The address can be released while its timer is handled. The release
	 * clears is_used before it takes this lock to unlink the node, so either
	 * this sees the release or the release unlinks what is added here.
	 */
	if (!ifaddr->is_used) {
		k_mutex_unlock(&global_lock);
		return;
	}

	sys_slist_find_and_remove(&active_dad_timers, &ifaddr->dad_node);
	sys_slist_append(&active_dad_timers, &ifaddr->dad_node);
	k_mutex_unlock(&global_lock);

	/* FUTURE: use schedule, not reschedule. */
	if (!k_work_delayable_remaining_get(&dad_timer)) {
		net_work_reschedule(&dad_timer, K_MSEC(DAD_TIMEOUT));
	}
}

static void dad_expired(struct net_if_addr *ifaddr)
{
	struct net_if *iface;

	/* The address can be removed while this runs without the lock, as
	 * the entry has already left active_dad_timers, which is where
	 * net_if_ipv6_addr_rm() looks for it. Leave a freed slot alone
	 * rather than working on it or putting it back on the timer list.
	 * It can also be freed after this check, so the places that change
	 * the address look again.
	 */
	if (!ifaddr->is_used) {
		return;
	}

	iface = net_if_get_by_index(ifaddr->ifindex);

	if (ifaddr->dad_tx_failures > 0U) {
		/* Nothing was ever asked, so nothing has answered and
		 * the address is no more known to be unique than it was
		 * to start with. Ask again.
		 */
		if (iface != NULL &&
		    net_ipv6_start_dad(iface, ifaddr) == 0) {
			ifaddr->dad_tx_failures = 0U;
			dad_queue(ifaddr);
			return;
		}

		/* A solicitation that was built but could not be sent
		 * leaves an entry for our own address in the
		 * neighbour cache, and nothing reclaims an incomplete
		 * one: only stale entries are evicted, and the reply
		 * timer is armed only for a solicitation that has a
		 * packet pending behind it. A failure would cost a
		 * cache slot for good, and a cache with no slot left
		 * is one of the two ways the send fails to begin
		 * with.
		 */
		if (iface != NULL) {
			net_ipv6_nbr_rm(iface,
					&ifaddr->address.in6_addr);
		}

		ifaddr->dad_tx_failures++;

		if (ifaddr->dad_tx_failures < DAD_MAX_TX_FAILURES) {
			dad_queue(ifaddr);
			return;
		}

		NET_ERR("Cannot send DAD query for %s at interface %d, "
			"leaving it tentative",
			net_sprint_ipv6_addr(&ifaddr->address.in6_addr),
			ifaddr->ifindex);
		return;
	}

	NET_DBG("DAD succeeded for %s at interface %d",
		net_sprint_ipv6_addr(&ifaddr->address.in6_addr),
		ifaddr->ifindex);

	if (iface == NULL) {
		return;
	}

	net_if_lock(iface);

	if (!ifaddr->is_used) {
		net_if_unlock(iface);
		return;
	}

	ifaddr_set_valid(ifaddr);
	net_if_unlock(iface);

	net_mgmt_event_notify_with_info(NET_EVENT_IPV6_DAD_SUCCEED,
					iface,
					&ifaddr->address.in6_addr,
					sizeof(struct net_in6_addr));

	/* The address gets added to neighbor cache which is not
	 * needed in this case as the address is our own one.
	 */
	net_ipv6_nbr_rm(iface, &ifaddr->address.in6_addr);

	/* Multicast groups joined so far were reported with the
	 * unspecified source, RFC 3810 ch 5.2.13.
	 */
	if (net_ipv6_is_ll_addr(&ifaddr->address.in6_addr)) {
		net_ipv6_mld_report_all(iface);
	}
}

static void dad_timeout(struct k_work *work)
{
	struct net_if_addr *ifaddr, *expired;
	int32_t delay;

	ARG_UNUSED(work);

	/* Handle one address at a time. An address that waits on a private
	 * list would cut the list short when its timer is started again, as
	 * that changes the link to the next entry.
	 */
	do {
		uint32_t current_time = k_uptime_get_32();

		expired = NULL;

		k_mutex_lock(&global_lock, K_FOREVER);

		/* DAD entries are ordered by construction.  Only the first one
		 * can have expired.
		 */
		ifaddr = SYS_SLIST_PEEK_HEAD_CONTAINER(&active_dad_timers, ifaddr, dad_node);
		if (ifaddr != NULL) {
			delay = (int32_t)(ifaddr->dad_start + DAD_TIMEOUT - current_time);
			if (delay > 0) {
				net_work_reschedule(&dad_timer, K_MSEC((uint32_t)delay));
			} else {
				/* Removing the ifaddr from active_dad_timers list */
				sys_slist_remove(&active_dad_timers, NULL, &ifaddr->dad_node);
				expired = ifaddr;
			}
		}

		k_mutex_unlock(&global_lock);

		if (expired != NULL) {
			dad_expired(expired);
		}
	} while (expired != NULL);
}

void net_if_ipv6_start_dad(struct net_if *iface,
			   struct net_if_addr *ifaddr)
{
	ifaddr->addr_state = NET_ADDR_TENTATIVE;

	if (net_if_is_up(iface)) {
		NET_DBG("Interface %p ll addr %s tentative IPv6 addr %s",
			iface,
			net_sprint_ll_addr(
					   net_if_get_link_addr(iface)->addr,
					   net_if_get_link_addr(iface)->len),
			net_sprint_ipv6_addr(&ifaddr->address.in6_addr));

		ifaddr->dad_count = 1U;
		ifaddr->ifindex = net_if_get_by_iface(iface);

		if (net_ipv6_start_dad(iface, ifaddr) != 0) {
			/* Remembered rather than only logged: the timer that
			 * fires next has to know that nothing was asked, or it
			 * would take the silence that follows for an answer.
			 */
			NET_WARN("Interface %p cannot send DAD query for %s yet",
				 iface,
				 net_sprint_ipv6_addr(&ifaddr->address.in6_addr));
			/* Drop the neighbour cache entry the attempt may have
			 * left behind, as dad_timeout() does for the ones
			 * that follow.
			 */
			net_ipv6_nbr_rm(iface, &ifaddr->address.in6_addr);
			ifaddr->dad_tx_failures = 1U;
		} else {
			ifaddr->dad_tx_failures = 0U;
		}

		dad_queue(ifaddr);
	} else {
		NET_DBG("Interface %p is down, starting DAD for %s later.",
			iface,
			net_sprint_ipv6_addr(&ifaddr->address.in6_addr));
	}
}

void net_if_start_dad(struct net_if *iface)
{
	struct net_if_addr *ifaddr, *next, *lladdr;
	struct net_if_ipv6 *ipv6;
	sys_slist_t dad_needed;

	NET_DBG("Starting DAD for iface %d", net_if_get_by_iface(iface));

	/* Add the link-local address. This also configures IPv6 on the
	 * interface. As the interface is up, the address add starts DAD for it
	 * directly, so it is skipped in the loop below. Do this without holding
	 * the interface lock because DAD transmits and can lock other interfaces.
	 */
	lladdr = iface_ipv6_lladdr_add(iface);

	net_if_lock(iface);

	ipv6 = iface->config.ip.ipv6;
	if (ipv6 == NULL) {
		goto out;
	}

	/* Start DAD for all the addresses that were added earlier when
	 * the interface was down.
	 */
	sys_slist_init(&dad_needed);

	ARRAY_FOR_EACH(ipv6->unicast, i) {
		if (!ipv6->unicast[i].is_used ||
		    ipv6->unicast[i].address.family != NET_AF_INET6 ||
		    &ipv6->unicast[i] == lladdr ||
		    net_ipv6_is_addr_loopback(
			    &ipv6->unicast[i].address.in6_addr)) {
			continue;
		}

		sys_slist_prepend(&dad_needed, &ipv6->unicast[i].dad_need_node);
	}

	net_if_unlock(iface);

	/* Start DAD for all the addresses without holding the iface lock
	 * to avoid any possible mutex deadlock issues.
	 */
	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&dad_needed,
					  ifaddr, next, dad_need_node) {
		net_if_ipv6_start_dad(iface, ifaddr);
	}

	return;

out:
	net_if_unlock(iface);
}

void net_if_ipv6_dad_failed(struct net_if *iface, const struct net_in6_addr *addr)
{
	struct net_if_addr *ifaddr;
	uint32_t timeout, preferred_lifetime;

	net_if_lock(iface);

	ifaddr = net_if_ipv6_addr_lookup(addr, &iface);
	if (!ifaddr) {
		NET_ERR("Cannot find %s address in interface %p",
			net_sprint_ipv6_addr(addr), iface);
		goto out;
	}

	if (IS_ENABLED(CONFIG_NET_IPV6_IID_STABLE) || IS_ENABLED(CONFIG_NET_IPV6_PE)) {
		ifaddr->dad_count++;
	}

	if (IS_ENABLED(CONFIG_NET_IPV6_PE)) {
		timeout = COND_CODE_1(CONFIG_NET_IPV6_PE,
				      (ifaddr->addr_timeout), (0));
		preferred_lifetime = COND_CODE_1(CONFIG_NET_IPV6_PE,
						 (ifaddr->addr_preferred_lifetime), (0U));

		if (!net_ipv6_pe_check_dad(ifaddr->dad_count)) {
			NET_ERR("Cannot generate PE address for interface %p",
				iface);
			iface->pe_enabled = false;
			net_mgmt_event_notify(NET_EVENT_IPV6_PE_DISABLED, iface);
		}
	}

	net_mgmt_event_notify_with_info(NET_EVENT_IPV6_DAD_FAILED, iface,
					&ifaddr->address.in6_addr,
					sizeof(struct net_in6_addr));

	/* The old address needs to be removed from the interface before we can
	 * start new DAD for the new PE address as the amount of address slots
	 * is limited.
	 */
	net_if_ipv6_addr_rm(iface, addr);

	if (IS_ENABLED(CONFIG_NET_IPV6_PE) && iface->pe_enabled) {
		net_if_unlock(iface);

		net_ipv6_pe_start(iface, addr, timeout, preferred_lifetime);
		return;
	}

out:
	net_if_unlock(iface);
}

static inline void iface_ipv6_dad_init(void)
{
	k_work_init_delayable(&dad_timer, dad_timeout);
	sys_slist_init(&active_dad_timers);
}

#else
#define net_if_ipv6_start_dad(...)
#define iface_ipv6_dad_init(...)
#endif /* CONFIG_NET_IPV6_DAD */

#if defined(CONFIG_NET_IPV6_ND)
#define RS_TIMEOUT (CONFIG_NET_IPV6_RS_TIMEOUT * MSEC_PER_SEC)
#define RS_COUNT 3

/* The interface lock is not held while the packet is sent, so net_if_stop_rs()
 * can run at any time. Check rs_active before sending and again before the
 * interface is put back on the list of active timers.
 */
static void rs_send(struct net_if *iface, struct net_if_ipv6 *ipv6)
{
	if (!ipv6->rs_active || net_if_flag_is_set(iface, NET_IF_IPV6_NO_ND)) {
		return;
	}

	NET_DBG("Starting ND/RS for iface %d", net_if_get_by_iface(iface));

	if (!net_ipv6_start_rs(iface)) {
		ipv6->rs_start = k_uptime_get_32();

		k_mutex_lock(&global_lock, K_FOREVER);

		if (!ipv6->rs_active) {
			k_mutex_unlock(&global_lock);
			return;
		}

		/* Make sure that the RS timer is not in the list twice */
		(void)sys_slist_find_and_remove(&active_rs_timers, &ipv6->rs_node);
		sys_slist_append(&active_rs_timers, &ipv6->rs_node);

		k_mutex_unlock(&global_lock);

		/* FUTURE: use schedule, not reschedule. */
		if (!k_work_delayable_remaining_get(&rs_timer)) {
			net_work_reschedule(&rs_timer, K_MSEC(RS_TIMEOUT));
		}
	}
}

/* rs_send() puts the node back on active_rs_timers. */
static void rs_expired(struct net_if_ipv6 *ipv6)
{
	struct net_if *iface = NULL;

	/* net_if_stop_rs() can run now, and the config can be released. Count
	 * only while the solicitations are active.
	 */
	k_mutex_lock(&global_lock, K_FOREVER);

	if (!ipv6->rs_active) {
		k_mutex_unlock(&global_lock);
		return;
	}

	/* Did not receive RA yet. */
	ipv6->rs_count++;

	k_mutex_unlock(&global_lock);

	STRUCT_SECTION_FOREACH(net_if, tmp) {
		if (tmp->config.ip.ipv6 == ipv6) {
			iface = tmp;
			break;
		}
	}

	if (iface) {
		NET_DBG("RS no respond iface %d count %d",
			net_if_get_by_iface(iface), ipv6->rs_count);
		if (ipv6->rs_count < RS_COUNT) {
			rs_send(iface, ipv6);
		}
	} else {
		NET_DBG("Interface IPv6 config %p not found", ipv6);
	}
}

static void rs_timeout(struct k_work *work)
{
	struct net_if_ipv6 *ipv6, *expired;
	int32_t delay;

	ARG_UNUSED(work);

	/* Handle one entry at a time. An entry that waits on a private list
	 * would cut the list short when its timer is started again, as that
	 * changes the link to the next entry.
	 */
	do {
		uint32_t current_time = k_uptime_get_32();

		expired = NULL;

		k_mutex_lock(&global_lock, K_FOREVER);

		/* RS entries are ordered by construction.  Only the first one
		 * can have expired.
		 */
		ipv6 = SYS_SLIST_PEEK_HEAD_CONTAINER(&active_rs_timers, ipv6, rs_node);
		if (ipv6 != NULL) {
			delay = (int32_t)(ipv6->rs_start + RS_TIMEOUT - current_time);
			if (delay > 0) {
				net_work_reschedule(&rs_timer, K_MSEC(delay));
			} else {
				/* Removing the ipv6 from active_rs_timers list */
				sys_slist_remove(&active_rs_timers, NULL, &ipv6->rs_node);
				expired = ipv6;
			}
		}

		k_mutex_unlock(&global_lock);

		if (expired != NULL) {
			rs_expired(expired);
		}
	} while (expired != NULL);
}

void net_if_start_rs(struct net_if *iface)
{
	struct net_if_ipv6 *ipv6;

	net_if_lock(iface);

	if (net_if_flag_is_set(iface, NET_IF_IPV6_NO_ND)) {
		goto out;
	}

	ipv6 = iface->config.ip.ipv6;
	if (!ipv6) {
		goto out;
	}

	ipv6->rs_active = true;

	net_if_unlock(iface);

	rs_send(iface, ipv6);

	return;
out:
	net_if_unlock(iface);
}

void net_if_stop_rs(struct net_if *iface)
{
	struct net_if_ipv6 *ipv6;

	net_if_lock(iface);

	ipv6 = iface->config.ip.ipv6;
	if (!ipv6) {
		goto out;
	}

	NET_DBG("Stopping ND/RS for iface %d", net_if_get_by_iface(iface));

	k_mutex_lock(&global_lock, K_FOREVER);
	ipv6->rs_active = false;
	sys_slist_find_and_remove(&active_rs_timers, &ipv6->rs_node);
	k_mutex_unlock(&global_lock);

out:
	net_if_unlock(iface);
}

static inline void iface_ipv6_nd_init(void)
{
	k_work_init_delayable(&rs_timer, rs_timeout);
	sys_slist_init(&active_rs_timers);
}

#else
#define net_if_start_rs(...)
#define net_if_stop_rs(...)
#define iface_ipv6_nd_init(...)
#endif /* CONFIG_NET_IPV6_ND */

#if defined(CONFIG_NET_IPV6_ND) && defined(CONFIG_NET_NATIVE_IPV6)

void net_if_nbr_reachability_hint(struct net_if *iface, const struct net_in6_addr *ipv6_addr)
{
	net_if_lock(iface);

	if (net_if_flag_is_set(iface, NET_IF_IPV6_NO_ND)) {
		goto out;
	}

	if (!iface->config.ip.ipv6) {
		goto out;
	}

	net_ipv6_nbr_reachability_hint(iface, ipv6_addr);

out:
	net_if_unlock(iface);
}

#endif

#if defined(CONFIG_NET_IPV6)

void net_if_ipv6_nbr_flush(struct net_if *iface)
{
	/* The neighbor cache has a lock of its own and the interface lock
	 * cannot be taken for a NULL interface anyway, so do not take it here.
	 */
	net_ipv6_nbr_clear_cache(iface);
}

bool net_if_ipv6_nbr_rm(struct net_if *iface, const struct net_in6_addr *addr)
{
	struct net_in6_addr nbr_addr;

	if (addr == NULL) {
		return false;
	}

	/* net_ipv6_nbr_rm() still takes the address by non-const pointer. */
	net_ipaddr_copy(&nbr_addr, addr);

	return net_ipv6_nbr_rm(iface, &nbr_addr);
}

#endif /* CONFIG_NET_IPV6 */

/* To be called when interface comes up so that all the non-joined multicast
 * groups are joined.
 */
static void rejoin_ipv6_mcast_groups(struct net_if *iface)
{
	struct net_if_mcast_addr *ifaddr, *next;
	struct net_if_ipv6 *ipv6;
	sys_slist_t rejoin_needed;

	sys_slist_init(&rejoin_needed);

	net_if_lock(iface);

	if (!net_if_flag_is_set(iface, NET_IF_IPV6)) {
		goto out;
	}

	if (net_if_config_ipv6_get(iface, &ipv6) < 0) {
		goto out;
	}

	/* If MLD is disabled on the interface, skip rejoining. */
	if (net_if_flag_is_set(iface, NET_IF_IPV6_NO_MLD)) {
		goto out;
	}

	/* Rejoin any mcast address present on the interface, but marked as not joined. */
	ARRAY_FOR_EACH(ipv6->mcast, i) {
		if (!ipv6->mcast[i].is_used ||
		    net_if_ipv6_maddr_is_joined(&ipv6->mcast[i])) {
			continue;
		}

		sys_slist_prepend(&rejoin_needed, &ipv6->mcast[i].rejoin_node);
	}

out:
	net_if_unlock(iface);

	/* Rejoin multicast groups without holding the iface lock to avoid any
	 * possible mutex deadlock issues.
	 */
	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&rejoin_needed,
					  ifaddr, next, rejoin_node) {
		int ret;

		ret = net_ipv6_mld_rejoin(iface, ifaddr);
		if (ret < 0) {
			NET_ERR("Cannot join mcast address %s for %d (%d)",
				net_sprint_ipv6_addr(&ifaddr->address.in6_addr),
				net_if_get_by_iface(iface), ret);
		} else {
			NET_DBG("Rejoined mcast address %s for %d",
				net_sprint_ipv6_addr(&ifaddr->address.in6_addr),
				net_if_get_by_iface(iface));
		}
	}
}

/* To be called when interface comes operational down so that multicast
 * groups are rejoined when back up.
 */
static void clear_joined_ipv6_mcast_groups(struct net_if *iface)
{
	struct net_if_ipv6 *ipv6;

	net_if_lock(iface);

	if (!net_if_flag_is_set(iface, NET_IF_IPV6)) {
		goto out;
	}

	/* If MLD is disabled on the interface, skip clearing. */
	if (net_if_flag_is_set(iface, NET_IF_IPV6_NO_MLD)) {
		goto out;
	}

	if (net_if_config_ipv6_get(iface, &ipv6) < 0) {
		goto out;
	}

	ARRAY_FOR_EACH(ipv6->mcast, i) {
		if (!ipv6->mcast[i].is_used) {
			continue;
		}

		net_if_ipv6_maddr_leave(iface, &ipv6->mcast[i]);
	}

out:
	net_if_unlock(iface);
}

static void address_expired(struct net_if_addr *ifaddr)
{
	struct net_if *iface;
	bool expired;

	NET_DBG("IPv6 address %s is expired",
		net_sprint_ipv6_addr(&ifaddr->address.in6_addr));

	iface = ipv6_ifaddr_iface_lock(ifaddr);
	if (iface == NULL) {
		return;
	}

	/* The address can be removed, replaced or refreshed after its timer
	 * expired. A refreshed address is back on the timer list, and a
	 * replacement either is on it too or has no lifetime limit.
	 */
	k_mutex_lock(&global_lock, K_FOREVER);
	expired = ifaddr->is_used && !ifaddr->is_infinite &&
		  !sys_slist_find(&active_address_lifetime_timers,
				  &ifaddr->lifetime.node, NULL);
	k_mutex_unlock(&global_lock);

	if (expired) {
		net_if_ipv6_addr_rm(iface, &ifaddr->address.in6_addr);
	}

	net_if_unlock(iface);
}

static void address_lifetime_timeout(struct k_work *work)
{
	struct net_if_addr *current, *next, *expired;
	uint32_t next_update;

	ARG_UNUSED(work);

	/* address_expired() calls net_if_ipv6_addr_rm(), which takes the
	 * interface lock. That lock is acquired before this one elsewhere, so
	 * the removals must happen with this lock released. Handle one address
	 * at a time, so that no address waits on a private list where a
	 * refresh of its timer would cut the list short.
	 */
	do {
		uint32_t current_time = k_uptime_get_32();

		expired = NULL;
		next_update = UINT32_MAX;

		k_mutex_lock(&global_lock, K_FOREVER);

		SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&active_address_lifetime_timers,
						  current, next, lifetime.node) {
			struct net_timeout *timeout = &current->lifetime;
			uint32_t this_update = net_timeout_evaluate(timeout,
								     current_time);

			if (this_update == 0U) {
				sys_slist_find_and_remove(
					&active_address_lifetime_timers,
					&current->lifetime.node);
				net_timeout_set(&current->lifetime, 0, 0);
				expired = current;
				break;
			}

			if (this_update < next_update) {
				next_update = this_update;
			}

			if (current == next) {
				break;
			}
		}

		if (expired == NULL && next_update != UINT32_MAX) {
			NET_DBG("Waiting for %d ms", (int32_t)next_update);

			net_work_reschedule(&address_lifetime_timer, K_MSEC(next_update));
		}

		k_mutex_unlock(&global_lock);

		if (expired != NULL) {
			address_expired(expired);
		}
	} while (expired != NULL);
}

#if defined(CONFIG_NET_TEST)
void net_address_lifetime_timeout(void)
{
	address_lifetime_timeout(NULL);
}
#endif

static void address_start_timer(struct net_if_addr *ifaddr, uint32_t vlifetime)
{
	/* Make sure that we do not insert the address twice to
	 * the lifetime timer list.
	 */
	sys_slist_find_and_remove(&active_address_lifetime_timers,
				  &ifaddr->lifetime.node);

	sys_slist_append(&active_address_lifetime_timers,
			 &ifaddr->lifetime.node);

	net_timeout_set(&ifaddr->lifetime, vlifetime, k_uptime_get_32());
	net_work_reschedule(&address_lifetime_timer, K_NO_WAIT);
}

void net_if_ipv6_addr_infinite_lifetime(struct net_if_addr *ifaddr)
{
	struct net_if *iface;

	/* Lock order: interface lock, then the global lock. */
	iface = ipv6_ifaddr_iface_lock(ifaddr);
	if (iface == NULL) {
		return;
	}

	k_mutex_lock(&global_lock, K_FOREVER);

	NET_DBG("Lifetime of %s is infinite", net_sprint_ipv6_addr(&ifaddr->address.in6_addr));

	/* The timer of the previous lifetime would expire the address */
	(void)sys_slist_find_and_remove(&active_address_lifetime_timers, &ifaddr->lifetime.node);
	net_timeout_set(&ifaddr->lifetime, 0, 0);

	ifaddr->is_infinite = true;

	k_mutex_unlock(&global_lock);

	net_if_unlock(iface);
}
#else /* CONFIG_NET_NATIVE_IPV6 */
#define address_start_timer(...)
#define net_if_ipv6_start_dad(...)
#define join_mcast_nodes(...)
#endif /* CONFIG_NET_NATIVE_IPV6 */

struct net_if_addr *net_if_ipv6_addr_lookup_raw(const uint8_t *addr,
						struct net_if **ret)
{
	struct net_if_addr *ifaddr = NULL;

	STRUCT_SECTION_FOREACH(net_if, iface) {
		struct net_if_ipv6 *ipv6;

		net_if_lock(iface);

		ipv6 = iface->config.ip.ipv6;
		if (!ipv6) {
			net_if_unlock(iface);
			continue;
		}

		ARRAY_FOR_EACH(ipv6->unicast, i) {
			if (!ipv6->unicast[i].is_used ||
			    ipv6->unicast[i].address.family != NET_AF_INET6) {
				continue;
			}

			if (net_ipv6_is_prefix(
				    addr,
				    ipv6->unicast[i].address.in6_addr.s6_addr,
				    128)) {

				if (ret) {
					*ret = iface;
				}

				ifaddr = &ipv6->unicast[i];

				/* If the interface is up, return the result immediately.
				 * Otherwise, keep searching and return the result only after
				 * checking there's no other interface that is up with given
				 * address.
				 */
				if (net_if_is_up(iface)) {
					net_if_unlock(iface);
					goto out;
				}
			}
		}

		net_if_unlock(iface);
	}

out:
	return ifaddr;
}

struct net_if_addr *net_if_ipv6_addr_lookup(const struct net_in6_addr *addr,
					    struct net_if **ret)
{
	return net_if_ipv6_addr_lookup_raw(addr->s6_addr, ret);
}

struct net_if_addr *net_if_ipv6_addr_lookup_by_iface_raw(struct net_if *iface,
							 const uint8_t *addr)
{
	struct net_if_addr *ifaddr = NULL;
	struct net_if_ipv6 *ipv6;

	net_if_lock(iface);

	ipv6 = iface->config.ip.ipv6;
	if (!ipv6) {
		goto out;
	}

	ARRAY_FOR_EACH(ipv6->unicast, i) {
		if (!ipv6->unicast[i].is_used ||
		    ipv6->unicast[i].address.family != NET_AF_INET6) {
			continue;
		}

		if (net_ipv6_is_prefix(
			    addr,
			    ipv6->unicast[i].address.in6_addr.s6_addr,
			    128)) {
			ifaddr = &ipv6->unicast[i];
			goto out;
		}
	}

out:
	net_if_unlock(iface);

	return ifaddr;
}

struct net_if_addr *net_if_ipv6_addr_lookup_by_iface(struct net_if *iface,
						     const struct net_in6_addr *addr)
{
	return net_if_ipv6_addr_lookup_by_iface_raw(iface, addr->s6_addr);
}

int z_impl_net_if_ipv6_addr_lookup_by_index(const struct net_in6_addr *addr)
{
	struct net_if *iface = NULL;
	struct net_if_addr *if_addr;

	if_addr = net_if_ipv6_addr_lookup(addr, &iface);
	if (!if_addr) {
		return 0;
	}

	return net_if_get_by_iface(iface);
}

#ifdef CONFIG_USERSPACE
static inline int z_vrfy_net_if_ipv6_addr_lookup_by_index(
					  const struct net_in6_addr *addr)
{
	struct net_in6_addr addr_v6;

	K_OOPS(k_usermode_from_copy(&addr_v6, (void *)addr, sizeof(addr_v6)));

	return z_impl_net_if_ipv6_addr_lookup_by_index(&addr_v6);
}
#include <zephyr/syscalls/net_if_ipv6_addr_lookup_by_index_mrsh.c>
#endif

void net_if_ipv6_addr_update_lifetime_locked(struct net_if_addr *ifaddr,
					     uint32_t vlifetime)
{
	/* Lock order: interface lock, then the global lock. */
	k_mutex_lock(&global_lock, K_FOREVER);

	NET_DBG("Updating expire time of %s by %u secs",
		net_sprint_ipv6_addr(&ifaddr->address.in6_addr),
		vlifetime);

	/* An address in DAD stays tentative until DAD completes. */
	if (ifaddr->addr_state != NET_ADDR_TENTATIVE) {
		ifaddr_set_valid(ifaddr);
	}

	address_start_timer(ifaddr, vlifetime);

	k_mutex_unlock(&global_lock);
}

void net_if_ipv6_addr_update_lifetime(struct net_if_addr *ifaddr,
				      uint32_t vlifetime)
{
	struct net_if *iface;

	iface = ipv6_ifaddr_iface_lock(ifaddr);
	if (iface == NULL) {
		return;
	}

	net_if_ipv6_addr_update_lifetime_locked(ifaddr, vlifetime);

	net_if_unlock(iface);
}

void net_if_ipv6_addr_set_deprecated_locked(struct net_if *iface, struct net_if_addr *ifaddr,
					    bool deprecated)
{
	enum net_addr_state old_state = ifaddr->addr_state;

	ifaddr->is_deprecated = deprecated;

	/* An address in DAD gets its state when DAD completes. */
	if (old_state == NET_ADDR_TENTATIVE) {
		return;
	}

	ifaddr_set_valid(ifaddr);

	if (old_state == NET_ADDR_PREFERRED && ifaddr->addr_state == NET_ADDR_DEPRECATED) {
		NET_DBG("IPv6 address %s is deprecated",
			net_sprint_ipv6_addr(&ifaddr->address.in6_addr));

		net_mgmt_event_notify_with_info(NET_EVENT_IPV6_ADDR_DEPRECATED, iface,
						&ifaddr->address.in6_addr,
						sizeof(struct net_in6_addr));
	}
}

void net_if_ipv6_addr_set_deprecated(struct net_if_addr *ifaddr, bool deprecated)
{
	struct net_if *iface;

	iface = ipv6_ifaddr_iface_lock(ifaddr);
	if (iface == NULL) {
		return;
	}

	net_if_ipv6_addr_set_deprecated_locked(iface, ifaddr, deprecated);

	net_if_unlock(iface);
}

static struct net_if_addr *ipv6_addr_find(struct net_if *iface,
					  const struct net_in6_addr *addr)
{
	struct net_if_ipv6 *ipv6 = iface->config.ip.ipv6;

	ARRAY_FOR_EACH(ipv6->unicast, i) {
		if (!ipv6->unicast[i].is_used) {
			continue;
		}

		if (net_ipv6_addr_cmp(
			    addr, &ipv6->unicast[i].address.in6_addr)) {

			return &ipv6->unicast[i];
		}
	}

	return NULL;
}

static inline void net_if_addr_init(struct net_if_addr *ifaddr,
				    const struct net_in6_addr *addr,
				    enum net_addr_type addr_type,
				    uint32_t vlifetime)
{
	ifaddr->is_used = true;
	ifaddr->is_added = true;
	ifaddr->is_temporary = false;
	ifaddr->is_deprecated = false;
	ifaddr->address.family = NET_AF_INET6;
	ifaddr->addr_type = addr_type;
	ifaddr->atomic_ref = ATOMIC_INIT(1);

	net_ipaddr_copy(&ifaddr->address.in6_addr, addr);

	/* FIXME - set the mcast addr for this node */

	if (vlifetime) {
		ifaddr->is_infinite = false;

		NET_DBG("Expiring %s in %u secs",
			net_sprint_ipv6_addr(addr),
			vlifetime);

		net_if_ipv6_addr_update_lifetime_locked(ifaddr, vlifetime);
	} else {
		ifaddr->is_infinite = true;
	}
}

struct net_if_addr *net_if_ipv6_addr_add(struct net_if *iface,
					 const struct net_in6_addr *addr,
					 enum net_addr_type addr_type,
					 uint32_t vlifetime)
{
	struct net_if_addr *ifaddr = NULL;
	struct net_if_ipv6 *ipv6;
	bool do_dad = false;
	bool join_mcast = false;

	net_if_lock(iface);

	if (net_if_config_ipv6_get(iface, &ipv6) < 0) {
		goto out;
	}

	ifaddr = ipv6_addr_find(iface, addr);
	if (ifaddr) {
		/* Address already exists, just return it but update ref count
		 * if it was not updated. This could happen if the address was
		 * added and then removed but for example an active connection
		 * was still using it. In this case we must update the ref count
		 * so that the address is not removed if the connection is closed.
		 */
		if (!ifaddr->is_added) {
			atomic_inc(&ifaddr->atomic_ref);
			ifaddr->is_added = true;
			/* Undo the demotion done on removal. An address still
			 * in DAD stays tentative until DAD completes.
			 */
			if (ifaddr->addr_state == NET_ADDR_DEPRECATED) {
				ifaddr_set_valid(ifaddr);
			}
		}

		goto out;
	}

	ARRAY_FOR_EACH(ipv6->unicast, i) {
		if (ipv6->unicast[i].is_used) {
			continue;
		}

		net_if_addr_init(&ipv6->unicast[i], addr, addr_type,
				 vlifetime);

		NET_DBG("[%zu] interface %d (%p) address %s type %s added", i,
			net_if_get_by_iface(iface), iface,
			net_sprint_ipv6_addr(addr),
			net_addr_type2str(addr_type));

		if (!(l2_flags_get(iface) & NET_L2_POINT_TO_POINT) &&
		    !net_ipv6_is_addr_loopback(addr) &&
		    !net_if_flag_is_set(iface, NET_IF_IPV6_NO_ND)) {
			/* The solicited-node multicast group must be joined
			 * regardless of DAD (RFC 4291 ch 2.8) so that the node
			 * answers neighbor solicitations for this address. The
			 * groups are joined without locks held.
			 */
			join_mcast = true;

			if (IS_ENABLED(CONFIG_NET_IPV6_DAD)) {
				do_dad = true;
			} else {
				/* Without DAD the address is usable
				 * immediately.
				 */
				ipv6->unicast[i].addr_state = NET_ADDR_PREFERRED;
			}
		} else {
			/* If DAD is not done for point-to-point links, then
			 * the address is usable immediately.
			 */
			ipv6->unicast[i].addr_state = NET_ADDR_PREFERRED;
		}

		net_mgmt_event_notify_with_info(
			NET_EVENT_IPV6_ADDR_ADD, iface,
			&ipv6->unicast[i].address.in6_addr,
			sizeof(struct net_in6_addr));

		ifaddr = &ipv6->unicast[i];
		break;
	}

	net_if_unlock(iface);

	if (ifaddr != NULL && !do_dad && net_ipv6_is_ll_addr(&ifaddr->address.in6_addr)) {
		/* Usable right away: the multicast groups joined so far were
		 * reported with the unspecified source, RFC 3810 ch 5.2.13.
		 */
		net_ipv6_mld_report_all(iface);
	}

	if (ifaddr != NULL && join_mcast) {
		/* The allnodes multicast group is only joined once as
		 * net_ipv6_mld_join() checks if we have already
		 * joined.
		 */
		join_mcast_nodes(iface, &ifaddr->address.in6_addr);

		if (do_dad) {
			/* RFC 4862 5.4.2
			 * Before sending a Neighbor Solicitation, an interface
			 * MUST join the all-nodes multicast address and the
			 * solicited-node multicast address of the tentative
			 * address. This is satisfied by the join above.
			 */
			net_if_ipv6_start_dad(iface, ifaddr);
		}
	}

	return ifaddr;

out:
	net_if_unlock(iface);

	return ifaddr;
}

bool net_if_ipv6_addr_rm(struct net_if *iface, const struct net_in6_addr *addr)
{
	struct net_if_addr *ifaddr;
	struct net_if_ipv6 *ipv6;
	bool result = true;
	int ret;

	if (iface == NULL || addr == NULL) {
		return false;
	}

	net_if_lock(iface);

	ipv6 = iface->config.ip.ipv6;
	if (!ipv6) {
		result = false;
		goto out;
	}

	ifaddr = ipv6_addr_find(iface, addr);
	if (ifaddr != NULL && !ifaddr->is_added) {
		/* The remaining references belong to the users of the
		 * address, only they may release them.
		 */
		NET_DBG("Address %s already removed",
			net_sprint_ipv6_addr(addr));
		result = false;
		goto out;
	}

	ret = net_if_addr_unref(iface, NET_AF_INET6, addr, &ifaddr);
	if (ret > 0) {
		NET_DBG("Address %s still in use (ref %d)",
			net_sprint_ipv6_addr(addr), ret);
		result = false;
		ifaddr->is_added = false;
		/* Existing users keep the address, source selection picks
		 * it only as a last resort. An address still in DAD stays
		 * tentative until DAD completes.
		 */
		if (ifaddr->addr_state == NET_ADDR_PREFERRED) {
			ifaddr->addr_state = NET_ADDR_DEPRECATED;
		}
		goto out;
	} else if (ret < 0) {
		NET_DBG("Address %s not found (%d)",
			net_sprint_ipv6_addr(addr), ret);
	}

out:
	net_if_unlock(iface);

	return result;
}

bool z_impl_net_if_ipv6_addr_add_by_index(int index,
					  const struct net_in6_addr *addr,
					  enum net_addr_type addr_type,
					  uint32_t vlifetime)
{
	struct net_if *iface;

	iface = net_if_get_by_index(index);
	if (!iface) {
		return false;
	}

	return net_if_ipv6_addr_add(iface, addr, addr_type, vlifetime) ?
		true : false;
}

#ifdef CONFIG_USERSPACE
bool z_vrfy_net_if_ipv6_addr_add_by_index(int index,
					  const struct net_in6_addr *addr,
					  enum net_addr_type addr_type,
					  uint32_t vlifetime)
{
	struct net_in6_addr addr_v6;
	struct net_if *iface;

	iface = z_vrfy_net_if_get_by_index(index);
	if (!iface) {
		return false;
	}

	K_OOPS(k_usermode_from_copy(&addr_v6, (void *)addr, sizeof(addr_v6)));

	return z_impl_net_if_ipv6_addr_add_by_index(index,
						    &addr_v6,
						    addr_type,
						    vlifetime);
}

#include <zephyr/syscalls/net_if_ipv6_addr_add_by_index_mrsh.c>
#endif /* CONFIG_USERSPACE */

bool z_impl_net_if_ipv6_addr_rm_by_index(int index,
					 const struct net_in6_addr *addr)
{
	struct net_if *iface;

	iface = net_if_get_by_index(index);
	if (!iface) {
		return false;
	}

	return net_if_ipv6_addr_rm(iface, addr);
}

#ifdef CONFIG_USERSPACE
bool z_vrfy_net_if_ipv6_addr_rm_by_index(int index,
					 const struct net_in6_addr *addr)
{
	struct net_in6_addr addr_v6;
	struct net_if *iface;

	iface = z_vrfy_net_if_get_by_index(index);
	if (!iface) {
		return false;
	}

	K_OOPS(k_usermode_from_copy(&addr_v6, (void *)addr, sizeof(addr_v6)));

	return z_impl_net_if_ipv6_addr_rm_by_index(index, &addr_v6);
}

#include <zephyr/syscalls/net_if_ipv6_addr_rm_by_index_mrsh.c>
#endif /* CONFIG_USERSPACE */

void net_if_ipv6_addr_foreach(struct net_if *iface, net_if_ip_addr_cb_t cb,
			      void *user_data)
{
	struct net_if_ipv6 *ipv6;

	if (iface == NULL) {
		return;
	}

	net_if_lock(iface);

	ipv6 = iface->config.ip.ipv6;
	if (ipv6 == NULL) {
		goto out;
	}

	ARRAY_FOR_EACH(ipv6->unicast, i) {
		struct net_if_addr *if_addr = &ipv6->unicast[i];

		if (!if_addr->is_used) {
			continue;
		}

		cb(iface, if_addr, user_data);
	}

out:
	net_if_unlock(iface);
}

struct net_if_mcast_addr *net_if_ipv6_maddr_add(struct net_if *iface,
						const struct net_in6_addr *addr)
{
	struct net_if_mcast_addr *ifmaddr = NULL;
	struct net_if_ipv6 *ipv6;
	int ret;

	if (iface == NULL || addr == NULL) {
		return NULL;
	}

	if (!net_ipv6_is_addr_mcast(addr)) {
		NET_DBG("Address %s is not a multicast address.",
			net_sprint_ipv6_addr(addr));
		return NULL;
	}

	net_if_lock(iface);

	if (net_if_config_ipv6_get(iface, &ipv6) < 0) {
		goto out;
	}

	ifmaddr = net_if_ipv6_maddr_lookup(addr, &iface);
	if (ifmaddr != NULL) {
		net_if_maddr_ref(ifmaddr);
		NET_DBG("Multicast address %s is already registered (ref %ld).",
			net_sprint_ipv6_addr(addr), atomic_get(&ifmaddr->atomic_ref));
		goto out;
	}

	ARRAY_FOR_EACH(ipv6->mcast, i) {
		if (ipv6->mcast[i].is_used) {
			continue;
		}

		ipv6->mcast[i].is_used = true;
		ipv6->mcast[i].is_joined = false;
		ipv6->mcast[i].address.family = NET_AF_INET6;
#if defined(CONFIG_NET_IPV6_MLD)
		ipv6->mcast[i].mld_resp_timeout = sys_timepoint_calc(K_FOREVER);
		ipv6->mcast[i].mld_retx_timeout = sys_timepoint_calc(K_FOREVER);
		ipv6->mcast[i].mld_retx_left = 0U;
#endif
		net_if_maddr_ref_init(&ipv6->mcast[i]);

		memcpy(&ipv6->mcast[i].address.in6_addr, addr, 16);

		ret = net_if_mcast_ip_addr_update(iface, &ipv6->mcast[i].address, true);
		if ((ret < 0) && (ret != -ENOTSUP)) {
			NET_DBG("Failed to add multicast address %s to iface %d (%p)",
				net_sprint_ipv6_addr(addr), net_if_get_by_iface(iface),
				iface);
			ipv6->mcast[i].is_used = false;
			goto out;
		}

		NET_DBG("[%zu] interface %d (%p) address %s added", i,
			net_if_get_by_iface(iface), iface,
			net_sprint_ipv6_addr(addr));

		net_mgmt_event_notify_with_info(
			NET_EVENT_IPV6_MADDR_ADD, iface,
			&ipv6->mcast[i].address.in6_addr,
			sizeof(struct net_in6_addr));

		ifmaddr = &ipv6->mcast[i];
		goto out;
	}

out:
	net_if_unlock(iface);

	return ifmaddr;
}

bool net_if_ipv6_maddr_rm(struct net_if *iface, const struct net_in6_addr *addr)
{
	bool ret = false;
	struct net_if_ipv6 *ipv6;
	int refcount;

	if (iface == NULL || addr == NULL) {
		return ret;
	}

	net_if_lock(iface);

	ipv6 = iface->config.ip.ipv6;
	if (!ipv6) {
		goto out;
	}

	ARRAY_FOR_EACH(ipv6->mcast, i) {
		if (!ipv6->mcast[i].is_used) {
			continue;
		}

		if (!net_ipv6_addr_cmp(&ipv6->mcast[i].address.in6_addr,
				       addr)) {
			continue;
		}

		refcount = net_if_maddr_unref(&ipv6->mcast[i]);
		if (refcount > 0) {
			NET_DBG("[%zu] interface %d (%p) address %s still in use (ref %ld)",
				i, net_if_get_by_iface(iface), iface,
				net_sprint_ipv6_addr(addr), atomic_get(&ipv6->mcast[i].atomic_ref));
			goto out;
		}
		if (refcount < 0) {
			/* Already released. */
			ret = true;
			goto out;
		}

		ipv6->mcast[i].is_used = false;

		(void)net_if_mcast_ip_addr_update(iface, &ipv6->mcast[i].address, false);

		NET_DBG("[%zu] interface %d (%p) address %s removed",
			i, net_if_get_by_iface(iface), iface,
			net_sprint_ipv6_addr(addr));

		net_mgmt_event_notify_with_info(
			NET_EVENT_IPV6_MADDR_DEL, iface,
			&ipv6->mcast[i].address.in6_addr,
			sizeof(struct net_in6_addr));

		ret = true;
		goto out;
	}

out:
	net_if_unlock(iface);

	return ret;
}

void net_if_ipv6_maddr_foreach(struct net_if *iface, net_if_ip_maddr_cb_t cb,
			       void *user_data)
{
	struct net_if_ipv6 *ipv6;

	if (iface == NULL || cb == NULL) {
		return;
	}

	net_if_lock(iface);

	ipv6 = iface->config.ip.ipv6;
	if (!ipv6) {
		goto out;
	}

	for (int i = 0; i < NET_IF_MAX_IPV6_MADDR; i++) {
		if (!ipv6->mcast[i].is_used) {
			continue;
		}

		cb(iface, &ipv6->mcast[i], user_data);
	}

out:
	net_if_unlock(iface);
}

struct net_if_mcast_addr *net_if_ipv6_maddr_lookup_raw(const uint8_t *maddr,
						       struct net_if **ret)
{
	struct net_if_mcast_addr *ifmaddr = NULL;

	STRUCT_SECTION_FOREACH(net_if, iface) {
		struct net_if_ipv6 *ipv6;

		if (ret && *ret && iface != *ret) {
			continue;
		}

		net_if_lock(iface);

		ipv6 = iface->config.ip.ipv6;
		if (!ipv6) {
			net_if_unlock(iface);
			continue;
		}

		ARRAY_FOR_EACH(ipv6->mcast, i) {
			if (!ipv6->mcast[i].is_used ||
			    ipv6->mcast[i].address.family != NET_AF_INET6) {
				continue;
			}

			if (net_ipv6_is_prefix(
				    maddr,
				    ipv6->mcast[i].address.in6_addr.s6_addr,
				    128)) {
				if (ret) {
					*ret = iface;
				}

				ifmaddr = &ipv6->mcast[i];
				net_if_unlock(iface);
				goto out;
			}
		}

		net_if_unlock(iface);
	}

out:
	return ifmaddr;
}

struct net_if_mcast_addr *net_if_ipv6_maddr_lookup(const struct net_in6_addr *maddr,
						   struct net_if **ret)
{
	return net_if_ipv6_maddr_lookup_raw(maddr->s6_addr, ret);
}

void net_if_ipv6_maddr_leave(struct net_if *iface, struct net_if_mcast_addr *addr)
{
	if (iface == NULL || addr == NULL) {
		return;
	}

	net_if_lock(iface);
	addr->is_joined = false;
	net_if_unlock(iface);
}

void net_if_ipv6_maddr_join(struct net_if *iface, struct net_if_mcast_addr *addr)
{
	if (iface == NULL || addr == NULL) {
		return;
	}

	net_if_lock(iface);
	addr->is_joined = true;
	net_if_unlock(iface);
}

struct net_in6_addr *net_if_ipv6_get_ll(struct net_if *iface,
				    enum net_addr_state addr_state)
{
	struct net_in6_addr *addr = NULL;
	struct net_if_ipv6 *ipv6;

	net_if_lock(iface);

	ipv6 = iface->config.ip.ipv6;
	if (!ipv6) {
		goto out;
	}

	ARRAY_FOR_EACH(ipv6->unicast, i) {
		if (!ipv6->unicast[i].is_used ||
		    (addr_state != NET_ADDR_ANY_STATE &&
		     ipv6->unicast[i].addr_state != addr_state) ||
		    ipv6->unicast[i].address.family != NET_AF_INET6) {
			continue;
		}

		if (net_ipv6_is_ll_addr(&ipv6->unicast[i].address.in6_addr)) {
			addr = &ipv6->unicast[i].address.in6_addr;
			goto out;
		}
	}

out:
	net_if_unlock(iface);

	return addr;
}

struct net_in6_addr *net_if_ipv6_get_ll_addr(enum net_addr_state state,
					 struct net_if **iface)
{
	struct net_in6_addr *addr = NULL;

	STRUCT_SECTION_FOREACH(net_if, tmp) {
		net_if_lock(tmp);

		addr = net_if_ipv6_get_ll(tmp, state);
		if (addr) {
			if (iface) {
				*iface = tmp;
			}

			net_if_unlock(tmp);
			goto out;
		}

		net_if_unlock(tmp);
	}

out:
	return addr;
}

static inline struct net_in6_addr *check_global_addr(struct net_if *iface,
						 enum net_addr_state state)
{
	struct net_if_ipv6 *ipv6 = iface->config.ip.ipv6;

	if (!ipv6) {
		return NULL;
	}

	ARRAY_FOR_EACH(ipv6->unicast, i) {
		if (!ipv6->unicast[i].is_used ||
		    (ipv6->unicast[i].addr_state != state) ||
		    ipv6->unicast[i].address.family != NET_AF_INET6) {
			continue;
		}

		if (!net_ipv6_is_ll_addr(&ipv6->unicast[i].address.in6_addr)) {
			return &ipv6->unicast[i].address.in6_addr;
		}
	}

	return NULL;
}

struct net_in6_addr *net_if_ipv6_get_global_addr(enum net_addr_state state,
					     struct net_if **iface)
{
	struct net_in6_addr *addr = NULL;

	STRUCT_SECTION_FOREACH(net_if, tmp) {
		if (iface && *iface && tmp != *iface) {
			continue;
		}

		net_if_lock(tmp);
		addr = check_global_addr(tmp, state);
		if (addr) {
			if (iface) {
				*iface = tmp;
			}

			net_if_unlock(tmp);
			goto out;
		}

		net_if_unlock(tmp);
	}

out:

	return addr;
}

#if defined(CONFIG_NET_NATIVE_IPV6)
static void remove_prefix_addresses(struct net_if *iface,
				    struct net_if_ipv6 *ipv6,
				    const struct net_in6_addr *addr,
				    uint8_t len)
{
	ARRAY_FOR_EACH(ipv6->unicast, i) {
		if (!ipv6->unicast[i].is_used ||
		    ipv6->unicast[i].address.family != NET_AF_INET6 ||
		    ipv6->unicast[i].addr_type != NET_ADDR_AUTOCONF) {
			continue;
		}

		if (net_ipv6_is_prefix(
				addr->s6_addr,
				ipv6->unicast[i].address.in6_addr.s6_addr,
				len)) {
			net_if_ipv6_addr_rm(iface,
					    &ipv6->unicast[i].address.in6_addr);
		}
	}
}

static void prefix_lifetime_expired(struct net_if_ipv6_prefix *ifprefix)
{
	struct net_if *iface = ifprefix->iface;
	bool expired;

	/* The interface is cleared when its config is released */
	if (iface == NULL) {
		return;
	}

	net_if_lock(iface);

	/* The prefix can be removed, replaced or refreshed after its timer
	 * expired. All of them clear lifetime_expired, so only a prefix that
	 * still waits for its expiry is handled.
	 */
	k_mutex_lock(&global_lock, K_FOREVER);
	expired = ifprefix->lifetime_expired;
	ifprefix->lifetime_expired = false;
	k_mutex_unlock(&global_lock);

	if (!expired) {
		goto out;
	}

	NET_DBG("Prefix %s/%d expired",
		net_sprint_ipv6_addr(&ifprefix->prefix),
		ifprefix->len);

	/* The addresses with this prefix are left alone, they have a valid
	 * lifetime of their own, RFC 4861 ch 6.3.5 and RFC 4862 ch 5.5.3.
	 */
	ifprefix->is_used = false;

	if (IS_ENABLED(CONFIG_NET_MGMT_EVENT_INFO)) {
		struct net_event_ipv6_prefix info;

		net_ipaddr_copy(&info.addr, &ifprefix->prefix);
		info.len = ifprefix->len;
		info.lifetime = 0;

		net_mgmt_event_notify_with_info(NET_EVENT_IPV6_PREFIX_DEL,
						iface,
						(const void *) &info,
						sizeof(struct net_event_ipv6_prefix));
	} else {
		net_mgmt_event_notify(NET_EVENT_IPV6_PREFIX_DEL, iface);
	}

out:
	net_if_unlock(iface);
}

static void prefix_timer_remove(struct net_if_ipv6_prefix *ifprefix)
{
	k_mutex_lock(&global_lock, K_FOREVER);

	NET_DBG("IPv6 prefix %s/%d removed",
		net_sprint_ipv6_addr(&ifprefix->prefix),
		ifprefix->len);

	sys_slist_find_and_remove(&active_prefix_lifetime_timers,
				  &ifprefix->lifetime.node);

	net_timeout_set(&ifprefix->lifetime, 0, 0);
	ifprefix->lifetime_expired = false;

	k_mutex_unlock(&global_lock);
}

void net_if_ipv6_prefix_timeout(struct net_if *iface, const struct net_in6_addr *prefix,
				uint8_t len)
{
	struct net_if_ipv6_prefix *ifprefix;

	net_if_lock(iface);

	/* Looked up with the lock held, so that the prefix cannot expire or
	 * its slot be given to another prefix before it is timed out.
	 */
	ifprefix = net_if_ipv6_prefix_lookup(iface, prefix, len);
	if (ifprefix != NULL) {
		prefix_timer_remove(ifprefix);

		/* The prefix times out now, not when its timer would fire */
		k_mutex_lock(&global_lock, K_FOREVER);
		ifprefix->lifetime_expired = true;
		k_mutex_unlock(&global_lock);

		prefix_lifetime_expired(ifprefix);
	}

	net_if_unlock(iface);
}

static void prefix_lifetime_timeout(struct k_work *work)
{
	struct net_if_ipv6_prefix *current, *next, *expired;
	uint32_t next_update;

	ARG_UNUSED(work);

	/* Handle one prefix at a time, with the lock released. A prefix that
	 * waits on a private list would cut the list short when its timer is
	 * refreshed, as that changes the link to the next entry.
	 */
	do {
		uint32_t current_time = k_uptime_get_32();

		expired = NULL;
		next_update = UINT32_MAX;

		k_mutex_lock(&global_lock, K_FOREVER);

		SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&active_prefix_lifetime_timers,
						  current, next, lifetime.node) {
			struct net_timeout *timeout = &current->lifetime;
			uint32_t this_update = net_timeout_evaluate(timeout,
								    current_time);

			if (this_update == 0U) {
				sys_slist_find_and_remove(
					&active_prefix_lifetime_timers,
					&current->lifetime.node);
				current->lifetime_expired = true;
				expired = current;
				break;
			}

			if (this_update < next_update) {
				next_update = this_update;
			}

			if (current == next) {
				break;
			}
		}

		if (expired == NULL && next_update != UINT32_MAX) {
			net_work_reschedule(&prefix_lifetime_timer, K_MSEC(next_update));
		}

		k_mutex_unlock(&global_lock);

		if (expired != NULL) {
			prefix_lifetime_expired(expired);
		}
	} while (expired != NULL);
}

static void prefix_start_timer(struct net_if_ipv6_prefix *ifprefix,
			       uint32_t lifetime)
{
	k_mutex_lock(&global_lock, K_FOREVER);

	(void)sys_slist_find_and_remove(&active_prefix_lifetime_timers,
					&ifprefix->lifetime.node);
	sys_slist_append(&active_prefix_lifetime_timers,
			 &ifprefix->lifetime.node);

	net_timeout_set(&ifprefix->lifetime, lifetime, k_uptime_get_32());
	ifprefix->lifetime_expired = false;
	net_work_reschedule(&prefix_lifetime_timer, K_NO_WAIT);

	k_mutex_unlock(&global_lock);
}

static struct net_if_ipv6_prefix *ipv6_prefix_find(struct net_if *iface,
						   const struct net_in6_addr *prefix,
						   uint8_t prefix_len)
{
	struct net_if_ipv6 *ipv6 = iface->config.ip.ipv6;

	if (!ipv6) {
		return NULL;
	}

	ARRAY_FOR_EACH(ipv6->prefix, i) {
		if (!ipv6->prefix[i].is_used) {
			continue;
		}

		if (net_ipv6_addr_cmp(prefix, &ipv6->prefix[i].prefix) &&
		    prefix_len == ipv6->prefix[i].len) {
			return &ipv6->prefix[i];
		}
	}

	return NULL;
}

static struct net_if_ipv6_prefix *ipv6_prefix_get(struct net_if_ipv6 *ipv6,
						  const struct net_in6_addr *addr)
{
	struct net_if_ipv6_prefix *prefix = NULL;

	if (ipv6 == NULL) {
		return NULL;
	}

	ARRAY_FOR_EACH(ipv6->prefix, i) {
		if (!ipv6->prefix[i].is_used) {
			continue;
		}

		if (net_ipv6_is_prefix(ipv6->prefix[i].prefix.s6_addr,
				       addr->s6_addr,
				       ipv6->prefix[i].len)) {
			if (prefix == NULL || prefix->len < ipv6->prefix[i].len) {
				prefix = &ipv6->prefix[i];
			}
		}
	}

	return prefix;
}

static void net_if_ipv6_prefix_init(struct net_if *iface,
				    struct net_if_ipv6_prefix *ifprefix,
				    const struct net_in6_addr *addr, uint8_t len,
				    uint32_t lifetime)
{
	ifprefix->is_used = true;
	ifprefix->len = len;
	ifprefix->iface = iface;
	net_ipaddr_copy(&ifprefix->prefix, addr);

	/* The expiry of the prefix that used the slot before does not apply to
	 * the new one, which has no timer yet.
	 */
	k_mutex_lock(&global_lock, K_FOREVER);
	ifprefix->lifetime_expired = false;
	k_mutex_unlock(&global_lock);

	if (lifetime == NET_IPV6_ND_INFINITE_LIFETIME) {
		ifprefix->is_infinite = true;
	} else {
		ifprefix->is_infinite = false;
	}
}

struct net_if_ipv6_prefix *net_if_ipv6_prefix_add(struct net_if *iface,
						  const struct net_in6_addr *prefix,
						  uint8_t len,
						  uint32_t lifetime)
{
	struct net_if_ipv6_prefix *ifprefix = NULL;
	struct net_if_ipv6 *ipv6;

	net_if_lock(iface);

	if (net_if_config_ipv6_get(iface, &ipv6) < 0) {
		goto out;
	}

	ifprefix = ipv6_prefix_find(iface, prefix, len);
	if (ifprefix) {
		goto out;
	}

	if (!ipv6) {
		goto out;
	}

	ARRAY_FOR_EACH(ipv6->prefix, i) {
		if (ipv6->prefix[i].is_used) {
			continue;
		}

		net_if_ipv6_prefix_init(iface, &ipv6->prefix[i], prefix,
					len, lifetime);

		NET_DBG("[%zu] interface %p prefix %s/%d added", i, iface,
			net_sprint_ipv6_addr(prefix), len);

		if (IS_ENABLED(CONFIG_NET_MGMT_EVENT_INFO)) {
			struct net_event_ipv6_prefix info;

			net_ipaddr_copy(&info.addr, prefix);
			info.len = len;
			info.lifetime = lifetime;

			net_mgmt_event_notify_with_info(NET_EVENT_IPV6_PREFIX_ADD,
							iface, (const void *) &info,
							sizeof(struct net_event_ipv6_prefix));
		} else {
			net_mgmt_event_notify(NET_EVENT_IPV6_PREFIX_ADD, iface);
		}

		ifprefix = &ipv6->prefix[i];
		goto out;
	}

out:
	net_if_unlock(iface);

	return ifprefix;
}

bool net_if_ipv6_prefix_rm(struct net_if *iface, const struct net_in6_addr *addr,
			   uint8_t len)
{
	bool ret = false;
	struct net_if_ipv6 *ipv6;

	net_if_lock(iface);

	ipv6 = iface->config.ip.ipv6;
	if (!ipv6) {
		goto out;
	}

	ARRAY_FOR_EACH(ipv6->prefix, i) {
		if (!ipv6->prefix[i].is_used) {
			continue;
		}

		if (!net_ipv6_addr_cmp(&ipv6->prefix[i].prefix, addr) ||
		    ipv6->prefix[i].len != len) {
			continue;
		}

		net_if_ipv6_prefix_unset_timer(&ipv6->prefix[i]);

		ipv6->prefix[i].is_used = false;

		/* Remove also all auto addresses if the they have the same
		 * prefix.
		 */
		remove_prefix_addresses(iface, ipv6, addr, len);

		if (IS_ENABLED(CONFIG_NET_MGMT_EVENT_INFO)) {
			struct net_event_ipv6_prefix info;

			net_ipaddr_copy(&info.addr, addr);
			info.len = len;
			info.lifetime = 0;

			net_mgmt_event_notify_with_info(NET_EVENT_IPV6_PREFIX_DEL,
							iface, (const void *) &info,
							sizeof(struct net_event_ipv6_prefix));
		} else {
			net_mgmt_event_notify(NET_EVENT_IPV6_PREFIX_DEL, iface);
		}

		ret = true;
		goto out;
	}

out:
	net_if_unlock(iface);

	return ret;
}

struct net_if_ipv6_prefix *net_if_ipv6_prefix_get(struct net_if *iface,
						  const struct net_in6_addr *addr)
{
	struct net_if_ipv6_prefix *prefix = NULL;
	struct net_if_ipv6 *ipv6;

	if (!iface) {
		iface = net_if_get_default();
	}

	if (!iface) {
		return NULL;
	}

	net_if_lock(iface);

	ipv6 = iface->config.ip.ipv6;
	if (!ipv6) {
		goto out;
	}

	prefix = ipv6_prefix_get(ipv6, addr);

out:
	if (prefix != NULL) {
		NET_DBG("Found prefix %s/%d for %s",
			net_sprint_ipv6_addr(&prefix->prefix),
			prefix->len,
			net_sprint_ipv6_addr(addr));
	} else {
		NET_DBG("No prefix found for %s",
			net_sprint_ipv6_addr(addr));
	}

	net_if_unlock(iface);

	return prefix;
}

struct net_if_ipv6_prefix *net_if_ipv6_prefix_lookup(struct net_if *iface,
						     const struct net_in6_addr *addr,
						     uint8_t len)
{
	struct net_if_ipv6_prefix *prefix = NULL;
	struct net_if_ipv6 *ipv6;

	net_if_lock(iface);

	ipv6 = iface->config.ip.ipv6;
	if (!ipv6) {
		goto out;
	}

	ARRAY_FOR_EACH(ipv6->prefix, i) {
		if (!ipv6->prefix[i].is_used || ipv6->prefix[i].len != len) {
			continue;
		}

		if (net_ipv6_is_prefix(ipv6->prefix[i].prefix.s6_addr,
				       addr->s6_addr, len)) {
			prefix = &ipv6->prefix[i];
			goto out;
		}
	}

out:
	net_if_unlock(iface);

	return prefix;
}

bool net_if_ipv6_addr_onlink(struct net_if **iface, const struct net_in6_addr *addr)
{
	struct net_if *best_iface = NULL;
	uint8_t best_len = 0U;

	STRUCT_SECTION_FOREACH(net_if, tmp) {
		struct net_if_ipv6 *ipv6;

		if (iface && *iface && *iface != tmp) {
			continue;
		}

		net_if_lock(tmp);

		ipv6 = tmp->config.ip.ipv6;
		if (!ipv6) {
			net_if_unlock(tmp);
			continue;
		}

		ARRAY_FOR_EACH(ipv6->prefix, i) {
			uint8_t plen;

			if (!ipv6->prefix[i].is_used) {
				continue;
			}

			plen = ipv6->prefix[i].len;
			if (plen <= best_len) {
				continue;
			}

			if (net_ipv6_is_prefix(ipv6->prefix[i].prefix.s6_addr,
					       addr->s6_addr, plen)) {
				best_len = plen;
				best_iface = tmp;
			}
		}

		net_if_unlock(tmp);
	}

	if (best_iface != NULL) {
		if (iface != NULL) {
			*iface = best_iface;
		}
		return true;
	}

	return false;
}

void net_if_ipv6_prefix_set_timer(struct net_if_ipv6_prefix *prefix,
				  uint32_t lifetime)
{
	/* No need to set a timer for infinite timeout */
	if (lifetime == 0xffffffff) {
		return;
	}

	NET_DBG("Prefix lifetime %u sec", lifetime);

	prefix_start_timer(prefix, lifetime);
}

void net_if_ipv6_prefix_unset_timer(struct net_if_ipv6_prefix *prefix)
{
	if (!prefix->is_used) {
		return;
	}

	prefix_timer_remove(prefix);
}

#if defined(CONFIG_NET_IPV6_ND_RA_TX)
int net_if_ipv6_prefix_set_advertise(struct net_if *iface,
				     const struct net_in6_addr *prefix,
				     uint8_t len, bool advertise)
{
	struct net_if_ipv6_prefix *ifprefix;
	bool send_ra = false;
	int ret = -ENOENT;

	net_if_lock(iface);

	ifprefix = net_if_ipv6_prefix_lookup(iface, prefix, len);
	if (ifprefix == NULL) {
		goto out;
	}

	ifprefix->is_advertised = advertise;
	ret = 0;

	send_ra = advertise && iface->config.ip.ipv6 != NULL &&
		  iface->config.ip.ipv6->is_router && net_if_is_up(iface);

out:
	net_if_unlock(iface);

	/* Send an advertisement immediately so that downstream hosts pick up
	 * the change without waiting for the periodic timer. This is done
	 * without holding net_if_lock() as the TX path may need to take the
	 * lock of another interface (ABBA).
	 */
	if (send_ra) {
		(void)net_ipv6_send_ra(iface, NULL);
	}

	return ret;
}

int net_if_ipv6_router_start(struct net_if *iface)
{
	struct net_in6_addr all_routers;
	struct net_if_ipv6 *ipv6;
	bool iface_up;
	int ret = 0;

	net_if_lock(iface);

	ipv6 = iface->config.ip.ipv6;
	if (ipv6 == NULL) {
		net_if_unlock(iface);
		return -ENOTSUP;
	}

	ipv6->is_router = true;
	iface_up = net_if_is_up(iface);

	net_if_unlock(iface);

	net_ipv6_ra_update_timer();

	/* Join the all-routers multicast group (ff02::2) so that the interface
	 * receives Router Solicitations from downstream hosts and can answer
	 * them with a Router Advertisement (RFC 4861 ch. 2.2 and 6.2.6).
	 *
	 * This is done without holding net_if_lock(): net_ipv6_mld_join()
	 * transmits an MLD report whose TX path locks other interfaces, so
	 * joining under the lock could deadlock (ABBA). net_ipv6_mld_join() is
	 * idempotent, so no explicit "already joined" check is needed.
	 */
	net_ipv6_addr_create_ll_allrouters_mcast(&all_routers);
	ret = net_ipv6_mld_join(iface, &all_routers);
	if (ret == -ENOTSUP) {
		/* MLD compiled out: still register the address locally so that
		 * solicitations to it are accepted.
		 */
		(void)net_if_ipv6_maddr_add(iface, &all_routers);
		ret = 0;
	} else if (ret < 0 && ret != -ENETDOWN) {
		NET_ERR("Cannot join all routers address for %d (%d)",
			net_if_get_by_iface(iface), ret);
	} else {
		ret = 0;
	}

	if (iface_up) {
		(void)net_ipv6_send_ra(iface, NULL);
	}

	return ret;
}

int net_if_ipv6_router_stop(struct net_if *iface)
{
	struct net_in6_addr all_routers;
	struct net_if_ipv6 *ipv6;

	net_if_lock(iface);

	ipv6 = iface->config.ip.ipv6;
	if (ipv6 == NULL) {
		net_if_unlock(iface);
		return -ENOTSUP;
	}

	ipv6->is_router = false;
	ipv6->ra_pending_at = 0;

	net_if_unlock(iface);

	net_ipv6_ra_update_timer();

	/* Leave the all-routers multicast group joined in router_start().
	 * Done without net_if_lock() held for the same ABBA reason as the join
	 * above (net_ipv6_mld_leave() transmits an MLD report).
	 */
	net_ipv6_addr_create_ll_allrouters_mcast(&all_routers);
	if (net_ipv6_mld_leave(iface, &all_routers) == -ENOTSUP) {
		(void)net_if_ipv6_maddr_rm(iface, &all_routers);
	}

	return 0;
}
#endif /* CONFIG_NET_IPV6_ND_RA_TX */

struct net_if_router *net_if_ipv6_router_lookup(struct net_if *iface,
						const struct net_in6_addr *addr)
{
	return iface_router_lookup(iface, NET_AF_INET6, addr);
}

struct net_if_router *net_if_ipv6_router_find_default(struct net_if *iface,
						      const struct net_in6_addr *addr)
{
	return iface_router_find_default(iface, NET_AF_INET6, addr);
}

void net_if_ipv6_router_update_lifetime(struct net_if_router *router,
					uint16_t lifetime)
{
	NET_DBG("Updating expire time of %s by %u secs",
		net_sprint_ipv6_addr(&router->address.in6_addr),
		lifetime);

	router->life_start = k_uptime_get_32();
	router->lifetime = lifetime;

	iface_router_update_timer(router->life_start);
}

struct net_if_router *net_if_ipv6_router_add(struct net_if *iface,
					     const struct net_in6_addr *addr,
					     bool is_default,
					     uint16_t lifetime)
{
	return iface_router_add(iface, NET_AF_INET6, addr, is_default, lifetime);
}

bool net_if_ipv6_router_rm(struct net_if_router *router)
{
	return iface_router_rm(router);
}

uint8_t net_if_ipv6_get_mcast_hop_limit(struct net_if *iface)
{
	int ret = 0;

	net_if_lock(iface);

	if (net_if_config_ipv6_get(iface, NULL) < 0) {
		goto out;
	}

	if (!iface->config.ip.ipv6) {
		goto out;
	}

	ret = iface->config.ip.ipv6->mcast_hop_limit;
out:
	net_if_unlock(iface);

	return ret;
}

void net_if_ipv6_set_mcast_hop_limit(struct net_if *iface, uint8_t hop_limit)
{
	net_if_lock(iface);

	if (net_if_config_ipv6_get(iface, NULL) < 0) {
		goto out;
	}

	if (!iface->config.ip.ipv6) {
		goto out;
	}

	iface->config.ip.ipv6->mcast_hop_limit = hop_limit;
out:
	net_if_unlock(iface);
}

uint8_t net_if_ipv6_get_hop_limit(struct net_if *iface)
{
	int ret = 0;

	net_if_lock(iface);

	if (net_if_config_ipv6_get(iface, NULL) < 0) {
		goto out;
	}

	if (!iface->config.ip.ipv6) {
		goto out;
	}

	ret = iface->config.ip.ipv6->hop_limit;
out:
	net_if_unlock(iface);

	return ret;
}

void net_if_ipv6_set_hop_limit(struct net_if *iface, uint8_t hop_limit)
{
	net_if_lock(iface);

	if (net_if_config_ipv6_get(iface, NULL) < 0) {
		goto out;
	}

	if (!iface->config.ip.ipv6) {
		goto out;
	}

	iface->config.ip.ipv6->hop_limit = hop_limit;
out:
	net_if_unlock(iface);
}

#endif /* CONFIG_NET_NATIVE_IPV6 */

static uint8_t get_diff_ipv6(const struct net_in6_addr *src,
			  const struct net_in6_addr *dst)
{
	return get_ipaddr_diff((const uint8_t *)src, (const uint8_t *)dst, 16);
}

static inline bool is_proper_ipv6_address(struct net_if_addr *addr)
{
	if (addr->is_used && addr->address.family == NET_AF_INET6 &&
	    !net_ipv6_is_ll_addr(&addr->address.in6_addr)) {
		if (addr->addr_state == NET_ADDR_PREFERRED ||
		    addr->addr_state == NET_ADDR_DEPRECATED) {
			return true;
		}
	}

	return false;
}

static bool use_public_address(bool prefer_public, bool is_temporary,
			       int flags)
{
	if (IS_ENABLED(CONFIG_NET_IPV6_PE)) {
		if (!prefer_public && is_temporary) {

			/* Allow socket to override the kconfig option */
			if (flags & ZSOCK_IPV6_PREFER_SRC_PUBLIC) {
				return true;
			}

			return false;
		}
	}

	if (flags & ZSOCK_IPV6_PREFER_SRC_TMP) {
		return false;
	}

	return true;
}

static struct net_in6_addr *net_if_ipv6_get_best_match(struct net_if *iface,
						       const struct net_in6_addr *dst,
						       uint8_t prefix_len, uint8_t *best_so_far,
						       int flags, bool vpn_subnet_only)
{
	enum net_addr_state addr_state = NET_ADDR_ANY_STATE;
	struct net_if_ipv6 *ipv6 = iface->config.ip.ipv6;
	struct net_if_addr *public_addr = NULL;
	struct net_in6_addr *src = NULL;
	uint8_t public_addr_len = 0;
	struct net_in6_addr *temp_addr = NULL;
	uint8_t len, temp_addr_len = 0;
	bool ret;

	if (!net_if_is_up(iface)) {
		return src;
	}

	net_if_lock(iface);

	ipv6 = iface->config.ip.ipv6;
	if (!ipv6) {
		goto out;
	}

	ARRAY_FOR_EACH(ipv6->unicast, i) {
		if (!is_proper_ipv6_address(&ipv6->unicast[i])) {
			continue;
		}

		if (IS_ENABLED(CONFIG_NET_VPN) && vpn_subnet_only) {
			/* An address of a VPN interface is used only for destinations in
			 * its own subnet. Without this, the longest prefix match can pick
			 * the tunnel address for a destination on another network, the
			 * VPN peer endpoint included, which typically is not desired.
			 */
#if defined(CONFIG_NET_NATIVE_IPV6)
			if (net_if_l2(iface) == &NET_L2_GET_NAME(VIRTUAL) &&
			    (net_virtual_get_iface_capabilities(iface) &
			     VIRTUAL_INTERFACE_VPN) != 0U) {
				struct net_if_ipv6_prefix *prefix;
				uint8_t match_prefix_len = 64U;

				prefix = ipv6_prefix_get(ipv6,
							 &ipv6->unicast[i].address.in6_addr);
				if (prefix != NULL) {
					match_prefix_len = prefix->len;
				}

				if (!net_ipv6_is_prefix(
					    (const uint8_t *)&ipv6->unicast[i].address.in6_addr,
					    (const uint8_t *)dst,
					    match_prefix_len)) {
					/* Skip this address as it is no match */
					continue;
				}
			}
#endif /* CONFIG_NET_NATIVE_IPV6 */
		}

		len = get_diff_ipv6(dst, &ipv6->unicast[i].address.in6_addr);
		if (len >= prefix_len) {
			len = prefix_len;
		}

		if (ipv6->unicast[i].addr_state == NET_ADDR_DEPRECATED &&
		    addr_state == NET_ADDR_PREFERRED) {
			/* We have a preferred address and a deprecated
			 * address. We prefer always the preferred address
			 * over the deprecated address.
			 * See RFC 6724 chapter 5.
			 */
			NET_DBG("skipping deprecated address %s",
				net_sprint_ipv6_addr(&ipv6->unicast[i].address.in6_addr));
			continue;
		}

		if (len >= *best_so_far ||
		    (ipv6->unicast[i].addr_state == NET_ADDR_PREFERRED &&
		     addr_state == NET_ADDR_DEPRECATED)) {
			/* Currently we have best deprecated address, but
			 * should now choose the preferred address regardless
			 * of the length.
			 */

			/* Mesh local address can only be selected for the same
			 * subnet.
			 */
			if (ipv6->unicast[i].is_mesh_local && len < 64 &&
			    !net_ipv6_is_addr_mcast_mesh(dst)) {
				continue;
			}

			addr_state = ipv6->unicast[i].addr_state;

			NET_DBG("[%zd] Checking %s (%s) dst %s/%d", i,
				net_sprint_ipv6_addr(&ipv6->unicast[i].address.in6_addr),
				addr_state == NET_ADDR_PREFERRED ? "preferred" :
				addr_state == NET_ADDR_DEPRECATED ? "deprecated" : "?",
				net_sprint_ipv6_addr(dst), prefix_len);

			ret = use_public_address(iface->pe_prefer_public,
						 ipv6->unicast[i].is_temporary,
						 flags);
			if (!ret) {
				temp_addr = &ipv6->unicast[i].address.in6_addr;
				temp_addr_len = len;

				*best_so_far = len;
				src = &ipv6->unicast[i].address.in6_addr;
				continue;
			}

			if (!ipv6->unicast[i].is_temporary) {
				public_addr = &ipv6->unicast[i];
				public_addr_len = len;
			}

			*best_so_far = len;
			src = &ipv6->unicast[i].address.in6_addr;
		}
	}

	if (IS_ENABLED(CONFIG_NET_IPV6_PE) && !iface->pe_prefer_public && temp_addr) {
		if (temp_addr_len >= *best_so_far) {
			*best_so_far = temp_addr_len;
			src = temp_addr;
		}
	} else {
		/* By default prefer always public address if found */
		if (flags & ZSOCK_IPV6_PREFER_SRC_PUBLIC) {
use_public:
			if (public_addr &&
			    !net_ipv6_addr_cmp(&public_addr->address.in6_addr, src)) {
				src = &public_addr->address.in6_addr;
				*best_so_far = public_addr_len;
			}
		} else if (flags & ZSOCK_IPV6_PREFER_SRC_TMP) {
			if (temp_addr && !net_ipv6_addr_cmp(temp_addr, src)) {
				src = temp_addr;
				*best_so_far = temp_addr_len;
			}
		} else if (flags & ZSOCK_IPV6_PREFER_SRC_PUBTMP_DEFAULT) {
			goto use_public;
		}
	}

out:
	net_if_unlock(iface);

	if (src != NULL) {
		NET_DBG("Selected %s (%s) dst %s/%d",
			net_sprint_ipv6_addr(src),
			addr_state == NET_ADDR_PREFERRED ? "preferred" :
			addr_state == NET_ADDR_DEPRECATED ? "deprecated" : "?",
			net_sprint_ipv6_addr(dst), prefix_len);
	}

	return src;
}

static struct net_if *net_if_ipv6_select_route_iface(const struct net_in6_addr *dst)
{
#if defined(CONFIG_NET_IPV6_ROUTE)
	struct net_route_entry *route;
	struct net_in6_addr *nexthop;
	struct net_if_router *router;
	struct net_nbr *nbr;

	if (dst == NULL || net_ipv6_is_ll_addr(dst) ||
	    net_ipv6_is_addr_mcast_link(dst)) {
		return NULL;
	}

	nbr = net_ipv6_nbr_lookup(NULL, dst);
	if (nbr != NULL) {
		return nbr->iface;
	}

	if (!net_route_ipv6_get_info(NULL, dst, &route, &nexthop)) {
		return NULL;
	}

	if (route != NULL) {
		return route->iface;
	}

	router = net_if_ipv6_router_find_default(NULL, dst);
	if (router != NULL) {
		return router->iface;
	}
#else
	ARG_UNUSED(dst);
#endif

	return NULL;
}

const struct net_in6_addr *net_if_ipv6_select_src_addr_hint(struct net_if *dst_iface,
							const struct net_in6_addr *dst,
							int flags)
{
	const struct net_in6_addr *src = NULL;
	uint8_t best_match = 0U;

	if (dst == NULL) {
		return NULL;
	}

	if (dst_iface == NULL && !net_ipv6_is_ll_addr(dst) &&
	    !net_ipv6_is_addr_mcast_link(dst)) {
		dst_iface = net_if_ipv6_select_route_iface(dst);
	}

	if (!net_ipv6_is_ll_addr(dst) && !net_ipv6_is_addr_mcast_link(dst)) {
		uint8_t prefix_len = 128;

#if defined(CONFIG_NET_NATIVE_IPV6)
		struct net_if_ipv6_prefix *prefix;

		/* On-link prefix bookkeeping is only maintained by the native
		 * IPv6 stack; offloaded interfaces fall back to a full-length
		 * match.
		 */
		prefix = net_if_ipv6_prefix_get(dst_iface, dst);
		if (prefix) {
			prefix_len = prefix->len;
		}
#endif /* CONFIG_NET_NATIVE_IPV6 */

		/* If caller has supplied interface, then use that. Otherwise,
		 * as neither the caller nor the route table picked an
		 * interface, a VPN interface address is no candidate outside
		 * its own subnet.
		 */
		if (dst_iface) {
			src = net_if_ipv6_get_best_match(dst_iface, dst, prefix_len, &best_match,
							 flags, !IS_ENABLED(CONFIG_NET_IPV6_ROUTE));
		} else {
			STRUCT_SECTION_FOREACH(net_if, iface) {
				struct net_in6_addr *addr;

				addr = net_if_ipv6_get_best_match(iface, dst, prefix_len,
								  &best_match, flags, true);
				if (addr) {
					src = addr;
				}
			}
		}

	} else {
		if (dst_iface) {
			src = net_if_ipv6_get_ll(dst_iface, NET_ADDR_PREFERRED);
		} else {
			struct net_in6_addr *addr = NULL;
			struct net_if *def = net_if_get_default();

			if (def != NULL) {
				addr = net_if_ipv6_get_ll(def, NET_ADDR_PREFERRED);
			}

			if (addr) {
				src = addr;
				goto out;
			}

			STRUCT_SECTION_FOREACH(net_if, iface) {
				addr = net_if_ipv6_get_ll(iface,
							  NET_ADDR_PREFERRED);
				if (addr) {
					src = addr;
					break;
				}
			}
		}
	}

	if (!src) {
		src = net_ipv6_unspecified_address();
	}

out:
	return src;
}

const struct net_in6_addr *net_if_ipv6_select_src_addr(struct net_if *dst_iface,
						   const struct net_in6_addr *dst)
{
	return net_if_ipv6_select_src_addr_hint(dst_iface,
						dst,
						ZSOCK_IPV6_PREFER_SRC_PUBTMP_DEFAULT);
}

struct net_if *net_if_ipv6_select_src_iface_addr(const struct net_in6_addr *dst,
						 const struct net_in6_addr **src_addr)
{
	struct net_if *iface = net_if_ipv6_select_route_iface(dst);
	const struct net_in6_addr *src;

	src = net_if_ipv6_select_src_addr(iface, dst);
	if (iface != NULL && src == net_ipv6_unspecified_address()) {
		src = net_if_ipv6_select_src_addr(NULL, dst);
	}

	if (src != net_ipv6_unspecified_address()) {
		net_if_ipv6_addr_lookup(src, &iface);
	}

	if (src_addr != NULL) {
		*src_addr = src;
	}

	if (iface == NULL) {
		iface = net_if_get_default();
	}

	return iface;
}

struct net_if *net_if_ipv6_select_src_iface(const struct net_in6_addr *dst)
{
	return net_if_ipv6_select_src_iface_addr(dst, NULL);
}

#if defined(CONFIG_NET_NATIVE_IPV6)

uint32_t net_if_ipv6_calc_reachable_time(struct net_if_ipv6 *ipv6)
{
	uint32_t min_reachable, max_reachable;
	uint32_t spread;

	if (ipv6->base_reachable_time == 0U) {
		return REACHABLE_TIME;
	}

	min_reachable = (MIN_RANDOM_NUMER * ipv6->base_reachable_time)
			/ MIN_RANDOM_DENOM;
	max_reachable = (MAX_RANDOM_NUMER * ipv6->base_reachable_time)
			/ MAX_RANDOM_DENOM;

	/* RFC 4861 uses MIN_RANDOM_FACTOR (1/2); round up so the range is never 0 ms */
	if (min_reachable == 0U) {
		min_reachable = 1U;
	}

	NET_DBG("min_reachable:%u max_reachable:%u", min_reachable,
		max_reachable);

	if (max_reachable <= min_reachable) {
		return min_reachable;
	}

	spread = max_reachable - min_reachable;

	return min_reachable + sys_rand32_get() % spread;
}

static void iface_ipv6_start(struct net_if *iface)
{
	if (!net_if_flag_is_set(iface, NET_IF_IPV6) ||
	    net_if_flag_is_set(iface, NET_IF_IPV6_NO_ND)) {
		return;
	}

	if (IS_ENABLED(CONFIG_NET_IPV6_DAD)) {
		net_if_start_dad(iface);
	} else {
		/* DAD normally generates the link-local address; do it here
		 * when DAD is disabled. The address add joins the relevant
		 * multicast groups (RFC 4291 ch 2.8), and the solicited-node
		 * groups for any other addresses were already (re)joined by
		 * rejoin_ipv6_mcast_groups() when the interface came up.
		 */
		iface_ipv6_lladdr_add(iface);
	}

	net_if_start_rs(iface);
}

static void iface_ipv6_stop(struct net_if *iface)
{
	struct net_if_ipv6 *ipv6;

	if (!net_if_flag_is_set(iface, NET_IF_IPV6) ||
	    net_if_flag_is_set(iface, NET_IF_IPV6_NO_ND)) {
		return;
	}

	/* notify_iface_down() runs without net_if_lock() held, so take it here
	 * to access the IPv6 address structures safely.
	 */
	net_if_lock(iface);

	ipv6 = iface->config.ip.ipv6;
	if (ipv6 == NULL) {
		net_if_unlock(iface);
		return;
	}

	IF_ENABLED(CONFIG_NET_IPV6_IID_STABLE, (ipv6->network_counter++));
	IF_ENABLED(CONFIG_NET_IPV6_IID_STABLE, (ipv6->iid = NULL));

	net_if_stop_rs(iface);

	/* Remove all autoconf addresses */
	ARRAY_FOR_EACH(ipv6->unicast, i) {
		if (ipv6->unicast[i].is_used &&
		    ipv6->unicast[i].address.family == NET_AF_INET6 &&
		    ipv6->unicast[i].addr_type == NET_ADDR_AUTOCONF) {
			(void)net_if_ipv6_addr_rm(iface,
						  &ipv6->unicast[i].address.in6_addr);
		}
	}

	net_if_unlock(iface);

	/* Drop cached neighbor entries: their reachability is no longer valid
	 * once the link is down, so they are re-resolved when it comes back.
	 */
	net_ipv6_nbr_clear_cache(iface);
}

static void iface_ipv6_init(int if_count)
{
	iface_ipv6_dad_init();
	iface_ipv6_nd_init();

	k_work_init_delayable(&address_lifetime_timer,
			      address_lifetime_timeout);
	k_work_init_delayable(&prefix_lifetime_timer, prefix_lifetime_timeout);

	if (if_count > ARRAY_SIZE(ipv6_addresses)) {
		NET_WARN("You have %zu IPv6 net_if addresses but %d "
			 "network interfaces", ARRAY_SIZE(ipv6_addresses),
			 if_count);
		NET_WARN("Consider increasing CONFIG_NET_IF_MAX_IPV6_COUNT "
			 "value.");
	}

	ARRAY_FOR_EACH(ipv6_addresses, i) {
		ipv6_config_defaults_set(&ipv6_addresses[i].ipv6);
	}
}
#endif /* CONFIG_NET_NATIVE_IPV6 */
#else /* CONFIG_NET_IPV6 */
struct net_if_mcast_addr *net_if_ipv6_maddr_lookup(const struct net_in6_addr *addr,
						   struct net_if **iface)
{
	ARG_UNUSED(addr);
	ARG_UNUSED(iface);

	return NULL;
}

struct net_if_addr *net_if_ipv6_addr_lookup(const struct net_in6_addr *addr,
					    struct net_if **ret)
{
	ARG_UNUSED(addr);
	ARG_UNUSED(ret);

	return NULL;
}

struct net_in6_addr *net_if_ipv6_get_global_addr(enum net_addr_state state,
					     struct net_if **iface)
{
	ARG_UNUSED(state);
	ARG_UNUSED(iface);

	return NULL;
}
#endif /* CONFIG_NET_IPV6 */

#if !defined(CONFIG_NET_NATIVE_IPV6)
#define join_mcast_allnodes(...)
#define leave_mcast_all(...)
#define clear_joined_ipv6_mcast_groups(...)
#define iface_ipv6_start(...)
#define iface_ipv6_stop(...)
#define iface_ipv6_init(...)
#endif /* !CONFIG_NET_NATIVE_IPV4 */

#if defined(CONFIG_NET_IPV4)
int net_if_config_ipv4_get(struct net_if *iface, struct net_if_ipv4 **ipv4)
{
	int ret = 0;

	net_if_lock(iface);

	if (!net_if_flag_is_set(iface, NET_IF_IPV4)) {
		ret = -ENOTSUP;
		goto out;
	}

	if (iface->config.ip.ipv4) {
		if (ipv4) {
			*ipv4 = iface->config.ip.ipv4;
		}

		goto out;
	}

	/* An interface that is not registered does not get a config */
	if (!net_if_is_registered(iface)) {
		ret = -ENODEV;
		goto out;
	}

	k_mutex_lock(&global_lock, K_FOREVER);

	ARRAY_FOR_EACH(ipv4_addresses, i) {
		if (ipv4_addresses[i].iface) {
			continue;
		}

		iface->config.ip.ipv4 = &ipv4_addresses[i].ipv4;
		ipv4_addresses[i].iface = iface;

		if (ipv4) {
			*ipv4 = &ipv4_addresses[i].ipv4;
		}

		k_mutex_unlock(&global_lock);
		goto out;
	}

	k_mutex_unlock(&global_lock);

	ret = -ESRCH;
out:
	net_if_unlock(iface);

	return ret;
}

#if defined(CONFIG_NET_NATIVE_IPV4)
static void ipv4_config_defaults_set(struct net_if_ipv4 *ipv4)
{
	ipv4->ttl = CONFIG_NET_INITIAL_TTL;
	ipv4->mcast_ttl = CONFIG_NET_INITIAL_MCAST_TTL;

#if defined(CONFIG_NET_IPV4_IGMP)
	ipv4->igmp_general_timeout = sys_timepoint_calc(K_FOREVER);
	/* No older version querier heard: the timers have expired */
	ipv4->igmp_v1_querier_timeout = sys_timepoint_calc(K_NO_WAIT);
	ipv4->igmp_v2_querier_timeout = sys_timepoint_calc(K_NO_WAIT);
	ipv4->igmp_version = 0U;
#endif

	IF_ENABLED(CONFIG_NET_IPV4_ACD, (ipv4->conflict_cnt = 0));
}
#else
#define ipv4_config_defaults_set(...)
#endif /* CONFIG_NET_NATIVE_IPV4 */

static void ipv4_addr_rm_all(struct net_if *iface, struct net_if_ipv4 *ipv4)
{
	ARRAY_FOR_EACH(ipv4->unicast, i) {
		struct net_if_addr *ifaddr = &ipv4->unicast[i].ipv4;
		struct net_in_addr addr;
		int ret;

		if (!ifaddr->is_used) {
			continue;
		}

		net_ipaddr_copy(&addr, &ifaddr->address.in_addr);

		/* Drop every reference so that the slot is released even if
		 * someone still holds one.
		 */
		do {
			ret = net_if_addr_unref(iface, NET_AF_INET, &addr, NULL);
		} while (ret > 0);

		ipv4->unicast[i].netmask.s_addr = 0;
	}
}

static void ipv4_maddr_rm_all(struct net_if *iface, struct net_if_ipv4 *ipv4)
{
	ARRAY_FOR_EACH(ipv4->mcast, i) {
		struct net_if_mcast_addr *maddr = &ipv4->mcast[i];
		struct net_in_addr addr;

		if (maddr->is_used) {
			net_ipaddr_copy(&addr, &maddr->address.in_addr);

			while (maddr->is_used) {
				(void)net_if_ipv4_maddr_rm(iface, &addr);
			}
		}

		maddr->is_joined = false;
	}
}

/* Release everything the interface has stored in its IPv4 config. The removal
 * is forced, any remaining references to the addresses are dropped, as the
 * config is about to be handed back to the pool. No IGMP leave is sent, the
 * caller is expected to have taken the interface down already.
 */
static void ipv4_config_cleanup(struct net_if *iface, struct net_if_ipv4 *ipv4)
{
	ipv4_addr_rm_all(iface, ipv4);
	ipv4_maddr_rm_all(iface, ipv4);

	iface_router_rm_all(iface, NET_AF_INET);

	if (IS_ENABLED(CONFIG_NET_IPV4_ROUTE)) {
		(void)net_route_ipv4_del_by_iface(iface);
	}

	ipv4->gw.s_addr = 0;

	ipv4_config_defaults_set(ipv4);
}

int net_if_config_ipv4_put(struct net_if *iface)
{
	int ret = 0;

	net_if_lock(iface);

	if (!net_if_flag_is_set(iface, NET_IF_IPV4)) {
		ret = -ENOTSUP;
		goto out;
	}

	if (net_if_is_admin_up(iface)) {
		ret = -EBUSY;
		goto out;
	}

	if (!iface->config.ip.ipv4) {
		ret = -EALREADY;
		goto out;
	}

	/* Return the config to the pool in a pristine state, the next
	 * interface allocating this slot must not inherit anything from us.
	 */
	ipv4_config_cleanup(iface, iface->config.ip.ipv4);

	k_mutex_lock(&global_lock, K_FOREVER);

	ARRAY_FOR_EACH(ipv4_addresses, i) {
		if (ipv4_addresses[i].iface != iface) {
			continue;
		}

		iface->config.ip.ipv4 = NULL;
		ipv4_addresses[i].iface = NULL;

		k_mutex_unlock(&global_lock);
		goto out;
	}

	k_mutex_unlock(&global_lock);

	ret = -ESRCH;
out:
	net_if_unlock(iface);

	return ret;
}

bool net_if_ipv4_addr_onlink(struct net_if **iface, const struct net_in_addr *addr)
{
	struct net_if *best_iface = NULL;
	uint8_t best_len = 0U;

	STRUCT_SECTION_FOREACH(net_if, tmp) {
		struct net_if_ipv4 *ipv4;

		if (iface != NULL && *iface != NULL && *iface != tmp) {
			continue;
		}

		net_if_lock(tmp);

		ipv4 = tmp->config.ip.ipv4;
		if (ipv4 == NULL) {
			net_if_unlock(tmp);
			continue;
		}

		ARRAY_FOR_EACH(ipv4->unicast, i) {
			uint32_t mask;
			uint32_t subnet;
			uint8_t mask_len;

			if (!ipv4->unicast[i].ipv4.is_used ||
			    ipv4->unicast[i].ipv4.address.family != NET_AF_INET) {
				continue;
			}

			mask = ipv4->unicast[i].netmask.s_addr;
			subnet = UNALIGNED_GET(&addr->s_addr) & mask;

			if ((ipv4->unicast[i].ipv4.address.in_addr.s_addr & mask) != subnet) {
				continue;
			}

			mask_len = (uint8_t)__builtin_popcount(net_ntohl(mask));
			if (mask_len <= best_len) {
				continue;
			}

			best_len = mask_len;
			best_iface = tmp;
		}

		net_if_unlock(tmp);
	}

	if (best_iface != NULL) {
		if (iface != NULL) {
			*iface = best_iface;
		}

		return true;
	}

	return false;
}

bool net_if_ipv4_addr_mask_cmp(struct net_if *iface,
			       const struct net_in_addr *addr)
{
	bool ret = false;
	struct net_if_ipv4 *ipv4;
	uint32_t subnet;

	net_if_lock(iface);

	ipv4 = iface->config.ip.ipv4;
	if (!ipv4) {
		goto out;
	}

	ARRAY_FOR_EACH(ipv4->unicast, i) {
		if (!ipv4->unicast[i].ipv4.is_used ||
		    ipv4->unicast[i].ipv4.address.family != NET_AF_INET) {
			continue;
		}

		subnet = UNALIGNED_GET(&addr->s_addr) &
			 ipv4->unicast[i].netmask.s_addr;

		if ((ipv4->unicast[i].ipv4.address.in_addr.s_addr &
		     ipv4->unicast[i].netmask.s_addr) == subnet) {
			ret = true;
			goto out;
		}
	}

out:
	net_if_unlock(iface);

	return ret;
}

static bool ipv4_is_broadcast_address(struct net_if *iface,
				      const uint8_t *addr)
{
	struct net_if_ipv4 *ipv4;
	bool ret = false;
	struct net_in_addr bcast;

	net_if_lock(iface);

	ipv4 = iface->config.ip.ipv4;
	if (!ipv4) {
		ret = false;
		goto out;
	}

	ARRAY_FOR_EACH(ipv4->unicast, i) {
		if (!ipv4->unicast[i].ipv4.is_used ||
		    ipv4->unicast[i].ipv4.address.family != NET_AF_INET) {
			continue;
		}

		/* A /31 or /32 prefix has no broadcast address (RFC 3021) */
		if (~net_ntohl(ipv4->unicast[i].netmask.s_addr) <= 1U) {
			continue;
		}

		bcast.s_addr = ipv4->unicast[i].ipv4.address.in_addr.s_addr |
			       ~ipv4->unicast[i].netmask.s_addr;

		if (bcast.s_addr == UNALIGNED_GET((uint32_t *)addr)) {
			ret = true;
			goto out;
		}
	}

out:
	net_if_unlock(iface);
	return ret;
}

bool net_if_ipv4_is_addr_bcast_raw(struct net_if *iface,
				   const uint8_t *addr)
{
	bool ret = false;

	if (iface) {
		ret = ipv4_is_broadcast_address(iface, addr);
		goto out;
	}

	STRUCT_SECTION_FOREACH(net_if, one_iface) {
		ret = ipv4_is_broadcast_address(one_iface, addr);
		if (ret) {
			goto out;
		}
	}

out:
	return ret;
}

bool net_if_ipv4_is_addr_bcast(struct net_if *iface,
			       const struct net_in_addr *addr)
{
	return net_if_ipv4_is_addr_bcast_raw(iface, addr->s4_addr);
}

static struct net_if *net_if_ipv4_select_route_iface(const struct net_in_addr *dst)
{
#if defined(CONFIG_NET_IPV4_ROUTE)
	struct net_route_entry *route;
	struct net_in_addr *nexthop;
	struct net_if_router *router;

	if (dst == NULL || net_ipv4_is_ll_addr(dst)) {
		return NULL;
	}

	if (!net_route_ipv4_get_info(NULL, dst, &route, &nexthop)) {
		return NULL;
	}

	if (route != NULL) {
		return route->iface;
	}

	router = net_if_ipv4_router_find_default(NULL, dst);
	if (router != NULL) {
		return router->iface;
	}
#else
	ARG_UNUSED(dst);
#endif

	return NULL;
}

struct net_if *net_if_ipv4_select_src_iface_addr(const struct net_in_addr *dst,
						 const struct net_in_addr **src_addr)
{
	struct net_if *selected = net_if_ipv4_select_route_iface(dst);
	const struct net_in_addr *src;

	src = net_if_ipv4_select_src_addr(selected, dst);
	if (selected != NULL && src == net_ipv4_unspecified_address()) {
		src = net_if_ipv4_select_src_addr(NULL, dst);
	}

	if (src != net_ipv4_unspecified_address()) {
		net_if_ipv4_addr_lookup(src, &selected);
	}

	if (selected == NULL) {
		selected = net_if_get_default();
	}

	if (src_addr != NULL) {
		*src_addr = src;
	}

	return selected;
}

struct net_if *net_if_ipv4_select_src_iface(const struct net_in_addr *dst)
{
	return net_if_ipv4_select_src_iface_addr(dst, NULL);
}

static uint8_t get_diff_ipv4(const struct net_in_addr *src,
			  const struct net_in_addr *dst)
{
	return get_ipaddr_diff((const uint8_t *)src, (const uint8_t *)dst, 4);
}

static inline bool is_proper_ipv4_address(struct net_if_addr *addr)
{
	if (addr->is_used && addr->addr_state == NET_ADDR_PREFERRED &&
	    addr->address.family == NET_AF_INET) {
		return true;
	}

	return false;
}

static struct net_in_addr *net_if_ipv4_get_best_match(struct net_if *iface,
						      const struct net_in_addr *dst,
						      uint8_t *best_so_far, bool ll,
						      bool allow_loopback, bool vpn_subnet_only)
{
	struct net_if_ipv4 *ipv4;
	struct net_in_addr *src = NULL;
	uint8_t len;

	if (!net_if_is_up(iface)) {
		return src;
	}

	net_if_lock(iface);

	ipv4 = iface->config.ip.ipv4;
	if (!ipv4) {
		goto out;
	}

	ARRAY_FOR_EACH(ipv4->unicast, i) {
		struct net_in_addr subnet;

		if (!is_proper_ipv4_address(&ipv4->unicast[i].ipv4)) {
			continue;
		}

		if (net_ipv4_is_ll_addr(&ipv4->unicast[i].ipv4.address.in_addr) != ll) {
			continue;
		}

		if (!allow_loopback &&
		    net_ipv4_is_addr_loopback(&ipv4->unicast[i].ipv4.address.in_addr)) {
			continue;
		}

		if (IS_ENABLED(CONFIG_NET_VPN) && vpn_subnet_only) {
			/* An address of a VPN interface is used only for destinations in
			 * its own subnet. Without this, the longest prefix match can pick
			 * the tunnel address for a destination on another network, the
			 * VPN peer endpoint included, which typically is not desired.
			 */
			if (net_if_l2(iface) == &NET_L2_GET_NAME(VIRTUAL) &&
			    (net_virtual_get_iface_capabilities(iface) &
			     VIRTUAL_INTERFACE_VPN) != 0U) {
				subnet.s_addr = ipv4->unicast[i].ipv4.address.in_addr.s_addr &
					ipv4->unicast[i].netmask.s_addr;

				if (subnet.s_addr !=
				    (dst->s_addr & ipv4->unicast[i].netmask.s_addr)) {
					/* Skip this address as it is no match */
					continue;
				}
			}
		}

		subnet.s_addr = ipv4->unicast[i].ipv4.address.in_addr.s_addr &
				ipv4->unicast[i].netmask.s_addr;
		len = get_diff_ipv4(dst, &subnet);
		if (len >= *best_so_far) {
			*best_so_far = len;
			src = &ipv4->unicast[i].ipv4.address.in_addr;
		}
	}

out:
	net_if_unlock(iface);

	return src;
}

static struct net_in_addr *if_ipv4_get_addr(struct net_if *iface,
					enum net_addr_state addr_state, bool ll)
{
	struct net_in_addr *addr = NULL;
	struct net_if_ipv4 *ipv4;

	if (!iface) {
		return NULL;
	}

	net_if_lock(iface);

	ipv4 = iface->config.ip.ipv4;
	if (!ipv4) {
		goto out;
	}

	ARRAY_FOR_EACH(ipv4->unicast, i) {
		if (!ipv4->unicast[i].ipv4.is_used ||
		    (addr_state != NET_ADDR_ANY_STATE &&
		     ipv4->unicast[i].ipv4.addr_state != addr_state) ||
		    ipv4->unicast[i].ipv4.address.family != NET_AF_INET) {
			continue;
		}

		if (!ll && net_ipv4_is_addr_loopback(&ipv4->unicast[i].ipv4.address.in_addr)) {
			continue;
		}

		if (net_ipv4_is_ll_addr(&ipv4->unicast[i].ipv4.address.in_addr)) {
			if (!ll) {
				continue;
			}
		} else {
			if (ll) {
				continue;
			}
		}

		addr = &ipv4->unicast[i].ipv4.address.in_addr;
		goto out;
	}

out:
	net_if_unlock(iface);

	return addr;
}

struct net_in_addr *net_if_ipv4_get_ll(struct net_if *iface,
				   enum net_addr_state addr_state)
{
	return if_ipv4_get_addr(iface, addr_state, true);
}

struct net_in_addr *net_if_ipv4_get_global_addr(struct net_if *iface,
					    enum net_addr_state addr_state)
{
	return if_ipv4_get_addr(iface, addr_state, false);
}

const struct net_in_addr *net_if_ipv4_select_src_addr(struct net_if *dst_iface,
						  const struct net_in_addr *dst)
{
	const struct net_in_addr *src = NULL;
	uint8_t best_match = 0U;
	bool allow_loopback;
	bool scoped_mcast;

	if (dst == NULL) {
		return NULL;
	}

	/* An unspecified destination is used while binding a wildcard socket. */
	allow_loopback = net_ipv4_is_addr_loopback(dst) || net_ipv4_is_addr_unspecified(dst);

	/* Multicast explicitly scoped to an interface can use a loopback source,
	 * so that multicast through the loopback interface works. Record it before
	 * the route lookup below can set dst_iface.
	 */
	scoped_mcast = dst_iface != NULL && net_ipv4_is_addr_mcast(dst);

	if (dst_iface == NULL && !net_ipv4_is_ll_addr(dst)) {
		dst_iface = net_if_ipv4_select_route_iface(dst);
	}

	if (!net_ipv4_is_ll_addr(dst)) {

		/* If caller has supplied interface, then use that. Otherwise,
		 * as neither the caller nor the route table picked an
		 * interface, a VPN interface address is no candidate outside
		 * its own subnet.
		 */
		if (dst_iface) {
			src = net_if_ipv4_get_best_match(dst_iface, dst, &best_match, false,
							 allow_loopback,
							 !IS_ENABLED(CONFIG_NET_IPV4_ROUTE));
		} else {
			STRUCT_SECTION_FOREACH(net_if, iface) {
				struct net_in_addr *addr;

				addr = net_if_ipv4_get_best_match(iface, dst, &best_match, false,
								  allow_loopback, true);
				if (addr) {
					src = addr;
				}
			}
		}

	} else {
		if (dst_iface) {
			/* Select as without a given interface, so that both give the
			 * same address. The best match skips an interface that is down,
			 * net_if_ipv4_get_ll() does not: keep it for that case.
			 */
			src = net_if_ipv4_get_best_match(dst_iface, dst, &best_match, true,
							 allow_loopback, true);
			if (src == NULL) {
				src = net_if_ipv4_get_ll(dst_iface, NET_ADDR_PREFERRED);
			}
		} else {
			struct net_in_addr *addr;

			STRUCT_SECTION_FOREACH(net_if, iface) {
				addr = net_if_ipv4_get_best_match(iface, dst, &best_match, true,
								  allow_loopback, true);
				if (addr) {
					src = addr;
				}
			}

			/* Check the default interface again. It will only
			 * be used if it has a valid LL address, and there was
			 * no better match on any other interface.
			 */
			addr = net_if_ipv4_get_best_match(net_if_get_default(), dst, &best_match,
							  true, allow_loopback, true);
			if (addr) {
				src = addr;
			}
		}
	}

	if (!src) {
		src = net_if_ipv4_get_global_addr(dst_iface,
						  NET_ADDR_PREFERRED);

		if (IS_ENABLED(CONFIG_NET_IPV4_AUTO) && !src) {
			/* Try to use LL address if there's really no other
			 * address available.
			 */
			src = net_if_ipv4_get_ll(dst_iface, NET_ADDR_PREFERRED);
		}

		/* Use a loopback source for scoped multicast only when the steps
		 * above select no other address of the interface (a link-local
		 * one only with CONFIG_NET_IPV4_AUTO). Otherwise the result
		 * depends on the order of the addresses, and differs from the
		 * selection without a given interface.
		 */
		if (src == NULL && scoped_mcast) {
			src = net_if_ipv4_get_best_match(dst_iface, dst, &best_match, false, true,
							 !IS_ENABLED(CONFIG_NET_IPV4_ROUTE));
		}

		if (!src) {
			src = net_ipv4_unspecified_address();
		}
	}

	return src;
}

/* Internal function to get the first IPv4 address of the interface */
struct net_if_addr *net_if_ipv4_addr_get_first_by_index(int ifindex)
{
	struct net_if *iface = net_if_get_by_index(ifindex);
	struct net_if_addr *ifaddr = NULL;
	struct net_if_ipv4 *ipv4;

	if (!iface) {
		return NULL;
	}

	net_if_lock(iface);

	ipv4 = iface->config.ip.ipv4;
	if (!ipv4) {
		goto out;
	}

	ARRAY_FOR_EACH(ipv4->unicast, i) {
		if (!ipv4->unicast[i].ipv4.is_used ||
		    ipv4->unicast[i].ipv4.address.family != NET_AF_INET) {
			continue;
		}

		ifaddr = &ipv4->unicast[i].ipv4;
		break;
	}

out:
	net_if_unlock(iface);

	return ifaddr;
}

struct net_if_addr *net_if_ipv4_addr_lookup_raw(const uint8_t *addr,
						struct net_if **ret)
{
	struct net_if_addr *ifaddr = NULL;

	STRUCT_SECTION_FOREACH(net_if, iface) {
		struct net_if_ipv4 *ipv4;

		net_if_lock(iface);

		ipv4 = iface->config.ip.ipv4;
		if (!ipv4) {
			net_if_unlock(iface);
			continue;
		}

		ARRAY_FOR_EACH(ipv4->unicast, i) {
			if (!ipv4->unicast[i].ipv4.is_used ||
			    ipv4->unicast[i].ipv4.address.family != NET_AF_INET) {
				continue;
			}

			if (UNALIGNED_GET((uint32_t *)addr) ==
			    ipv4->unicast[i].ipv4.address.in_addr.s_addr) {

				if (ret) {
					*ret = iface;
				}

				ifaddr = &ipv4->unicast[i].ipv4;

				/* If the interface is up, return the result immediately.
				 * Otherwise, keep searching and return the result only after
				 * checking there's no other interface that is up with given
				 * address.
				 */
				if (net_if_is_up(iface)) {
					net_if_unlock(iface);
					goto out;
				}
			}
		}

		net_if_unlock(iface);
	}

out:
	return ifaddr;
}

struct net_if_addr *net_if_ipv4_addr_lookup(const struct net_in_addr *addr,
					    struct net_if **ret)
{
	return net_if_ipv4_addr_lookup_raw(addr->s4_addr, ret);
}

struct net_if_addr *net_if_ipv4_addr_lookup_by_iface_raw(struct net_if *iface,
							 const uint8_t *addr)
{
	struct net_if_addr *ifaddr = NULL;
	struct net_if_ipv4 *ipv4;

	net_if_lock(iface);

	ipv4 = iface->config.ip.ipv4;
	if (ipv4 == NULL) {
		goto out;
	}

	ARRAY_FOR_EACH(ipv4->unicast, i) {
		if (!ipv4->unicast[i].ipv4.is_used ||
		    ipv4->unicast[i].ipv4.address.family != NET_AF_INET) {
			continue;
		}

		if (UNALIGNED_GET((uint32_t *)addr) ==
		    ipv4->unicast[i].ipv4.address.in_addr.s_addr) {
			ifaddr = &ipv4->unicast[i].ipv4;
			goto out;
		}
	}

out:
	net_if_unlock(iface);

	return ifaddr;
}

struct net_if_addr *net_if_ipv4_addr_lookup_by_iface(struct net_if *iface,
						     const struct net_in_addr *addr)
{
	return net_if_ipv4_addr_lookup_by_iface_raw(iface, addr->s4_addr);
}

int z_impl_net_if_ipv4_addr_lookup_by_index(const struct net_in_addr *addr)
{
	struct net_if_addr *if_addr;
	struct net_if *iface = NULL;

	if_addr = net_if_ipv4_addr_lookup(addr, &iface);
	if (!if_addr) {
		return 0;
	}

	return net_if_get_by_iface(iface);
}

#ifdef CONFIG_USERSPACE
static inline int z_vrfy_net_if_ipv4_addr_lookup_by_index(
					  const struct net_in_addr *addr)
{
	struct net_in_addr addr_v4;

	K_OOPS(k_usermode_from_copy(&addr_v4, (void *)addr, sizeof(addr_v4)));

	return z_impl_net_if_ipv4_addr_lookup_by_index(&addr_v4);
}
#include <zephyr/syscalls/net_if_ipv4_addr_lookup_by_index_mrsh.c>
#endif

struct net_in_addr net_if_ipv4_get_netmask_by_addr(struct net_if *iface,
					       const struct net_in_addr *addr)
{
	struct net_in_addr netmask = { 0 };
	struct net_if_ipv4 *ipv4;
	uint32_t subnet;

	net_if_lock(iface);

	if (net_if_config_ipv4_get(iface, NULL) < 0) {
		goto out;
	}

	ipv4 = iface->config.ip.ipv4;
	if (ipv4 == NULL) {
		goto out;
	}

	ARRAY_FOR_EACH(ipv4->unicast, i) {
		if (!ipv4->unicast[i].ipv4.is_used ||
		    ipv4->unicast[i].ipv4.address.family != NET_AF_INET) {
			continue;
		}

		subnet = UNALIGNED_GET(&addr->s_addr) &
			 ipv4->unicast[i].netmask.s_addr;

		if ((ipv4->unicast[i].ipv4.address.in_addr.s_addr &
		     ipv4->unicast[i].netmask.s_addr) == subnet) {
			netmask = ipv4->unicast[i].netmask;
			goto out;
		}
	}

out:
	net_if_unlock(iface);

	return netmask;
}

bool net_if_ipv4_set_netmask_by_addr(struct net_if *iface,
				     const struct net_in_addr *addr,
				     const struct net_in_addr *netmask)
{
	struct net_if_ipv4 *ipv4;
	uint32_t subnet;
	bool ret = false;

	net_if_lock(iface);

	if (net_if_config_ipv4_get(iface, NULL) < 0) {
		goto out;
	}

	ipv4 = iface->config.ip.ipv4;
	if (ipv4 == NULL) {
		goto out;
	}

	ARRAY_FOR_EACH(ipv4->unicast, i) {
		if (!ipv4->unicast[i].ipv4.is_used ||
		    ipv4->unicast[i].ipv4.address.family != NET_AF_INET) {
			continue;
		}

		subnet = UNALIGNED_GET(&addr->s_addr) &
			 ipv4->unicast[i].netmask.s_addr;

		if ((ipv4->unicast[i].ipv4.address.in_addr.s_addr &
		     ipv4->unicast[i].netmask.s_addr) == subnet) {
			ipv4->unicast[i].netmask = *netmask;
			ret = true;
			goto out;
		}
	}

out:
	net_if_unlock(iface);

	return ret;
}

bool z_impl_net_if_ipv4_set_netmask_by_addr_by_index(int index,
						     const struct net_in_addr *addr,
						     const struct net_in_addr *netmask)
{
	struct net_if *iface;

	iface = net_if_get_by_index(index);
	if (!iface) {
		return false;
	}

	net_if_ipv4_set_netmask_by_addr(iface, addr, netmask);

	return true;
}

#ifdef CONFIG_USERSPACE
bool z_vrfy_net_if_ipv4_set_netmask_by_addr_by_index(int index,
						     const struct net_in_addr *addr,
						     const struct net_in_addr *netmask)
{
	struct net_in_addr ipv4_addr, netmask_addr;
	struct net_if *iface;

	iface = z_vrfy_net_if_get_by_index(index);
	if (!iface) {
		return false;
	}

	K_OOPS(k_usermode_from_copy(&ipv4_addr, (void *)addr,
				    sizeof(ipv4_addr)));
	K_OOPS(k_usermode_from_copy(&netmask_addr, (void *)netmask,
				    sizeof(netmask_addr)));

	return z_impl_net_if_ipv4_set_netmask_by_addr_by_index(index,
							       &ipv4_addr,
							       &netmask_addr);
}

#include <zephyr/syscalls/net_if_ipv4_set_netmask_by_addr_by_index_mrsh.c>
#endif /* CONFIG_USERSPACE */

struct net_in_addr net_if_ipv4_get_gw(struct net_if *iface)
{
	struct net_in_addr gw = { 0 };

	net_if_lock(iface);

	if (net_if_config_ipv4_get(iface, NULL) < 0) {
		goto out;
	}

	if (!iface->config.ip.ipv4) {
		goto out;
	}

	gw = iface->config.ip.ipv4->gw;
out:
	net_if_unlock(iface);

	return gw;
}

void net_if_ipv4_set_gw(struct net_if *iface, const struct net_in_addr *gw)
{
	net_if_lock(iface);

	if (net_if_config_ipv4_get(iface, NULL) < 0) {
		goto out;
	}

	if (!iface->config.ip.ipv4) {
		goto out;
	}

	net_ipaddr_copy(&iface->config.ip.ipv4->gw, gw);
out:
	net_if_unlock(iface);
}

bool z_impl_net_if_ipv4_set_gw_by_index(int index,
					const struct net_in_addr *gw)
{
	struct net_if *iface;

	iface = net_if_get_by_index(index);
	if (!iface) {
		return false;
	}

	net_if_ipv4_set_gw(iface, gw);

	return true;
}

#ifdef CONFIG_USERSPACE
bool z_vrfy_net_if_ipv4_set_gw_by_index(int index,
					const struct net_in_addr *gw)
{
	struct net_in_addr gw_addr;
	struct net_if *iface;

	iface = z_vrfy_net_if_get_by_index(index);
	if (!iface) {
		return false;
	}

	K_OOPS(k_usermode_from_copy(&gw_addr, (void *)gw, sizeof(gw_addr)));

	return z_impl_net_if_ipv4_set_gw_by_index(index, &gw_addr);
}

#include <zephyr/syscalls/net_if_ipv4_set_gw_by_index_mrsh.c>
#endif /* CONFIG_USERSPACE */

static struct net_if_addr *ipv4_addr_find(struct net_if *iface,
					  const struct net_in_addr *addr)
{
	struct net_if_ipv4 *ipv4 = iface->config.ip.ipv4;

	ARRAY_FOR_EACH(ipv4->unicast, i) {
		if (!ipv4->unicast[i].ipv4.is_used) {
			continue;
		}

		if (net_ipv4_addr_cmp(addr,
				      &ipv4->unicast[i].ipv4.address.in_addr)) {
			return &ipv4->unicast[i].ipv4;
		}
	}

	return NULL;
}

#if defined(CONFIG_NET_IPV4_ACD)
void net_if_ipv4_acd_succeeded(struct net_if *iface, struct net_if_addr *ifaddr)
{
	net_if_lock(iface);

	NET_DBG("ACD succeeded for %s at interface %d",
		net_sprint_ipv4_addr(&ifaddr->address.in_addr),
		ifaddr->ifindex);

	ifaddr_set_valid(ifaddr);

	net_mgmt_event_notify_with_info(NET_EVENT_IPV4_ACD_SUCCEED, iface,
					&ifaddr->address.in_addr,
					sizeof(struct net_in_addr));

	net_if_unlock(iface);
}

void net_if_ipv4_acd_failed(struct net_if *iface, struct net_if_addr *ifaddr)
{
	net_if_lock(iface);

	NET_DBG("ACD failed for %s at interface %d",
		net_sprint_ipv4_addr(&ifaddr->address.in_addr),
		ifaddr->ifindex);

	net_mgmt_event_notify_with_info(NET_EVENT_IPV4_ACD_FAILED, iface,
					&ifaddr->address.in_addr,
					sizeof(struct net_in_addr));

	net_if_ipv4_addr_rm(iface, &ifaddr->address.in_addr);

	net_if_unlock(iface);
}

void net_if_ipv4_start_acd(struct net_if *iface, struct net_if_addr *ifaddr)
{
	if ((l2_flags_get(iface) & NET_L2_POINT_TO_POINT) ||
	    net_ipv4_is_addr_loopback(&ifaddr->address.in_addr)) {
		return;
	}

	ifaddr->addr_state = NET_ADDR_TENTATIVE;

	if (net_if_is_up(iface)) {
		NET_DBG("Interface %p ll addr %s tentative IPv4 addr %s",
			iface,
			net_sprint_ll_addr(net_if_get_link_addr(iface)->addr,
					   net_if_get_link_addr(iface)->len),
			net_sprint_ipv4_addr(&ifaddr->address.in_addr));

		if (net_ipv4_acd_start(iface, ifaddr) != 0) {
			NET_DBG("Failed to start ACD for %s on iface %d.",
				net_sprint_ipv4_addr(&ifaddr->address.in_addr),
				net_if_get_by_iface(iface));

			/* Just act as if no conflict was detected. */
			net_if_ipv4_acd_succeeded(iface, ifaddr);
		}
	} else {
		NET_DBG("Interface %p is down, starting ACD for %s later.",
			iface, net_sprint_ipv4_addr(&ifaddr->address.in_addr));
	}
}

void net_if_start_acd(struct net_if *iface)
{
	struct net_if_addr *ifaddr, *next;
	struct net_if_ipv4 *ipv4;
	sys_slist_t acd_needed;
	int ret;

	net_if_lock(iface);

	NET_DBG("Starting ACD for iface %d", net_if_get_by_iface(iface));

	ret = net_if_config_ipv4_get(iface, &ipv4);
	if (ret < 0) {
		if (ret != -ENOTSUP) {
			NET_WARN("Cannot do ACD IPv4 config is not valid.");
		}

		goto out;
	}

	if (!ipv4) {
		goto out;
	}

	ipv4->conflict_cnt = 0;

	/* Start ACD for all the addresses that were added earlier when
	 * the interface was down.
	 */
	sys_slist_init(&acd_needed);

	/* Start ACD for all the addresses that were added earlier when
	 * the interface was down.
	 */
	ARRAY_FOR_EACH(ipv4->unicast, i) {
		if (!ipv4->unicast[i].ipv4.is_used ||
		    ipv4->unicast[i].ipv4.address.family != NET_AF_INET ||
		    net_ipv4_is_addr_loopback(
			    &ipv4->unicast[i].ipv4.address.in_addr)) {
			continue;
		}

		sys_slist_prepend(&acd_needed, &ipv4->unicast[i].ipv4.acd_need_node);
	}

	net_if_unlock(iface);

	/* Start ACD for all the addresses without holding the iface lock
	 * to avoid any possible mutex deadlock issues.
	 */
	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&acd_needed,
					  ifaddr, next, acd_need_node) {
		net_if_ipv4_start_acd(iface, ifaddr);
	}

	return;

out:
	net_if_unlock(iface);
}
#else
#define net_if_ipv4_start_acd(...)
#define net_if_start_acd(...)
#endif /* CONFIG_NET_IPV4_ACD */

struct net_if_addr *net_if_ipv4_addr_add(struct net_if *iface,
					 const struct net_in_addr *addr,
					 enum net_addr_type addr_type,
					 uint32_t vlifetime)
{
	uint32_t default_netmask = UINT32_MAX << (32 - CONFIG_NET_IPV4_DEFAULT_NETMASK);
	struct net_if_addr *ifaddr = NULL;
	struct net_if_addr_ipv4 *cur;
	struct net_if_ipv4 *ipv4;
	bool do_acd = false, override = false;
	int idx;

	net_if_lock(iface);

	if (net_if_config_ipv4_get(iface, &ipv4) < 0) {
		goto out;
	}

	ifaddr = ipv4_addr_find(iface, addr);
	if (ifaddr) {
		/* TODO: should set addr_type/vlifetime */
		/* Address already exists, just return it but update ref count
		 * if it was not updated. This could happen if the address was
		 * added and then removed but for example an active connection
		 * was still using it. In this case we must update the ref count
		 * so that the address is not removed if the connection is closed.
		 */
		if (!ifaddr->is_added) {
			atomic_inc(&ifaddr->atomic_ref);
			ifaddr->is_added = true;
			/* Undo the demotion done on removal. An address still
			 * in ACD stays tentative until ACD completes.
			 */
			if (ifaddr->addr_state == NET_ADDR_DEPRECATED) {
				ifaddr->addr_state = NET_ADDR_PREFERRED;
			}
		}

		goto out;
	}

	ARRAY_FOR_EACH(ipv4->unicast, i) {
		cur = &ipv4->unicast[i];

		if (addr_type == NET_ADDR_DHCP
		    && cur->ipv4.addr_type == NET_ADDR_OVERRIDABLE) {
			ifaddr = &cur->ipv4;
			idx = i;
			override = true;
			break;
		}

		if (!ipv4->unicast[i].ipv4.is_used) {
			ifaddr = &cur->ipv4;
			idx = i;
			break;
		}
	}

	if (ifaddr) {
		/* If we are overriding an existing address, remember to cancel
		 * acd and send del event. Without these, mDNS announcement will
		 * send also the old address that is no longer in use.
		 */
		if (override) {
			/* But do not send address removal if the address is the same */
			if (!net_ipv4_addr_cmp(&ifaddr->address.in_addr, addr)) {
				net_ipv4_acd_cancel(iface, ifaddr);
				net_mgmt_event_notify_with_info(NET_EVENT_IPV4_ADDR_DEL,
								iface,
								&ifaddr->address.in_addr,
								sizeof(struct net_in_addr));
			}
		}

		ifaddr->is_used = true;
		ifaddr->is_added = true;
		ifaddr->address.family = NET_AF_INET;
		ifaddr->address.in_addr.s4_addr32[0] =
						addr->s4_addr32[0];
		ifaddr->addr_type = addr_type;
		ifaddr->atomic_ref = ATOMIC_INIT(1);

		/* Caller has to take care of timers and their expiry */
		if (vlifetime) {
			ifaddr->is_infinite = false;
		} else {
			ifaddr->is_infinite = true;
		}

		/**
		 *  TODO: Handle properly PREFERRED/DEPRECATED state when
		 *  address in use, expired and renewal state.
		 */

		NET_DBG("[%d] interface %d (%p) address %s type %s added",
			idx, net_if_get_by_iface(iface), iface,
			net_sprint_ipv4_addr(addr),
			net_addr_type2str(addr_type));

		if (IS_ENABLED(CONFIG_NET_IPV4_ACD) &&
		    !(l2_flags_get(iface) & NET_L2_POINT_TO_POINT) &&
		    !net_ipv4_is_addr_loopback(addr)) {
			/* ACD is started after the lock is released. */
			do_acd = true;
		} else {
			ifaddr->addr_state = NET_ADDR_PREFERRED;
		}

		cur->netmask.s_addr = net_htonl(default_netmask);

		net_mgmt_event_notify_with_info(NET_EVENT_IPV4_ADDR_ADD, iface,
						&ifaddr->address.in_addr,
						sizeof(struct net_in_addr));

		net_if_unlock(iface);

		if (do_acd) {
			net_if_ipv4_start_acd(iface, ifaddr);
		}

		return ifaddr;
	}

out:
	net_if_unlock(iface);

	return ifaddr;
}

bool net_if_ipv4_addr_rm(struct net_if *iface, const struct net_in_addr *addr)
{
	struct net_if_addr *ifaddr;
	struct net_if_ipv4 *ipv4;
	bool result = true;
	int ret;

	if (iface == NULL || addr == NULL) {
		return false;
	}

	net_if_lock(iface);

	ipv4 = iface->config.ip.ipv4;
	if (!ipv4) {
		result = false;
		goto out;
	}

	ifaddr = ipv4_addr_find(iface, addr);
	if (ifaddr != NULL && !ifaddr->is_added) {
		/* The remaining references belong to the users of the
		 * address, only they may release them.
		 */
		NET_DBG("Address %s already removed",
			net_sprint_ipv4_addr(addr));
		result = false;
		goto out;
	}

	ret = net_if_addr_unref(iface, NET_AF_INET, addr, &ifaddr);
	if (ret > 0) {
		NET_DBG("Address %s still in use (ref %d)",
			net_sprint_ipv4_addr(addr), ret);
		result = false;
		ifaddr->is_added = false;
		/* Existing users keep the address, it is no longer offered
		 * as a source for new connections. An address still in ACD
		 * stays tentative until ACD completes.
		 */
		if (ifaddr->addr_state == NET_ADDR_PREFERRED) {
			ifaddr->addr_state = NET_ADDR_DEPRECATED;
		}
		goto out;
	} else if (ret < 0) {
		NET_DBG("Address %s not found (%d)",
			net_sprint_ipv4_addr(addr), ret);
	}

out:
	net_if_unlock(iface);

	return result;
}

bool z_impl_net_if_ipv4_addr_add_by_index(int index,
					  const struct net_in_addr *addr,
					  enum net_addr_type addr_type,
					  uint32_t vlifetime)
{
	struct net_if *iface;
	struct net_if_addr *if_addr;

	iface = net_if_get_by_index(index);
	if (!iface) {
		return false;
	}

	if_addr = net_if_ipv4_addr_add(iface, addr, addr_type, vlifetime);
	return if_addr ? true : false;
}

#ifdef CONFIG_USERSPACE
bool z_vrfy_net_if_ipv4_addr_add_by_index(int index,
					  const struct net_in_addr *addr,
					  enum net_addr_type addr_type,
					  uint32_t vlifetime)
{
	struct net_in_addr addr_v4;
	struct net_if *iface;

	iface = z_vrfy_net_if_get_by_index(index);
	if (!iface) {
		return false;
	}

	K_OOPS(k_usermode_from_copy(&addr_v4, (void *)addr, sizeof(addr_v4)));

	return z_impl_net_if_ipv4_addr_add_by_index(index,
						    &addr_v4,
						    addr_type,
						    vlifetime);
}

#include <zephyr/syscalls/net_if_ipv4_addr_add_by_index_mrsh.c>
#endif /* CONFIG_USERSPACE */

bool z_impl_net_if_ipv4_addr_rm_by_index(int index,
					 const struct net_in_addr *addr)
{
	struct net_if *iface;

	iface = net_if_get_by_index(index);
	if (!iface) {
		return false;
	}

	return net_if_ipv4_addr_rm(iface, addr);
}

#ifdef CONFIG_USERSPACE
bool z_vrfy_net_if_ipv4_addr_rm_by_index(int index,
					 const struct net_in_addr *addr)
{
	struct net_in_addr addr_v4;
	struct net_if *iface;

	iface = z_vrfy_net_if_get_by_index(index);
	if (!iface) {
		return false;
	}

	K_OOPS(k_usermode_from_copy(&addr_v4, (void *)addr, sizeof(addr_v4)));

	return (uint32_t)z_impl_net_if_ipv4_addr_rm_by_index(index, &addr_v4);
}

#include <zephyr/syscalls/net_if_ipv4_addr_rm_by_index_mrsh.c>
#endif /* CONFIG_USERSPACE */

void net_if_ipv4_addr_foreach(struct net_if *iface, net_if_ip_addr_cb_t cb,
			      void *user_data)
{
	struct net_if_ipv4 *ipv4;

	if (iface == NULL) {
		return;
	}

	net_if_lock(iface);

	ipv4 = iface->config.ip.ipv4;
	if (ipv4 == NULL) {
		goto out;
	}

	ARRAY_FOR_EACH(ipv4->unicast, i) {
		struct net_if_addr *if_addr = &ipv4->unicast[i].ipv4;

		if (!if_addr->is_used) {
			continue;
		}

		cb(iface, if_addr, user_data);
	}

out:
	net_if_unlock(iface);
}

static struct net_if_mcast_addr *ipv4_maddr_find(struct net_if *iface,
						 bool is_used,
						 const struct net_in_addr *addr)
{
	struct net_if_ipv4 *ipv4 = iface->config.ip.ipv4;

	if (!ipv4) {
		return NULL;
	}

	ARRAY_FOR_EACH(ipv4->mcast, i) {
		if ((is_used && !ipv4->mcast[i].is_used) ||
		    (!is_used && ipv4->mcast[i].is_used)) {
			continue;
		}

		if (addr) {
			if (!net_ipv4_addr_cmp(&ipv4->mcast[i].address.in_addr,
					       addr)) {
				continue;
			}
		}

		return &ipv4->mcast[i];
	}

	return NULL;
}
struct net_if_mcast_addr *net_if_ipv4_maddr_add(struct net_if *iface,
						const struct net_in_addr *addr)
{
	struct net_if_mcast_addr *maddr = NULL;
	int ret;

	if (iface == NULL || addr == NULL) {
		return NULL;
	}

	if (!net_ipv4_is_addr_mcast(addr)) {
		NET_DBG("Address %s is not a multicast address.",
			net_sprint_ipv4_addr(addr));
		return NULL;
	}

	net_if_lock(iface);

	if (net_if_config_ipv4_get(iface, NULL) < 0) {
		goto out;
	}

	maddr = net_if_ipv4_maddr_lookup(addr, &iface);
	if (maddr != NULL) {
		NET_DBG("Multicast address %s is already registered (ref %ld).",
			net_sprint_ipv4_addr(addr), atomic_get(&maddr->atomic_ref));
		net_if_maddr_ref(maddr);
		goto out;
	}

	maddr = ipv4_maddr_find(iface, false, NULL);
	if (maddr) {
		maddr->is_used = true;
		maddr->is_joined = false;
		maddr->address.family = NET_AF_INET;
		maddr->address.in_addr.s4_addr32[0] = addr->s4_addr32[0];
#if defined(CONFIG_NET_IPV4_IGMP)
		maddr->igmp_resp_timeout = sys_timepoint_calc(K_FOREVER);
		maddr->igmp_retx_timeout = sys_timepoint_calc(K_FOREVER);
		maddr->igmp_retx_left = 0U;
#endif
#if defined(CONFIG_NET_IPV4_IGMPV3)
		maddr->sources_len = 0;
#endif
		ret = net_if_mcast_ip_addr_update(iface, &maddr->address, true);
		if ((ret < 0) && (ret != -ENOTSUP)) {
			NET_DBG("Failed to add multicast address %s to iface %d (%p)",
				net_sprint_ipv4_addr(addr), net_if_get_by_iface(iface),
				iface);
			maddr->is_used = false;
			maddr = NULL;
			goto out;
		}

		net_if_maddr_ref_init(maddr);

		NET_DBG("interface %d (%p) address %s added",
			net_if_get_by_iface(iface), iface,
			net_sprint_ipv4_addr(addr));

		net_mgmt_event_notify_with_info(
			NET_EVENT_IPV4_MADDR_ADD, iface,
			&maddr->address.in_addr,
			sizeof(struct net_in_addr));
	}

out:
	net_if_unlock(iface);

	return maddr;
}

bool net_if_ipv4_maddr_rm(struct net_if *iface, const struct net_in_addr *addr)
{
	struct net_if_mcast_addr *maddr;
	bool ret = false;
	int refcount;

	if (iface == NULL || addr == NULL) {
		return ret;
	}

	net_if_lock(iface);

	maddr = ipv4_maddr_find(iface, true, addr);
	if (maddr == NULL) {
		goto out;
	}

	refcount = net_if_maddr_unref(maddr);
	if (refcount > 0) {
		NET_DBG("interface %d (%p) address %s still in use (ref %ld)",
			net_if_get_by_iface(iface), iface, net_sprint_ipv4_addr(addr),
			atomic_get(&maddr->atomic_ref));
		goto out;
	}
	if (refcount < 0) {
		/* Already released. */
		ret = true;
		goto out;
	}

	maddr->is_used = false;

	(void)net_if_mcast_ip_addr_update(iface, &maddr->address, false);

	NET_DBG("interface %d (%p) address %s removed",
		net_if_get_by_iface(iface), iface, net_sprint_ipv4_addr(addr));

	net_mgmt_event_notify_with_info(NET_EVENT_IPV4_MADDR_DEL, iface,
					&maddr->address.in_addr,
					sizeof(struct net_in_addr));

	ret = true;

out:
	net_if_unlock(iface);

	return ret;
}

void net_if_ipv4_maddr_foreach(struct net_if *iface, net_if_ip_maddr_cb_t cb,
			       void *user_data)
{
	struct net_if_ipv4 *ipv4;

	if (iface == NULL || cb == NULL) {
		return;
	}

	net_if_lock(iface);

	ipv4 = iface->config.ip.ipv4;
	if (!ipv4) {
		goto out;
	}

	for (int i = 0; i < NET_IF_MAX_IPV4_MADDR; i++) {
		if (!ipv4->mcast[i].is_used) {
			continue;
		}

		cb(iface, &ipv4->mcast[i], user_data);
	}

out:
	net_if_unlock(iface);
}

struct net_if_mcast_addr *net_if_ipv4_maddr_lookup(const struct net_in_addr *maddr,
						   struct net_if **ret)
{
	struct net_if_mcast_addr *addr = NULL;

	STRUCT_SECTION_FOREACH(net_if, iface) {
		if (ret && *ret && iface != *ret) {
			continue;
		}

		net_if_lock(iface);

		addr = ipv4_maddr_find(iface, true, maddr);
		if (addr) {
			if (ret) {
				*ret = iface;
			}

			net_if_unlock(iface);
			goto out;
		}

		net_if_unlock(iface);
	}

out:
	return addr;
}

void net_if_ipv4_maddr_leave(struct net_if *iface, struct net_if_mcast_addr *addr)
{
	if (iface == NULL || addr == NULL) {
		return;
	}

	net_if_lock(iface);
	addr->is_joined = false;
	net_if_unlock(iface);
}

void net_if_ipv4_maddr_join(struct net_if *iface, struct net_if_mcast_addr *addr)
{
	if (iface == NULL || addr == NULL) {
		return;
	}

	net_if_lock(iface);
	addr->is_joined = true;
	net_if_unlock(iface);
}

#if defined(CONFIG_NET_IPV4)

void net_if_ipv4_nbr_flush(struct net_if *iface)
{
	/* The ARP cache has a lock of its own and the interface lock cannot be
	 * taken for a NULL interface anyway, so do not take it here.
	 */
	net_arp_clear_cache(iface);
}

bool net_if_ipv4_nbr_rm(struct net_if *iface, const struct net_in_addr *addr)
{
	if (addr == NULL) {
		return false;
	}

	return net_arp_entry_rm(iface, addr);
}

#endif /* CONFIG_NET_IPV4 */

#if defined(CONFIG_NET_NATIVE_IPV4)
uint8_t net_if_ipv4_get_ttl(struct net_if *iface)
{
	int ret = 0;

	net_if_lock(iface);

	if (net_if_config_ipv4_get(iface, NULL) < 0) {
		goto out;
	}

	if (!iface->config.ip.ipv4) {
		goto out;
	}

	ret = iface->config.ip.ipv4->ttl;
out:
	net_if_unlock(iface);

	return ret;
}

void net_if_ipv4_set_ttl(struct net_if *iface, uint8_t ttl)
{
	net_if_lock(iface);

	if (net_if_config_ipv4_get(iface, NULL) < 0) {
		goto out;
	}

	if (!iface->config.ip.ipv4) {
		goto out;
	}

	iface->config.ip.ipv4->ttl = ttl;
out:
	net_if_unlock(iface);
}

uint8_t net_if_ipv4_get_mcast_ttl(struct net_if *iface)
{
	int ret = 0;

	net_if_lock(iface);

	if (net_if_config_ipv4_get(iface, NULL) < 0) {
		goto out;
	}

	if (!iface->config.ip.ipv4) {
		goto out;
	}

	ret = iface->config.ip.ipv4->mcast_ttl;
out:
	net_if_unlock(iface);

	return ret;
}

void net_if_ipv4_set_mcast_ttl(struct net_if *iface, uint8_t ttl)
{
	net_if_lock(iface);

	if (net_if_config_ipv4_get(iface, NULL) < 0) {
		goto out;
	}

	if (!iface->config.ip.ipv4) {
		goto out;
	}

	iface->config.ip.ipv4->mcast_ttl = ttl;
out:
	net_if_unlock(iface);
}

struct net_if_router *net_if_ipv4_router_lookup(struct net_if *iface,
						const struct net_in_addr *addr)
{
	return iface_router_lookup(iface, NET_AF_INET, addr);
}

struct net_if_router *net_if_ipv4_router_find_default(struct net_if *iface,
						      const struct net_in_addr *addr)
{
	return iface_router_find_default(iface, NET_AF_INET, addr);
}

struct net_if_router *net_if_ipv4_router_add(struct net_if *iface,
					     const struct net_in_addr *addr,
					     bool is_default,
					     uint16_t lifetime)
{
	return iface_router_add(iface, NET_AF_INET, addr, is_default, lifetime);
}

bool net_if_ipv4_router_rm(struct net_if_router *router)
{
	return iface_router_rm(router);
}

int net_if_ipv4_route_add(struct net_if *iface, const struct net_in_addr *addr, uint8_t mask_len,
			  const struct net_in_addr *nexthop, uint32_t lifetime)
{
#if defined(CONFIG_NET_IPV4_ROUTE)
	struct net_route_entry *route;

	route = net_route_ipv4_add(iface, (struct net_in_addr *)addr, mask_len,
				   (struct net_in_addr *)nexthop, lifetime, 0);

	return route == NULL ? -ENOMEM : 0;
#else
	ARG_UNUSED(iface);
	ARG_UNUSED(addr);
	ARG_UNUSED(mask_len);
	ARG_UNUSED(nexthop);
	ARG_UNUSED(lifetime);

	return -ENOTSUP;
#endif
}

static void iface_ipv4_init(int if_count)
{
	int i;

	if (if_count > ARRAY_SIZE(ipv4_addresses)) {
		NET_WARN("You have %zu IPv4 net_if addresses but %d "
			 "network interfaces", ARRAY_SIZE(ipv4_addresses),
			 if_count);
		NET_WARN("Consider increasing CONFIG_NET_IF_MAX_IPV4_COUNT "
			 "value.");
	}

	for (i = 0; i < ARRAY_SIZE(ipv4_addresses); i++) {
		ipv4_config_defaults_set(&ipv4_addresses[i].ipv4);
	}
}

static void leave_ipv4_mcast_all(struct net_if *iface)
{
	struct net_if_ipv4 *ipv4 = iface->config.ip.ipv4;

	if (!ipv4) {
		return;
	}

	ARRAY_FOR_EACH(ipv4->mcast, i) {
		if (!ipv4->mcast[i].is_used ||
		    !ipv4->mcast[i].is_joined) {
			continue;
		}

		net_ipv4_igmp_send_leave(iface, &ipv4->mcast[i]);
	}
}

static void iface_ipv4_start(struct net_if *iface)
{
	if (!net_if_flag_is_set(iface, NET_IF_IPV4)) {
		return;
	}

	if (IS_ENABLED(CONFIG_NET_IPV4_ACD)) {
		net_if_start_acd(iface);
	}
}

/* To be called when interface comes up so that all the non-joined multicast
 * groups are joined.
 */
static void rejoin_ipv4_mcast_groups(struct net_if *iface)
{
	struct net_if_mcast_addr *ifaddr, *next;
	struct net_if_ipv4 *ipv4;
	sys_slist_t rejoin_needed;

	net_if_lock(iface);

	if (!net_if_flag_is_set(iface, NET_IF_IPV4)) {
		goto out;
	}

	if (net_if_config_ipv4_get(iface, &ipv4) < 0) {
		goto out;
	}

	sys_slist_init(&rejoin_needed);

	/* Rejoin any mcast address present on the interface, but marked as not joined. */
	ARRAY_FOR_EACH(ipv4->mcast, i) {
		if (!ipv4->mcast[i].is_used ||
		    net_if_ipv4_maddr_is_joined(&ipv4->mcast[i])) {
			continue;
		}

		sys_slist_prepend(&rejoin_needed, &ipv4->mcast[i].rejoin_node);
	}

	net_if_unlock(iface);

	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&rejoin_needed, ifaddr, next, rejoin_node) {
		int ret;

		ret = net_ipv4_igmp_rejoin(iface, ifaddr);
		if (ret < 0) {
			NET_ERR("Cannot join mcast address %s for %d (%d)",
				net_sprint_ipv4_addr(&ifaddr->address.in_addr),
				net_if_get_by_iface(iface), ret);
		} else {
			NET_DBG("Rejoined mcast address %s for %d",
				net_sprint_ipv4_addr(&ifaddr->address.in_addr),
				net_if_get_by_iface(iface));
		}
	}

	return;

out:
	net_if_unlock(iface);
}

/* To be called when interface comes operational down so that multicast
 * groups are rejoined when back up.
 */
static void clear_joined_ipv4_mcast_groups(struct net_if *iface)
{
	struct net_if_ipv4 *ipv4;

	net_if_lock(iface);

	if (!net_if_flag_is_set(iface, NET_IF_IPV4)) {
		goto out;
	}

	if (net_if_config_ipv4_get(iface, &ipv4) < 0) {
		goto out;
	}

	ARRAY_FOR_EACH(ipv4->mcast, i) {
		if (!ipv4->mcast[i].is_used) {
			continue;
		}

		net_if_ipv4_maddr_leave(iface, &ipv4->mcast[i]);
	}

out:
	net_if_unlock(iface);
}

#endif /* CONFIG_NET_NATIVE_IPV4 */
#else  /* CONFIG_NET_IPV4 */
struct net_if_mcast_addr *net_if_ipv4_maddr_lookup(const struct net_in_addr *addr,
						   struct net_if **iface)
{
	ARG_UNUSED(addr);
	ARG_UNUSED(iface);

	return NULL;
}

struct net_if_addr *net_if_ipv4_addr_lookup(const struct net_in_addr *addr,
					    struct net_if **ret)
{
	ARG_UNUSED(addr);
	ARG_UNUSED(ret);

	return NULL;
}

struct net_in_addr *net_if_ipv4_get_global_addr(struct net_if *iface,
					    enum net_addr_state addr_state)
{
	ARG_UNUSED(addr_state);
	ARG_UNUSED(iface);

	return NULL;
}
#endif /* CONFIG_NET_IPV4 */

#if !defined(CONFIG_NET_NATIVE_IPV4)
#define leave_ipv4_mcast_all(...)
#define clear_joined_ipv4_mcast_groups(...)
#define iface_ipv4_init(...)
#define iface_ipv4_start(...)
#endif /* !CONFIG_NET_NATIVE_IPV4 */

struct net_if *net_if_select_src_iface(const struct net_sockaddr *dst)
{
	struct net_if *iface = NULL;

	if (!dst) {
		goto out;
	}

	if (IS_ENABLED(CONFIG_NET_IPV6) && dst->sa_family == NET_AF_INET6) {
		iface = net_if_ipv6_select_src_iface(&net_sin6(dst)->sin6_addr);
		goto out;
	}

	if (IS_ENABLED(CONFIG_NET_IPV4) && dst->sa_family == NET_AF_INET) {
		iface = net_if_ipv4_select_src_iface(&net_sin(dst)->sin_addr);
		goto out;
	}

out:
	if (iface == NULL) {
		iface = net_if_get_default();
	}

	return iface;
}

static struct net_if_addr *get_ifaddr(struct net_if *iface,
				      net_sa_family_t family,
				      const void *addr,
				      unsigned int *mcast_addr_count)
{
	struct net_if_addr *ifaddr = NULL;

	net_if_lock(iface);

	if (IS_ENABLED(CONFIG_NET_IPV6) && family == NET_AF_INET6) {
		struct net_if_ipv6 *ipv6 =
			COND_CODE_1(CONFIG_NET_IPV6, (iface->config.ip.ipv6), (NULL));
		struct net_in6_addr maddr;
		unsigned int maddr_count = 0;
		int found = -1;

		if (ipv6 == NULL) {
			goto out;
		}

		net_ipv6_addr_create_solicited_node((struct net_in6_addr *)addr,
						    &maddr);

		ARRAY_FOR_EACH(ipv6->unicast, i) {
			struct net_in6_addr unicast_maddr;

			if (!ipv6->unicast[i].is_used) {
				continue;
			}

			/* Count how many times this solicited-node multicast address is identical
			 * for all the used unicast addresses
			 */
			net_ipv6_addr_create_solicited_node(
				&ipv6->unicast[i].address.in6_addr,
				&unicast_maddr);

			if (net_ipv6_addr_cmp(&maddr, &unicast_maddr)) {
				maddr_count++;
			}

			if (!net_ipv6_addr_cmp(&ipv6->unicast[i].address.in6_addr, addr)) {
				continue;
			}

			found = i;
		}

		if (found >= 0) {
			ifaddr = &ipv6->unicast[found];

			if (mcast_addr_count != NULL) {
				*mcast_addr_count = maddr_count;
			}
		}

		goto out;
	}

	if (IS_ENABLED(CONFIG_NET_IPV4) && family == NET_AF_INET) {
		struct net_if_ipv4 *ipv4 =
			COND_CODE_1(CONFIG_NET_IPV4, (iface->config.ip.ipv4), (NULL));

		if (ipv4 == NULL) {
			goto out;
		}

		ARRAY_FOR_EACH(ipv4->unicast, i) {
			if (!ipv4->unicast[i].ipv4.is_used) {
				continue;
			}

			if (!net_ipv4_addr_cmp(&ipv4->unicast[i].ipv4.address.in_addr,
					       addr)) {
				continue;
			}

			ifaddr = &ipv4->unicast[i].ipv4;

			goto out;
		}
	}

out:
	net_if_unlock(iface);

	return ifaddr;
}

/* This helper function is used only in tests. */
#if defined(CONFIG_NET_TEST)
struct net_if_addr *net_if_ipv6_get_ifaddr(struct net_if *iface,
					   const void *addr)
{
	return get_ifaddr(iface, NET_AF_INET6, addr, NULL);
}
#endif /* CONFIG_NET_TEST */

static void remove_ipv6_ifaddr(struct net_if *iface,
			       struct net_if_addr *ifaddr,
			       unsigned int maddr_count)
{
	struct net_if_ipv6 *ipv6;

	net_if_lock(iface);

	ipv6 = COND_CODE_1(CONFIG_NET_IPV6, (iface->config.ip.ipv6), (NULL));
	if (!ipv6) {
		goto out;
	}

	if (!ifaddr->is_infinite) {
		k_mutex_lock(&global_lock, K_FOREVER);

#if defined(CONFIG_NET_NATIVE_IPV6)
		sys_slist_find_and_remove(&active_address_lifetime_timers,
					  &ifaddr->lifetime.node);

		if (sys_slist_is_empty(&active_address_lifetime_timers)) {
			k_work_cancel_delayable(&address_lifetime_timer);
		}
#endif
		k_mutex_unlock(&global_lock);
	}

#if defined(CONFIG_NET_IPV6_DAD)
	if (!net_if_flag_is_set(iface, NET_IF_IPV6_NO_ND)) {
		k_mutex_lock(&global_lock, K_FOREVER);
		(void)sys_slist_find_and_remove(&active_dad_timers,
						&ifaddr->dad_node);
		k_mutex_unlock(&global_lock);

		/* A tentative address still has the entry for itself that
		 * the DAD solicitation left in the neighbour cache, so
		 * remove it here. The address state is checked rather than
		 * membership of active_dad_timers, because dad_timeout()
		 * unlinks the address from that list before it processes it
		 * with the lock released.
		 */
		if (ifaddr->addr_state == NET_ADDR_TENTATIVE) {
			net_ipv6_nbr_rm(iface, &ifaddr->address.in6_addr);
		}
	}
#endif

	if (maddr_count == 1) {
		/* Remove the solicited-node multicast address only if no other
		 * unicast address is also using it
		 */
		struct net_in6_addr maddr;

		net_ipv6_addr_create_solicited_node(&ifaddr->address.in6_addr,
						    &maddr);
		net_if_ipv6_maddr_rm(iface, &maddr);
	}

	/* Using the IPv6 address pointer here can give false
	 * info if someone adds a new IP address into this position
	 * in the address array. This is quite unlikely thou.
	 */
	net_mgmt_event_notify_with_info(NET_EVENT_IPV6_ADDR_DEL,
					iface,
					&ifaddr->address.in6_addr,
					sizeof(struct net_in6_addr));
out:
	net_if_unlock(iface);
}

static void remove_ipv4_ifaddr(struct net_if *iface,
			       struct net_if_addr *ifaddr)
{
	struct net_if_ipv4 *ipv4;

	net_if_lock(iface);

	ipv4 = COND_CODE_1(CONFIG_NET_IPV4, (iface->config.ip.ipv4), (NULL));
	if (!ipv4) {
		goto out;
	}

	net_ipv4_acd_cancel(iface, ifaddr);

	net_mgmt_event_notify_with_info(NET_EVENT_IPV4_ADDR_DEL,
					iface,
					&ifaddr->address.in_addr,
					sizeof(struct net_in_addr));
out:
	net_if_unlock(iface);
}

#if defined(CONFIG_NET_IF_LOG_LEVEL)
#define NET_LOG_LEVEL CONFIG_NET_IF_LOG_LEVEL
#else
#define NET_LOG_LEVEL 0
#endif

#if NET_LOG_LEVEL >= LOG_LEVEL_DBG
struct net_if_addr *net_if_addr_ref_debug(struct net_if *iface,
					  net_sa_family_t family,
					  const void *addr,
					  const char *caller,
					  int line)
#else
struct net_if_addr *net_if_addr_ref(struct net_if *iface,
				    net_sa_family_t family,
				    const void *addr)
#endif /* NET_LOG_LEVEL >= LOG_LEVEL_DBG */
{
	struct net_if_addr *ifaddr;
	atomic_val_t ref;

#if NET_LOG_LEVEL >= LOG_LEVEL_DBG
	char addr_str[IS_ENABLED(CONFIG_NET_IPV6) ?
		      NET_INET6_ADDRSTRLEN : NET_INET_ADDRSTRLEN];

	__ASSERT(iface, "iface is NULL (%s():%d)", caller, line);
#endif

	ifaddr = get_ifaddr(iface, family, addr, NULL);

	do {
		ref = ifaddr ? atomic_get(&ifaddr->atomic_ref) : 0;
		if (!ref) {
#if NET_LOG_LEVEL >= LOG_LEVEL_DBG
			NET_ERR("iface %d addr %s (%s():%d)",
				net_if_get_by_iface(iface),
				net_addr_ntop(family,
					      addr,
					      addr_str, sizeof(addr_str)),
				caller, line);
#endif
			return NULL;
		}
	} while (!atomic_cas(&ifaddr->atomic_ref, ref, ref + 1));

#if NET_LOG_LEVEL >= LOG_LEVEL_DBG
	NET_DBG("[%d] ifaddr %s state %d ref %ld (%s():%d)",
		net_if_get_by_iface(iface),
		net_addr_ntop(ifaddr->address.family,
			      (void *)&ifaddr->address.in_addr,
			      addr_str, sizeof(addr_str)),
		ifaddr->addr_state,
		ref + 1,
		caller, line);
#endif

	return ifaddr;
}

#if NET_LOG_LEVEL >= LOG_LEVEL_DBG
int net_if_addr_unref_debug(struct net_if *iface,
			    net_sa_family_t family,
			    const void *addr,
			    struct net_if_addr **ret_ifaddr,
			    const char *caller, int line)
#else
int net_if_addr_unref(struct net_if *iface,
		      net_sa_family_t family,
		      const void *addr,
		      struct net_if_addr **ret_ifaddr)
#endif /* NET_LOG_LEVEL >= LOG_LEVEL_DBG */
{
	struct net_if_addr *ifaddr;
	unsigned int maddr_count = 0;
	atomic_val_t ref;

#if NET_LOG_LEVEL >= LOG_LEVEL_DBG
	char addr_str[IS_ENABLED(CONFIG_NET_IPV6) ?
		      NET_INET6_ADDRSTRLEN : NET_INET_ADDRSTRLEN];

	__ASSERT(iface, "iface is NULL (%s():%d)", caller, line);
#endif

	ifaddr = get_ifaddr(iface, family, addr, &maddr_count);

	if (!ifaddr) {
#if NET_LOG_LEVEL >= LOG_LEVEL_DBG
		NET_ERR("iface %d addr %s (%s():%d)",
			net_if_get_by_iface(iface),
			net_addr_ntop(family,
				      addr,
				      addr_str, sizeof(addr_str)),
			caller, line);
#endif
		return -EINVAL;
	}

	do {
		ref = atomic_get(&ifaddr->atomic_ref);
		if (!ref) {
#if NET_LOG_LEVEL >= LOG_LEVEL_DBG
			NET_ERR("*** ERROR *** iface %d ifaddr %p "
				"is freed already (%s():%d)",
				net_if_get_by_iface(iface),
				ifaddr,
				caller, line);
#endif
			return -EINVAL;
		}

	} while (!atomic_cas(&ifaddr->atomic_ref, ref, ref - 1));

#if NET_LOG_LEVEL >= LOG_LEVEL_DBG
	NET_DBG("[%d] ifaddr %s state %d ref %ld (%s():%d)",
		net_if_get_by_iface(iface),
		net_addr_ntop(ifaddr->address.family,
			      (void *)&ifaddr->address.in_addr,
			      addr_str, sizeof(addr_str)),
		ifaddr->addr_state,
		ref - 1, caller, line);
#endif

	if (ref > 1) {
		if (ret_ifaddr) {
			*ret_ifaddr = ifaddr;
		}

		return ref - 1;
	}

	ifaddr->is_used = false;

	if (IS_ENABLED(CONFIG_NET_IPV6) && family == NET_AF_INET6 && addr != NULL) {
		remove_ipv6_ifaddr(iface, ifaddr, maddr_count);
	}

	if (IS_ENABLED(CONFIG_NET_IPV4) && family == NET_AF_INET && addr != NULL) {
		remove_ipv4_ifaddr(iface, ifaddr);
	}

	return 0;
}

enum net_verdict net_if_recv_data(struct net_if *iface, struct net_pkt *pkt)
{
	const struct net_l2 *l2 = net_if_l2(iface);

	NET_ASSERT(l2 != NULL);

	if (IS_ENABLED(CONFIG_NET_PROMISCUOUS_MODE) &&
	    net_if_is_promisc(iface)) {
		struct net_pkt *new_pkt;

		new_pkt = net_pkt_clone(pkt, K_NO_WAIT);

		if (net_promisc_mode_input(new_pkt) == NET_DROP) {
			net_pkt_unref(new_pkt);
		}
	}

	return l2->recv(iface, pkt);
}

void net_if_register_link_cb(struct net_if_link_cb *link,
			     net_if_link_callback_t cb)
{
	k_mutex_lock(&global_lock, K_FOREVER);

	sys_slist_find_and_remove(&link_callbacks, &link->node);
	sys_slist_prepend(&link_callbacks, &link->node);

	link->cb = cb;

	k_mutex_unlock(&global_lock);
}

void net_if_unregister_link_cb(struct net_if_link_cb *link)
{
	k_mutex_lock(&global_lock, K_FOREVER);

	sys_slist_find_and_remove(&link_callbacks, &link->node);

	k_mutex_unlock(&global_lock);
}

void net_if_call_link_cb(struct net_if *iface, struct net_linkaddr *lladdr,
			 int status)
{
	struct net_if_link_cb *link, *tmp;

	k_mutex_lock(&global_lock, K_FOREVER);

	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&link_callbacks, link, tmp, node) {
		link->cb(iface, lladdr, status);
	}

	k_mutex_unlock(&global_lock);
}

#if defined(CONFIG_NET_RX_CHECKSUM_OFFLOAD) || defined(CONFIG_NET_TX_CHECKSUM_OFFLOAD)
static bool need_calc_checksum(struct net_if *iface, enum ethernet_hw_caps caps,
			      enum net_if_checksum_type chksum_type)
{
	struct ethernet_config config;
	enum ethernet_config_type config_type;

	if (net_if_l2(iface) != &NET_L2_GET_NAME(ETHERNET)) {
		/* For VLANs, figure out the main Ethernet interface and
		 * get the offloading capabilities from it.
		 */
		if (IS_ENABLED(CONFIG_NET_VLAN) && net_eth_is_vlan_interface(iface)) {
			iface = net_eth_get_vlan_main(iface);
			if (iface == NULL) {
				return true;
			}

			NET_ASSERT(net_if_l2(iface) == &NET_L2_GET_NAME(ETHERNET));
		} else {
			return true;
		}
	}

	if (!(net_eth_get_hw_capabilities(iface) & caps)) {
		return true; /* No checksum offload*/
	}

	if (caps == ETHERNET_HW_RX_CHKSUM_OFFLOAD) {
		config_type = ETHERNET_CONFIG_TYPE_RX_CHECKSUM_SUPPORT;
	} else {
		config_type = ETHERNET_CONFIG_TYPE_TX_CHECKSUM_SUPPORT;
	}

	if (net_eth_get_hw_config(iface, config_type, &config) != 0) {
		return false; /* No extra info, assume all offloaded. */
	}

	/* bitmaps are encoded such that this works */
	return !((config.chksum_support & chksum_type) == chksum_type);
}

#endif /* CONFIG_NET_RX_CHECKSUM_OFFLOAD || CONFIG_NET_TX_CHECKSUM_OFFLOAD */

#if defined(CONFIG_NET_TX_CHECKSUM_OFFLOAD)
bool net_if_need_calc_tx_checksum(struct net_if *iface, enum net_if_checksum_type chksum_type)
{
	return need_calc_checksum(iface, ETHERNET_HW_TX_CHKSUM_OFFLOAD, chksum_type);
}
#endif /* CONFIG_NET_TX_CHECKSUM_OFFLOAD */

#if defined(CONFIG_NET_RX_CHECKSUM_OFFLOAD)
bool net_if_need_calc_rx_checksum(struct net_if *iface, enum net_if_checksum_type chksum_type)
{
	return need_calc_checksum(iface, ETHERNET_HW_RX_CHKSUM_OFFLOAD, chksum_type);
}
#endif /* CONFIG_NET_RX_CHECKSUM_OFFLOAD */

int net_if_get_by_iface(struct net_if *iface)
{
	if (!(iface >= _net_if_list_start && iface < _net_if_list_end)) {
		return -1;
	}

	return (iface - _net_if_list_start) + 1;
}

void net_if_foreach(net_if_cb_t cb, void *user_data)
{
	STRUCT_SECTION_FOREACH(net_if, iface) {
		if (!net_if_is_registered(iface)) {
			continue;
		}

		cb(iface, user_data);
	}
}

bool net_if_is_offloaded(struct net_if *iface)
{
	return (IS_ENABLED(CONFIG_NET_OFFLOAD) &&
		net_if_is_ip_offloaded(iface)) ||
	       (IS_ENABLED(CONFIG_NET_SOCKETS_OFFLOAD) &&
		net_if_is_socket_offloaded(iface));
}

static void rejoin_multicast_groups(struct net_if *iface)
{
#if defined(CONFIG_NET_NATIVE_IPV6)
	rejoin_ipv6_mcast_groups(iface);
	if (l2_flags_get(iface) & NET_L2_MULTICAST) {
		join_mcast_allnodes(iface);
	}
#endif
#if defined(CONFIG_NET_NATIVE_IPV4)
	rejoin_ipv4_mcast_groups(iface);
#endif
#if !defined(CONFIG_NET_NATIVE_IPV6) && !defined(CONFIG_NET_NATIVE_IPV4)
	ARG_UNUSED(iface);
#endif
}

static void notify_iface_up(struct net_if *iface)
{
	net_if_flag_set(iface, NET_IF_RUNNING);
	net_mgmt_event_notify(NET_EVENT_IF_UP, iface);

	/* net_virtual_enable() and the IPv6/IPv4 startup below transmit packets
	 * (RS, MLD join) and lock other interfaces, so drop net_if_lock() around
	 * them - otherwise two interfaces coming up concurrently could deadlock
	 * (ABBA). The caller holds the lock exactly once.
	 */
	net_if_unlock(iface);

	net_virtual_enable(iface);

	/* If the interface is only having point-to-point traffic then we do
	 * not need to run DAD etc for it.
	 */
	if (!net_if_is_offloaded(iface) &&
	    !(l2_flags_get(iface) & NET_L2_POINT_TO_POINT)) {
		/* Make sure that we update the IPv6 addresses and join the
		 * multicast groups.
		 */
		rejoin_multicast_groups(iface);
		iface_ipv6_start(iface);
		iface_ipv4_start(iface);
		net_ipv4_autoconf_start(iface);
	}

	net_if_lock(iface);
}

static void notify_iface_down(struct net_if *iface)
{
	net_if_flag_clear(iface, NET_IF_RUNNING);
	net_mgmt_event_notify(NET_EVENT_IF_DOWN, iface);

	/* As in notify_iface_up(), drop net_if_lock() around the parts that
	 * transmit packets and lock other interfaces.
	 */
	net_if_unlock(iface);

	net_virtual_disable(iface);

	if (!net_if_is_offloaded(iface) &&
	    !(l2_flags_get(iface) & NET_L2_POINT_TO_POINT)) {
		iface_ipv6_stop(iface);
		clear_joined_ipv6_mcast_groups(iface);
		clear_joined_ipv4_mcast_groups(iface);
		net_ipv4_autoconf_reset(iface);
	}

	if (IS_ENABLED(CONFIG_NET_NATIVE_TCP)) {
		if (IS_ENABLED(CONFIG_NET_TCP_PRESERVE_CONTEXT_STATE_ON_IFACE_DOWN)) {
			NET_INFO("Not closing TCP connections at interface down");
		} else {
			net_tcp_close_all_for_iface(iface);
		}
	}

	net_if_lock(iface);
}

static void notify_oper_state(struct net_if *iface, const bool up)
{
	if (up) {
		notify_iface_up(iface);
	} else {
		notify_iface_down(iface);
	}
}

const char *net_if_oper_state2str(enum net_if_oper_state state)
{
	switch (state) {
	case NET_IF_OPER_UNKNOWN:
		return "UNKNOWN";
	case NET_IF_OPER_NOTPRESENT:
		return "NOTPRESENT";
	case NET_IF_OPER_DOWN:
		return "DOWN";
	case NET_IF_OPER_LOWERLAYERDOWN:
		return "LOWERLAYERDOWN";
	case NET_IF_OPER_TESTING:
		return "TESTING";
	case NET_IF_OPER_DORMANT:
		return "DORMANT";
	case NET_IF_OPER_UP:
		return "UP";
	default:
		break;
	}

	return "<invalid>";
}

static void update_operational_state(struct net_if *iface)
{
	enum net_if_oper_state prev_state = iface->if_dev->oper_state;
	enum net_if_oper_state new_state = NET_IF_OPER_UNKNOWN;
	bool notified_up, is_up, changed;

	if (!net_if_is_admin_up(iface)) {
		new_state = NET_IF_OPER_DOWN;
		goto exit;
	}

	if (!net_if_is_carrier_ok(iface)) {
#if defined(CONFIG_NET_L2_VIRTUAL)
		if (net_if_l2(iface) == &NET_L2_GET_NAME(VIRTUAL)) {
			new_state = NET_IF_OPER_LOWERLAYERDOWN;
		} else
#endif /* CONFIG_NET_L2_VIRTUAL */
		{
			new_state = NET_IF_OPER_DOWN;
		}

		goto exit;
	}

	if (net_if_is_dormant(iface)) {
		new_state = NET_IF_OPER_DORMANT;
		goto exit;
	}

	new_state = NET_IF_OPER_UP;

exit:
	if (net_if_oper_state_set(iface, new_state) != new_state) {
		NET_ERR("Failed to update oper state to %d", new_state);
		return;
	}

	NET_DBG("iface %d (%p), oper state %s admin %s carrier %s dormant %s",
		net_if_get_by_iface(iface), iface,
		net_if_oper_state2str(net_if_oper_state(iface)),
		net_if_is_admin_up(iface) ? "UP" : "DOWN",
		net_if_is_carrier_ok(iface) ? "ON" : "OFF",
		net_if_is_dormant(iface) ? "ON" : "OFF");

	/* The notify functions release the lock while they run. Another thread may
	 * be inside one of them right now. It reads the operational state again
	 * before it finishes, so it also delivers this change. Do not start a second
	 * notification here, because the two would run at the same time.
	 */
	if (net_if_flag_test_and_set(iface, NET_IF_OPER_NOTIFYING)) {
		/* Tell the running thread about the change, even if the state is
		 * back to what it has delivered by the time it looks again.
		 */
		if ((prev_state == NET_IF_OPER_UP) != (new_state == NET_IF_OPER_UP)) {
			net_if_flag_set(iface, NET_IF_OPER_CHANGED);
		}

		return;
	}

	notified_up = (prev_state == NET_IF_OPER_UP);

	while (true) {
		changed = net_if_flag_test_and_clear(iface, NET_IF_OPER_CHANGED);
		is_up = (net_if_oper_state(iface) == NET_IF_OPER_UP);

		if (is_up == notified_up) {
			if (!changed || !is_up) {
				break;
			}

			/* The interface went down and came back while the last
			 * notification was running. The services are still running
			 * with the old state, so stop them and start them again.
			 */
			notify_oper_state(iface, !is_up);
		}

		notify_oper_state(iface, is_up);
		notified_up = is_up;
	}

	net_if_flag_clear(iface, NET_IF_OPER_NOTIFYING);
}

static void init_igmp(struct net_if *iface)
{
#if defined(CONFIG_NET_IPV4_IGMP)
	/* Ensure IPv4 is enabled for this interface. */
	if (net_if_config_ipv4_get(iface, NULL)) {
		return;
	}

	net_ipv4_igmp_init(iface);
#else
	ARG_UNUSED(iface);
	return;
#endif
}

int net_if_up(struct net_if *iface)
{
	const struct device *dev;
	int status = 0;

	NET_DBG("iface %d (%p)", net_if_get_by_iface(iface), iface);

	net_if_lock(iface);

	if (!net_if_is_registered(iface)) {
		status = -ENODEV;
		goto out;
	}

	if (net_if_flag_is_set(iface, NET_IF_UP)) {
		status = -EALREADY;
		goto out;
	}

	dev = net_if_get_device(iface);
	NET_ASSERT(dev != NULL);

	/* If the device is not ready it is pointless trying to take it up. */
	if (!device_is_ready(dev)) {
		NET_DBG("Device %s (%p) is not ready", dev->name, dev);
		status = -ENXIO;
		goto out;
	}

	/* If the L2 does not support enable just set the flag */
	if (!net_if_l2(iface) || !net_if_l2(iface)->enable) {
		goto done;
	}

	/* Notify L2 to enable the interface. Note that the interface is still down
	 * at this point from network interface point of view i.e., the NET_IF_UP
	 * flag has not been set yet.
	 */
	status = net_if_l2(iface)->enable(iface, true);
	if (status < 0) {
		NET_DBG("Cannot take interface %d up (%d)",
			net_if_get_by_iface(iface), status);
		goto out;
	}

	init_igmp(iface);

done:
	net_if_flag_set(iface, NET_IF_UP);
	net_mgmt_event_notify(NET_EVENT_IF_ADMIN_UP, iface);
	update_operational_state(iface);

out:
	net_if_unlock(iface);

	return status;
}

static int iface_down(struct net_if *iface, bool force)
{
	int status = 0;

	NET_DBG("iface %d", net_if_get_by_iface(iface));

	net_if_lock(iface);

	if (!net_if_flag_is_set(iface, NET_IF_UP)) {
		status = -EALREADY;
		goto out;
	}

	leave_mcast_all(iface);
	leave_ipv4_mcast_all(iface);

	/* If the L2 does not support enable just clear the flag */
	if (!net_if_l2(iface) || !net_if_l2(iface)->enable) {
		goto done;
	}

	/* Notify L2 to disable the interface */
	status = net_if_l2(iface)->enable(iface, false);
	if (status < 0) {
		if (!force) {
			goto out;
		}

		/* The device may be gone, so the interface goes down anyway */
		NET_DBG("Cannot disable interface %d (%d)",
			net_if_get_by_iface(iface), status);
		status = 0;
	}

done:
	net_if_flag_clear(iface, NET_IF_UP);
	net_mgmt_event_notify(NET_EVENT_IF_ADMIN_DOWN, iface);
	update_operational_state(iface);

out:
	net_if_unlock(iface);

	return status;
}

int net_if_down(struct net_if *iface)
{
	return iface_down(iface, false);
}

void net_if_carrier_on(struct net_if *iface)
{
	if (iface == NULL) {
		return;
	}

	net_if_lock(iface);

	if (!net_if_flag_test_and_set(iface, NET_IF_LOWER_UP)) {
		update_operational_state(iface);
	}

	net_if_unlock(iface);
}

void net_if_carrier_off(struct net_if *iface)
{
	if (iface == NULL) {
		return;
	}

	net_if_lock(iface);

	if (net_if_flag_test_and_clear(iface, NET_IF_LOWER_UP)) {
		update_operational_state(iface);
	}

	net_if_unlock(iface);
}

void net_if_dormant_on(struct net_if *iface)
{
	if (iface == NULL) {
		return;
	}

	net_if_lock(iface);

	if (!net_if_flag_test_and_set(iface, NET_IF_DORMANT)) {
		update_operational_state(iface);
	}

	net_if_unlock(iface);
}

void net_if_dormant_off(struct net_if *iface)
{
	if (iface == NULL) {
		return;
	}

	net_if_lock(iface);

	if (net_if_flag_test_and_clear(iface, NET_IF_DORMANT)) {
		update_operational_state(iface);
	}

	net_if_unlock(iface);
}

#if defined(CONFIG_NET_PROMISCUOUS_MODE)
static int promisc_mode_set(struct net_if *iface, bool enable)
{
	enum net_l2_flags l2_flags = 0;

	if (iface == NULL) {
		return -EINVAL;
	}

	l2_flags = l2_flags_get(iface);
	if (!(l2_flags & NET_L2_PROMISC_MODE)) {
		return -ENOTSUP;
	}

#if defined(CONFIG_NET_L2_ETHERNET)
	if (net_if_l2(iface) == &NET_L2_GET_NAME(ETHERNET)) {
		int ret = net_eth_promisc_mode(iface, enable);

		if (ret < 0) {
			return ret;
		}
	}
#else
	ARG_UNUSED(enable);

	return -ENOTSUP;
#endif

	return 0;
}

int net_if_set_promisc(struct net_if *iface)
{
	int ret;

	net_if_lock(iface);

	ret = promisc_mode_set(iface, true);
	if (ret < 0 && ret != -EALREADY) {
		goto out;
	}

	ret = net_if_flag_test_and_set(iface, NET_IF_PROMISC);
	if (ret) {
		ret = -EALREADY;
		goto out;
	}

out:
	net_if_unlock(iface);

	return ret;
}

void net_if_unset_promisc(struct net_if *iface)
{
	int ret;

	net_if_lock(iface);

	ret = promisc_mode_set(iface, false);
	if (ret < 0) {
		goto out;
	}

	net_if_flag_clear(iface, NET_IF_PROMISC);

out:
	net_if_unlock(iface);
}

bool net_if_is_promisc(struct net_if *iface)
{
	if (iface == NULL) {
		return false;
	}

	return net_if_flag_is_set(iface, NET_IF_PROMISC);
}
#endif /* CONFIG_NET_PROMISCUOUS_MODE */

#ifdef CONFIG_NET_POWER_MANAGEMENT

int net_if_suspend(struct net_if *iface)
{
	int ret = 0;

	net_if_lock(iface);

	if (net_if_are_pending_tx_packets(iface)) {
		ret = -EBUSY;
		goto out;
	}

	if (net_if_flag_test_and_set(iface, NET_IF_SUSPENDED)) {
		ret = -EALREADY;
		goto out;
	}

	net_stats_add_suspend_start_time(iface, k_cycle_get_32());

out:
	net_if_unlock(iface);

	return ret;
}

int net_if_resume(struct net_if *iface)
{
	int ret = 0;

	net_if_lock(iface);

	if (!net_if_flag_is_set(iface, NET_IF_SUSPENDED)) {
		ret = -EALREADY;
		goto out;
	}

	net_if_flag_clear(iface, NET_IF_SUSPENDED);

	net_stats_add_suspend_end_time(iface, k_cycle_get_32());

out:
	net_if_unlock(iface);

	return ret;
}

bool net_if_is_suspended(struct net_if *iface)
{
	return net_if_flag_is_set(iface, NET_IF_SUSPENDED);
}

#endif /* CONFIG_NET_POWER_MANAGEMENT */

#if defined(CONFIG_NET_PKT_TIMESTAMP_THREAD)
static void net_tx_ts_thread(void *p1, void *p2, void *p3)
{
	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	struct net_pkt *pkt;

	NET_DBG("Starting TX timestamp callback thread");

	while (1) {
		pkt = k_fifo_get(&tx_ts_queue, K_FOREVER);
		if (pkt) {
			net_if_call_timestamp_cb(pkt);
		}
		net_pkt_unref(pkt);
	}
}

void net_if_register_timestamp_cb(struct net_if_timestamp_cb *handle,
				  struct net_pkt *pkt,
				  struct net_if *iface,
				  net_if_timestamp_callback_t cb)
{
	if (timestamp_cb_dispatch_is_current()) {
		sys_slist_find_and_remove(&timestamp_callbacks, &handle->node);
		sys_slist_prepend(&timestamp_callbacks, &handle->node);

		handle->iface = iface;
		handle->cb = cb;
		handle->pkt = pkt;
		return;
	}

	k_mutex_lock(&global_lock, K_FOREVER);

	sys_slist_find_and_remove(&timestamp_callbacks, &handle->node);
	sys_slist_prepend(&timestamp_callbacks, &handle->node);

	handle->iface = iface;
	handle->cb = cb;
	handle->pkt = pkt;

	k_mutex_unlock(&global_lock);
}

void net_if_unregister_timestamp_cb(struct net_if_timestamp_cb *handle)
{
	if (timestamp_cb_dispatch_is_current()) {
		timestamp_cb_clear(handle);
		return;
	}

	k_mutex_lock(&global_lock, K_FOREVER);

	sys_slist_find_and_remove(&timestamp_callbacks, &handle->node);
	timestamp_cb_clear(handle);

	k_mutex_unlock(&global_lock);
}

void net_if_call_timestamp_cb(struct net_pkt *pkt)
{
	sys_snode_t *sn, *sns;

	k_mutex_lock(&global_lock, K_FOREVER);
	timestamp_cb_dispatch_thread = k_current_get();
	timestamp_cb_dispatch_depth++;

	SYS_SLIST_FOR_EACH_NODE_SAFE(&timestamp_callbacks, sn, sns) {
		struct net_if_timestamp_cb *handle =
			CONTAINER_OF(sn, struct net_if_timestamp_cb, node);

		if (handle->cb == NULL) {
			continue;
		}

		if (((handle->iface == NULL) ||
		     (handle->iface == net_pkt_iface(pkt))) &&
		    (handle->pkt == NULL || handle->pkt == pkt)) {
			handle->cb(pkt);
		}
	}

	timestamp_cb_prune_locked();
	NET_ASSERT(timestamp_cb_dispatch_depth > 0);
	if (timestamp_cb_dispatch_depth > 0) {
		timestamp_cb_dispatch_depth--;
	}

	if (timestamp_cb_dispatch_depth == 0) {
		timestamp_cb_dispatch_thread = NULL;
	}

	k_mutex_unlock(&global_lock);
}

void net_if_add_tx_timestamp(struct net_pkt *pkt)
{
	/* Take the reference first: the timestamp thread may preempt the
	 * caller as soon as the packet is queued, and drop its reference.
	 */
	net_pkt_ref(pkt);
	k_fifo_put(&tx_ts_queue, pkt);
}
#endif /* CONFIG_NET_PKT_TIMESTAMP_THREAD */

bool net_if_is_ethernet(struct net_if *iface)
{
	if (IS_ENABLED(CONFIG_NET_L2_ETHERNET)) {
		return net_if_l2(iface) == &NET_L2_GET_NAME(ETHERNET) &&
		       net_eth_type_is_ethernet(iface);
	}

	return false;
}

struct net_if *net_if_get_first_ethernet(void)
{
	STRUCT_SECTION_FOREACH(net_if, iface) {
		if (!net_if_is_registered(iface)) {
			continue;
		}

		if (net_if_is_ethernet(iface)) {
			return iface;
		}
	}
	return NULL;
}

bool net_if_is_wifi(struct net_if *iface)
{
	if (net_if_is_offloaded(iface)) {
		return net_off_is_wifi_offloaded(iface);
	}

	if (IS_ENABLED(CONFIG_NET_L2_ETHERNET)) {
		return net_if_l2(iface) == &NET_L2_GET_NAME(ETHERNET) &&
			net_eth_type_is_wifi(iface);
	}

	return false;
}

struct net_if *net_if_get_first_wifi(void)
{
	STRUCT_SECTION_FOREACH(net_if, iface) {
		if (!net_if_is_registered(iface)) {
			continue;
		}

		if (net_if_is_wifi(iface)) {
			return iface;
		}
	}
	return NULL;
}

struct net_if *net_if_get_wifi_sta(void)
{
	STRUCT_SECTION_FOREACH(net_if, iface) {
		if (!net_if_is_registered(iface)) {
			continue;
		}

		if (net_if_is_wifi(iface)
#ifdef CONFIG_WIFI_NM
			&& wifi_nm_iface_is_sta(iface)
#endif
			) {
			return iface;
		}
	}

	/* If no STA interface is found, return the first WiFi interface */
	return net_if_get_first_wifi();
}

struct net_if *net_if_get_wifi_sap(void)
{
	STRUCT_SECTION_FOREACH(net_if, iface) {
		if (!net_if_is_registered(iface)) {
			continue;
		}

		if (net_if_is_wifi(iface)
#ifdef CONFIG_WIFI_NM
			&& wifi_nm_iface_is_sap(iface)
#endif
			) {
			return iface;
		}
	}

	/* If no STA interface is found, return the first WiFi interface */
	return net_if_get_first_wifi();
}

struct net_if *net_if_get_wifi_nan(void)
{
#ifdef CONFIG_WIFI_NM
	STRUCT_SECTION_FOREACH(net_if, iface) {
		if (!net_if_is_registered(iface)) {
			continue;
		}

		if (net_if_is_wifi(iface) &&
		    (wifi_nm_get_type_iface(iface) & BIT(WIFI_TYPE_NAN)) != 0U) {
			return iface;
		}
	}
#endif
	return NULL;
}

int net_if_get_name(struct net_if *iface, char *buf, int len)
{
#if defined(CONFIG_NET_INTERFACE_NAME)
	int name_len;

	if (iface == NULL || buf == NULL || len <= 0) {
		return -EINVAL;
	}

	k_mutex_lock(&global_lock, K_FOREVER);

	name_len = strlen(net_if_get_config(iface)->name);
	if (name_len >= len) {
		k_mutex_unlock(&global_lock);
		return -ERANGE;
	}

	/* Copy string and null terminator */
	memcpy(buf, net_if_get_config(iface)->name, name_len + 1);

	k_mutex_unlock(&global_lock);

	return name_len;
#else
	return -ENOTSUP;
#endif
}

int net_if_set_name(struct net_if *iface, const char *buf)
{
#if defined(CONFIG_NET_INTERFACE_NAME)
	int name_len;

	if (iface == NULL || buf == NULL) {
		return -EINVAL;
	}

	name_len = strlen(buf);
	if (name_len >= sizeof(iface->config.name)) {
		return -ENAMETOOLONG;
	}

	k_mutex_lock(&global_lock, K_FOREVER);

	STRUCT_SECTION_FOREACH(net_if, iface_check) {
		if (iface_check == iface) {
			continue;
		}

		if (memcmp(net_if_get_config(iface_check)->name,
			   buf,
			   name_len + 1) == 0) {
			k_mutex_unlock(&global_lock);
			return -EALREADY;
		}
	}

	/* Copy string and null terminator */
	memcpy(net_if_get_config(iface)->name, buf, name_len + 1);

	k_mutex_unlock(&global_lock);

	return 0;
#else
	return -ENOTSUP;
#endif
}

int net_if_get_by_name(const char *name)
{
#if defined(CONFIG_NET_INTERFACE_NAME)
	int ret = -ENOENT;

	if (name == NULL) {
		return -EINVAL;
	}

	k_mutex_lock(&global_lock, K_FOREVER);

	STRUCT_SECTION_FOREACH(net_if, iface) {
		if (!net_if_is_registered(iface)) {
			continue;
		}

		if (strncmp(net_if_get_config(iface)->name, name,
			    sizeof(net_if_get_config(iface)->name)) == 0) {
			ret = net_if_get_by_iface(iface);
			break;
		}
	}

	k_mutex_unlock(&global_lock);

	return ret;
#else
	return -ENOTSUP;
#endif
}

#if defined(CONFIG_NET_INTERFACE_NAME)
static void set_default_name(struct net_if *iface)
{
	char name[CONFIG_NET_INTERFACE_NAME_LEN + 1];
	const char *prefix;
	int if_count;
	int ret;
	uint8_t n;

	if (net_if_is_wifi(iface)) {
		prefix = "wlan";
	} else if (IS_ENABLED(CONFIG_NET_L2_ETHERNET) &&
		   (net_if_l2(iface) == &NET_L2_GET_NAME(ETHERNET))) {
		prefix = "eth";
	} else if (IS_ENABLED(CONFIG_NET_L2_IEEE802154) &&
		   (net_if_l2(iface) == &NET_L2_GET_NAME(IEEE802154))) {
		prefix = "ieee";
	} else if (IS_ENABLED(CONFIG_NET_L2_DUMMY) &&
		   (net_if_l2(iface) == &NET_L2_GET_NAME(DUMMY))) {
		prefix = "dummy";
	} else if (IS_ENABLED(CONFIG_NET_L2_CANBUS_RAW) &&
		   (net_if_l2(iface) == &NET_L2_GET_NAME(CANBUS_RAW))) {
		prefix = "can";
	} else if (IS_ENABLED(CONFIG_NET_L2_PPP) &&
		   (net_if_l2(iface) == &NET_L2_GET_NAME(PPP))) {
		prefix = "ppp";
	} else if (IS_ENABLED(CONFIG_NET_L2_OPENTHREAD) &&
		   (net_if_l2(iface) == &NET_L2_GET_NAME(OPENTHREAD))) {
		prefix = "thread";
	} else if (IS_ENABLED(CONFIG_NET_VLAN) &&
		   (net_if_l2(iface) == &NET_L2_GET_NAME(VIRTUAL)) &&
		   net_eth_is_vlan_interface(iface)) {
		prefix = "vlan";
	} else {
		prefix = "net";
	}

	NET_IFACE_COUNT(&if_count);

	/* Another interface can already have the name, so try the next number.
	 * A long prefix can cut the number off, so the name can repeat. Every
	 * other interface blocks at most one name, which bounds the loop.
	 */
	for (n = 0; n <= MIN(if_count, UINT8_MAX - 1); n++) {
		snprintk(name, sizeof(name), "%s%d", prefix, n);

		ret = net_if_set_name(iface, name);
		if (ret != -EALREADY) {
			break;
		}
	}

	if (ret < 0) {
		NET_WARN("Cannot set default name for interface %d (%p) (%d)",
			 net_if_get_by_iface(iface), iface, ret);
	}
}
#endif /* CONFIG_NET_INTERFACE_NAME */

void net_if_users_put(struct net_if *iface)
{
	if (atomic_dec(&iface->users) == 1 && !net_if_is_registered(iface)) {
		k_sem_give(&iface->users_done);
	}
}

bool net_if_users_get(struct net_if *iface)
{
	/* Raise the count first and read the flag second. If the interface is
	 * being unregistered at the same time, then either net_if_users_wait()
	 * sees this thread in the count and waits for it, or this thread sees
	 * that the interface is not registered, lowers the count again and
	 * returns false. Reading the flag first could miss both.
	 */
	(void)atomic_inc(&iface->users);

	if (!net_if_is_registered(iface)) {
		net_if_users_put(iface);

		return false;
	}

	return true;
}

void net_if_users_wait(struct net_if *iface)
{
	k_sem_reset(&iface->users_done);

	while (atomic_get(&iface->users) != 0) {
		k_sem_take(&iface->users_done, K_FOREVER);
	}
}

#if defined(CONFIG_NET_HOTPLUG)
static K_MUTEX_DEFINE(registration_lock);

int net_if_register(struct net_if *iface)
{
	int ret = 0;

	NET_ASSERT(iface != NULL);

	if (net_mgmt_is_event_context()) {
		return -EDEADLK;
	}

	k_mutex_lock(&registration_lock, K_FOREVER);

	if (!device_is_ready(net_if_get_device(iface))) {
		ret = -ENODEV;
		goto out;
	}

	if (net_if_is_registered(iface)) {
		ret = -EALREADY;
		goto out;
	}

	init_iface(iface);

#if defined(CONFIG_NET_INTERFACE_NAME)
	if (net_if_get_config(iface)->name[0] == '\0') {
		set_default_name(iface);
	}
#endif

	net_stats_prometheus_init(iface);

	net_if_flag_clear(iface, NET_IF_UNREGISTERED);

	net_mgmt_event_notify(NET_EVENT_IF_REGISTERED, iface);

out:
	k_mutex_unlock(&registration_lock);

	return ret;
}

/* The driver does not decide when its interface goes up. The stack does it
 * after the event is delivered, as net_if_post_init() does at boot. An
 * interface that was unregistered in the meantime stays down.
 */
static void if_registered_handler(uint64_t event, struct net_if *iface,
				  void *info, size_t info_length, void *user_data)
{
	ARG_UNUSED(event);
	ARG_UNUSED(info);
	ARG_UNUSED(info_length);
	ARG_UNUSED(user_data);

	if (net_if_flag_is_set(iface, NET_IF_NO_AUTO_START)) {
		return;
	}

	(void)net_if_up(iface);
}

NET_MGMT_REGISTER_EVENT_HANDLER(if_registered, NET_EVENT_IF_REGISTERED,
				if_registered_handler, NULL);

/* Detach what is attached to the interface and what it is attached to */
static void iface_detach(struct net_if *iface)
{
#if defined(CONFIG_NET_L2_VIRTUAL)
	struct virtual_interface_context *vctx, *tmp;

	SYS_SLIST_FOR_EACH_CONTAINER_SAFE(&iface->config.virtual_interfaces,
					  vctx, tmp, node) {
		struct net_if *virtual_iface = vctx->virtual_iface;

		if (IS_ENABLED(CONFIG_NET_VLAN) &&
		    net_eth_is_vlan_interface(virtual_iface)) {
			(void)net_eth_vlan_disable(iface,
						   net_eth_get_vlan_tag(virtual_iface));
		} else {
			(void)net_virtual_interface_attach(virtual_iface, NULL);
		}
	}

	if (net_if_l2(iface) == &NET_L2_GET_NAME(VIRTUAL) &&
	    net_virtual_get_iface(iface) != NULL) {
		(void)net_virtual_interface_attach(iface, NULL);
	}
#endif

#if defined(CONFIG_NET_ETHERNET_BRIDGE)
	if (net_if_l2(iface) == &NET_L2_GET_NAME(ETHERNET)) {
		struct ethernet_context *eth_ctx = net_if_l2_data(iface);

		if (eth_ctx->bridge != NULL) {
			(void)eth_bridge_iface_remove(eth_ctx->bridge, iface);
		}
	}
#endif
}

int net_if_unregister(struct net_if *iface)
{
	int ret = 0;

	NET_ASSERT(iface != NULL);

	if (net_mgmt_is_event_context()) {
		return -EDEADLK;
	}

	k_mutex_lock(&registration_lock, K_FOREVER);

	if (!net_if_is_registered(iface)) {
		ret = -EALREADY;
		goto out;
	}

	net_if_lock(iface);
	net_if_flag_set(iface, NET_IF_UNREGISTERED);
	net_if_unlock(iface);

	net_mgmt_event_notify(NET_EVENT_IF_UNREGISTERING, iface);

	if (IS_ENABLED(CONFIG_NET_DHCPV4)) {
		net_dhcpv4_iface_removed(iface);
	}

	if (IS_ENABLED(CONFIG_NET_DHCPV6)) {
		net_dhcpv6_iface_removed(iface);
	}

	if (IS_ENABLED(CONFIG_NET_IPV6_RA_RDNSS)) {
		net_ipv6_nd_rdnss_clear(iface);
	}

	iface_detach(iface);

	(void)iface_down(iface, true);

	if (IS_ENABLED(CONFIG_NET_IPV4)) {
		(void)net_if_config_ipv4_put(iface);
	}

	if (IS_ENABLED(CONFIG_NET_IPV6)) {
		(void)net_if_config_ipv6_put(iface);
	}

	net_arp_iface_removed(iface);

	if (IS_ENABLED(CONFIG_NET_PROMISCUOUS_MODE)) {
		net_promisc_iface_removed(iface);
	}

#if defined(CONFIG_NET_POWER_MANAGEMENT)
	/* Reset the power management state */
	(void)net_if_resume(iface);
#endif

	/* Deliver the events about the interface going down before it is gone */
	(void)net_mgmt_event_barrier();

	k_mutex_lock(&global_lock, K_FOREVER);

	if (default_iface == iface) {
		default_iface = NULL;
	}

#if defined(CONFIG_NET_INTERFACE_NAME)
	net_if_get_config(iface)->name[0] = '\0';
#endif

	k_mutex_unlock(&global_lock);

	if (IS_ENABLED(CONFIG_NET_CONTEXT)) {
		net_context_iface_removed(iface);
	}

	net_if_users_wait(iface);

#if defined(CONFIG_NET_STATISTICS_PER_INTERFACE)
	/* The counters belong to the device that is gone */
	memset(&iface->stats, 0, sizeof(iface->stats));
#endif

out:
	k_mutex_unlock(&registration_lock);

	return ret;
}
#else
int net_if_register(struct net_if *iface)
{
	ARG_UNUSED(iface);

	return -ENOTSUP;
}

int net_if_unregister(struct net_if *iface)
{
	ARG_UNUSED(iface);

	return -ENOTSUP;
}
#endif /* CONFIG_NET_HOTPLUG */

void net_if_init(void)
{
	int if_count = 0;

	NET_DBG("");

	k_mutex_lock(&global_lock, K_FOREVER);

	net_tc_tx_init();

	STRUCT_SECTION_FOREACH(net_if, iface) {

		NET_ASSERT(iface->if_dev != NULL);

		/* The interface stays in the list when its device is not ready, and
		 * code that walks all interfaces still takes these locks.
		 */
		k_mutex_init(&iface->lock);
		k_mutex_init(&iface->tx_lock);
		k_sem_init(&iface->users_done, 0, 1);

		/* The slot is counted, the rest is done when it is registered. */
		if (!net_if_is_registered(iface)) {
			if_count++;
			continue;
		}

		init_iface(iface);

#if defined(CONFIG_NET_INTERFACE_NAME)
		/* If the driver did not set the name, then set
		 * a default name for the network interface.
		 */
		if (net_if_get_config(iface)->name[0] == '\0') {
			set_default_name(iface);
		}
#endif

		net_stats_prometheus_init(iface);

		if_count++;
	}

	if (if_count == 0) {
		NET_ERR("There is no network interface to work with!");
		goto out;
	}

#if defined(CONFIG_ASSERT)
	/* Do extra check that verifies that interface count is properly
	 * done.
	 */
	int count_if;

	NET_IFACE_COUNT(&count_if);
	NET_ASSERT(count_if == if_count);
#endif

	iface_ipv6_init(if_count);
	iface_ipv4_init(if_count);
	iface_router_init();

#if defined(CONFIG_NET_PKT_TIMESTAMP_THREAD)
	k_thread_create(&tx_thread_ts, tx_ts_stack,
			K_KERNEL_STACK_SIZEOF(tx_ts_stack),
			net_tx_ts_thread,
			NULL, NULL, NULL, TX_TS_THREAD_PRIO, 0, K_NO_WAIT);
	k_thread_name_set(&tx_thread_ts, "tx_tstamp");
#endif /* CONFIG_NET_PKT_TIMESTAMP_THREAD */

out:
	k_mutex_unlock(&global_lock);
}

void net_if_post_init(void)
{
	NET_DBG("");

	/* After TX is running, attempt to bring the interface up */
	STRUCT_SECTION_FOREACH(net_if, iface) {
		if (net_if_is_registered(iface) &&
		    !net_if_flag_is_set(iface, NET_IF_NO_AUTO_START)) {
			net_if_up(iface);
		}
	}
}
