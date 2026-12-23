/*
 * Copyright (c) 2019 Intel Corporation
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <zephyr/logging/log.h>
LOG_MODULE_DECLARE(conn_mgr, CONFIG_NET_CONNECTION_MANAGER_LOG_LEVEL);

#include <errno.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_log.h>
#include <zephyr/net/net_mgmt.h>
#include "conn_mgr_private.h"

/* With CONFIG_NET_MGMT_EVENT_DIRECT the handlers run in the thread that raised the event, which
 * may hold the lock of an interface, while the net_mgmt callback lock is held. They therefore take
 * no lock and only record which interface changed. The monitor thread reads the interface state.
 */
static void conn_mgr_iface_events_handler(uint64_t mgmt_event, struct net_if *iface,
					  void *info __unused, size_t info_length __unused,
					  void *user_data __unused)
{
	int idx;

	NET_DBG("%s event 0x%" PRIx64 " received on iface %d (%p)", "Iface", mgmt_event,
		net_if_get_by_iface(iface), iface);

	if ((mgmt_event & CONN_MGR_IFACE_EVENTS_MASK) != mgmt_event) {
		return;
	}

	idx = conn_mgr_get_index_for_if(iface);
	if (idx < 0) {
		return;
	}

	NET_DBG("Iface index %d", idx);

	conn_mgr_mon_iface_changed(idx, CONN_MGR_MON_UP_CHANGED);
}

NET_MGMT_REGISTER_EVENT_HANDLER(conn_mgr_iface_events, CONN_MGR_IFACE_EVENTS_MASK,
				conn_mgr_iface_events_handler, NULL);

#if defined(CONFIG_NET_IPV6)
static void conn_mgr_ipv6_events_handler(uint64_t mgmt_event, struct net_if *iface,
					 void *info __unused, size_t info_length __unused,
					 void *user_data __unused)
{
	int idx;

	NET_DBG("%s event 0x%" PRIx64 " received on iface %d (%p)", "IPv6", mgmt_event,
		net_if_get_by_iface(iface), iface);

	if ((mgmt_event & CONN_MGR_IPV6_EVENTS_MASK) != mgmt_event) {
		return;
	}

	idx = conn_mgr_get_index_for_if(iface);
	if (idx < 0) {
		return;
	}

	NET_DBG("Iface index %d", idx);

	switch (NET_MGMT_GET_COMMAND(mgmt_event)) {
	case NET_EVENT_IPV6_CMD_DAD_SUCCEED:
		__fallthrough;
	case NET_EVENT_IPV6_CMD_ADDR_ADD:
		conn_mgr_mon_iface_changed(idx, CONN_MGR_MON_IPV6_GAINED);
		break;
	case NET_EVENT_IPV6_CMD_DAD_FAILED:
		__fallthrough;
	case NET_EVENT_IPV6_CMD_ADDR_DEL:
		conn_mgr_mon_iface_changed(idx, CONN_MGR_MON_IPV6_LOST);
		break;
	default:
		break;
	}
}

NET_MGMT_REGISTER_EVENT_HANDLER(conn_mgr_ipv6_events, CONN_MGR_IPV6_EVENTS_MASK,
				conn_mgr_ipv6_events_handler, NULL);
#endif /* CONFIG_NET_IPV6 */

#if defined(CONFIG_NET_IPV4)
static void conn_mgr_ipv4_events_handler(uint64_t mgmt_event, struct net_if *iface,
					 void *info __unused, size_t info_length __unused,
					 void *user_data __unused)
{
	int idx;

	NET_DBG("%s event 0x%" PRIx64 " received on iface %d (%p)", "IPv4", mgmt_event,
		net_if_get_by_iface(iface), iface);

	if ((mgmt_event & CONN_MGR_IPV4_EVENTS_MASK) != mgmt_event) {
		return;
	}

	idx = conn_mgr_get_index_for_if(iface);
	if (idx < 0) {
		return;
	}

	NET_DBG("Iface index %d", idx);

	switch (NET_MGMT_GET_COMMAND(mgmt_event)) {
	case NET_EVENT_IPV4_CMD_ACD_SUCCEED:
		__fallthrough;
	case NET_EVENT_IPV4_CMD_ADDR_ADD:
		conn_mgr_mon_iface_changed(idx, CONN_MGR_MON_IPV4_GAINED);
		break;
	case NET_EVENT_IPV4_CMD_ACD_FAILED:
		__fallthrough;
	case NET_EVENT_IPV4_CMD_ADDR_DEL:
		conn_mgr_mon_iface_changed(idx, CONN_MGR_MON_IPV4_LOST);
		break;
	default:
		break;
	}
}

NET_MGMT_REGISTER_EVENT_HANDLER(conn_mgr_ipv4_events, CONN_MGR_IPV4_EVENTS_MASK,
				conn_mgr_ipv4_events_handler, NULL);
#endif /* CONFIG_NET_IPV4 */

#if defined(CONFIG_DNS_RESOLVER)
static void conn_mgr_dns_events_handler(uint64_t mgmt_event, struct net_if *iface __unused,
					void *info __unused, size_t info_length __unused,
					void *user_data __unused)
{
	NET_DBG("DNS event 0x%" PRIx64 " received", mgmt_event);

	if ((mgmt_event & CONN_MGR_DNS_EVENTS_MASK) != mgmt_event) {
		return;
	}

	k_sem_give(&conn_mgr_mon_updated);
}

NET_MGMT_REGISTER_EVENT_HANDLER(conn_mgr_dns_events, CONN_MGR_DNS_EVENTS_MASK,
				conn_mgr_dns_events_handler, NULL);
#endif /* CONFIG_DNS_RESOLVER */
