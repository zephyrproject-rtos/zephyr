/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_SUBSYS_NET_LIB_SNMP_SNMP_NOTIFY_H_
#define ZEPHYR_SUBSYS_NET_LIB_SNMP_SNMP_NOTIFY_H_

/* Notifications the agent itself originates; no-ops without receivers. */
void snmp_notify_cold_start(void);
void snmp_notify_authentication_failure(void);

/* Wait for the notification that is being sent, if there is one. */
void snmp_notify_wait(void);

#endif /* ZEPHYR_SUBSYS_NET_LIB_SNMP_SNMP_NOTIFY_H_ */
