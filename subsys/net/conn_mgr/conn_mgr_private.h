/*
 * Copyright (c) 2019 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef __CONN_MGR_PRV_H__
#define __CONN_MGR_PRV_H__

#include <zephyr/net/conn_mgr_connectivity.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/iterable_sections.h>

#if defined(CONFIG_NET_IPV6) && defined(CONFIG_NET_IPV4)
#define CONN_MGR_IFACE_MAX		MAX(CONFIG_NET_IF_MAX_IPV6_COUNT, \
					    CONFIG_NET_IF_MAX_IPV4_COUNT)
#elif defined(CONFIG_NET_IPV6)
#define CONN_MGR_IFACE_MAX		CONFIG_NET_IF_MAX_IPV6_COUNT
#else
#define CONN_MGR_IFACE_MAX		CONFIG_NET_IF_MAX_IPV4_COUNT
#endif

/* External state flags */
#define CONN_MGR_IF_UP			BIT(0)
#define CONN_MGR_IF_IPV6_SET		BIT(1)
#define CONN_MGR_IF_IPV4_SET		BIT(2)

/* Configuration flags */
#define CONN_MGR_IF_IGNORED		BIT(7)

/* Internal state flags */
#define CONN_MGR_IF_READY		BIT(13)
#define CONN_MGR_IF_READY_IPV4		BIT(14)
#define CONN_MGR_IF_READY_IPV6		BIT(15)

/* Special value indicating invalid state. */
#define CONN_MGR_IF_STATE_INVALID	0xFFFF

/* NET_MGMT event masks */
#define CONN_MGR_IFACE_EVENTS_MASK	(NET_EVENT_IF_DOWN		| \
					 NET_EVENT_IF_UP)

#define CONN_MGR_CONN_IFACE_EVENTS_MASK	(NET_EVENT_IF_ADMIN_UP		|\
					 NET_EVENT_IF_ADMIN_DOWN	|\
					 NET_EVENT_IF_UP		|\
					 NET_EVENT_IF_DOWN)

#define CONN_MGR_CONN_SELF_EVENTS_MASK	(NET_EVENT_CONN_IF_TIMEOUT	| \
					 NET_EVENT_CONN_IF_FATAL_ERROR	| \
					 NET_EVENT_CONN_IF_IDLE_TIMEOUT)

#define CONN_MGR_IPV6_EVENTS_MASK	(NET_EVENT_IPV6_ADDR_ADD	| \
					 NET_EVENT_IPV6_ADDR_DEL	| \
					 NET_EVENT_IPV6_DAD_SUCCEED	| \
					 NET_EVENT_IPV6_DAD_FAILED)

#define CONN_MGR_IPV4_EVENTS_MASK	(NET_EVENT_IPV4_ADDR_ADD	| \
					 NET_EVENT_IPV4_ADDR_DEL	| \
					 NET_EVENT_IPV4_ACD_SUCCEED	| \
					 NET_EVENT_IPV4_ACD_FAILED)

#define CONN_MGR_DNS_EVENTS_MASK	(NET_EVENT_DNS_SERVER_ADD	| \
					 NET_EVENT_DNS_SERVER_DEL	| \
					 NET_EVENT_DNS_SERVERS_RECONFIGURED)

extern struct k_sem conn_mgr_mon_updated;
extern struct k_mutex conn_mgr_mon_lock;

/* Cause conn_mgr_connectivity to Initialize all connectivity implementation bindings */
void conn_mgr_conn_init(void);

/* Index of the iface in the state array, -ENOENT if the iface is not tracked */
int conn_mgr_get_index_for_if(struct net_if *iface);

/* Changes recorded by the event handlers for the monitor thread to apply */
#define CONN_MGR_MON_UP_CHANGED		BIT(0)	/* Read the oper-up state again */
#define CONN_MGR_MON_IPV6_GAINED	BIT(1)	/* Set IPv6 if a global address is preferred */
#define CONN_MGR_MON_IPV6_LOST		BIT(2)	/* Clear IPv6 if no global address is */
#define CONN_MGR_MON_IPV4_GAINED	BIT(3)	/* Set IPv4 if a global address is preferred */
#define CONN_MGR_MON_IPV4_LOST		BIT(4)	/* Clear IPv4 if no global address is */

/* Record changes of the iface at idx and wake the monitor thread. Takes no lock, so it can be
 * called from an event handler.
 */
void conn_mgr_mon_iface_changed(int idx, atomic_val_t changes);

/* Internal helper function to allow the shell net cm command to safely read conn_mgr state. */
uint16_t conn_mgr_if_state(struct net_if *iface);

#endif /* __CONN_MGR_PRV_H__ */
