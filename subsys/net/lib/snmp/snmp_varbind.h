/*
 * SPDX-FileCopyrightText: Copyright The Zephyr Project Contributors
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef ZEPHYR_SUBSYS_NET_LIB_SNMP_SNMP_VARBIND_H_
#define ZEPHYR_SUBSYS_NET_LIB_SNMP_SNMP_VARBIND_H_

#include <stddef.h>
#include <stdint.h>

#include <zephyr/net/snmp.h>

#include "snmp_ber.h"

/*
 * Decode the value of a variable binding. oid_buf receives the
 * sub-identifiers of an OID value. Returns -ENOTSUP for a type the agent
 * does not know and -EMSGSIZE for a value of a length that no instance of the
 * type in val->type has here. Any other error is a value that does not decode
 * as that type.
 */
int snmp_varbind_decode_value(struct snmp_ber_reader *vb, struct snmp_value *val,
			      uint32_t *oid_buf);

/*
 * Size of one encoded variable binding, header included, or 0 when the name
 * or the value cannot be encoded.
 */
size_t snmp_varbind_size(const uint32_t *name, size_t name_len, const struct snmp_value *val);

/*
 * Append one variable binding. Nothing is written on error: -EINVAL when the
 * name or the value cannot be encoded, -EMSGSIZE when it does not fit.
 */
int snmp_varbind_write(struct snmp_ber_writer *w, const uint32_t *name, size_t name_len,
		       const struct snmp_value *val);

#endif /* ZEPHYR_SUBSYS_NET_LIB_SNMP_SNMP_VARBIND_H_ */
