/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_SUBSYS_NET_LIB_SNMP_SNMP_STORAGE_H_
#define ZEPHYR_SUBSYS_NET_LIB_SNMP_SNMP_STORAGE_H_

#include <stddef.h>

#include <zephyr/net/snmp.h>

/*
 * Access to the storage in use: the application's or, with
 * CONFIG_SNMP_STORAGE_RAM, the agent's own. Without either both report
 * -ENOENT. A load that claims more than size bytes reports -EMSGSIZE.
 */
int snmp_storage_load(enum snmp_storage_item item, void *buf, size_t size);
int snmp_storage_store(enum snmp_storage_item item, const void *data, size_t len);

/* Replace the storage, with NULL by the default one; snmp_agent_set_storage()
 * calls this with the agent stopped.
 */
void snmp_storage_set(const struct snmp_storage *storage);

#endif /* ZEPHYR_SUBSYS_NET_LIB_SNMP_SNMP_STORAGE_H_ */
