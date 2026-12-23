/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_SUBSYS_NET_LIB_SNMP_MIB2_SNMP_H_
#define ZEPHYR_SUBSYS_NET_LIB_SNMP_MIB2_SNMP_H_

#include <stdbool.h>

/* Tell the snmp group that the agent starts, which snmpSetSerialNo reflects. */
void snmp_mib2_snmp_restart(void);

/*
 * Read snmpEnableAuthenTraps: whether authenticationFailure notifications may
 * be sent. Returns 0, or -EIO when the stored value is not usable.
 */
int snmp_mib2_snmp_authen_traps_get(bool *enabled);

#endif /* ZEPHYR_SUBSYS_NET_LIB_SNMP_MIB2_SNMP_H_ */
