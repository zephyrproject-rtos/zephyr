/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_SUBSYS_NET_LIB_SNMP_SNMP_TRANSPORT_H_
#define ZEPHYR_SUBSYS_NET_LIB_SNMP_SNMP_TRANSPORT_H_

#include <stdint.h>

/*
 * Kernel uptime in milliseconds at the last snmp_agent_start(), zero before
 * the first: the re-initialization epoch that sysUpTime counts from.
 */
int64_t snmp_agent_start_uptime(void);

#endif /* ZEPHYR_SUBSYS_NET_LIB_SNMP_SNMP_TRANSPORT_H_ */
