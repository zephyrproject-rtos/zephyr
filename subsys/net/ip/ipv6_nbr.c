/** @file
 * @brief IPv6 Neighbor related functions
 */

/*
 * Copyright (c) 2018 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* By default this prints too much data, set the value to 1 to see
 * neighbor cache contents.
 */
#define NET_DEBUG_NBR 0

#include <zephyr/logging/log.h>
LOG_MODULE_REGISTER(net_ipv6_nd, CONFIG_NET_IPV6_ND_LOG_LEVEL);

#include <errno.h>
#include <stdlib.h>
#include <zephyr/random/random.h>
#include <zephyr/net/net_core.h>
#include <zephyr/net/net_log.h>
#include <zephyr/net/net_pkt.h>
#include <zephyr/net/net_stats.h>
#include <zephyr/net/net_context.h>
#include <zephyr/net/net_mgmt.h>
#include <zephyr/net/dns_resolve.h>
#include <zephyr/net/icmp.h>
#include <zephyr/net/ethernet.h>
#include "net_private.h"
#include "connection.h"
#include "icmpv6.h"
#include "udp_internal.h"
#include "tcp_internal.h"
#include "ipv6.h"
#include "nbr.h"
#include "6lo.h"
#include "route_ipv6.h"
#include "net_stats.h"
#include "pmtu.h"
#include "dhcpv6/dhcpv6_internal.h"

/* Timeout value to be used when allocating net buffer during various
 * neighbor discovery procedures.
 */
#define ND_NET_BUF_TIMEOUT K_MSEC(100)

/* Timeout for various buffer allocations in this file. */
#define NET_BUF_TIMEOUT K_MSEC(50)

/* Maximum reachable time value specified in RFC 4861 section
 * 6.2.1. Router Configuration Variables, AdvReachableTime
 */
#define MAX_REACHABLE_TIME NET_IPV6_MAX_REACHABLE_TIME

/* IPv6 minimum link MTU specified in RFC 8200 section 5
 * Packet Size Issues
 */
#define MIN_IPV6_MTU NET_IPV6_MTU
#define MAX_IPV6_MTU 0xffff
#if defined(CONFIG_NET_IPV6_DAD)
#define NET_IPV6_DAD_NONCE_OPT_LEN 8U
#endif /* CONFIG_NET_IPV6_DAD */

#if defined(CONFIG_NET_IPV6_NBR_CACHE) || defined(CONFIG_NET_IPV6_ND)
/* Global stale counter, whenever ipv6 neighbor enters into
 * stale state, stale counter is incremented by one.
 * When network stack tries to add new neighbor and if table
 * is full, oldest (oldest stale counter) neighbor in stale
 * state will be removed from the table and new entry will be
 * added.
 */
static uint32_t stale_counter;
#endif

#if defined(CONFIG_NET_IPV6_ND)
static void ipv6_nd_reachable_timeout(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(ipv6_nd_reachable_timer, ipv6_nd_reachable_timeout);
static void ipv6_nd_restart_reachable_timer(struct net_nbr *nbr, int64_t time);
#endif

#if defined(CONFIG_NET_IPV6_NBR_CACHE)

/* Protocol constants from RFC 4861 Chapter 10 */
#define MAX_MULTICAST_SOLICIT 3
#define MAX_UNICAST_SOLICIT   3
#define DELAY_FIRST_PROBE_TIME (5 * MSEC_PER_SEC)
#define RETRANS_TIMER 1000 /* ms */

extern void net_neighbor_remove(struct net_nbr *nbr);
extern void net_neighbor_table_clear(struct net_nbr_table *table);

static void ipv6_ns_reply_timeout(struct k_work *work);

/** Neighbor Solicitation reply timer */
static K_WORK_DELAYABLE_DEFINE(ipv6_ns_reply_timer, ipv6_ns_reply_timeout);

NET_NBR_POOL_INIT(net_neighbor_pool,
		  CONFIG_NET_IPV6_MAX_NEIGHBORS,
		  sizeof(struct net_ipv6_nbr_data),
		  net_neighbor_remove);

NET_NBR_TABLE_INIT(NET_NBR_GLOBAL,
		   neighbor,
		   net_neighbor_pool,
		   net_neighbor_table_clear);

static K_MUTEX_DEFINE(nbr_lock);

void net_ipv6_nbr_lock(void)
{
	(void)k_mutex_lock(&nbr_lock, K_FOREVER);
}

void net_ipv6_nbr_unlock(void)
{
	k_mutex_unlock(&nbr_lock);
}

const char *net_ipv6_nbr_state2str(enum net_ipv6_nbr_state state)
{
	switch (state) {
	case NET_IPV6_NBR_STATE_INCOMPLETE:
		return "incomplete";
	case NET_IPV6_NBR_STATE_REACHABLE:
		return "reachable";
	case NET_IPV6_NBR_STATE_STALE:
		return "stale";
	case NET_IPV6_NBR_STATE_DELAY:
		return "delay";
	case NET_IPV6_NBR_STATE_PROBE:
		return "probe";
	case NET_IPV6_NBR_STATE_STATIC:
		return "static";
	}

	return "<invalid state>";
}

static inline struct net_nbr *get_ipv6_nbr(int idx)
{
	return &net_neighbor_pool[idx];
}

static void ipv6_nbr_set_state(struct net_nbr *nbr,
			       enum net_ipv6_nbr_state new_state)
{
	if (new_state == net_ipv6_nbr_data(nbr)->state ||
	    net_ipv6_nbr_data(nbr)->state == NET_IPV6_NBR_STATE_STATIC) {
		return;
	}

	NET_DBG("nbr %p %s -> %s", nbr,
		net_ipv6_nbr_state2str(net_ipv6_nbr_data(nbr)->state),
		net_ipv6_nbr_state2str(new_state));

	net_ipv6_nbr_data(nbr)->state = new_state;

	if (net_ipv6_nbr_data(nbr)->state == NET_IPV6_NBR_STATE_STALE) {
		if (stale_counter + 1 != UINT32_MAX) {
			net_ipv6_nbr_data(nbr)->stale_counter = stale_counter++;
		} else {
			/* Global stale counter reached UINT32_MAX, reset it and
			 * respective neighbors stale counter too.
			 */
			struct net_nbr *n = NULL;
			struct net_ipv6_nbr_data *data = NULL;
			int i;

			stale_counter = 0U;

			for (i = 0; i < CONFIG_NET_IPV6_MAX_NEIGHBORS; i++) {
				n = get_ipv6_nbr(i);
				if (!n || !n->ref) {
					continue;
				}

				data = net_ipv6_nbr_data(nbr);
				if (!data) {
					continue;
				}

				if (data->state != NET_IPV6_NBR_STATE_STALE) {
					continue;
				}

				data->stale_counter = stale_counter++;
			}
		}
	}
}

struct iface_cb_data {
	net_nbr_cb_t cb;
	void *user_data;
};

static void iface_cb(struct net_if *iface, void *user_data)
{
	struct iface_cb_data *data = user_data;
	int i;

	net_ipv6_nbr_lock();

	for (i = 0; i < CONFIG_NET_IPV6_MAX_NEIGHBORS; i++) {
		struct net_nbr *nbr = get_ipv6_nbr(i);

		if (!nbr->ref || nbr->iface != iface) {
			continue;
		}

		data->cb(nbr, data->user_data);
	}

	net_ipv6_nbr_unlock();
}

void net_ipv6_nbr_foreach(net_nbr_cb_t cb, void *user_data)
{
	struct iface_cb_data cb_data = {
		.cb = cb,
		.user_data = user_data,
	};

	/* Return the neighbors according to network interface. This makes it
	 * easier in the callback to use the neighbor information.
	 */
	net_if_foreach(iface_cb, &cb_data);
}

#if NET_DEBUG_NBR
void nbr_print(void)
{
	int i;

	for (i = 0; i < CONFIG_NET_IPV6_MAX_NEIGHBORS; i++) {
		struct net_nbr *nbr = get_ipv6_nbr(i);

		if (!nbr->ref) {
			continue;
		}

		NET_DBG("[%d] %p %d/%d/%d/%d/%d pending %p iface %p/%d "
			"ll %s addr %s",
			i, nbr, nbr->ref, net_ipv6_nbr_data(nbr)->ns_count,
			net_ipv6_nbr_data(nbr)->is_router,
			net_ipv6_nbr_data(nbr)->state,
			net_ipv6_nbr_data(nbr)->link_metric,
			net_ipv6_nbr_data(nbr)->pending,
			nbr->iface, nbr->idx,
			nbr->idx == NET_NBR_LLADDR_UNKNOWN ? "?" :
			net_sprint_ll_addr(
				net_nbr_get_lladdr(nbr->idx)->addr,
				net_nbr_get_lladdr(nbr->idx)->len),
			net_sprint_ipv6_addr(&net_ipv6_nbr_data(nbr)->addr));
	}
}
#else
#define nbr_print(...)
#endif

static struct net_nbr *nbr_lookup(struct net_nbr_table *table,
				  struct net_if *iface,
				  const struct net_in6_addr *addr)
{
	int i;

	for (i = 0; i < CONFIG_NET_IPV6_MAX_NEIGHBORS; i++) {
		struct net_nbr *nbr = get_ipv6_nbr(i);

		if (!nbr->ref) {
			continue;
		}

		if (iface && nbr->iface != iface) {
			continue;
		}

		if (net_ipv6_addr_cmp(&net_ipv6_nbr_data(nbr)->addr, addr)) {
			return nbr;
		}
	}

	return NULL;
}

static inline void nbr_clear_ns_pending(struct net_ipv6_nbr_data *data)
{
	struct net_pkt *pkt;

	data->send_ns = 0;

	while (!k_fifo_is_empty(&data->pending_queue)) {
		pkt = k_fifo_get(&data->pending_queue, K_FOREVER);
		data->pending_count--;

		NET_DBG("Releasing pending pkt %p (ref %ld)",
			pkt, atomic_get(&pkt->atomic_ref) - 2);

		/* Reference taken when queued */
		net_pkt_unref(pkt);

		/* Reference handed over by the sender */
		net_pkt_unref(pkt);
	}
}

/* Detach the queued packets of a resolved neighbor while nbr_lock is held, so
 * they can be transmitted after the lock is released.
 */
static void nbr_collect_pending(struct net_ipv6_nbr_data *data, struct k_fifo *pending_list)
{
	struct net_pkt *pkt;

	while (!k_fifo_is_empty(&data->pending_queue)) {
		pkt = k_fifo_get(&data->pending_queue, K_NO_WAIT);
		if (pkt == NULL) {
			break;
		}

		data->pending_count--;
		k_fifo_put(pending_list, pkt);
	}

	data->send_ns = 0;
}

/* Send packets previously detached by nbr_collect_pending(), without nbr_lock. */
static void nbr_send_pending_list(struct k_fifo *pending_list)
{
	struct net_pkt *pkt;

	while (!k_fifo_is_empty(pending_list)) {
		k_timeout_t timeout = K_FOREVER;
		int ret;

		pkt = k_fifo_get(pending_list, K_NO_WAIT);
		if (pkt == NULL) {
			break;
		}

		NET_DBG("Sending pending pkt %p to %s", pkt,
			net_sprint_ipv6_addr(&NET_IPV6_HDR(pkt)->dst));

		/* Reference taken when queued */
		net_pkt_unref(pkt);

		/* This is not the thread of the sender. Do not wait for the
		 * packets a block is split to.
		 */
		if (net_pkt_gso_type(pkt) != NET_GSO_NONE) {
			timeout = K_NO_WAIT;
		}

		ret = net_try_send_data(pkt, timeout);
		if (ret < 0) {
			NET_DBG("Cannot send pkt %p (%d)", pkt, ret);

			/* The send call of the block has returned already */
			if (ret == -ENOBUFS && net_pkt_gso_type(pkt) != NET_GSO_NONE) {
				net_gso_update_drop_stats(pkt, net_gso_segment_count(pkt));
			}

			net_pkt_unref(pkt);
		}
	}
}

static inline void nbr_free(struct net_nbr *nbr)
{
	NET_DBG("nbr %p", nbr);

	nbr_clear_ns_pending(net_ipv6_nbr_data(nbr));

	net_ipv6_nbr_data(nbr)->reachable = 0;
	net_ipv6_nbr_data(nbr)->reachable_timeout = 0;

	net_nbr_unref(nbr);
	net_nbr_unlink(nbr, NULL);
}

bool net_ipv6_nbr_rm(struct net_if *iface, struct net_in6_addr *addr)
{
	struct net_nbr *nbr;
#if defined(CONFIG_NET_MGMT_EVENT_INFO)
	struct net_event_ipv6_nbr info;
#endif

	net_ipv6_nbr_lock();

	nbr = nbr_lookup(&net_neighbor.table, iface, addr);
	if (!nbr) {
		net_ipv6_nbr_unlock();
		return false;
	}

	/* The caller may have left the interface open, so report the removal
	 * against the one the neighbor was actually found on.
	 */
	iface = nbr->iface;

	/* Remove any routes with nbr as nexthop in first place */
	if (IS_ENABLED(CONFIG_NET_IPV6_ROUTE)) {
		net_route_ipv6_del_by_nexthop(iface, addr);
	}

	nbr_free(nbr);

#if defined(CONFIG_NET_MGMT_EVENT_INFO)
	info.idx = -1;
	net_ipaddr_copy(&info.addr, addr);
	net_mgmt_event_notify_with_info(NET_EVENT_IPV6_NBR_DEL,
					iface, (void *) &info,
					sizeof(struct net_event_ipv6_nbr));
#else
	net_mgmt_event_notify(NET_EVENT_IPV6_NBR_DEL, iface);
#endif

	net_ipv6_nbr_unlock();
	return true;
}

void net_ipv6_nbr_clear_cache(struct net_if *iface)
{
	/* The lock is recursive, so it can be held across net_ipv6_nbr_rm(),
	 * which takes it again. Removing an entry frees its slot, so the
	 * indexed scan simply skips it on the next pass.
	 */
	net_ipv6_nbr_lock();

	for (int i = 0; i < CONFIG_NET_IPV6_MAX_NEIGHBORS; i++) {
		struct net_nbr *nbr = get_ipv6_nbr(i);
		struct net_in6_addr addr;

		if (nbr->ref == 0 || (iface != NULL && nbr->iface != iface) ||
		    net_ipv6_nbr_data(nbr)->state == NET_IPV6_NBR_STATE_STATIC) {
			continue;
		}

		/* Copy the address out first: net_ipv6_nbr_rm() frees the entry
		 * and then reads the address it is passed, so a pointer into the
		 * freed entry would be a use-after-free.
		 */
		net_ipaddr_copy(&addr, &net_ipv6_nbr_data(nbr)->addr);
		net_ipv6_nbr_rm(nbr->iface, &addr);
	}

	net_ipv6_nbr_unlock();
}

#if defined(CONFIG_NET_IPV6_NBR_CACHE)
#define NS_REPLY_TIMEOUT CONFIG_NET_IPV6_NS_TIMEOUT
#else
#define NS_REPLY_TIMEOUT (1 * MSEC_PER_SEC)
#endif /* CONFIG_NET_IPV6_NBR_CACHE */

static void ipv6_ns_reply_timeout(struct k_work *work)
{
	int64_t current = k_uptime_get();
	struct net_nbr *nbr = NULL;
	struct net_ipv6_nbr_data *data;
	struct net_pkt *pending;
	int ret;
	int i;

	ARG_UNUSED(work);

	net_ipv6_nbr_lock();

	for (i = 0; i < CONFIG_NET_IPV6_MAX_NEIGHBORS; i++) {
		int64_t remaining;

		nbr = get_ipv6_nbr(i);

		if (!nbr || !nbr->ref) {
			continue;
		}

		data = net_ipv6_nbr_data(nbr);
		if (!data) {
			continue;
		}

		if (!data->send_ns) {
			continue;
		}

		remaining = data->send_ns + NS_REPLY_TIMEOUT - current;

		if (remaining > 0) {
			if (!k_work_delayable_remaining_get(
				    &ipv6_ns_reply_timer)) {
				net_work_reschedule(&ipv6_ns_reply_timer,
						    K_MSEC(remaining));
			}

			continue;
		}

		data->send_ns = 0;

		/* We did not receive reply to a sent NS */
		if (k_fifo_is_empty(&net_ipv6_nbr_data(nbr)->pending_queue)) {
			/* Silently return, this is not an error as the work
			 * cannot be cancelled in certain cases.
			 */
			continue;
		}

		if (nbr->idx != NET_NBR_LLADDR_UNKNOWN) {
			struct k_fifo pending_list;

			/* Resolved in the meantime, for example by an RA or
			 * a received NS. Send the pending packets without
			 * holding nbr_lock to preserve lock order with
			 * net_if_lock().
			 */
			k_fifo_init(&pending_list);
			nbr_collect_pending(data, &pending_list);

			net_ipv6_nbr_unlock();
			nbr_send_pending_list(&pending_list);
			net_ipv6_nbr_lock();
			continue;
		}

		/* Drop the oldest pending packet. */
		pending = k_fifo_get(&data->pending_queue, K_FOREVER);
		data->pending_count--;

		NET_DBG("NS nbr %p pending %p timeout to %s", nbr, pending,
			net_sprint_ipv6_addr(&NET_IPV6_HDR(pending)->dst));

		NET_DBG("Dropping pending pkt %p", pending);

		/* Reference taken when queued */
		net_pkt_unref(pending);

		/* Reference handed over by the sender */
		net_pkt_unref(pending);

		if (!k_fifo_is_empty(&data->pending_queue)) {
			struct net_if *iface = nbr->iface;
			struct net_in6_addr tgt;
			struct net_in6_addr src;
			bool forwarding;

			/* Solicit again for the remaining packets, which
			 * stay queued in their original order. Use the
			 * source address of the next one, as the first NS did.
			 */
			pending = k_fifo_peek_head(&data->pending_queue);
			net_ipv6_addr_copy_raw(src.s6_addr, NET_IPV6_HDR(pending)->src);
			forwarding = net_pkt_forwarding(pending);
			net_ipaddr_copy(&tgt, &data->addr);

			net_ipv6_nbr_unlock();

			ret = net_ipv6_send_ns(iface, NULL, forwarding ? NULL : &src, NULL, &tgt,
					       false);

			net_ipv6_nbr_lock();

			nbr = nbr_lookup(&net_neighbor.table, iface, &tgt);
			if (nbr == NULL) {
				continue;
			}

			data = net_ipv6_nbr_data(nbr);
			if (ret == 0) {
				if (!k_fifo_is_empty(&data->pending_queue)) {
					data->send_ns = k_uptime_get();

					if (k_work_delayable_remaining_get(&ipv6_ns_reply_timer) ==
					    0) {
						net_work_reschedule(&ipv6_ns_reply_timer,
								    K_MSEC(NS_REPLY_TIMEOUT));
					}
				}

				continue;
			}

			NET_DBG("Cannot send NS (%d), dropping pending packets", ret);

			nbr_clear_ns_pending(data);
		}

		NET_DBG("Dropping neighbor %p", nbr);

		net_nbr_unref(nbr);
	}

	net_ipv6_nbr_unlock();
}

static void nbr_init(struct net_nbr *nbr, struct net_if *iface,
		     const struct net_in6_addr *addr, bool is_router,
		     enum net_ipv6_nbr_state state)
{
	nbr->idx = NET_NBR_LLADDR_UNKNOWN;
	nbr->iface = iface;

	net_ipaddr_copy(&net_ipv6_nbr_data(nbr)->addr, addr);
	ipv6_nbr_set_state(nbr, state);
	net_ipv6_nbr_data(nbr)->is_router = is_router;
	net_ipv6_nbr_data(nbr)->send_ns = 0;

	if (!net_ipv6_nbr_data(nbr)->pending_queue_initialized) {
		/* Initialize the pending queue for this neighbor */
		k_fifo_init(&net_ipv6_nbr_data(nbr)->pending_queue);
		net_ipv6_nbr_data(nbr)->pending_queue_initialized = true;
		net_ipv6_nbr_data(nbr)->pending_count = 0;
	}

#if defined(CONFIG_NET_IPV6_ND)
	net_ipv6_nbr_data(nbr)->reachable = 0;
	net_ipv6_nbr_data(nbr)->reachable_timeout = 0;
#endif
}

static struct net_nbr *nbr_new(struct net_if *iface,
			       const struct net_in6_addr *addr, bool is_router,
			       enum net_ipv6_nbr_state state)
{
	struct net_nbr *nbr = net_nbr_get(&net_neighbor.table);

	if (!nbr) {
		return NULL;
	}

	nbr_init(nbr, iface, addr, is_router, state);

	NET_DBG("nbr %p iface %p/%d state %d IPv6 %s",
		nbr, iface, net_if_get_by_iface(iface), state,
		net_sprint_ipv6_addr(addr));

	return nbr;
}

static void dbg_update_neighbor_lladdr(const struct net_linkaddr *new_lladdr,
				       const struct net_linkaddr *old_lladdr,
				       const struct net_in6_addr *addr)
{
	char out[sizeof("xx:xx:xx:xx:xx:xx:xx:xx")];

	snprintk(out, sizeof(out), "%s",
		 net_sprint_ll_addr(old_lladdr->addr, old_lladdr->len));

	NET_DBG("Updating neighbor %s lladdr %s (was %s)",
		net_sprint_ipv6_addr(addr),
		net_sprint_ll_addr(new_lladdr->addr, new_lladdr->len),
		out);
}

static void dbg_update_neighbor_lladdr_raw(uint8_t *new_lladdr,
					   struct net_linkaddr *old_lladdr,
					   struct net_in6_addr *addr)
{
	struct net_linkaddr lladdr = {
		.len = old_lladdr->len,
	};

	memcpy(lladdr.addr, new_lladdr, lladdr.len);

	dbg_update_neighbor_lladdr(&lladdr, old_lladdr, addr);
}

#define dbg_addr(action, pkt_str, src, dst, pkt)			\
	do {								\
		NET_DBG("%s %s from %s to %s iface %p/%d",		\
			action, pkt_str,				\
			net_sprint_ipv6_addr(src),		\
			net_sprint_ipv6_addr(dst),		\
			net_pkt_iface(pkt),				\
			net_if_get_by_iface(net_pkt_iface(pkt)));	\
	} while (false)

#define dbg_addr_recv(pkt_str, src, dst, pkt)	\
	dbg_addr("Received", pkt_str, src, dst, pkt)

#define dbg_addr_sent(pkt_str, src, dst, pkt)	\
	dbg_addr("Sent", pkt_str, src, dst, pkt)

#define dbg_addr_with_tgt(action, pkt_str, src, dst, target, pkt)	\
	do {								\
		NET_DBG("%s %s from %s to %s, target %s iface %p/%d",	\
			action,						\
			pkt_str,                                        \
			net_sprint_ipv6_addr(src),		\
			net_sprint_ipv6_addr(dst),		\
			net_sprint_ipv6_addr(target),	\
			net_pkt_iface(pkt),				\
			net_if_get_by_iface(net_pkt_iface(pkt)));	\
	} while (false)

#define dbg_addr_recv_tgt(pkt_str, src, dst, tgt, pkt)		\
	dbg_addr_with_tgt("Received", pkt_str, src, dst, tgt, pkt)

#define dbg_addr_sent_tgt(pkt_str, src, dst, tgt, pkt)		\
	dbg_addr_with_tgt("Sent", pkt_str, src, dst, tgt, pkt)

static void ipv6_nd_remove_old_stale_nbr(void)
{
	struct net_nbr *nbr = NULL;
	struct net_ipv6_nbr_data *data = NULL;
	int nbr_idx = -1;
	uint32_t oldest = UINT32_MAX;
	int i;

	for (i = 0; i < CONFIG_NET_IPV6_MAX_NEIGHBORS; i++) {
		nbr = get_ipv6_nbr(i);
		if (!nbr || !nbr->ref) {
			continue;
		}

		data = net_ipv6_nbr_data(nbr);
		if (!data || data->is_router ||
		    data->state != NET_IPV6_NBR_STATE_STALE) {
			continue;
		}

		if (nbr_idx == -1) {
			nbr_idx = i;
			oldest = data->stale_counter;
			continue;
		}

		if (oldest == MIN(oldest, data->stale_counter)) {
			continue;
		}

		nbr_idx = i;
		oldest = data->stale_counter;
	}

	if (nbr_idx != -1) {
		nbr = get_ipv6_nbr(nbr_idx);
		if (!nbr) {
			return;
		}

		net_ipv6_nbr_rm(nbr->iface,
				&net_ipv6_nbr_data(nbr)->addr);
	}
}

static struct net_nbr *add_nbr(struct net_if *iface,
			       const struct net_in6_addr *addr,
			       bool is_router,
			       enum net_ipv6_nbr_state state)
{
	struct net_nbr *nbr;

	nbr = nbr_lookup(&net_neighbor.table, iface, addr);
	if (nbr) {
		return nbr;
	}

	nbr = nbr_new(iface, addr, is_router, state);
	if (nbr) {
		return nbr;
	}

	/* Check if there are any stale neighbors, delete the oldest
	 * one and try to add new neighbor.
	 */
	ipv6_nd_remove_old_stale_nbr();

	nbr = nbr_new(iface, addr, is_router, state);
	if (!nbr) {
		return NULL;
	}

	return nbr;
}

struct net_nbr *net_ipv6_nbr_add(struct net_if *iface,
				 const struct net_in6_addr *addr,
				 const struct net_linkaddr *lladdr,
				 bool is_router,
				 enum net_ipv6_nbr_state state)
{
	struct net_nbr *nbr;
	bool send_ns = false;
	int ret;
#if defined(CONFIG_NET_MGMT_EVENT_INFO)
	struct net_event_ipv6_nbr info;
#endif

	net_ipv6_nbr_lock();

	nbr = add_nbr(iface, addr, is_router, state);
	if (nbr == NULL) {
		NET_ERR("Could not add router neighbor %s [%s]",
			net_sprint_ipv6_addr(addr),
			lladdr ? net_sprint_ll_addr(lladdr->addr, lladdr->len) : "unknown");
		net_ipv6_nbr_unlock();
		return NULL;
	}

	if (lladdr && net_nbr_link(nbr, iface, lladdr) == -EALREADY &&
	    net_ipv6_nbr_data(nbr)->state != NET_IPV6_NBR_STATE_STATIC) {
		/* Update the lladdr if the node was already known */
		struct net_linkaddr *cached_lladdr;

		cached_lladdr = net_nbr_get_lladdr(nbr->idx);

		if (memcmp(cached_lladdr->addr, lladdr->addr, lladdr->len)) {
			dbg_update_neighbor_lladdr(lladdr, cached_lladdr, addr);

			net_linkaddr_set(cached_lladdr, (uint8_t *)lladdr->addr,
					 lladdr->len);

			ipv6_nbr_set_state(nbr, NET_IPV6_NBR_STATE_STALE);
		} else if (net_ipv6_nbr_data(nbr)->state ==
			   NET_IPV6_NBR_STATE_INCOMPLETE) {
			ipv6_nbr_set_state(nbr, NET_IPV6_NBR_STATE_STALE);
		}
	}

	if (net_ipv6_nbr_data(nbr)->state == NET_IPV6_NBR_STATE_INCOMPLETE) {
		send_ns = true;
	}

	NET_DBG("[%d] nbr %p state %d router %d IPv6 %s ll %s iface %p/%d",
		nbr->idx, nbr, state, is_router,
		net_sprint_ipv6_addr(addr),
		lladdr ? net_sprint_ll_addr(lladdr->addr, lladdr->len) : "[unknown]",
		nbr->iface, net_if_get_by_iface(nbr->iface));

#if defined(CONFIG_NET_MGMT_EVENT_INFO)
	info.idx = nbr->idx;
	net_ipaddr_copy(&info.addr, addr);
#endif

	net_ipv6_nbr_unlock();

	if (send_ns) {
		/* Send NS so that we can verify that the neighbor is
		 * reachable. Run without nbr_lock because sending an NS
		 * acquires net_if_lock(), which is ordered outside nbr_lock.
		 */
		ret = net_ipv6_send_ns(iface, NULL, NULL, NULL, addr, false);
		if (ret < 0) {
			NET_DBG("Cannot send NS (%d)", ret);
		}
	}

#if defined(CONFIG_NET_MGMT_EVENT_INFO)
	net_mgmt_event_notify_with_info(NET_EVENT_IPV6_NBR_ADD,
					iface, (void *) &info,
					sizeof(struct net_event_ipv6_nbr));
#else
	net_mgmt_event_notify(NET_EVENT_IPV6_NBR_ADD, iface);
#endif

	return nbr;
}

void net_neighbor_remove(struct net_nbr *nbr)
{
	NET_DBG("Neighbor %p removed", nbr);

	return;
}

void net_neighbor_table_clear(struct net_nbr_table *table)
{
	NET_DBG("Neighbor table %p cleared", table);
}

struct net_in6_addr *net_ipv6_nbr_lookup_by_index(struct net_if *iface,
					      uint8_t idx)
{
	int i;

	if (idx == NET_NBR_LLADDR_UNKNOWN) {
		return NULL;
	}

	net_ipv6_nbr_lock();

	for (i = 0; i < CONFIG_NET_IPV6_MAX_NEIGHBORS; i++) {
		struct net_nbr *nbr = get_ipv6_nbr(i);

		if (!nbr->ref) {
			continue;
		}

		if (iface && nbr->iface != iface) {
			continue;
		}

		if (nbr->idx == idx) {
			net_ipv6_nbr_unlock();
			return &net_ipv6_nbr_data(nbr)->addr;
		}
	}

	net_ipv6_nbr_unlock();
	return NULL;
}
#else
const char *net_ipv6_nbr_state2str(enum net_ipv6_nbr_state state)
{
	return "<unknown state>";
}
#endif /* CONFIG_NET_IPV6_NBR_CACHE */

#if defined(CONFIG_NET_IPV6_DAD)
int net_ipv6_start_dad(struct net_if *iface, struct net_if_addr *ifaddr)
{
	return net_ipv6_send_ns(iface, NULL, NULL, NULL,
				&ifaddr->address.in6_addr, true);
}

static inline bool dad_failed(struct net_if *iface, struct net_in6_addr *addr)
{
	if (net_ipv6_is_ll_addr(addr)) {
		NET_ERR("DAD failed, no ll IPv6 address!");
		return false;
	}

	net_if_ipv6_dad_failed(iface, addr);

	return true;
}
#endif /* CONFIG_NET_IPV6_DAD */

#if defined(CONFIG_NET_IPV6_NBR_CACHE)
/* iface restricts the route and default router lookup. When iface is NULL,
 * pref_iface selects the default router to try first.
 */
static struct net_in6_addr *check_route(struct net_if *iface,
				    struct net_if *pref_iface,
				    struct net_in6_addr *dst,
				    bool *try_route)
{
	struct net_in6_addr *nexthop = NULL;
	struct net_route_entry *route = NULL;
	struct net_if_router *router;

	if (IS_ENABLED(CONFIG_NET_IPV6_ROUTE)) {
		route = net_route_ipv6_lookup(iface, dst);
	}

	/* The IS_ENABLED() check drops the route calls also without
	 * compiler optimization.
	 */
	if (IS_ENABLED(CONFIG_NET_IPV6_ROUTE) && route != NULL) {
		nexthop = net_route_ipv6_get_nexthop(route);

		NET_DBG("Route %p nexthop %s iface %p/%d",
			route,
			nexthop ? net_sprint_ipv6_addr(nexthop) :
			"<unknown>",
			iface, net_if_get_by_iface(iface));

		if (!nexthop) {
			net_route_ipv6_del(route);

			NET_DBG("No route to host %s",
				net_sprint_ipv6_addr(dst));

			return NULL;
		}
	} else {
		/* No specific route to this host, use the default
		 * route instead.
		 */
		router = NULL;
		if (pref_iface != NULL) {
			router = net_if_ipv6_router_find_default(pref_iface, dst);
		}

		if (router == NULL && iface == NULL) {
			router = net_if_ipv6_router_find_default(NULL, dst);
		}

		if (!router) {
			NET_DBG("No default route to %s",
				net_sprint_ipv6_addr(dst));

			/* Try to send the packet anyway */
			nexthop = dst;
			if (try_route) {
				*try_route = true;
			}

			return nexthop;
		}

		nexthop = &router->address.in6_addr;

		NET_DBG("Router %p nexthop %s", router,
			net_sprint_ipv6_addr(nexthop));
	}

	return nexthop;
}

/* Whether a packet whose destination has the longest on-link prefix on best
 * stays on its own interface instead: if the destination is on-link there
 * too, and the prefix there is at least as long.
 */
static bool keep_onlink_pkt_iface(struct net_pkt *pkt, struct net_if *best,
				  const struct net_in6_addr *dst)
{
	struct net_if *pkt_iface = net_pkt_iface(pkt);
	struct net_if_ipv6_prefix *own;
	struct net_if_ipv6_prefix *other;

	if (pkt_iface == NULL || pkt_iface == best) {
		return false;
	}

	own = net_if_ipv6_prefix_get(pkt_iface, dst);
	if (own == NULL) {
		return false;
	}

	other = net_if_ipv6_prefix_get(best, dst);

	return other == NULL || own->len >= other->len;
}

enum net_verdict net_ipv6_prepare_for_send(struct net_pkt *pkt)
{
	NET_PKT_DATA_ACCESS_CONTIGUOUS_DEFINE(ipv6_access, struct net_ipv6_hdr);
	struct net_in6_addr *nexthop = NULL;
	struct net_if *pkt_iface;
	struct net_if *iface = NULL;
	struct net_ipv6_hdr *ip_hdr;
	struct net_in6_addr dst_ip;
	enum net_verdict verdict;
	struct net_nbr *nbr;
	int ret;

	NET_ASSERT(pkt && pkt->buffer);

	pkt_iface = net_pkt_iface(pkt);
	if (net_ipv6_pkt_iface_bound(pkt)) {
		iface = pkt_iface;
	}

	ip_hdr = (struct net_ipv6_hdr *)net_pkt_get_data(pkt, &ipv6_access);
	if (!ip_hdr) {
		return NET_DROP;
	}

	net_ipv6_addr_copy_raw(dst_ip.s6_addr, ip_hdr->dst);

	verdict = net_ipv6_prepare_for_send_fragment(pkt);
	if (verdict != NET_OK) {
		return verdict;
	}

	/* If the IPv6 destination address is not link local, then try to get
	 * the next hop from routing table if we have multi interface routing
	 * enabled. The reason for this is that the neighbor cache will not
	 * contain public IPv6 address information so in that case we should
	 * not enter this branch.
	 */
	if ((net_pkt_lladdr_dst(pkt)->len > 0 &&
	     ((IS_ENABLED(CONFIG_NET_IPV6_FORWARDING) &&
	      (net_ipv6_is_ll_addr(&dst_ip) ||
	       net_if_ipv6_addr_onlink(iface != NULL ? &iface : NULL, &dst_ip) ||
	       net_pkt_forwarding(pkt))) ||
	      !IS_ENABLED(CONFIG_NET_IPV6_FORWARDING))) ||
	    net_ipv6_is_addr_mcast(&dst_ip) ||
	    /* Workaround Linux bug, see:
	     * https://github.com/zephyrproject-rtos/zephyr/issues/3111
	     */
	    net_if_flag_is_set(net_pkt_iface(pkt), NET_IF_POINTOPOINT) ||
	    net_if_flag_is_set(net_pkt_iface(pkt), NET_IF_IPV6_NO_ND)) {
		return NET_OK;
	}

	/* Several interfaces can have the destination on-link, for example two
	 * on one subnet. The longest prefix decides. On a tie the packet keeps
	 * its interface, which may have been chosen for its source address.
	 * Off-link, try its default router and neighbours first. An explicit
	 * binding restricts the route and default router lookup to that interface.
	 */
	if (net_if_ipv6_addr_onlink(&iface, &dst_ip)) {
		if (keep_onlink_pkt_iface(pkt, iface, &dst_ip)) {
			iface = pkt_iface;
		}

		nexthop = &dst_ip;
		net_pkt_set_iface(pkt, iface);
	} else if (net_ipv6_is_ll_addr(&dst_ip)) {
		nexthop = &dst_ip;
	} else {
		/* We need to figure out where the destination
		 * host is located.
		 */
		bool try_route = false;

		nexthop = check_route(iface, pkt_iface, &dst_ip, &try_route);
		if (!nexthop) {
			return NET_DROP;
		}

		if (try_route) {
			goto try_send;
		}
	}

	if (!iface) {
		/* This means that the dst was not onlink, so try to
		 * figure out the interface using nexthop instead.
		 */
		if (pkt_iface != NULL && net_if_ipv6_addr_onlink(&pkt_iface, nexthop)) {
			iface = pkt_iface;
		} else if (net_if_ipv6_addr_onlink(&iface, nexthop)) {
			net_pkt_set_iface(pkt, iface);
		} else {
			/* nexthop might be the nbr list, e.g. a link-local
			 * address of a connected peer. The entry is valid only
			 * under the neighbor lock: once it is released, another
			 * thread can remove the entry, which clears nbr->iface.
			 */
			net_ipv6_nbr_lock();
			nbr = NULL;
			if (pkt_iface != NULL) {
				nbr = nbr_lookup(&net_neighbor.table, pkt_iface, nexthop);
			}

			if (nbr == NULL) {
				nbr = nbr_lookup(&net_neighbor.table, NULL, nexthop);
			}

			if (nbr != NULL) {
				iface = nbr->iface;
			}
			net_ipv6_nbr_unlock();

			if (iface != NULL) {
				net_pkt_set_iface(pkt, iface);
			} else {
				iface = net_pkt_iface(pkt);
			}
		}

		/* If the above check returns null, we try to send
		 * the packet and hope for the best.
		 */
	}

try_send:
	if (IS_ENABLED(CONFIG_NET_IPV6_PMTU)) {
		struct net_pmtu_entry *entry;
		struct net_sockaddr_in6 dst = {
			.sin6_family = NET_AF_INET6,
		};

		net_ipaddr_copy(&dst.sin6_addr, (struct net_in6_addr *)ip_hdr->dst);

		entry = net_pmtu_get_entry((struct net_sockaddr *)&dst);
		if (entry == NULL) {
			ret = net_pmtu_update_mtu((struct net_sockaddr *)&dst,
						  net_if_get_mtu(net_pkt_iface(pkt)));
			if (ret < 0) {
				NET_DBG("Cannot update PMTU for %s (%d)",
					net_sprint_ipv6_addr(&dst.sin6_addr),
					ret);
			}
		}
	}

	net_ipv6_nbr_lock();

	nbr = nbr_lookup(&net_neighbor.table, iface, nexthop);

	NET_DBG("Neighbor lookup %p (%d) iface %p/%d addr %s state %s", nbr,
		nbr ? nbr->idx : NET_NBR_LLADDR_UNKNOWN,
		iface, net_if_get_by_iface(iface),
		net_sprint_ipv6_addr(nexthop),
		nbr ? net_ipv6_nbr_state2str(net_ipv6_nbr_data(nbr)->state) :
		"-");

	if (nbr && nbr->idx != NET_NBR_LLADDR_UNKNOWN) {
		struct net_linkaddr *lladdr;

		lladdr = net_nbr_get_lladdr(nbr->idx);

		(void)net_linkaddr_set(net_pkt_lladdr_dst(pkt), lladdr->addr,
				       lladdr->len);

		NET_DBG("Neighbor %p addr %s", nbr,
			net_sprint_ll_addr(lladdr->addr, lladdr->len));

		/* Start the NUD if we are in STALE state.
		 * See RFC 4861 ch 7.3.3 for details.
		 */
#if defined(CONFIG_NET_IPV6_ND)
		if (net_ipv6_nbr_data(nbr)->state == NET_IPV6_NBR_STATE_STALE) {
			ipv6_nbr_set_state(nbr, NET_IPV6_NBR_STATE_DELAY);

			ipv6_nd_restart_reachable_timer(nbr,
							DELAY_FIRST_PROBE_TIME);
		}
#endif
		net_ipv6_nbr_unlock();
		return NET_OK;
	}

	net_ipv6_nbr_unlock();

#if defined(CONFIG_NET_IPV6_ND)
	struct net_in6_addr src_ip;

	net_ipv6_addr_copy_raw(src_ip.s6_addr, ip_hdr->src);

	iface = net_pkt_iface(pkt);

	NET_DBG("pkt %p (buffer %p) will be sent later to iface %p/%d",
		pkt, pkt->buffer, iface, net_if_get_by_iface(iface));

	/* We need to send NS and wait for NA before sending the packet. If the packet was
	 * forwarded from another interface do not use the original source address.
	 * The packet belongs to the neighbor pending queue from here on, or is
	 * released on error, so it must not be touched afterwards.
	 */
	ret = net_ipv6_send_ns(iface, pkt,
			       net_pkt_forwarding(pkt) ? NULL : &src_ip,
			       NULL, nexthop, false);
	if (ret < 0) {
		NET_DBG("Cannot send NS (%d) iface %p/%d",
			ret, iface, net_if_get_by_iface(iface));
	}

	return NET_CONTINUE;
#else
	ARG_UNUSED(ret);

	NET_DBG("pkt %p (buffer %p) cannot be sent to iface %p/%d, "
		"dropping it.", pkt, pkt->buffer,
		net_pkt_iface(pkt), net_if_get_by_iface(net_pkt_iface(pkt)));

	return NET_DROP;
#endif /* CONFIG_NET_IPV6_ND */
}

struct net_nbr *net_ipv6_nbr_lookup(struct net_if *iface,
				    const struct net_in6_addr *addr)
{
	struct net_nbr *nbr;

	net_ipv6_nbr_lock();
	nbr = nbr_lookup(&net_neighbor.table, iface, addr);
	net_ipv6_nbr_unlock();

	return nbr;
}

struct net_nbr *net_ipv6_get_nbr(struct net_if *iface, uint8_t idx)
{
	struct net_nbr *ret = NULL;
	int i;

	if (idx == NET_NBR_LLADDR_UNKNOWN) {
		return NULL;
	}

	net_ipv6_nbr_lock();

	for (i = 0; i < CONFIG_NET_IPV6_MAX_NEIGHBORS; i++) {
		struct net_nbr *nbr = get_ipv6_nbr(i);

		if (nbr->ref) {
			if (iface && nbr->iface != iface) {
				continue;
			}

			if (nbr->idx == idx) {
				ret = nbr;
				break;
			}
		}
	}

	net_ipv6_nbr_unlock();
	return ret;
}

static inline uint8_t get_llao_len(struct net_if *iface)
{
	struct net_linkaddr *lladdr = net_if_get_link_addr(iface);
	uint8_t total_len;

	NET_ASSERT(lladdr != NULL);

	total_len = lladdr->len + sizeof(struct net_icmpv6_nd_opt_hdr);

	return ROUND_UP(total_len, 8U);
}

/* A router must set the Router (R) flag in its Neighbor Advertisements
 * (RFC 4861 4.4/7.2.4). Return the flag when IPv6 forwarding is enabled,
 * otherwise 0 so host builds keep sending NAs with R=0.
 */
static inline uint8_t na_router_flag(void)
{
	return IS_ENABLED(CONFIG_NET_IPV6_FORWARDING) ? NET_ICMPV6_NA_FLAG_ROUTER : 0U;
}

static inline bool set_llao(struct net_pkt *pkt,
			    struct net_linkaddr *lladdr,
			    uint8_t llao_len, uint8_t type)
{
	struct net_icmpv6_nd_opt_hdr opt_hdr = {
		.type = type,
		.len  = llao_len >> 3,
	};

	NET_ASSERT(lladdr != NULL);

	if (net_pkt_write(pkt, &opt_hdr,
			  sizeof(struct net_icmpv6_nd_opt_hdr)) ||
	    net_pkt_write(pkt, lladdr->addr, lladdr->len) ||
	    net_pkt_memset(pkt, 0, llao_len - lladdr->len - 2)) {
		return false;
	}

	return true;
}

static bool read_llao(struct net_pkt *pkt,
		      uint8_t len,
		      struct net_linkaddr *lladdr)
{
	uint8_t padding;

	lladdr->len = NET_LINK_ADDR_MAX_LENGTH;

	if (net_pkt_lladdr_src(pkt)->len < lladdr->len) {
		lladdr->len = net_pkt_lladdr_src(pkt)->len;
	}

	if (net_pkt_read(pkt, lladdr->addr, lladdr->len)) {
		return false;
	}

	padding = len * 8U - 2 - lladdr->len;
	if (padding) {
		if (net_pkt_skip(pkt, padding)) {
			return false;
		}
	}

	return true;
}

#if defined(CONFIG_NET_IPV6_DAD)
static bool set_dad_nonce_opt(struct net_pkt *pkt,
			      const uint8_t nonce[NET_IF_IPV6_DAD_NONCE_LEN])
{
	struct net_icmpv6_nd_opt_hdr opt_hdr = {
		.type = NET_ICMPV6_ND_OPT_NONCE,
		.len = 1U,
	};

	if (net_pkt_write(pkt, &opt_hdr, sizeof(opt_hdr)) ||
	    net_pkt_write(pkt, nonce, NET_IF_IPV6_DAD_NONCE_LEN)) {
		return false;
	}

	return true;
}

static bool read_dad_nonce_opt(struct net_pkt *pkt,
			       uint8_t len,
			       uint8_t nonce[NET_IF_IPV6_DAD_NONCE_LEN])
{
	size_t opt_len = (size_t)len * 8U;

	if (opt_len < NET_IPV6_DAD_NONCE_OPT_LEN) {
		return false;
	}

	if (net_pkt_read(pkt, nonce, NET_IF_IPV6_DAD_NONCE_LEN)) {
		return false;
	}

	if (opt_len > NET_IPV6_DAD_NONCE_OPT_LEN) {
		if (net_pkt_skip(pkt, opt_len - NET_IPV6_DAD_NONCE_OPT_LEN)) {
			return false;
		}
	}

	return true;
}
#endif /* CONFIG_NET_IPV6_DAD */

int net_ipv6_send_na(struct net_if *iface, const struct net_in6_addr *src,
		     const struct net_in6_addr *dst, const struct net_in6_addr *tgt,
		     uint8_t flags)
{
	NET_PKT_DATA_ACCESS_CONTIGUOUS_DEFINE(na_access,
					      struct net_icmpv6_na_hdr);
	int ret = -ENOBUFS;
	struct net_icmpv6_na_hdr *na_hdr;
	struct net_pkt *pkt;
	uint8_t llao_len;

	llao_len = get_llao_len(iface);

	pkt = net_pkt_alloc_with_buffer(iface,
					sizeof(struct net_icmpv6_na_hdr) +
					llao_len,
					NET_AF_INET6, NET_IPPROTO_ICMPV6,
					ND_NET_BUF_TIMEOUT);
	if (!pkt) {
		return -ENOMEM;
	}

	net_pkt_set_ipv6_hop_limit(pkt, NET_IPV6_ND_HOP_LIMIT);

	if (net_ipv6_create(pkt, src, dst) ||
	    net_icmpv6_create(pkt, NET_ICMPV6_NA, 0)) {
		goto drop;
	}

	na_hdr = (struct net_icmpv6_na_hdr *)net_pkt_get_data(pkt, &na_access);
	if (!na_hdr) {
		goto drop;
	}

	/* Let's make sure reserved part is full of 0 */
	memset(na_hdr, 0, sizeof(struct net_icmpv6_na_hdr));

	na_hdr->flags = flags;
	net_ipv6_addr_copy_raw(na_hdr->tgt, (uint8_t *)tgt);

	if (net_pkt_set_data(pkt, &na_access)) {
		goto drop;
	}

	if (!set_llao(pkt, net_if_get_link_addr(iface),
		      llao_len, NET_ICMPV6_ND_OPT_TLLAO)) {
		goto drop;
	}

	net_pkt_cursor_init(pkt);
	net_ipv6_finalize(pkt, NET_IPPROTO_ICMPV6);

	dbg_addr_sent_tgt("Neighbor Advertisement", src, dst, &na_hdr->tgt,
			  pkt);

	if (net_send_data(pkt) < 0) {
		net_stats_update_ipv6_nd_drop(iface);
		ret = -EINVAL;

		goto drop;
	}

	net_stats_update_icmp_sent(iface);
	net_stats_update_ipv6_nd_sent(iface);

	return 0;

drop:
	net_pkt_unref(pkt);

	return ret;
}

static void ns_routing_info(struct net_pkt *pkt,
			    struct net_in6_addr *nexthop,
			    struct net_in6_addr *tgt)
{
	if (CONFIG_NET_IPV6_LOG_LEVEL >= LOG_LEVEL_DBG) {
		char out[NET_IPV6_ADDR_LEN];

		snprintk(out, sizeof(out), "%s",
			 net_sprint_ipv6_addr(nexthop));

		if (net_ipv6_addr_cmp(nexthop, tgt)) {
			NET_DBG("Routing to %s iface %p/%d",
				out,
				net_pkt_iface(pkt),
				net_if_get_by_iface(net_pkt_iface(pkt)));
		} else {
			NET_DBG("Routing to %s via %s iface %p/%d",
				net_sprint_ipv6_addr(tgt),
				out,
				net_pkt_iface(pkt),
				net_if_get_by_iface(net_pkt_iface(pkt)));
		}
	}
}

static enum net_verdict handle_ns_input(struct net_icmp_ctx *ctx,
					struct net_pkt *pkt,
					struct net_icmp_ip_hdr *hdr,
					struct net_icmp_hdr *icmp_hdr,
					void *user_data)
{
	NET_PKT_DATA_ACCESS_CONTIGUOUS_DEFINE(ns_access,
					      struct net_icmpv6_ns_hdr);
	NET_PKT_DATA_ACCESS_DEFINE(nd_access, struct net_icmpv6_nd_opt_hdr);
	struct net_ipv6_hdr *ip_hdr = hdr->ipv6;
	uint16_t length = net_pkt_get_len(pkt);
	uint8_t flags = 0U;
	bool routing = false;
	struct net_icmpv6_nd_opt_hdr *nd_opt_hdr;
	struct net_icmpv6_ns_hdr *ns_hdr;
	struct net_if_addr *ifaddr;
	const struct net_in6_addr *na_src;
	const struct net_in6_addr *na_dst;
	struct net_in6_addr *tgt;
	struct net_in6_addr ns_tgt, ns_src, ns_dst;
	struct net_linkaddr src_lladdr;
#if defined(CONFIG_NET_IPV6_DAD)
	uint8_t ns_dad_nonce[NET_IF_IPV6_DAD_NONCE_LEN];
	bool ns_dad_nonce_present = false;
#endif
	struct net_pkt_cursor backup;
	int ret;

	src_lladdr.len = 0;

	net_pkt_cursor_backup(pkt, &backup);

	if (net_if_flag_is_set(net_pkt_iface(pkt), NET_IF_IPV6_NO_ND)) {
		goto drop;
	}

	ns_hdr = (struct net_icmpv6_ns_hdr *)net_pkt_get_data(pkt, &ns_access);
	if (!ns_hdr) {
		NET_ERR("DROP: NULL NS header");
		goto drop;
	}

	dbg_addr_recv_tgt("Neighbor Solicitation",
			  &ip_hdr->src, &ip_hdr->dst, &ns_hdr->tgt, pkt);

	net_ipv6_addr_copy_raw(ns_tgt.s6_addr, ns_hdr->tgt);
	net_ipv6_addr_copy_raw(ns_src.s6_addr, ip_hdr->src);
	net_ipv6_addr_copy_raw(ns_dst.s6_addr, ip_hdr->dst);

	net_stats_update_ipv6_nd_recv(net_pkt_iface(pkt));

	if (length < (sizeof(struct net_ipv6_hdr) +
		      sizeof(struct net_icmp_hdr) +
		      sizeof(struct net_icmpv6_ns_hdr))) {
		goto drop;
	}

	if (ip_hdr->hop_limit != NET_IPV6_ND_HOP_LIMIT) {
		goto drop;
	}

	if (net_ipv6_is_addr_mcast(&ns_tgt)) {
		goto drop;
	}

	if (icmp_hdr->code != 0U) {
		goto drop;
	}

	ret = net_pkt_acknowledge_data(pkt, &ns_access);
	if (ret < 0) {
		NET_ERR("DROP: failed to acknowledge NS data");
		goto drop;
	}

	net_pkt_set_ipv6_ext_opt_len(pkt, sizeof(struct net_icmpv6_ns_hdr));
	length -= (sizeof(struct net_ipv6_hdr) + sizeof(struct net_icmp_hdr));

	nd_opt_hdr = (struct net_icmpv6_nd_opt_hdr *)
				net_pkt_get_data(pkt, &nd_access);

	while (nd_opt_hdr && nd_opt_hdr->len > 0 &&
	       net_pkt_ipv6_ext_opt_len(pkt) < length) {
		uint8_t prev_opt_len;

		ret = net_pkt_acknowledge_data(pkt, &nd_access);
		if (ret < 0) {
			NET_ERR("DROP: failed to acknowledge ND data");
			goto drop;
		}

		switch (nd_opt_hdr->type) {
		case NET_ICMPV6_ND_OPT_SLLAO:
			if (net_ipv6_is_addr_unspecified(&ns_src)) {
				goto drop;
			}

			if (!read_llao(pkt, nd_opt_hdr->len, &src_lladdr)) {
				NET_ERR("DROP: failed to read LLAO");
				goto drop;
			}

			break;
#if defined(CONFIG_NET_IPV6_DAD)
		case NET_ICMPV6_ND_OPT_NONCE:
			if (!read_dad_nonce_opt(pkt, nd_opt_hdr->len,
						ns_dad_nonce)) {
				NET_ERR("DROP: failed to read DAD nonce");
				goto drop;
			}

			/* RFC7527 nonce matching is only defined for 8-byte
			 * ND option format (len == 1, 6-byte payload).
			 */
			if (nd_opt_hdr->len == 1U) {
				ns_dad_nonce_present = true;
			}
			break;
#endif
		default:
			NET_DBG("Unknown ND option 0x%x", nd_opt_hdr->type);
			break;
		}

		prev_opt_len = net_pkt_ipv6_ext_opt_len(pkt);

		net_pkt_set_ipv6_ext_opt_len(pkt,
					     net_pkt_ipv6_ext_opt_len(pkt) +
					     (nd_opt_hdr->len << 3));

		if (prev_opt_len >= net_pkt_ipv6_ext_opt_len(pkt)) {
			NET_ERR("DROP: Corrupted NS message");
			goto drop;
		}

		nd_opt_hdr = (struct net_icmpv6_nd_opt_hdr *)
					net_pkt_get_data(pkt, &nd_access);
	}

	if (IS_ENABLED(CONFIG_NET_IPV6_FORWARDING)) {
		ifaddr = net_if_ipv6_addr_lookup(&ns_tgt, NULL);
	} else {
		ifaddr = net_if_ipv6_addr_lookup_by_iface(
			    net_pkt_iface(pkt), &ns_tgt);
	}

	if (!ifaddr) {
		if (IS_ENABLED(CONFIG_NET_IPV6_FORWARDING)) {
			struct net_in6_addr *nexthop;

			nexthop = check_route(NULL, NULL, &ns_tgt, NULL);
			if (nexthop) {
				ns_routing_info(pkt, nexthop, &ns_tgt);
				na_dst = &ns_dst;
				/* Note that the target is not the address of
				 * the "nethop" as that is a link-local address
				 * which is not routable.
				 */
				tgt = &ns_tgt;

				/* Source address must be one of our real
				 * interface address where the packet was
				 * received.
				 */
				na_src = net_if_ipv6_select_src_addr(
						net_pkt_iface(pkt),
						&ns_src);
				if (!na_src) {
					NET_DBG("DROP: No interface address "
						"for dst %s iface %p/%d",
						net_sprint_ipv6_addr(&ns_src),
						net_pkt_iface(pkt),
						net_if_get_by_iface(
							net_pkt_iface(pkt)));
					goto silent_drop;
				}

				routing = true;
				goto nexthop_found;
			}
		}

		NET_DBG("DROP: No such interface address %s",
			net_sprint_ipv6_addr(&ns_tgt));
		goto silent_drop;
	} else {
		tgt = &ifaddr->address.in6_addr;
		na_src = &ns_dst;
	}

nexthop_found:

#if !defined(CONFIG_NET_IPV6_DAD)
	if (net_ipv6_is_addr_unspecified(&ns_src)) {
		goto drop;
	}

#else /* CONFIG_NET_IPV6_DAD */

	/* Do DAD */
	if (net_ipv6_is_addr_unspecified(&ns_src)) {
		if (!net_ipv6_is_addr_solicited_node(&ns_dst)) {
			NET_DBG("DROP: Not solicited node addr %s",
				net_sprint_ipv6_addr(&ns_dst));
			goto silent_drop;
		}

		if (ifaddr->addr_state == NET_ADDR_TENTATIVE &&
		    ns_dad_nonce_present &&
		    memcmp(ifaddr->dad_nonce, ns_dad_nonce,
			   NET_IF_IPV6_DAD_NONCE_LEN) == 0) {
			NET_DBG("DROP: Ignore self DAD probe by nonce for %s iface %p/%d",
				net_sprint_ipv6_addr(&ifaddr->address.in6_addr),
				net_pkt_iface(pkt),
				net_if_get_by_iface(net_pkt_iface(pkt)));
			goto silent_drop;
		}

		if (ifaddr->addr_state == NET_ADDR_TENTATIVE) {
			NET_DBG("DROP: DAD failed for %s iface %p/%d",
				net_sprint_ipv6_addr(&ifaddr->address.in6_addr),
				net_pkt_iface(pkt),
				net_if_get_by_iface(net_pkt_iface(pkt)));

			dad_failed(net_pkt_iface(pkt),
				   &ifaddr->address.in6_addr);
			goto silent_drop;
		}

		/* We reuse the received packet for the NA addresses*/
		net_ipv6_addr_create_ll_allnodes_mcast(&ns_dst);
		net_ipaddr_copy((struct net_in6_addr *)ip_hdr->src,
				net_if_ipv6_select_src_addr(
					net_pkt_iface(pkt), &ns_dst));

		na_src = &ns_src;
		na_dst = &ns_dst;
		flags = NET_ICMPV6_NA_FLAG_OVERRIDE;
		goto send_na;
	}
#endif /* CONFIG_NET_IPV6_DAD */

	if (net_ipv6_is_my_addr(&ns_src)) {
		NET_DBG("DROP: Duplicate IPv6 %s address",
			net_sprint_ipv6_addr(&ns_src));
		goto silent_drop;
	}

	/* Address resolution */
	if (net_ipv6_is_addr_solicited_node(&ns_dst)) {
		na_src = &ns_tgt;
		na_dst = &ns_src;
		flags = NET_ICMPV6_NA_FLAG_SOLICITED |
			NET_ICMPV6_NA_FLAG_OVERRIDE;
		goto send_na;
	}

	if (routing) {
		/* No need to do NUD here when the target is being routed. */
		goto send_na;
	}

	/* Neighbor Unreachability Detection (NUD) */
	if (IS_ENABLED(CONFIG_NET_IPV6_FORWARDING)) {
		ifaddr = net_if_ipv6_addr_lookup(&ns_dst, NULL);
	} else {
		ifaddr = net_if_ipv6_addr_lookup_by_iface(
						net_pkt_iface(pkt),
						&ns_dst);
	}

	if (ifaddr) {
		na_src = &ns_tgt;
		na_dst = &ns_src;
		tgt = &ifaddr->address.in6_addr;
		flags = NET_ICMPV6_NA_FLAG_SOLICITED |
			NET_ICMPV6_NA_FLAG_OVERRIDE;
		goto send_na;
	} else {
		NET_DBG("DROP: NUD failed");
		goto silent_drop;
	}

send_na:
	flags |= na_router_flag();

	if (src_lladdr.len > 0) {
		if (!net_ipv6_nbr_add(net_pkt_iface(pkt),
				      &ns_src, &src_lladdr, false,
				      NET_IPV6_NBR_STATE_INCOMPLETE)) {
			goto drop;
		}
	}

	if (!net_ipv6_send_na(net_pkt_iface(pkt), na_src,
			      na_dst, tgt, flags)) {
		net_pkt_cursor_restore(pkt, &backup);
		return NET_CONTINUE;
	}

	NET_DBG("DROP: Cannot send NA");

	return NET_DROP;

drop:
	net_stats_update_ipv6_nd_drop(net_pkt_iface(pkt));

	return NET_DROP;

silent_drop:
	/* If the event is not really an error then just ignore it and
	 * return NET_CONTINUE so that icmpv6 module will not complain about it.
	 */
	net_stats_update_ipv6_nd_drop(net_pkt_iface(pkt));

	net_pkt_cursor_restore(pkt, &backup);
	return NET_CONTINUE;
}
#endif /* CONFIG_NET_IPV6_NBR_CACHE */

#if defined(CONFIG_NET_IPV6_ND)
static void ipv6_nd_restart_reachable_timer(struct net_nbr *nbr, int64_t time)
{
	int64_t remaining;

	if (nbr) {
		net_ipv6_nbr_data(nbr)->reachable = k_uptime_get();
		net_ipv6_nbr_data(nbr)->reachable_timeout = time;
	}

	remaining = k_ticks_to_ms_ceil32(
		k_work_delayable_remaining_get(&ipv6_nd_reachable_timer));
	if (!remaining || remaining > time) {
		net_work_reschedule(&ipv6_nd_reachable_timer, K_MSEC(time));
	}
}

static void ipv6_nd_reachable_timeout(struct k_work *work)
{
	int64_t current = k_uptime_get();
	struct net_nbr *nbr = NULL;
	struct net_ipv6_nbr_data *data = NULL;
	int ret;
	int i;

	net_ipv6_nbr_lock();

	for (i = 0; i < CONFIG_NET_IPV6_MAX_NEIGHBORS; i++) {
		int64_t remaining;

		nbr = get_ipv6_nbr(i);
		if (!nbr || !nbr->ref) {
			continue;
		}

		data = net_ipv6_nbr_data(nbr);
		if (!data) {
			continue;
		}

		if (!data->reachable) {
			continue;
		}

		remaining = data->reachable + data->reachable_timeout - current;
		if (remaining > 0) {
			ipv6_nd_restart_reachable_timer(NULL, remaining);
			continue;
		}

		data->reachable = 0;

		switch (data->state) {
		case NET_IPV6_NBR_STATE_STATIC:
			NET_ASSERT(false, "Static entry shall never timeout");
			break;

		case NET_IPV6_NBR_STATE_INCOMPLETE:
			if (data->ns_count >= MAX_MULTICAST_SOLICIT) {
				net_ipv6_nbr_rm(nbr->iface, &data->addr);
			} else {
				struct net_if *iface = nbr->iface;
				struct net_in6_addr addr;

				data->ns_count++;
				net_ipaddr_copy(&addr, &data->addr);

				NET_DBG("nbr %p incomplete count %u", nbr,
					data->ns_count);

				net_ipv6_nbr_unlock();

				ret = net_ipv6_send_ns(iface, NULL, NULL, NULL, &addr, false);
				if (ret < 0) {
					NET_DBG("Cannot send NS (%d)", ret);
				}

				net_ipv6_nbr_lock();
			}
			break;

		case NET_IPV6_NBR_STATE_REACHABLE:
			data->state = NET_IPV6_NBR_STATE_STALE;

			NET_DBG("nbr %p moving %s state to STALE (%d)",
				nbr,
				net_sprint_ipv6_addr(&data->addr),
				data->state);
			break;

		case NET_IPV6_NBR_STATE_STALE:
			NET_DBG("nbr %p removing stale address %s",
				nbr,
				net_sprint_ipv6_addr(&data->addr));
			net_ipv6_nbr_rm(nbr->iface, &data->addr);
			break;

		case NET_IPV6_NBR_STATE_DELAY:
			data->state = NET_IPV6_NBR_STATE_PROBE;
			data->ns_count = 0U;

			NET_DBG("nbr %p moving %s state to PROBE (%d)",
				nbr,
				net_sprint_ipv6_addr(&data->addr),
				data->state);

			/* Intentionally continuing to probe state */
			__fallthrough;

		case NET_IPV6_NBR_STATE_PROBE:
			if (data->ns_count >= MAX_UNICAST_SOLICIT) {
				net_ipv6_nbr_rm(nbr->iface, &data->addr);
			} else {
				struct net_if *iface = nbr->iface;
				struct net_in6_addr addr;

				data->ns_count++;
				net_ipaddr_copy(&addr, &data->addr);

				NET_DBG("nbr %p probe count %u", nbr,
					data->ns_count);

				ipv6_nd_restart_reachable_timer(nbr, RETRANS_TIMER);

				net_ipv6_nbr_unlock();

				ret = net_ipv6_send_ns(iface, NULL, NULL, &addr, &addr, false);
				if (ret < 0) {
					NET_DBG("Cannot send NS (%d)", ret);
				}

				net_ipv6_nbr_lock();
			}
			break;
		}
	}

	net_ipv6_nbr_unlock();
}

void net_ipv6_nbr_set_reachable_timer(struct net_if *iface,
				      struct net_nbr *nbr)
{
	uint32_t time;

	time = net_if_ipv6_get_reachable_time(iface);

	NET_ASSERT(time, "Zero reachable timeout!");

	NET_DBG("Starting reachable timer nbr %p data %p time %d ms",
		nbr, net_ipv6_nbr_data(nbr), time);

	ipv6_nd_restart_reachable_timer(nbr, time);
}

void net_ipv6_nbr_reachability_hint(struct net_if *iface,
				    const struct net_in6_addr *ipv6_addr)
{
	struct net_nbr *nbr = NULL;

	net_ipv6_nbr_lock();

	nbr = nbr_lookup(&net_neighbor.table, iface, ipv6_addr);

	NET_DBG("nbr %p got rechability hint", nbr);

	if (nbr && net_ipv6_nbr_data(nbr)->state != NET_IPV6_NBR_STATE_INCOMPLETE &&
	    net_ipv6_nbr_data(nbr)->state != NET_IPV6_NBR_STATE_STATIC) {
		ipv6_nbr_set_state(nbr, NET_IPV6_NBR_STATE_REACHABLE);

		/* We might have active timer from PROBE */
		net_ipv6_nbr_data(nbr)->reachable = 0;
		net_ipv6_nbr_data(nbr)->reachable_timeout = 0;

		net_ipv6_nbr_set_reachable_timer(iface, nbr);
	}

	net_ipv6_nbr_unlock();
}
#endif /* CONFIG_NET_IPV6_ND */

#if defined(CONFIG_NET_IPV6_NBR_CACHE)
static inline bool handle_na_neighbor(struct net_pkt *pkt,
				      struct net_icmpv6_na_hdr *na_hdr,
				      struct net_in6_addr *na_tgt,
				      uint16_t tllao_offset)
{
	struct net_linkaddr lladdr = { 0 };
	bool lladdr_changed = false;
	struct net_linkaddr *cached_lladdr;
	struct net_nbr *nbr;
	bool point_to_point = net_if_flag_is_set(net_pkt_iface(pkt), NET_IF_POINTOPOINT);

	net_ipv6_nbr_lock();

	nbr = nbr_lookup(&net_neighbor.table, net_pkt_iface(pkt), na_tgt);

	NET_DBG("Neighbor lookup %p iface %p/%d addr %s", nbr,
		net_pkt_iface(pkt), net_if_get_by_iface(net_pkt_iface(pkt)),
		net_sprint_ipv6_addr(na_tgt));

	if (!nbr) {
		nbr_print();

		NET_DBG("No such neighbor found, msg discarded");
		goto err;
	}

	if (tllao_offset) {
		lladdr.len = net_pkt_lladdr_src(pkt)->len;

		net_pkt_cursor_init(pkt);

		if (net_pkt_skip(pkt, tllao_offset) ||
		    net_pkt_read(pkt, lladdr.addr, lladdr.len)) {
			goto err;
		}
	}

	if (nbr->idx == NET_NBR_LLADDR_UNKNOWN) {
		struct net_linkaddr nbr_lladdr;

		/* RFC 7066, ch 2.2:
		 * for point-to-point interfaces the target link layer address is not required.
		 */
		if (!tllao_offset && !point_to_point) {
			NET_DBG("No target link layer address.");
			goto err;
		}

		(void)net_linkaddr_set(&nbr_lladdr, lladdr.addr, lladdr.len);

		if (net_nbr_link(nbr, net_pkt_iface(pkt), &nbr_lladdr)) {
			nbr_free(nbr);
			goto err;
		}

		NET_DBG("[%d] nbr %p state %d IPv6 %s ll %s",
			nbr->idx, nbr, net_ipv6_nbr_data(nbr)->state,
			net_sprint_ipv6_addr(na_tgt),
			net_sprint_ll_addr(nbr_lladdr.addr, nbr_lladdr.len));
	}

	cached_lladdr = net_nbr_get_lladdr(nbr->idx);
	if (!cached_lladdr) {
		NET_DBG("No lladdr but index defined");
		goto err;
	}

	if (tllao_offset) {
		lladdr_changed = memcmp(lladdr.addr,
					cached_lladdr->addr,
					cached_lladdr->len);
	}

	/* Update the cached address if we do not yet known it */
	if (net_ipv6_nbr_data(nbr)->state == NET_IPV6_NBR_STATE_INCOMPLETE) {
		if (!tllao_offset && !point_to_point) {
			goto err;
		}

		if (lladdr_changed) {
			dbg_update_neighbor_lladdr_raw(
				lladdr.addr, cached_lladdr, na_tgt);

			net_linkaddr_set(cached_lladdr, lladdr.addr,
					 cached_lladdr->len);
		}

		if (na_hdr->flags & NET_ICMPV6_NA_FLAG_SOLICITED) {
			ipv6_nbr_set_state(nbr, NET_IPV6_NBR_STATE_REACHABLE);
			net_ipv6_nbr_data(nbr)->ns_count = 0U;

			/* We might have active timer from PROBE */
			net_ipv6_nbr_data(nbr)->reachable = 0;
			net_ipv6_nbr_data(nbr)->reachable_timeout = 0;

			net_ipv6_nbr_set_reachable_timer(net_pkt_iface(pkt),
							 nbr);
		} else {
			ipv6_nbr_set_state(nbr, NET_IPV6_NBR_STATE_STALE);
		}

		net_ipv6_nbr_data(nbr)->is_router =
			(na_hdr->flags & NET_ICMPV6_NA_FLAG_ROUTER);

		goto send_pending;
	}

	/* We do not update the address if override bit is not set
	 * and we have a valid address in the cache.
	 */
	if (!(na_hdr->flags & NET_ICMPV6_NA_FLAG_OVERRIDE) && lladdr_changed) {
		if (net_ipv6_nbr_data(nbr)->state ==
		    NET_IPV6_NBR_STATE_REACHABLE) {
			ipv6_nbr_set_state(nbr, NET_IPV6_NBR_STATE_STALE);
		}

		goto err;
	}

	if (na_hdr->flags & NET_ICMPV6_NA_FLAG_OVERRIDE ||
	    (!(na_hdr->flags & NET_ICMPV6_NA_FLAG_OVERRIDE) &&
	     !lladdr_changed)) {

		if (lladdr_changed) {
			dbg_update_neighbor_lladdr_raw(
				lladdr.addr, cached_lladdr, na_tgt);

			net_linkaddr_set(cached_lladdr, lladdr.addr,
					 cached_lladdr->len);
		}

		if (na_hdr->flags & NET_ICMPV6_NA_FLAG_SOLICITED) {
			ipv6_nbr_set_state(nbr, NET_IPV6_NBR_STATE_REACHABLE);

			/* We might have active timer from PROBE */
			net_ipv6_nbr_data(nbr)->reachable = 0;
			net_ipv6_nbr_data(nbr)->reachable_timeout = 0;

			net_ipv6_nbr_set_reachable_timer(net_pkt_iface(pkt),
							 nbr);
		} else {
			if (lladdr_changed) {
				ipv6_nbr_set_state(nbr,
						   NET_IPV6_NBR_STATE_STALE);
			}
		}
	}

	if (net_ipv6_nbr_data(nbr)->is_router &&
	    !(na_hdr->flags & NET_ICMPV6_NA_FLAG_ROUTER)) {
		/* Update the routing if the peer is no longer
		 * a router.
		 */
		/* FIXME */
	}

	net_ipv6_nbr_data(nbr)->is_router =
		(na_hdr->flags & NET_ICMPV6_NA_FLAG_ROUTER);

send_pending:
	{
		struct k_fifo pending_list;

		/* Detach pending messages under nbr_lock and send them after releasing
		 * it, since net_try_send_data() takes net_if_lock().
		 */
		k_fifo_init(&pending_list);
		nbr_collect_pending(net_ipv6_nbr_data(nbr), &pending_list);

		net_ipv6_nbr_unlock();

		nbr_send_pending_list(&pending_list);
		return true;
	}

err:
	net_ipv6_nbr_unlock();
	return false;
}

static enum net_verdict handle_na_input(struct net_icmp_ctx *ctx,
					struct net_pkt *pkt,
					struct net_icmp_ip_hdr *hdr,
					struct net_icmp_hdr *icmp_hdr,
					void *user_data)
{
	NET_PKT_DATA_ACCESS_CONTIGUOUS_DEFINE(na_access,
					      struct net_icmpv6_na_hdr);
	NET_PKT_DATA_ACCESS_DEFINE(nd_access, struct net_icmpv6_nd_opt_hdr);
	struct net_ipv6_hdr *ip_hdr = hdr->ipv6;
	uint16_t length = net_pkt_get_len(pkt);
	uint16_t tllao_offset = 0U;
	struct net_icmpv6_nd_opt_hdr *nd_opt_hdr;
	struct net_icmpv6_na_hdr *na_hdr;
	struct net_in6_addr na_tgt, na_dst;
	struct net_if_addr *ifaddr;
	struct net_pkt_cursor backup;
	int ret;

	if (net_if_flag_is_set(net_pkt_iface(pkt), NET_IF_IPV6_NO_ND)) {
		goto drop;
	}

	net_pkt_cursor_backup(pkt, &backup);

	na_hdr = (struct net_icmpv6_na_hdr *)net_pkt_get_data(pkt, &na_access);
	if (!na_hdr) {
		NET_ERR("DROP: NULL NA header");
		goto drop;
	}

	dbg_addr_recv_tgt("Neighbor Advertisement",
			  &ip_hdr->src, &ip_hdr->dst, &na_hdr->tgt, pkt);

	net_stats_update_ipv6_nd_recv(net_pkt_iface(pkt));

	net_ipv6_addr_copy_raw(na_tgt.s6_addr, na_hdr->tgt);
	net_ipv6_addr_copy_raw(na_dst.s6_addr, ip_hdr->dst);

	if (length < (sizeof(struct net_ipv6_hdr) + sizeof(struct net_icmp_hdr) +
		      sizeof(struct net_icmpv6_na_hdr))) {
		goto drop;
	}

	if (ip_hdr->hop_limit != NET_IPV6_ND_HOP_LIMIT) {
		goto drop;
	}

	if (net_ipv6_is_addr_mcast(&na_tgt)) {
		goto drop;
	}

	if ((na_hdr->flags & NET_ICMPV6_NA_FLAG_SOLICITED) &&
	     net_ipv6_is_addr_mcast(&na_dst)) {
		goto drop;
	}

	if (icmp_hdr->code != 0U) {
		goto drop;
	}

	ret = net_pkt_acknowledge_data(pkt, &na_access);
	if (ret < 0) {
		NET_ERR("DROP: failed to acknowledge NA data");
		goto drop;
	}

	net_pkt_set_ipv6_ext_opt_len(pkt, sizeof(struct net_icmpv6_na_hdr));
	length -= (sizeof(struct net_ipv6_hdr) + sizeof(struct net_icmp_hdr));

	nd_opt_hdr = (struct net_icmpv6_nd_opt_hdr *)
				net_pkt_get_data(pkt, &nd_access);

	while (nd_opt_hdr && nd_opt_hdr->len &&
	       net_pkt_ipv6_ext_opt_len(pkt) < length) {
		uint8_t prev_opt_len;

		switch (nd_opt_hdr->type) {
		case NET_ICMPV6_ND_OPT_TLLAO:
			tllao_offset = net_pkt_ip_hdr_len(pkt) +
				net_pkt_ipv6_ext_len(pkt) +
				sizeof(struct net_icmp_hdr) +
				net_pkt_ipv6_ext_opt_len(pkt) + 1 + 1;
			break;

		default:
			NET_DBG("Unknown ND option 0x%x", nd_opt_hdr->type);
			break;
		}

		prev_opt_len = net_pkt_ipv6_ext_opt_len(pkt);

		net_pkt_set_ipv6_ext_opt_len(pkt,
					     net_pkt_ipv6_ext_opt_len(pkt) +
					     (nd_opt_hdr->len << 3));

		if (prev_opt_len >= net_pkt_ipv6_ext_opt_len(pkt)) {
			NET_ERR("DROP: Corrupted NA message");
			goto drop;
		}

		ret = net_pkt_acknowledge_data(pkt, &nd_access);
		if (ret < 0) {
			NET_ERR("DROP: failed to acknowledge ND data");
			goto drop;
		}

		nd_opt_hdr = (struct net_icmpv6_nd_opt_hdr *)
					net_pkt_get_data(pkt, &nd_access);
	}

	ifaddr = net_if_ipv6_addr_lookup_by_iface(net_pkt_iface(pkt), &na_tgt);
	if (ifaddr) {
		NET_DBG("Interface %p/%d already has address %s",
			net_pkt_iface(pkt),
			net_if_get_by_iface(net_pkt_iface(pkt)),
			net_sprint_ipv6_addr(&na_tgt));

#if defined(CONFIG_NET_IPV6_DAD)
		if (ifaddr->addr_state == NET_ADDR_TENTATIVE) {
			dad_failed(net_pkt_iface(pkt), &na_tgt);
		}
#endif /* CONFIG_NET_IPV6_DAD */

		goto drop;
	}

	if (!handle_na_neighbor(pkt, na_hdr, &na_tgt, tllao_offset)) {
		/* Update the statistics but silently drop NA msg if the sender
		 * is not known or if there was an error in the message.
		 * Returning <0 will cause error message to be printed which
		 * is too much for this non error.
		 */
		net_stats_update_ipv6_nd_drop(net_pkt_iface(pkt));
	}

	net_pkt_cursor_restore(pkt, &backup);
	return NET_CONTINUE;

drop:
	net_stats_update_ipv6_nd_drop(net_pkt_iface(pkt));

	return NET_DROP;
}

int net_ipv6_send_ns(struct net_if *iface,
		     struct net_pkt *pending,
		     const struct net_in6_addr *src,
		     const struct net_in6_addr *dst,
		     const struct net_in6_addr *tgt,
		     bool is_my_address)
{
	NET_PKT_DATA_ACCESS_CONTIGUOUS_DEFINE(ns_access,
					      struct net_icmpv6_ns_hdr);
	struct net_pkt *pkt = NULL;
	int ret = -ENOBUFS;
	struct net_icmpv6_ns_hdr *ns_hdr;
	struct net_in6_addr node_dst;
	struct net_nbr *nbr;
#if defined(CONFIG_NET_IPV6_DAD)
	struct net_if_addr *ifaddr = NULL;
#endif
	uint8_t llao_len;

	if (!dst) {
		net_ipv6_addr_create_solicited_node(tgt, &node_dst);
		dst = &node_dst;
	}

	llao_len = get_llao_len(iface);

	if (is_my_address) {
		src = net_ipv6_unspecified_address();
		llao_len = 0U;
#if defined(CONFIG_NET_IPV6_DAD)
		ifaddr = net_if_ipv6_addr_lookup_by_iface(iface, tgt);
		if (ifaddr) {
			sys_rand_get(ifaddr->dad_nonce, NET_IF_IPV6_DAD_NONCE_LEN);
		}
#endif
	} else {
		if (!src) {
			src = net_if_ipv6_select_src_addr(iface, tgt);
		}

		if (net_ipv6_is_addr_unspecified(src)) {
			NET_DBG("No source address for NS (tgt %s)",
				net_sprint_ipv6_addr(tgt));
			ret = -EINVAL;

			goto drop;
		}
	}

	pkt = net_pkt_alloc_with_buffer(iface,
					sizeof(struct net_icmpv6_ns_hdr) +
					llao_len
#if defined(CONFIG_NET_IPV6_DAD)
					+ (is_my_address ?
					   NET_IPV6_DAD_NONCE_OPT_LEN : 0U)
#endif
					,
					NET_AF_INET6, NET_IPPROTO_ICMPV6,
					ND_NET_BUF_TIMEOUT);
	if (!pkt) {
		ret = -ENOMEM;
		goto drop;
	}

	/* Avoid recursive loop with network packet capturing */
	if (IS_ENABLED(CONFIG_NET_CAPTURE) && pending) {
		net_pkt_set_captured(pkt, net_pkt_is_captured(pending));
	}

	net_pkt_set_ipv6_hop_limit(pkt, NET_IPV6_ND_HOP_LIMIT);

	if (net_ipv6_create(pkt, src, dst) ||
	    net_icmpv6_create(pkt, NET_ICMPV6_NS, 0)) {
		goto drop;
	}

	ns_hdr = (struct net_icmpv6_ns_hdr *)net_pkt_get_data(pkt, &ns_access);
	if (!ns_hdr) {
		goto drop;
	}

	ns_hdr->reserved = 0U;
	net_ipv6_addr_copy_raw(ns_hdr->tgt, (uint8_t *)tgt);

	if (net_pkt_set_data(pkt, &ns_access)) {
		goto drop;
	}

	if (!is_my_address) {
		if (!set_llao(pkt, net_if_get_link_addr(iface),
			      llao_len, NET_ICMPV6_ND_OPT_SLLAO)) {
			goto drop;
		}
#if defined(CONFIG_NET_IPV6_DAD)
	} else if (ifaddr) {
		if (!set_dad_nonce_opt(pkt, ifaddr->dad_nonce)) {
			goto drop;
		}
#endif
	}

	net_pkt_cursor_init(pkt);
	net_ipv6_finalize(pkt, NET_IPPROTO_ICMPV6);

	net_ipv6_nbr_lock();
	nbr = add_nbr(iface, tgt, false,
		      NET_IPV6_NBR_STATE_INCOMPLETE);
	if (!nbr) {
		NET_DBG("Could not create new neighbor %s",
			net_sprint_ipv6_addr(&ns_hdr->tgt));
		net_ipv6_nbr_unlock();
		goto drop;
	}

	if (pending != NULL) {
		if (k_fifo_is_empty(&net_ipv6_nbr_data(nbr)->pending_queue)) {
			k_fifo_put(&net_ipv6_nbr_data(nbr)->pending_queue, pending);
			net_ipv6_nbr_data(nbr)->pending_count++;
			pending = net_pkt_ref(pending);

			NET_DBG("Setting timeout %d for NS", NS_REPLY_TIMEOUT);

			net_ipv6_nbr_data(nbr)->send_ns = k_uptime_get();

			/* Let's start the timer if necessary */
			if (!k_work_delayable_remaining_get(&ipv6_ns_reply_timer)) {
				net_work_reschedule(&ipv6_ns_reply_timer,
						    K_MSEC(NS_REPLY_TIMEOUT));
			}
		} else {
			/* If there is already a pending packet
			 * for this neighbor, we do not send the NS but just
			 * add the packet to the pending queue.
			 */
			if (k_queue_unique_append(&net_ipv6_nbr_data(nbr)->pending_queue._queue,
						  pending)) {
				struct net_ipv6_nbr_data *data = net_ipv6_nbr_data(nbr);

				pending = net_pkt_ref(pending);
				data->pending_count++;

				NET_DBG("Adding pending packet %p for NS to nbr %p",
					pending, nbr);

				/* Keep the latest packets: a neighbour that never answers
				 * must not pin the whole TX pool.
				 */
				if (data->pending_count > CONFIG_NET_IPV6_ND_PENDING_MAX) {
					struct net_pkt *oldest =
						k_fifo_get(&data->pending_queue, K_NO_WAIT);

					data->pending_count--;
					NET_DBG("Pending queue for nbr %p full, dropping pkt %p",
						nbr, oldest);

					/* Reference taken when queued */
					net_pkt_unref(oldest);

					/* Reference handed over by the sender */
					net_pkt_unref(oldest);
				}
			} else {
				NET_DBG("Packet %p already pending for "
					"operation for nbr %p.",
					pending, nbr);
			}

			/* Let the system timeout and then send the NS again */
			net_ipv6_nbr_unlock();
			net_pkt_unref(pkt);
			return 0;
		}
	}

	dbg_addr_sent_tgt("Neighbor Solicitation", src, dst, &ns_hdr->tgt, pkt);

	net_ipv6_nbr_unlock();

	if (net_send_data(pkt) < 0) {
		NET_DBG("Cannot send NS %p (pending %p)", pkt, pending);

		if (pending != NULL) {
			net_ipv6_nbr_lock();
			nbr = nbr_lookup(&net_neighbor.table, iface, tgt);
			if (nbr != NULL) {
				nbr_clear_ns_pending(net_ipv6_nbr_data(nbr));
			}
			net_ipv6_nbr_unlock();
			pending = NULL;
		}

		goto drop;
	}

	net_stats_update_icmp_sent(iface);
	net_stats_update_ipv6_nd_sent(iface);

	return 0;

drop:
	if (pending != NULL) {
		net_pkt_unref(pending);
	}

	if (pkt) {
		net_pkt_unref(pkt);
	}

	net_stats_update_ipv6_nd_drop(iface);

	return ret;
}
#endif /* CONFIG_NET_IPV6_NBR_CACHE */

#if defined(CONFIG_NET_IPV6_ND)
int net_ipv6_send_rs(struct net_if *iface)
{
	uint8_t llao_len = 0U;
	int ret = -ENOBUFS;
	const struct net_in6_addr *src;
	struct net_in6_addr dst;
	struct net_pkt *pkt;

	net_ipv6_addr_create_ll_allrouters_mcast(&dst);
	src = net_if_ipv6_select_src_addr(iface, &dst);

	if (!net_ipv6_is_addr_unspecified(src)) {
		llao_len = get_llao_len(iface);
	}

	pkt = net_pkt_alloc_with_buffer(iface,
					sizeof(struct net_icmpv6_rs_hdr) +
					llao_len,
					NET_AF_INET6, NET_IPPROTO_ICMPV6,
					ND_NET_BUF_TIMEOUT);
	if (!pkt) {
		return -ENOMEM;
	}

	net_pkt_set_ipv6_hop_limit(pkt, NET_IPV6_ND_HOP_LIMIT);

	if (net_ipv6_create(pkt, src, &dst) ||
	    net_icmpv6_create(pkt, NET_ICMPV6_RS, 0) ||
	    net_pkt_memset(pkt, 0, sizeof(struct net_icmpv6_rs_hdr))) {
		goto drop;
	}

	if (llao_len > 0) {
		if (!set_llao(pkt, net_if_get_link_addr(iface),
			      llao_len, NET_ICMPV6_ND_OPT_SLLAO)) {
			goto drop;
		}
	}

	net_pkt_cursor_init(pkt);
	net_ipv6_finalize(pkt, NET_IPPROTO_ICMPV6);

	dbg_addr_sent("Router Solicitation", src, &dst, pkt);

	if (net_send_data(pkt) < 0) {
		net_stats_update_ipv6_nd_drop(iface);
		ret = -EINVAL;

		goto drop;
	}

	net_stats_update_icmp_sent(iface);
	net_stats_update_ipv6_nd_sent(iface);

	return 0;

drop:
	net_pkt_unref(pkt);

	return ret;
}

int net_ipv6_start_rs(struct net_if *iface)
{
	return net_ipv6_send_rs(iface);
}

#if defined(CONFIG_NET_IPV6_ND_RA_TX)
/* Router Advertisement transmission constants from RFC 4861 ch. 10. */
#define MIN_DELAY_BETWEEN_RAS 3000 /* ms */
#define MAX_RA_DELAY_TIME     500  /* ms */

static struct k_work_delayable ipv6_ra_timer;
static struct k_work_delayable ipv6_ra_solicited_timer;

static int add_ra_prefix_option(struct net_pkt *pkt,
				struct net_if_ipv6_prefix *prefix)
{
	struct net_icmpv6_nd_opt_hdr opt_hdr = {
		.type = NET_ICMPV6_ND_OPT_PREFIX_INFO,
		.len = (sizeof(struct net_icmpv6_nd_opt_hdr) +
			sizeof(struct net_icmpv6_nd_opt_prefix_info)) / 8U,
	};
	struct net_icmpv6_nd_opt_prefix_info pfx_info = { 0 };
	uint32_t lifetime;

	if (prefix->is_infinite) {
		lifetime = NET_IPV6_ND_INFINITE_LIFETIME;
	} else {
		lifetime = net_timeout_remaining(&prefix->lifetime,
						 k_uptime_get_32());
	}

	pfx_info.prefix_len = prefix->len;
	pfx_info.flags = NET_ICMPV6_RA_FLAG_ONLINK | NET_ICMPV6_RA_FLAG_AUTONOMOUS;
	pfx_info.valid_lifetime = net_htonl(lifetime);
	pfx_info.preferred_lifetime = net_htonl(lifetime);
	net_ipv6_addr_copy_raw(pfx_info.prefix, prefix->prefix.s6_addr);

	if (net_pkt_write(pkt, &opt_hdr, sizeof(opt_hdr)) ||
	    net_pkt_write(pkt, &pfx_info, sizeof(pfx_info))) {
		return -ENOBUFS;
	}

	return 0;
}

int net_ipv6_send_ra(struct net_if *iface, const struct net_in6_addr *dst)
{
	struct net_icmpv6_ra_hdr ra_hdr = { 0 };
	struct net_in6_addr dst_addr;
	struct net_if_ipv6 *ipv6;
	const struct net_in6_addr *src;
	struct net_pkt *pkt = NULL;
	bool is_multicast;
	uint8_t llao_len;
	size_t pkt_len;
	int adv_count = 0;
	int ret = -ENOBUFS;

	is_multicast = (dst == NULL);
	if (is_multicast) {
		net_ipv6_addr_create_ll_allnodes_mcast(&dst_addr);
		dst = &dst_addr;
	}

	/* The prefix array is walked twice below, so keep the interface
	 * locked while the advertisement is constructed. The lock is released
	 * before the packet is handed over to the TX path, as that may need
	 * to take the lock of another interface.
	 */
	net_if_lock(iface);

	ipv6 = iface->config.ip.ipv6;
	if (ipv6 == NULL) {
		ret = -ENOTSUP;
		goto unlock;
	}

	/* Router Advertisements must be sourced from a link-local address. */
	src = net_if_ipv6_get_ll(iface, NET_ADDR_PREFERRED);
	if (src == NULL) {
		NET_DBG("No LL address for RA on iface %d",
			net_if_get_by_iface(iface));
		ret = -EADDRNOTAVAIL;
		goto unlock;
	}

	llao_len = get_llao_len(iface);

	ARRAY_FOR_EACH(ipv6->prefix, i) {
		if (ipv6->prefix[i].is_used && ipv6->prefix[i].is_advertised) {
			adv_count++;
		}
	}

	pkt_len = sizeof(struct net_icmpv6_ra_hdr) + llao_len +
		  adv_count * (sizeof(struct net_icmpv6_nd_opt_hdr) +
			       sizeof(struct net_icmpv6_nd_opt_prefix_info));

	pkt = net_pkt_alloc_with_buffer(iface, pkt_len, NET_AF_INET6,
					NET_IPPROTO_ICMPV6, ND_NET_BUF_TIMEOUT);
	if (pkt == NULL) {
		ret = -ENOMEM;
		goto unlock;
	}

	net_pkt_set_ipv6_hop_limit(pkt, NET_IPV6_ND_HOP_LIMIT);

	ra_hdr.cur_hop_limit = net_if_ipv6_get_hop_limit(iface);
	ra_hdr.router_lifetime =
		net_htons(CONFIG_NET_IPV6_ND_RA_TX_ROUTER_LIFETIME);

	if (net_ipv6_create(pkt, src, dst) ||
	    net_icmpv6_create(pkt, NET_ICMPV6_RA, 0) ||
	    net_pkt_write(pkt, &ra_hdr, sizeof(ra_hdr))) {
		goto drop;
	}

	if (llao_len > 0U &&
	    !set_llao(pkt, net_if_get_link_addr(iface), llao_len,
		      NET_ICMPV6_ND_OPT_SLLAO)) {
		goto drop;
	}

	ARRAY_FOR_EACH(ipv6->prefix, i) {
		if (!ipv6->prefix[i].is_used || !ipv6->prefix[i].is_advertised) {
			continue;
		}

		if (add_ra_prefix_option(pkt, &ipv6->prefix[i]) < 0) {
			goto drop;
		}
	}

	net_pkt_cursor_init(pkt);
	net_ipv6_finalize(pkt, NET_IPPROTO_ICMPV6);

	dbg_addr_sent("Router Advertisement", src, dst, pkt);

	/* Rate limiting of the multicast advertisements is based on this
	 * timestamp, so take it before the packet is actually sent.
	 */
	if (is_multicast) {
		ipv6->ra_last_sent = k_uptime_get();
	}

	net_if_unlock(iface);

	if (net_send_data(pkt) < 0) {
		net_stats_update_ipv6_nd_drop(iface);
		net_pkt_unref(pkt);

		return -EINVAL;
	}

	net_stats_update_icmp_sent(iface);
	net_stats_update_ipv6_nd_sent(iface);

	return 0;

drop:
	net_pkt_unref(pkt);

unlock:
	net_if_unlock(iface);

	return ret;
}

static bool ipv6_ra_have_router(void)
{
	STRUCT_SECTION_FOREACH(net_if, iface) {
		struct net_if_ipv6 *ipv6 = iface->config.ip.ipv6;

		if (ipv6 != NULL && ipv6->is_router) {
			return true;
		}
	}

	return false;
}

/* Periodically transmit unsolicited Router Advertisements on all router
 * interfaces.
 */
static void ipv6_ra_timeout(struct k_work *work)
{
	ARG_UNUSED(work);

	STRUCT_SECTION_FOREACH(net_if, iface) {
		struct net_if_ipv6 *ipv6 = iface->config.ip.ipv6;

		if (ipv6 == NULL || !ipv6->is_router) {
			continue;
		}

		if (!net_if_is_up(iface)) {
			continue;
		}

		(void)net_ipv6_send_ra(iface, NULL);
	}

	if (ipv6_ra_have_router()) {
		net_work_reschedule(&ipv6_ra_timer,
				    K_SECONDS(CONFIG_NET_IPV6_ND_RA_TX_INTERVAL));
	}
}

void net_ipv6_ra_update_timer(void)
{
	if (ipv6_ra_have_router()) {
		/* Do not restart an already running period. */
		net_work_schedule(&ipv6_ra_timer,
				  K_SECONDS(CONFIG_NET_IPV6_ND_RA_TX_INTERVAL));
	} else {
		(void)k_work_cancel_delayable(&ipv6_ra_timer);
	}
}

/* Reschedule the solicited advertisement timer according to the earliest
 * advertisement that is still due.
 */
static void ipv6_ra_solicited_update(void)
{
	int64_t now = k_uptime_get();
	int64_t next = 0;

	STRUCT_SECTION_FOREACH(net_if, iface) {
		struct net_if_ipv6 *ipv6;

		net_if_lock(iface);

		ipv6 = iface->config.ip.ipv6;
		if (ipv6 != NULL && ipv6->ra_pending_at != 0 &&
		    (next == 0 || ipv6->ra_pending_at < next)) {
			next = ipv6->ra_pending_at;
		}

		net_if_unlock(iface);
	}

	if (next != 0) {
		net_work_reschedule(&ipv6_ra_solicited_timer,
				    K_MSEC(MAX(next - now, 0)));
	}
}

/* Transmit the Router Advertisements that were requested by a received Router
 * Solicitation and that are now due.
 */
static void ipv6_ra_solicited_timeout(struct k_work *work)
{
	int64_t now = k_uptime_get();

	ARG_UNUSED(work);

	STRUCT_SECTION_FOREACH(net_if, iface) {
		struct net_if_ipv6 *ipv6;
		bool do_send = false;

		net_if_lock(iface);

		ipv6 = iface->config.ip.ipv6;
		if (ipv6 != NULL && ipv6->ra_pending_at != 0 &&
		    ipv6->ra_pending_at <= now) {
			ipv6->ra_pending_at = 0;
			do_send = ipv6->is_router && net_if_is_up(iface);
		}

		net_if_unlock(iface);

		if (do_send) {
			(void)net_ipv6_send_ra(iface, NULL);
		}
	}

	ipv6_ra_solicited_update();
}

static enum net_verdict handle_rs_input(struct net_icmp_ctx *ctx,
					struct net_pkt *pkt,
					struct net_icmp_ip_hdr *hdr,
					struct net_icmp_hdr *icmp_hdr,
					void *user_data)
{
	struct net_if *iface = net_pkt_iface(pkt);
	struct net_ipv6_hdr *ip_hdr = hdr->ipv6;
	uint16_t length = net_pkt_get_len(pkt);
	struct net_if_ipv6 *ipv6;
	int64_t now, due;

	ARG_UNUSED(ctx);
	ARG_UNUSED(user_data);

	dbg_addr_recv("Router Solicitation", &ip_hdr->src, &ip_hdr->dst, pkt);

	net_stats_update_ipv6_nd_recv(iface);

	/* Validate the solicitation as required by RFC 4861 ch. 6.1.1. The
	 * hop limit check makes sure that the solicitation originates from
	 * this link and cannot be spoofed by an off-link sender.
	 */
	if (length < (sizeof(struct net_ipv6_hdr) +
		      sizeof(struct net_icmp_hdr) +
		      sizeof(struct net_icmpv6_rs_hdr))) {
		goto drop;
	}

	if (ip_hdr->hop_limit != NET_IPV6_ND_HOP_LIMIT) {
		goto drop;
	}

	if (icmp_hdr->code != 0U) {
		goto drop;
	}

	net_if_lock(iface);

	ipv6 = iface->config.ip.ipv6;
	if (ipv6 == NULL || !ipv6->is_router) {
		net_if_unlock(iface);
		goto drop;
	}

	/* Answer the solicitation with a (multicast) Router Advertisement,
	 * RFC 4861 ch. 6.2.6. The advertisement is delayed by a random amount
	 * of time and consecutive multicast advertisements are kept at least
	 * MIN_DELAY_BETWEEN_RAS apart so that a burst of solicitations cannot
	 * be amplified into a burst of advertisements.
	 */
	if (ipv6->ra_pending_at == 0) {
		now = k_uptime_get();
		due = now + (int64_t)(sys_rand32_get() % MAX_RA_DELAY_TIME);

		if (due - ipv6->ra_last_sent < MIN_DELAY_BETWEEN_RAS) {
			due = ipv6->ra_last_sent + MIN_DELAY_BETWEEN_RAS;
		}

		ipv6->ra_pending_at = due;
	}

	net_if_unlock(iface);

	ipv6_ra_solicited_update();

	return NET_OK;

drop:
	net_stats_update_ipv6_nd_drop(iface);

	return NET_DROP;
}
#endif /* CONFIG_NET_IPV6_ND_RA_TX */

static inline struct net_nbr *handle_ra_neighbor(struct net_pkt *pkt, uint8_t len,
						 struct net_in6_addr *ra_src)
{
	struct net_linkaddr lladdr;

	if (!read_llao(pkt, len, &lladdr)) {
		return NULL;
	}

	return net_ipv6_nbr_add(net_pkt_iface(pkt), ra_src,
				&lladdr, true,
				NET_IPV6_NBR_STATE_STALE);
}

static inline void handle_prefix_onlink(struct net_pkt *pkt,
					struct net_icmpv6_nd_opt_prefix_info *prefix_info,
					uint32_t valid_lifetime)
{
	struct net_if_ipv6_prefix *prefix;
	struct net_in6_addr received_prefix;

	net_ipv6_addr_copy_raw(received_prefix.s6_addr, prefix_info->prefix);

	prefix = net_if_ipv6_prefix_lookup(net_pkt_iface(pkt), &received_prefix,
					   prefix_info->prefix_len);
	if (!prefix) {
		if (valid_lifetime == 0U) {
			return;
		}

		prefix = net_if_ipv6_prefix_add(net_pkt_iface(pkt),
						(struct net_in6_addr *)prefix_info->prefix,
						prefix_info->prefix_len, valid_lifetime);
		if (prefix) {
			NET_DBG("Interface %p/%d add prefix %s/%d lifetime %u",
				net_pkt_iface(pkt),
				net_if_get_by_iface(net_pkt_iface(pkt)),
				net_sprint_ipv6_addr(&prefix_info->prefix),
				prefix_info->prefix_len,
				valid_lifetime);
		} else {
			NET_ERR("Prefix %s/%d could not be added to "
				"iface %p/%d",
				net_sprint_ipv6_addr(&prefix_info->prefix),
				prefix_info->prefix_len,
				net_pkt_iface(pkt),
				net_if_get_by_iface(net_pkt_iface(pkt)));

			return;
		}
	}

	switch (valid_lifetime) {
	case 0:
		NET_DBG("Interface %p/%d delete prefix %s/%d",
			net_pkt_iface(pkt),
			net_if_get_by_iface(net_pkt_iface(pkt)),
			net_sprint_ipv6_addr(&prefix_info->prefix),
			prefix_info->prefix_len);

		/* RFC 4861 ch 6.3.4, the prefix times out immediately. Its
		 * addresses have a valid lifetime of their own.
		 */
		net_if_ipv6_prefix_timeout(net_pkt_iface(pkt), &received_prefix,
					   prefix_info->prefix_len);
		break;

	case NET_IPV6_ND_INFINITE_LIFETIME:
		NET_DBG("Interface %p/%d prefix %s/%d infinite",
			net_pkt_iface(pkt),
			net_if_get_by_iface(net_pkt_iface(pkt)),
			net_sprint_ipv6_addr(&prefix->prefix),
			prefix->len);

		/* The timer of a previous finite lifetime is not to expire the
		 * prefix.
		 */
		net_if_ipv6_prefix_unset_timer(prefix);
		net_if_ipv6_prefix_set_lf(prefix, true);
		break;

	default:
		NET_DBG("Interface %p/%d update prefix %s/%u lifetime %u",
			net_pkt_iface(pkt),
			net_if_get_by_iface(net_pkt_iface(pkt)),
			net_sprint_ipv6_addr(&prefix_info->prefix),
			prefix_info->prefix_len, valid_lifetime);

		net_if_ipv6_prefix_set_lf(prefix, false);
		net_if_ipv6_prefix_set_timer(prefix, valid_lifetime);
		break;
	}
}

static inline void handle_prefix_autonomous(struct net_pkt *pkt,
					    struct net_icmpv6_nd_opt_prefix_info *prefix_info,
					    uint32_t valid_lifetime, uint32_t preferred_lifetime)
{
	struct net_if *iface = net_pkt_iface(pkt);
	struct net_in6_addr received_prefix;
	struct net_in6_addr addr = { };
	struct net_if_addr *ifaddr;
	int ret;

	net_ipv6_addr_copy_raw(received_prefix.s6_addr, prefix_info->prefix);

	/* Create IPv6 address using the given prefix and iid.
	 */
	ret = net_ipv6_addr_generate_iid(iface, &received_prefix,
			 COND_CODE_1(CONFIG_NET_IPV6_IID_STABLE,
				     ((uint8_t *)&iface->config.ip.ipv6->network_counter),
				     (NULL)),
			 COND_CODE_1(CONFIG_NET_IPV6_IID_STABLE,
				     (sizeof(iface->config.ip.ipv6->network_counter)),
				     (0U)),
			 0U,
			 &addr,
			 net_if_get_link_addr(iface));
	if (ret < 0) {
		NET_WARN("IPv6 IID generation issue (%d)", ret);
		return;
	}

	ifaddr = net_if_ipv6_addr_lookup(&addr, NULL);
	if (ifaddr && ifaddr->addr_type == NET_ADDR_AUTOCONF) {
		uint32_t lifetime;

		if (valid_lifetime == NET_IPV6_ND_INFINITE_LIFETIME) {
			net_if_ipv6_addr_infinite_lifetime(ifaddr);
		} else {
			/* RFC 4862 ch 5.5.3 */
			if (net_ipv6_slaac_valid_lifetime(ifaddr, valid_lifetime, &lifetime)) {
				NET_DBG("Timer updating for address %s lifetime %u secs",
					net_sprint_ipv6_addr(&addr), lifetime);

				net_if_ipv6_addr_update_lifetime(ifaddr, lifetime);
			} else {
				NET_DBG("Lifetime %u secs ignored for address %s",
					valid_lifetime, net_sprint_ipv6_addr(&addr));
			}

			net_if_addr_set_lf(ifaddr, false);
		}

		/* RFC 4862 ch 5.5.3 e), the preferred lifetime is reset
		 * whatever happens to the valid lifetime. Only a zero
		 * Preferred Lifetime is acted on, it deprecates the address.
		 */
		net_if_ipv6_addr_set_deprecated(ifaddr, preferred_lifetime == 0U);
	} else if (valid_lifetime > 0U) {
		struct net_if_addr *new_ifaddr;

		if (valid_lifetime == NET_IPV6_ND_INFINITE_LIFETIME) {
			new_ifaddr = net_if_ipv6_addr_add(iface, &addr,
							  NET_ADDR_AUTOCONF, 0);
		} else {
			new_ifaddr = net_if_ipv6_addr_add(iface, &addr, NET_ADDR_AUTOCONF,
							  valid_lifetime);
		}

		if (new_ifaddr == NULL) {
			NET_ERR("Failed to add SLAAC address %s",
				net_sprint_ipv6_addr(&addr));
		} else {
			NET_INFO("Received: %s", net_sprint_ipv6_addr(&addr));

			/* RFC 4862 ch 5.5.3 d), the preferred lifetime comes
			 * from the option too.
			 */
			if (preferred_lifetime == 0U &&
			    new_ifaddr->addr_type == NET_ADDR_AUTOCONF) {
				net_if_ipv6_addr_set_deprecated(new_ifaddr, true);
			}
		}
	}

	/* If privacy extensions are enabled, then start the procedure for that
	 * too.
	 */
	if (IS_ENABLED(CONFIG_NET_IPV6_PE) && iface->pe_enabled) {
		net_ipv6_pe_start(iface, &received_prefix, valid_lifetime, preferred_lifetime);
	}
}

static inline bool handle_ra_prefix(struct net_pkt *pkt)
{
	NET_PKT_DATA_ACCESS_DEFINE(rapfx_access,
				   struct net_icmpv6_nd_opt_prefix_info);
	struct net_icmpv6_nd_opt_prefix_info *pfx_info;
	uint32_t valid_lifetime, preferred_lifetime;
	int ret;

	pfx_info = (struct net_icmpv6_nd_opt_prefix_info *)
				net_pkt_get_data(pkt, &rapfx_access);
	if (!pfx_info) {
		return false;
	}

	ret = net_pkt_acknowledge_data(pkt, &rapfx_access);
	if (ret < 0) {
		return false;
	}

	valid_lifetime = net_ntohl(pfx_info->valid_lifetime);
	preferred_lifetime = net_ntohl(pfx_info->preferred_lifetime);

	if (valid_lifetime >= preferred_lifetime &&
	    !net_ipv6_is_ll_addr_raw(pfx_info->prefix)) {
		if (pfx_info->flags & NET_ICMPV6_RA_FLAG_ONLINK) {
			handle_prefix_onlink(pkt, pfx_info, valid_lifetime);
		}

		if ((pfx_info->flags & NET_ICMPV6_RA_FLAG_AUTONOMOUS) &&
		    (pfx_info->prefix_len == NET_IPV6_DEFAULT_PREFIX_LEN)) {
			handle_prefix_autonomous(pkt, pfx_info, valid_lifetime, preferred_lifetime);
		}
	}

	return true;
}

#if defined(CONFIG_NET_6LO_CONTEXT)
/* 6lowpan Context Option RFC 6775, 4.2 */
static inline bool handle_ra_6co(struct net_pkt *pkt, uint8_t len)
{
	NET_PKT_DATA_ACCESS_DEFINE(ctx_access, struct net_icmpv6_nd_opt_6co);
	struct net_icmpv6_nd_opt_6co *context;

	context = (struct net_icmpv6_nd_opt_6co *)
				net_pkt_get_data(pkt, &ctx_access);
	if (!context) {
		return false;
	}

	/* RFC 6775, 4.2
	 * Context Length: 8-bit unsigned integer.  The number of leading
	 * bits in the Context Prefix field that are valid.  The value ranges
	 * from 0 to 128.  If it is more than 64, then the Length MUST be 3.
	 */
	if (context->context_len > 128U ||
	    (context->context_len > 64 && len != 3U) ||
	    (context->context_len <= 64U && len != 2U)) {
		/* Per RFC 6775 the context length is at most 128. A larger
		 * value makes context_len/8 exceed the prefix size and
		 * underflows the memset length below.
		 */
		return false;
	}

	context->context_len = context->context_len / 8U;

	/* context_len: The number of leading bits in the Context Prefix
	 * field that are valid. Rest must be set to 0 by the sender and
	 * ignored by the receiver. But since there is no way to make sure
	 * the sender followed the rule, let's make sure rest is set to 0.
	 */
	if (context->context_len != sizeof(context->prefix)) {
		(void)memset(context->prefix + context->context_len, 0,
			     sizeof(context->prefix) - context->context_len);
	}

	net_6lo_set_context(net_pkt_iface(pkt), context);

	return true;
}
#endif

static inline bool handle_ra_route_info(struct net_pkt *pkt, uint8_t len,
					struct net_in6_addr *ra_src)
{
	NET_PKT_DATA_ACCESS_DEFINE(routeinfo_access,
				   struct net_icmpv6_nd_opt_route_info);
	struct net_icmpv6_nd_opt_route_info *route_info;
	struct net_route_entry *route;
	struct net_in6_addr prefix_buf = { 0 };
	uint8_t prefix_field_len = (len - 1) * 8;
	uint32_t route_lifetime;
	uint8_t prefix_len;
	uint8_t preference;
	int ret;

	route_info = (struct net_icmpv6_nd_opt_route_info *)
				net_pkt_get_data(pkt, &routeinfo_access);
	if (!route_info) {
		return false;
	}

	ret = net_pkt_acknowledge_data(pkt, &routeinfo_access);
	if (ret < 0) {
		return false;
	}

	prefix_len = route_info->prefix_len;
	route_lifetime = net_ntohl(route_info->route_lifetime);
	preference = route_info->flags.prf;

	ret = net_pkt_read(pkt, &prefix_buf, prefix_field_len);
	if (ret < 0) {
		NET_ERR("Error reading prefix, %d", ret);
		return false;
	}

	/* RFC 4191 ch 2.3, the option is ignored */
	if (preference == NET_ROUTE_PREFERENCE_RESERVED) {
		NET_DBG("Reserved preference, route info option ignored");
		return true;
	}

	if (route_lifetime == 0) {
		/* RFC 4191 ch 3.1, the route is located by the prefix, the
		 * prefix length and the next hop router.
		 */
		ret = net_route_ipv6_del_exact(net_pkt_iface(pkt), &prefix_buf,
					       prefix_len, ra_src);
		if (ret < 0) {
			NET_DBG("No route to delete (%d)", ret);
		}
	} else {
		route = net_route_ipv6_add(net_pkt_iface(pkt),
					   &prefix_buf,
					   prefix_len,
					   ra_src,
					   route_lifetime,
					   preference);
		if (route == NULL) {
			NET_DBG("Failed to add route");
		}
	}

	return true;
}

#if defined(CONFIG_NET_IPV6_RA_RDNSS)
static inline bool handle_ra_rdnss(struct net_pkt *pkt, uint8_t len)
{
	NET_PKT_DATA_ACCESS_DEFINE(rdnss_access, struct net_icmpv6_nd_opt_rdnss);
	struct net_icmpv6_nd_opt_rdnss *rdnss;
	struct dns_resolve_context *ctx;
	struct net_sockaddr_in6 dns = {
		.sin6_family = NET_AF_INET6
	};
	const struct net_sockaddr *dns_servers[] = {
		(struct net_sockaddr *)&dns, NULL
	};
	int interfaces[] = {
		net_if_get_by_iface(net_pkt_iface(pkt))
	};
	size_t rdnss_size;
	int ret;

	rdnss = (struct net_icmpv6_nd_opt_rdnss *) net_pkt_get_data(pkt, &rdnss_access);
	if (!rdnss) {
		return false;
	}

	ret = net_pkt_acknowledge_data(pkt, &rdnss_access);
	if (ret < 0) {
		return false;
	}

	rdnss_size = len * 8U - 2 - sizeof(struct net_icmpv6_nd_opt_rdnss);
	if ((rdnss_size % NET_IPV6_ADDR_SIZE) != 0) {
		return false;
	}

	/* Recursive DNS servers option may present 1 or more addresses,
	 * each 16 bytes in length. DNS servers should be listed in order
	 * of preference, choose the first and skip the rest.
	 */
	ret = net_pkt_read(pkt, dns.sin6_addr.s6_addr, NET_IPV6_ADDR_SIZE);
	if (ret < 0) {
		NET_ERR("Failed to read RDNSS address, %d", ret);
		return false;
	}

	/* Skip the rest of the DNS servers. */
	if (net_pkt_skip(pkt, rdnss_size - NET_IPV6_ADDR_SIZE)) {
		NET_ERR("Failed to skip RDNSS address, %d", ret);
		return false;
	}

	ctx = dns_resolve_get_default();
	if (rdnss->lifetime > 0) {
		ret = dns_resolve_reconfigure_with_interfaces(ctx, NULL, dns_servers,
							      interfaces,
							      DNS_SOURCE_IPV6_RA);
	} else {
		dns.sin6_port = net_htons(53);
		ret = dns_resolve_remove_server_addresses(ctx, dns_servers, interfaces);
	}

	if (ret < 0) {
		if (rdnss->lifetime > 0) {
			NET_DBG("Failed to set RDNSS resolve address: %d", ret);
		} else {
			NET_DBG("Failed to remove RDNSS resolve address: %d", ret);
		}
	}

	return true;
}
#endif

static enum net_verdict handle_ra_input(struct net_icmp_ctx *ctx,
					struct net_pkt *pkt,
					struct net_icmp_ip_hdr *hdr,
					struct net_icmp_hdr *icmp_hdr,
					void *user_data)
{
	NET_PKT_DATA_ACCESS_CONTIGUOUS_DEFINE(ra_access,
					      struct net_icmpv6_ra_hdr);
	NET_PKT_DATA_ACCESS_DEFINE(nd_access, struct net_icmpv6_nd_opt_hdr);
	struct net_ipv6_hdr *ip_hdr = hdr->ipv6;
	uint16_t length = net_pkt_get_len(pkt);
	struct net_nbr *nbr = NULL;
	struct net_icmpv6_nd_opt_hdr *nd_opt_hdr;
	struct net_icmpv6_ra_hdr *ra_hdr;
	struct net_if_router *router;
	uint32_t mtu, reachable_time, retrans_timer;
	uint16_t router_lifetime;
	struct net_in6_addr ra_src;
	struct net_pkt_cursor backup;
	uint8_t ra_flags;
	int ret;

	ARG_UNUSED(user_data);

	if (net_if_flag_is_set(net_pkt_iface(pkt), NET_IF_IPV6_NO_ND)) {
		goto drop;
	}

	net_pkt_cursor_backup(pkt, &backup);

	ra_hdr = (struct net_icmpv6_ra_hdr *)net_pkt_get_data(pkt, &ra_access);
	if (!ra_hdr) {
		NET_ERR("DROP: NULL RA header");
		goto drop;
	}

	dbg_addr_recv("Router Advertisement", &ip_hdr->src, &ip_hdr->dst, pkt);

	net_stats_update_ipv6_nd_recv(net_pkt_iface(pkt));

	net_ipv6_addr_copy_raw(ra_src.s6_addr, ip_hdr->src);

	if (length < (sizeof(struct net_ipv6_hdr) + sizeof(struct net_icmp_hdr) +
		      sizeof(struct net_icmpv6_ra_hdr))) {
		goto drop;
	}

	if (ip_hdr->hop_limit != NET_IPV6_ND_HOP_LIMIT) {
		goto drop;
	}

	if (!net_ipv6_is_ll_addr(&ra_src)) {
		goto drop;
	}

	if (icmp_hdr->code != 0U) {
		goto drop;
	}

	ret = net_pkt_acknowledge_data(pkt, &ra_access);
	if (ret < 0) {
		NET_ERR("DROP: failed to acknowledge RA data");
		goto drop;
	}

	ra_flags = ra_hdr->flags;
	router_lifetime = net_ntohs(ra_hdr->router_lifetime);
	reachable_time = net_ntohl(ra_hdr->reachable_time);
	retrans_timer = net_ntohl(ra_hdr->retrans_timer);

	if (ra_hdr->cur_hop_limit) {
		net_if_ipv6_set_hop_limit(net_pkt_iface(pkt),
					  ra_hdr->cur_hop_limit);
		NET_DBG("New hop limit %d",
			net_if_ipv6_get_hop_limit(net_pkt_iface(pkt)));
	}

	if (reachable_time && reachable_time <= MAX_REACHABLE_TIME &&
	    (net_if_ipv6_get_base_reachable_time(net_pkt_iface(pkt)) !=
	     reachable_time)) {
		net_if_ipv6_set_base_reachable_time(net_pkt_iface(pkt),
						    reachable_time);
		net_if_ipv6_set_reachable_time(
			net_pkt_iface(pkt)->config.ip.ipv6);
	}

	if (retrans_timer) {
		net_if_ipv6_set_retrans_timer(net_pkt_iface(pkt),
					      retrans_timer);
	}

	net_pkt_set_ipv6_ext_opt_len(pkt, sizeof(struct net_icmpv6_ra_hdr));
	length -= (sizeof(struct net_ipv6_hdr) + sizeof(struct net_icmp_hdr));

	nd_opt_hdr = (struct net_icmpv6_nd_opt_hdr *)
				net_pkt_get_data(pkt, &nd_access);

	while (nd_opt_hdr) {
		ret = net_pkt_acknowledge_data(pkt, &nd_access);
		if (ret < 0) {
			NET_ERR("DROP: failed to acknowledge ND data");
			goto drop;
		}

		switch (nd_opt_hdr->type) {
		case NET_ICMPV6_ND_OPT_SLLAO:
			/* Update existing neighbor cache entry with link layer address. */
			nbr = handle_ra_neighbor(pkt, nd_opt_hdr->len, &ra_src);
			if (!nbr) {
				goto drop;
			}

			break;
		case NET_ICMPV6_ND_OPT_MTU:
			/* MTU has reserved 2 bytes, so skip it. */
			if (net_pkt_skip(pkt, 2) ||
			    net_pkt_read_be32(pkt, &mtu)) {
				goto drop;
			}

			if (mtu < MIN_IPV6_MTU || mtu > MAX_IPV6_MTU) {
				NET_ERR("DROP: Unsupported MTU %u, min is %u, "
					"max is %u",
					mtu, MIN_IPV6_MTU, MAX_IPV6_MTU);
				goto drop;
			}

			net_if_set_mtu(net_pkt_iface(pkt), mtu);

			break;
		case NET_ICMPV6_ND_OPT_PREFIX_INFO:
			if (nd_opt_hdr->len != 4) {
				NET_ERR("DROP: Invalid %s length (%d)",
					"prefix opt", nd_opt_hdr->len);
				goto drop;
			}

			if (!handle_ra_prefix(pkt)) {
				goto drop;
			}

			break;
#if defined(CONFIG_NET_6LO_CONTEXT)
		case NET_ICMPV6_ND_OPT_6CO:
			/* RFC 6775, 4.2 (Length)*/
			if (!(nd_opt_hdr->len == 2U || nd_opt_hdr->len == 3U)) {
				NET_ERR("DROP: Invalid %s length %d",
					"6CO", nd_opt_hdr->len);
				goto drop;
			}

			if (!handle_ra_6co(pkt, nd_opt_hdr->len)) {
				goto drop;
			}

			break;
#endif
		case NET_ICMPV6_ND_OPT_ROUTE:
			if (!IS_ENABLED(CONFIG_NET_IPV6_ROUTE)) {
				NET_DBG("Route option skipped");
				goto skip;
			}

			/* RFC 4191, ch. 2.3 */
			if (nd_opt_hdr->len == 0U || nd_opt_hdr->len > 3U) {
				NET_ERR("DROP: Invalid %s length (%d)",
					"route info opt", nd_opt_hdr->len);
				goto drop;
			}

			if (!handle_ra_route_info(pkt, nd_opt_hdr->len, &ra_src)) {
				goto drop;
			}

			break;
#if defined(CONFIG_NET_IPV6_RA_RDNSS)
		case NET_ICMPV6_ND_OPT_RDNSS:
			if (!handle_ra_rdnss(pkt, nd_opt_hdr->len)) {
				goto drop;
			}
			break;
#endif

		case NET_ICMPV6_ND_OPT_DNSSL:
			NET_DBG("DNSSL option skipped");
			goto skip;

		default:
			NET_DBG("Unknown ND option 0x%x", nd_opt_hdr->type);
		skip:
			if (net_pkt_skip(pkt, nd_opt_hdr->len * 8U - 2)) {
				goto drop;
			}

			break;
		}

		nd_opt_hdr = (struct net_icmpv6_nd_opt_hdr *)
					net_pkt_get_data(pkt, &nd_access);
	}

	if (nbr == NULL) {
		/* Add neighbor cache entry using link local address, regardless
		 * of link layer address presence in Router Advertisement.
		 */
		nbr = net_ipv6_nbr_add(net_pkt_iface(pkt), &ra_src,
				       NULL, true, NET_IPV6_NBR_STATE_INCOMPLETE);
	}

	router = net_if_ipv6_router_lookup(net_pkt_iface(pkt), &ra_src);
	if (router) {
		if (!router_lifetime) {
			/* TODO: Start rs_timer on iface if no routers
			 * at all available on iface.
			 */
			net_if_ipv6_router_rm(router);
		} else {
			if (nbr) {
				net_ipv6_nbr_data(nbr)->is_router = true;
			}

			net_if_ipv6_router_update_lifetime(
					router, router_lifetime);
		}
	} else if (router_lifetime != 0U) {
		/* RFC 4861 ch 6.3.4, a router with a zero lifetime is not a
		 * default router and no entry is created for it.
		 */
		net_if_ipv6_router_add(net_pkt_iface(pkt), &ra_src, true,
				       router_lifetime);
	}

	{
		struct k_fifo pending_list;

		k_fifo_init(&pending_list);

		net_ipv6_nbr_lock();

		/* Without SLLAO the entry stays unresolved. Sending the pending
		 * packets now would only queue them again, so leave them to the
		 * NS reply timeout.
		 */
		if (nbr != NULL && nbr->idx != NET_NBR_LLADDR_UNKNOWN) {
			nbr_collect_pending(net_ipv6_nbr_data(nbr), &pending_list);
		}

		net_ipv6_nbr_unlock();

		nbr_send_pending_list(&pending_list);
	}

	/* Cancel the RS timer on iface */
	net_if_stop_rs(net_pkt_iface(pkt));

	net_dhcpv6_handle_ra(net_pkt_iface(pkt),
			     (ra_flags & NET_ICMPV6_RA_HDR_FLAG_MANAGED) != 0U,
			     (ra_flags & NET_ICMPV6_RA_HDR_FLAG_OTHER) != 0U);

	net_pkt_cursor_restore(pkt, &backup);
	return NET_CONTINUE;

drop:
	net_stats_update_ipv6_nd_drop(net_pkt_iface(pkt));

	return NET_DROP;
}
#endif /* CONFIG_NET_IPV6_ND */

#if defined(CONFIG_NET_IPV6_PMTU_PTB)
/* Packet format described in RFC 4443 ch 3.2. Packet Too Big Message */
static enum net_verdict handle_ptb_input(struct net_icmp_ctx *ctx,
					 struct net_pkt *pkt,
					 struct net_icmp_ip_hdr *hdr,
					 struct net_icmp_hdr *icmp_hdr,
			    void *user_data)
{
	NET_PKT_DATA_ACCESS_CONTIGUOUS_DEFINE(ptb_access, struct net_icmpv6_ptb);
	struct net_ipv6_hdr *ip_hdr = hdr->ipv6;
	uint16_t length = net_pkt_get_len(pkt);
	struct net_icmpv6_ptb *ptb_hdr;
	struct net_sockaddr_in6 sockaddr_src = {
		.sin6_family = NET_AF_INET6,
	};
	struct net_pmtu_entry *entry;
	struct net_pkt_cursor backup;
	uint32_t mtu;
	int ret;

	ARG_UNUSED(user_data);

	net_pkt_cursor_backup(pkt, &backup);

	ptb_hdr = (struct net_icmpv6_ptb *)net_pkt_get_data(pkt, &ptb_access);
	if (!ptb_hdr) {
		NET_DBG("DROP: NULL PTB header");
		goto drop;
	}

	dbg_addr_recv("Packet Too Big", &ip_hdr->src, &ip_hdr->dst, pkt);

	net_stats_update_ipv6_pmtu_recv(net_pkt_iface(pkt));

	if (length < (sizeof(struct net_ipv6_hdr) +
		      sizeof(struct net_icmp_hdr) +
		      sizeof(struct net_icmpv6_ptb))) {
		NET_DBG("DROP: length %d too big %zd",
			length, sizeof(struct net_ipv6_hdr) +
			sizeof(struct net_icmp_hdr) +
			sizeof(struct net_icmpv6_ptb));
		goto drop;
	}

	ret = net_pkt_acknowledge_data(pkt, &ptb_access);
	if (ret < 0) {
		NET_DBG("DROP: cannot acknowledge PTB data");
		goto drop;
	}

	mtu = net_ntohl(ptb_hdr->mtu);

	if (mtu < MIN_IPV6_MTU || mtu > MAX_IPV6_MTU) {
		NET_DBG("DROP: Unsupported MTU %u, min is %u, max is %u",
			mtu, MIN_IPV6_MTU, MAX_IPV6_MTU);
		goto drop;
	}

	net_ipaddr_copy(&sockaddr_src.sin6_addr, (struct net_in6_addr *)&ip_hdr->src);

	entry = net_pmtu_get_entry((struct net_sockaddr *)&sockaddr_src);
	if (entry == NULL) {
		NET_DBG("DROP: Cannot find PMTU entry for %s",
			net_sprint_ipv6_addr(&ip_hdr->src));
		goto silent_drop;
	}

	/* We must not accept larger PMTU value than what we already know.
	 * RFC 8201 chapter 4 page 8.
	 */
	if (entry->mtu > 0 && entry->mtu < mtu) {
		NET_DBG("DROP: PMTU for %s %u larger than %u",
			net_sprint_ipv6_addr(&ip_hdr->src), mtu,
			entry->mtu);
		goto silent_drop;
	}

	ret = net_pmtu_update_entry(entry, mtu);
	if (ret > 0) {
		NET_DBG("PMTU for %s changed from %u to %u",
			net_sprint_ipv6_addr(&ip_hdr->src), ret, mtu);
	}

	net_pkt_cursor_restore(pkt, &backup);
	return NET_CONTINUE;
drop:
	net_stats_update_ipv6_pmtu_drop(net_pkt_iface(pkt));

	return NET_DROP;

silent_drop:
	/* If the event is not really an error then just ignore it and
	 * return NET_CONTINUE so that icmpv6 module will not complain about it.
	 */
	net_stats_update_ipv6_pmtu_drop(net_pkt_iface(pkt));

	net_pkt_cursor_restore(pkt, &backup);
	return NET_CONTINUE;
}
#endif /* CONFIG_NET_IPV6_PMTU_PTB */

#if defined(CONFIG_NET_IPV6_NBR_CACHE)
static struct net_icmp_ctx ns_ctx;
static struct net_icmp_ctx na_ctx;
#endif /* CONFIG_NET_IPV6_NBR_CACHE */

#if defined(CONFIG_NET_IPV6_ND)
static struct net_icmp_ctx ra_ctx;
#endif /* CONFIG_NET_IPV6_ND */

#if defined(CONFIG_NET_IPV6_ND_RA_TX)
static struct net_icmp_ctx rs_ctx;
#endif /* CONFIG_NET_IPV6_ND_RA_TX */

#if defined(CONFIG_NET_IPV6_PMTU_PTB)
static struct net_icmp_ctx ptb_ctx;
#endif /* CONFIG_NET_IPV6_PMTU_PTB */

#if defined(CONFIG_NET_TEST) && defined(CONFIG_NET_IPV6_NBR_CACHE)
/* Check if the NS reply timer is pending and cancel it if so.
 * Returns 1 if the timer was cancelled, 0 if it was not pending.
 * This is only used by the tests to verify that we are not leaking
 * any net_pkt/buf.
 */
int net_ipv6_nbr_test_cancel(void)
{
	if (k_work_delayable_is_pending(&ipv6_ns_reply_timer)) {
		NET_DBG("Cancelling NS reply timer");

		(void)k_work_cancel_delayable(&ipv6_ns_reply_timer);

		return 1;
	}

	return 0;
}
#endif /* CONFIG_NET_TEST */

#if defined(CONFIG_NET_IPV6_UNSOLICITED_NA)
static void send_unsolicited_na(struct net_if *iface, const struct net_in6_addr *addr)
{
	struct net_in6_addr dst;
	int ret;

	net_ipv6_addr_create_ll_allnodes_mcast(&dst);

	/* RFC 4861 ch 7.2.6: an unsolicited Neighbor Advertisement to the
	 * all-nodes multicast address, target set to our own address and the
	 * Override flag set so neighbors replace a stale link-layer address.
	 */
	ret = net_ipv6_send_na(iface, addr, &dst, addr,
			    NET_ICMPV6_NA_FLAG_OVERRIDE | na_router_flag());
	if (ret < 0) {
		NET_DBG("Cannot send unsolicited NA for %s on iface %d (%d)",
			net_sprint_ipv6_addr(addr), net_if_get_by_iface(iface), ret);
	}
}

static void unsolicited_na_addr_event(uint64_t mgmt_event, struct net_if *iface, void *info,
				      size_t info_length, void *user_data __unused)
{
	struct net_if_addr *ifaddr;
	struct net_in6_addr addr;

	if (mgmt_event != NET_EVENT_IPV6_ADDR_ADD && mgmt_event != NET_EVENT_IPV6_DAD_SUCCEED) {
		return;
	}

	/* With DAD disabled an address is preferred as soon as it is added, so
	 * NET_EVENT_IPV6_ADDR_ADD can fire while the interface is still down.
	 * Only announce on an up interface (matches gratuitous ARP).
	 */
	if (!net_if_is_up(iface)) {
		return;
	}

	if (info == NULL || info_length != sizeof(struct net_in6_addr)) {
		return;
	}

	net_ipaddr_copy(&addr, (const struct net_in6_addr *)info);

	/* Only announce a usable (preferred) address, and announce each exactly
	 * once: with DAD enabled the address is still tentative on ADDR_ADD and
	 * is announced later on DAD_SUCCEED (which also fires when an address is
	 * re-validated as the interface comes back up, covering reconnects);
	 * with DAD disabled it is already preferred on ADDR_ADD.
	 */
	ifaddr = net_if_ipv6_addr_lookup_by_iface(iface, &addr);
	if (ifaddr == NULL || ifaddr->addr_state != NET_ADDR_PREFERRED) {
		return;
	}

	send_unsolicited_na(iface, &addr);
}

NET_MGMT_REGISTER_EVENT_HANDLER(unsolicited_na_addr_events,
				NET_EVENT_IPV6_ADDR_ADD | NET_EVENT_IPV6_DAD_SUCCEED,
				unsolicited_na_addr_event, NULL);
#endif /* CONFIG_NET_IPV6_UNSOLICITED_NA */

void net_ipv6_nbr_init(void)
{
	int ret;

#if defined(CONFIG_NET_IPV6_NBR_CACHE)
	ret = net_icmp_init_ctx(&ns_ctx, NET_AF_INET6, NET_ICMPV6_NS, 0, handle_ns_input);
	if (ret < 0) {
		NET_ERR("Cannot register %s handler (%d)", STRINGIFY(NET_ICMPV6_NS),
			ret);
	}

	ret = net_icmp_init_ctx(&na_ctx, NET_AF_INET6, NET_ICMPV6_NA, 0, handle_na_input);
	if (ret < 0) {
		NET_ERR("Cannot register %s handler (%d)", STRINGIFY(NET_ICMPV6_NA),
			ret);
	}
#endif
#if defined(CONFIG_NET_IPV6_ND)
	ret = net_icmp_init_ctx(&ra_ctx, NET_AF_INET6, NET_ICMPV6_RA, 0, handle_ra_input);
	if (ret < 0) {
		NET_ERR("Cannot register %s handler (%d)", STRINGIFY(NET_ICMPV6_RA),
			ret);
	}
#endif

#if defined(CONFIG_NET_IPV6_ND_RA_TX)
	ret = net_icmp_init_ctx(&rs_ctx, NET_AF_INET6, NET_ICMPV6_RS, 0,
				handle_rs_input);
	if (ret < 0) {
		NET_ERR("Cannot register %s handler (%d)", STRINGIFY(NET_ICMPV6_RS),
			ret);
	}

	/* The advertisement timers are only started once an interface
	 * actually takes the router role, see net_ipv6_ra_update_timer().
	 */
	k_work_init_delayable(&ipv6_ra_timer, ipv6_ra_timeout);
	k_work_init_delayable(&ipv6_ra_solicited_timer,
			      ipv6_ra_solicited_timeout);
#endif

#if defined(CONFIG_NET_IPV6_PMTU_PTB)
	ret = net_icmp_init_ctx(&ptb_ctx, NET_AF_INET6, NET_ICMPV6_PACKET_TOO_BIG, 0,
				handle_ptb_input);
	if (ret < 0) {
		NET_ERR("Cannot register %s handler (%d)", STRINGIFY(NET_ICMPV6_PACKET_TOO_BIG),
			ret);
	}
#endif

	ARG_UNUSED(ret);
}
