/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_SUBSYS_NET_LIB_SNMP_SNMP_TRANSPORT_H_
#define ZEPHYR_SUBSYS_NET_LIB_SNMP_SNMP_TRANSPORT_H_

#include <stddef.h>
#include <stdint.h>

#include <zephyr/net/net_ip.h>

/*
 * Kernel uptime in milliseconds at the last snmp_agent_start(), zero before
 * the first: the re-initialization epoch that sysUpTime counts from.
 */
int64_t snmp_agent_start_uptime(void);

/*
 * Send a datagram from the agent's socket of the destination's family.
 * Returns 0, -ENOTCONN when the agent is not running, or the negative errno
 * of the send.
 */
int snmp_transport_send(const struct net_sockaddr *dst, net_socklen_t dst_len, const void *data,
			size_t len);

#endif /* ZEPHYR_SUBSYS_NET_LIB_SNMP_SNMP_TRANSPORT_H_ */
